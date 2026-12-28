/*
 * GPS208 platform hooks for the UniFi agent: flash, telemetry, applying the
 * controller's port settings and the inform TCP connection.
 */
#include <string.h>
#include "CH57x_common.h"
#include "eth_driver.h"
#include "../src/app.h"
#include "uf_hw.h"
#include "uf_agent.h"
#include "uf_cfg.h"
#include "uf_msg.h"
#include "uf_http.h"
#include "uf_store.h"

int unifi_sock = -1;

static uint8_t started, connected, vlan_ignored;
static uint32_t restart_at;
static uint16_t sent, src_port = 49152;
static uint8_t rxbuf[WCHNET_TCP_MSS];

/* ---- flash, time, randomness, log ---- */
uint8_t uh_flash_read(uint32_t addr, uint8_t *buf, uint16_t len)
{
    memcpy(buf, (const void *)addr, len);
    return 1;
}

uint8_t uh_flash_erase(uint32_t addr) { return !cf_erase(addr); }

uint8_t uh_flash_write(uint32_t addr, const uint8_t *buf, uint16_t len)
{
    return !cf_write(addr, buf, len);
}

uint32_t uh_uptime(void) { return ms_now / 1000; }

/* Only used for CBC initialisation vectors, which need not be secret. The
 * chip has no random generator: mix the unit's MAC with timing jitter. */
void uh_random(uint8_t *buf, uint8_t len)
{
    static uint32_t x;

    if (!x)
        x = crc32_buf(net.mac, 6) | 1;
    while (len--) {
        x ^= SysTick->VAL + ms_now;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        *buf++ = (uint8_t)(x >> 8);
    }
}

void uh_log(const char *msg, uint16_t val) { log_printf("%s%u\r\n", msg, val); }
void uh_log_x(const char *msg, const char *s) { log_printf("%s%s\r\n", msg, s); }

/* ---- what the switch reports ---- */
uint8_t uh_ip(uint8_t *ip)
{
    if (!net.up)
        return 0;
    memcpy(ip, net.ip, 4);
    return 1;
}

static void be64(uint8_t *d, uint64_t v)
{
    int i;

    for (i = 7; i >= 0; i--, v >>= 8)
        d[i] = (uint8_t)v;
}

void uh_telemetry(void)
{
    int i;

    for (i = 0; i < UF_NPORTS; i++) {
        struct uf_tport *t = &uf_tele.p[i];
        const struct port_stat *s = &ports[i];

        t->enabled = s->enabled;
        t->up = s->up;
        t->speed = s->speed;
        t->full_duplex = s->full;
        be64(t->rx_pkts, s->rx_pkts);
        be64(t->tx_pkts, s->tx_pkts);
        be64(t->rx_bytes, s->rx_bytes);
        be64(t->tx_bytes, s->tx_bytes);
        t->rx_err = s->rx_err;
        t->tx_err = s->tx_drop;
        t->macs = 0;
        t->poe_on = i < UF_NPOE && poe_port_on(i + 1);
        t->poe_dw = i < UF_NPOE && poe.valid ? poe.dw[i] : 0;
        t->poe_dv = i < UF_NPOE && poe.valid ? poe.dv : 0;
    }
    uf_tele.blocked = loop_blocked;
    uf_tele.aggregated = 0;
    if (uf_live.nv != 0xff && uf_live.has_lag)
        for (i = 0; i < 2; i++)
            if (cfg.lag_mode[i] != LAG_OFF)
                uf_tele.aggregated |= cfg.lag[i];
}

uint8_t uh_uplink(void) { return cfg.uplink; }

/* A group this hardware can form: 2 to 4 of the first four ports of one
 * chip, without the uplink. Returns the chip, -1 otherwise. */
static int lag_chip(uint16_t m)
{
    int i, c = -1, n = 0;

    for (i = 0; i < NPORTS; i++) {
        if (!(m & (1u << i)))
            continue;
        if ((c >= 0 && sw_chip_of(i) != c) || sw_port_of(i) > 3 || i + 1 == cfg.uplink)
            return -1;
        c = sw_chip_of(i);
        n++;
    }
    return n >= 2 ? c : -1;
}

/* Jumbo frames, flow control, loop protection and LACP groups */
static void apply_extras(void)
{
    uint16_t what = 0, want, lag[2] = { 0, 0 };
    uint8_t mode[2] = { LAG_OFF, LAG_OFF };
    int g, c;

    if (uf_plan.jumbo && cfg.jumbo != uf_plan.jumbo) {
        cfg.jumbo = uf_plan.jumbo;
        what |= SW_JUMBO;
    }
    if (uf_plan.loop && (uf_plan.loop == 2) != (cfg.loop != 0)) {
        cfg.loop = uf_plan.loop == 2 ? 2 : 0;
        what |= SW_LOOP;
    }
    want = (uint16_t)((cfg.flow_on & ~uf_plan.flow_off) | uf_plan.flow_on);
    if (want != cfg.flow_on)
        what |= SW_FLOW;
    cfg.flow_on = want;
    want = (uint16_t)((cfg.flow_off & ~uf_plan.flow_on) | uf_plan.flow_off);
    if (want != cfg.flow_off)
        what |= SW_FLOW;
    cfg.flow_off = want;

    if (uf_plan.has_lag) {
        for (g = 0; g < 2; g++) {
            if (!uf_plan.lag[g])
                continue;
            c = lag_chip(uf_plan.lag[g]);
            if (c < 0 || lag[c]) {
                log_printf("unifi: aggregate of ports %x not possible on this hardware, NOT applied\r\n",
                           uf_plan.lag[g]);
                continue;
            }
            lag[c] = uf_plan.lag[g];
            mode[c] = LAG_ACTIVE;
        }
        if (uf_plan.n_lag > 2)
            log_printf("unifi: only two aggregates are possible\r\n");
        for (c = 0; c < 2; c++) {
            if (cfg.lag[c] != lag[c] || cfg.lag_mode[c] != mode[c])
                what |= SW_LAG;
            cfg.lag[c] = lag[c];
            cfg.lag_mode[c] = mode[c];
        }
    }
    if (what)
        features_apply(what);
}

/* The controller's VLANs become the switch's own. Returns why they could not,
 * and then what was there stays. */
static const char *apply_vlans(void)
{
    struct vlan t[NVLAN], old[NVLAN];
    uint16_t pvid[NPORTS], was_pvid[NPORTS], up = (uint16_t)(1u << (cfg.uplink - 1));
    uint8_t was_on = cfg.vlan_on, split = uf_plan.nv > 1;
    const char *err;
    int i, k, j, n = 1;

    memset(t, 0, sizeof(t));
    t[0].id = 1;
    for (j = 0; j < uf_plan.nv; j++) {
        if (uf_plan.vid[j] == 1)
            k = 0;
        else if (n < NVLAN)
            k = n++;
        else
            return "more than 8 VLANs";
        t[k].id = uf_plan.vid[j];
        t[k].members = uf_plan.member[j];
        t[k].untagged = (uint16_t)(uf_plan.member[j] & ~uf_plan.tagged[j]);
    }
    /* a port is always an untagged member of the VLAN of its PVID */
    for (i = 0; i < NPORTS; i++) {
        pvid[i] = uf_plan.pvid[i];
        if (pvid[i] != 1)
            split = 1;
        for (k = 0; k < n && t[k].id != pvid[i]; k++)
            ;
        if (k == n)
            return "a port has a VLAN that does not exist";
        t[k].members |= (uint16_t)(1u << i);
        t[k].untagged |= (uint16_t)(1u << i);
    }
    /* the management network must still come in from the uplink, the same way */
    for (k = 0; k < n && t[k].id != mgmt_vid(); k++)
        ;
    if ((split || mgmt_vid() != 1)
        && (k == n || !(t[k].members & up) || (mgmt_vid() == 1 && pvid[cfg.uplink - 1] != 1)))
        return "they would cut off the management network";

    memcpy(old, cfg.vlan, sizeof(old));
    memcpy(was_pvid, cfg.pvid, sizeof(was_pvid));
    for (k = 0; k < n; k++)             /* keep the names given to each id */
        for (i = 0; i < NVLAN; i++)
            if (old[i].id == t[k].id)
                memcpy(t[k].name, old[i].name, sizeof(t[k].name));
    if (split == was_on && (!split || (!memcmp(t, old, sizeof(t)) && !memcmp(pvid, was_pvid, sizeof(pvid)))))
        return 0;
    memcpy(cfg.vlan, t, sizeof(t));
    memcpy(cfg.pvid, pvid, sizeof(pvid));
    cfg.vlan_on = split;
    err = sw_apply(SW_VLAN);
    if (err) {
        memcpy(cfg.vlan, old, sizeof(old));
        memcpy(cfg.pvid, was_pvid, sizeof(was_pvid));
        cfg.vlan_on = was_on;
        sw_apply(SW_VLAN);
    }
    return err;
}

/* The address the controller gives the switch. The management chip restarts to
 * take it; the traffic and the PoE go on. */
static void apply_net(void)
{
    const struct uf_net *n = &uf_plan.net;
    int i, in_net = 1;

    if (!n->dhcp) {
        if (!(n->ip[0] | n->ip[1] | n->ip[2] | n->ip[3]))
            return;                     /* nothing sent */
        for (i = 0; i < 4; i++)
            if ((n->ip[i] ^ n->gw[i]) & n->mask[i])
                in_net = 0;
        if (!n->mask[0] || n->ip[0] == 0 || n->ip[0] >= 224
            || (!in_net && (n->gw[0] | n->gw[1] | n->gw[2] | n->gw[3]))) {
            log_printf("unifi: address NOT applied: it does not make sense\r\n");
            return;
        }
        if (!cfg.dhcp && !memcmp(cfg.ip, n->ip, 4) && !memcmp(cfg.mask, n->mask, 4) && !memcmp(cfg.gw, n->gw, 4))
            return;
        memcpy(cfg.ip, n->ip, 4);
        memcpy(cfg.mask, n->mask, 4);
        memcpy(cfg.gw, n->gw, 4);
    } else if (cfg.dhcp) {
        return;
    }
    cfg.dhcp = n->dhcp;
    if (config_save())
        return;
    log_printf("unifi: new address, the management chip restarts\r\n");
    restart_at = (ms_now + 3000) | 1;   /* after the applied version is stored */
}

/* the name given in the controller becomes the switch's own */
void uh_set_name(const char *name, uint8_t len)
{
    char before[sizeof(cfg.host)], wanted[sizeof(cfg.host)];

    if (len > sizeof(wanted) - 1)
        len = sizeof(wanted) - 1;
    memcpy(wanted, name, len);
    wanted[len] = 0;
    strcpy(before, cfg.host);
    host_set(wanted);
    if (strcmp(before, cfg.host))
        config_save();
}

/* Port and PoE enable, VLANs, speeds, address and the settings above are applied */
uint8_t uh_apply(void)
{
    const char *why;
    int i;

    for (i = 0; i < UF_NPORTS; i++) {
        int en = (uf_plan.enable >> i) & 1;

        /* the controller's names show on the switch's own page too */
        if (((uf_plan.has_name >> i) & 1) && uf_plan.name[i][0]) {
            strncpy(cfg.name[i], uf_plan.name[i], sizeof(cfg.name[0]) - 1);
            cfg.name[i][sizeof(cfg.name[0]) - 1] = 0;
        }
        if (en != ports[i].enabled) {
            if (sw_port_enable(i + 1, en))
                return UF_AE_TABLE;
            ports[i].enabled = (uint8_t)en;
        }
        if (uf_plan.speed[i] != cfg.speed[i] && !(i + 1 == cfg.uplink && uf_plan.speed[i] > 1)) {
            cfg.speed[i] = uf_plan.speed[i];
            sw_port_speed(i + 1);
        }
        if (i < UF_NPOE) {
            int on = en && !((uf_plan.poe_off >> i) & 1);
            if (on != poe_port_wanted(i + 1))
                poe_set(i + 1, on);
        }
    }
    apply_extras();
    why = apply_vlans();
    vlan_ignored = why != 0;
    if (why)
        log_printf("unifi: VLANs NOT applied: %s\r\n", why);
    apply_net();
    return UF_AE_NONE;
}

uint8_t uh_command(const char *cmd, uint32_t port)
{
    if (!strcmp(cmd, "reboot")) {
        /* restarts the management chip only: traffic and PoE go on */
        sys_reboot();
    }
    if (!strcmp(cmd, "power-cycle") && port >= 1 && port <= UF_NPOE) {
        poe_cycle((int)port);
        return 1;
    }
    return 0;
}

/* ---- transport ---- */
static void finish(uint8_t result)
{
    if (unifi_sock >= 0) {
        WCHNET_SocketClose((uint8_t)unifi_sock, result == UF_XR_OK ? TCP_CLOSE_NORMAL : TCP_CLOSE_ABANDON);
        unifi_sock = -1;
    }
    connected = 0;
    uf_agent_done(result);
}

uint8_t uh_tcp_open(const uint8_t *ip, uint16_t port)
{
    SOCK_INF s;
    uint8_t id;

    memset(&s, 0, sizeof(s));
    memcpy(s.IPAddr, ip, 4);
    s.DesPort = port;
    s.SourPort = src_port;
    src_port = src_port == 65000 ? 49152 : src_port + 1;
    s.ProtoType = PROTO_TYPE_TCP;
    s.RecvStartPoint = (uint32_t)rxbuf;
    s.RecvBufLen = sizeof(rxbuf);
    if (WCHNET_SocketCreat(&id, &s))
        return 0;
    if (WCHNET_SocketConnect(id)) {
        WCHNET_SocketClose(id, TCP_CLOSE_ABANDON);
        return 0;
    }
    unifi_sock = id;
    sent = 0;
    connected = 0;
    return 1;
}

void uh_udp_discovery(void) { }

SEAM void unifi_tcp_event(uint8_t sock, uint8_t ev)
{
    if ((int)sock != unifi_sock)
        return;
    if (ev & SINT_STAT_CONNECT)
        connected = 1;
    if (ev & SINT_STAT_TIM_OUT)
        finish(UF_XR_CONNECT);
    else if (ev & SINT_STAT_DISCONNECT) {
        uint8_t ok = uf_resp_closed() == UF_RS_DONE;
        unifi_sock = -1;
        finish(ok ? UF_XR_OK : UF_XR_ABORT);
    }
}

SEAM void unifi_tcp_data(const uint8_t *p, int len)
{
    uint8_t st;

    /* the reply shares the buffer of the request: it may not come early */
    if (sent < uf_xfer.len) {
        finish(UF_XR_ABORT);
        return;
    }
    st = uf_resp_feed(p, (uint16_t)len);
    if (st == UF_RS_DONE)
        finish(UF_XR_OK);
    else if (st == UF_RS_ERROR)
        finish(UF_XR_ABORT);
}

/* ---- life cycle ---- */
SEAM void unifi_start(void) { started = 0; }

static void start(void)
{
    static const uint8_t none[4];
    const uint8_t *ctrl = memcmp(cfg.ctrl_ip, none, 4) ? cfg.ctrl_ip : net.gw;

    uf_agent_init(net.mac, ctrl, cfg.ctrl_port);
    strcpy(uf_self.hostname, cfg.host);     /* the start wipes it */
    started = 1;
}

SEAM void unifi_poll(void)
{
    static uint32_t first;

    if (restart_at && (int32_t)(ms_now - restart_at) >= 0) {
        restart_at = 0;
        sys_reboot();
    }
    if (!net.up)
        return;
    strcpy(uf_self.hostname, cfg.host);     /* it can be renamed at any time */
    /* let the PoE controller and the switches be read once before reporting */
    if (!started) {
        if (!first)
            first = ms_now;
        if (ms_now - first < 5000)
            return;
        start();
    }
    if (unifi_sock >= 0 && connected && sent < uf_xfer.len)
        sent += (uint16_t)net_tcp_send((uint8_t)unifi_sock, uf_xfer.buf + sent, uf_xfer.len - sent);
    if (uf_agent_expired())
        finish(UF_XR_ABORT);
    uf_agent_poll();
}

void unifi_forget(void)
{
    if (!started)
        uf_store_load();
    uf_agent_forget();
}

void unifi_status(void)
{
    if (!started) {
        log_printf("unifi: %s\r\n", cfg.unifi ? "waiting for the network" : "off");
        return;
    }
    log_printf("unifi: %s, controller %u.%u.%u.%u:%u\r\n",
               (uf_state.flags & UF_SF_ADOPTED) ? "adopted" : "not adopted",
               uf_state.ctrl_ip[0], uf_state.ctrl_ip[1], uf_state.ctrl_ip[2], uf_state.ctrl_ip[3], uf_state.ctrl_port);
    log_printf("inform %u  ok %u  failed %u  last http %u  auth errors %u\r\n",
               uf_agent.n_inform, uf_agent.n_ok, uf_agent.n_fail, uf_agent.last_status, uf_agent.n_auth_fail);
    log_printf("largest reply %u  too large %u  config error %u  apply error %u%s\r\n",
               uf_agent.max_resp, uf_agent.n_oversize, uf_agent.last_cfg_err, uf_agent.last_apply_err,
               vlan_ignored ? "  (VLANs ignored)" : "");
}

/* one line for the web status */
void unifi_json(int *adopted, int *ok, int *fail, int *http, int *vlan)
{
    *adopted = started && (uf_state.flags & UF_SF_ADOPTED);
    *ok = started ? uf_agent.n_ok : 0;
    *fail = started ? uf_agent.n_fail : 0;
    *http = started ? uf_agent.last_status : 0;
    *vlan = vlan_ignored;
}

uint16_t uh_mgmt_vlan(void) { return cfg.vlan_on ? (uint16_t)mgmt_vid() : 1; }
