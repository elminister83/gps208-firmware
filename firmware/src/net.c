/*
 * WCH network library glue: address (DHCP with a fixed fallback), the web
 * server socket and the events of the UniFi connection.
 */
#include <string.h>
#include "CH57x_common.h"
#include "eth_driver.h"
#include "app.h"

#define HTTP_PORT   80
#define RXBUF       WCHNET_TCP_MSS
#define FALLBACK_MS 30000
#define RETRY_MS    600000
#define USE_FIXED   0x5A        /* kept in a register across a software reset */

struct netstate net;

#define NWEB 2
static uint8_t rxbuf[NWEB][RXBUF];
static int8_t rxowner[NWEB] = { -1, -1 };
static uint8_t listen_sock;
static uint32_t dhcp_since;
static uint8_t listening, fixed, leasing;

void ETH_IRQHandler(void)
{
    WCHNET_ETHIsr();
}

static void listen_web(void)
{
    SOCK_INF s;

    if (listening)
        return;
    memset(&s, 0, sizeof(s));
    s.SourPort = HTTP_PORT;
    s.ProtoType = PROTO_TYPE_TCP;
    if (!WCHNET_SocketCreat(&listen_sock, &s) && !WCHNET_SocketListen(listen_sock))
        listening = 1;
}

static uint8_t dhcp_event(uint8_t status, void *arg)
{
    const uint8_t *p = arg;

    if (status) {
        log_printf("dhcp: no lease (%02x)\r\n", status);
        return 1;
    }
    memcpy(net.ip, p, 4);
    memcpy(net.gw, p + 4, 4);
    memcpy(net.mask, p + 8, 4);
    net.dhcp_ok = 1;
    net.up = 1;
    log_printf("dhcp: %u.%u.%u.%u\r\n", net.ip[0], net.ip[1], net.ip[2], net.ip[3]);
    listen_web();
    return 0;
}

/* The address on the unit's label: the factory keeps it as 12 hex digits in
 * the data flash, which this firmware only reads. Without it (data flash
 * cleared) the processor's own address is used. */
#define LABEL_MAC   ((const char *)0x3E820u)

SEAM void mac_load(uint8_t *mac)
{
    uint8_t m[6] = { 0 };
    int i;

    for (i = 0; i < 12; i++) {
        char c = LABEL_MAC[i];
        int v = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;

        if (v < 0)
            break;
        m[i >> 1] = (uint8_t)(m[i >> 1] << 4 | v);
    }
    if (i == 12 && !(m[0] & 1) && (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]))
        memcpy(mac, m, 6);
    else
        WCHNET_GetMacAddr(mac);
}

static void start_stack(const uint8_t *ip, const uint8_t *gw, const uint8_t *mask)
{
    uint8_t r = ETH_LibInit((uint8_t *)ip, (uint8_t *)gw, (uint8_t *)mask, net.mac);

    if (r)
        log_printf("net: init error %02x\r\n", r);
}

void net_rejoin(void)
{
    if (!leasing)           /* not started yet, or a fixed address */
        return;
    WCHNET_DHCPStop();
    net.up = net.dhcp_ok = 0;
    WCHNET_DHCPSetHostname(cfg.host);
    WCHNET_DHCPStart(dhcp_event);
    dhcp_since = ms_now;
}

void net_init(void)
{
    static const uint8_t none[4];

    fixed = R8_GLOB_RESET_KEEP == USE_FIXED;
    R8_GLOB_RESET_KEEP = 0;
    mac_load(net.mac);
    if (cfg.dhcp && !fixed) {
        start_stack(none, none, none);
        WCHNET_DHCPSetHostname(cfg.host);
        WCHNET_DHCPStart(dhcp_event);
        dhcp_since = ms_now;
        leasing = 1;
    } else {
        memcpy(net.ip, cfg.ip, 4);
        memcpy(net.gw, cfg.gw, 4);
        memcpy(net.mask, cfg.mask, 4);
        start_stack(net.ip, net.gw, net.mask);
        net.up = 1;
        listen_web();
    }
}

static void release(uint8_t id)
{
    int i;

    for (i = 0; i < NWEB; i++)
        if (rxowner[i] == (int8_t)id)
            rxowner[i] = -1;
}

static void accept_web(uint8_t id)
{
    int i;

    release(id);
    for (i = 0; i < NWEB; i++)
        if (rxowner[i] < 0) {
            rxowner[i] = (int8_t)id;
            WCHNET_ModifyRecvBuf(id, (uint32_t)rxbuf[i], RXBUF);
            web_open(id);
            return;
        }
    WCHNET_SocketClose(id, TCP_CLOSE_RST);
}

static void socket_event(uint8_t id, uint8_t ev)
{
    int unifi = (int)id == unifi_sock;

    if (ev & SINT_STAT_CONNECT) {
        if (unifi)
            unifi_tcp_event(id, SINT_STAT_CONNECT);
        else
            accept_web(id);
    }
    if (ev & SINT_STAT_RECV) {
        uint32_t addr, len;
        /* hand the bytes over in place, then release them */
        while (WCHNET_SocketRecvLen(id, 0)) {
            len = WCHNET_SocketRecvLen(id, &addr);
            if (!len)
                break;
            if (len > SocketInf[id].RecvStartPoint + SocketInf[id].RecvBufLen - addr)
                len = SocketInf[id].RecvStartPoint + SocketInf[id].RecvBufLen - addr;
            if (unifi)
                unifi_tcp_data((const uint8_t *)addr, (int)len);
            else
                web_input(id, (const uint8_t *)addr, (int)len);
            if (WCHNET_SocketRecv(id, 0, &len) || !len)
                break;
        }
    }
    if (ev & (SINT_STAT_DISCONNECT | SINT_STAT_TIM_OUT)) {
        if (unifi)
            unifi_tcp_event(id, ev & (SINT_STAT_DISCONNECT | SINT_STAT_TIM_OUT));
        else {
            web_closed(id);
            release(id);
        }
    }
}

int net_tcp_send(uint8_t sock, const void *p, uint32_t len)
{
    uint32_t n = len;

    if (WCHNET_SocketSend(sock, (uint8_t *)p, &n))
        return 0;
    return (int)n;
}

SEAM void net_poll(void)
{
    uint8_t g, i, ev;

    WCHNET_MainTask();
    if (WCHNET_QueryGlobalInt()) {
        g = WCHNET_GetGlobalInt();
        if (g & GINT_STAT_PHY_CHANGE) {
            net.link = (WCHNET_GetPHYStatus() & PHY_Linked_Status) != 0;
            log_printf("net: link %s\r\n", net.link ? "up" : "down");
        }
        /* without an address yet the library takes anyone else's packets from
         * 0.0.0.0 (a neighbour asking DHCP) for a conflict */
        if ((g & GINT_STAT_IP_CONFLI) && net.up)
            log_printf("net: address conflict\r\n");
        if (g & GINT_STAT_SOCKET)
            for (i = 0; i < WCHNET_MAX_SOCKET_NUM; i++) {
                ev = WCHNET_GetSocketInt(i);
                if (ev)
                    socket_event(i, ev);
            }
    }
    if (cfg.dhcp && !fixed && !net.up && ms_now - dhcp_since > FALLBACK_MS) {
        log_printf("net: no DHCP server, restarting with the fixed address\r\n");
        /* with a change on trial, restarting undoes it: ask DHCP again there */
        if (!web_vlan_pending())
            R8_GLOB_RESET_KEEP = USE_FIXED;
        sys_reboot();
    }
    /* on the fallback address and nobody using it: ask DHCP again */
    if (cfg.dhcp && fixed && ms_now > RETRY_MS && web_idle_ms() > RETRY_MS)
        sys_reboot();
}
