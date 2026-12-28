/* GPS208 V6 management firmware: shared declarations. */
#ifndef APP_H
#define APP_H

#include <stdint.h>
#include <stddef.h>

#define FW_VERSION  "0.9.0"
#define NPORTS      10      /* 8 PoE ports + 2 uplinks */
#define NPOE        8

/* ---- time, log, console (main.c / console.c) ---- */
extern volatile uint32_t ms_now;
void delay_us(uint32_t us);
void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_puts(const char *s);
int parse_ip(const char *s, uint8_t *ip);              /* 0 = good */
#define NARGS 22
int console_words(char *line, char **a);                /* splits in place */
void log_capture(char *buf, int max);                   /* output goes to buf... */
int log_captured(void);                                 /* ...until here; bytes written */
void cli_help(void);
int cli_run(int n, char **a);                           /* 0 = unknown command */
int cli_features(int step);             /* prints a piece of the feature settings; 0 = no more */
void cli_feature_state(void);
void console_init(void);
void console_start(void);                    /* first prompt */
void console_lock(void);
void console_poll(void);
void sys_reboot(void);

/* single producer (interrupt), single consumer (main loop) */
struct ring { volatile uint8_t head, tail; uint8_t buf[128]; };
static inline void ring_put(struct ring *r, uint8_t c)
{
    uint8_t n = (uint8_t)((r->head + 1) & 127);
    if (n != r->tail) {
        r->buf[r->head] = c;
        r->head = n;
    }
}
static inline int ring_get(struct ring *r)
{
    int c;
    if (r->tail == r->head)
        return -1;
    c = r->buf[r->tail];
    r->tail = (uint8_t)((r->tail + 1) & 127);
    return c;
}

/* ---- PoE controller U4 on UART3 (poe.c) ---- */
struct poe {
    uint16_t dw[NPOE];      /* power per port, tenths of a watt */
    uint16_t dv;            /* PoE rail, tenths of a volt */
    uint8_t mask;           /* enabled ports as reported, bit7 = port 1 */
    uint8_t valid;          /* a reply was read in the last 10 s */
    uint32_t replies;
};
extern struct poe poe;
void poe_init(void);
void poe_poll(void);
int poe_port_on(int port);                  /* 1..8 */
int  poe_port_wanted(int port);
void poe_set(int port, int on);
void poe_cycle(int port);
uint16_t poe_total_dw(void);

/* ---- two-wire bus to the RTL8367S (smi.c) ---- */
int smi_probe(int chip);                    /* finds the wiring, returns chip id or -1 */
int smi_present(int chip);
int smi_read(int chip, uint16_t reg);       /* value or -1 */
int smi_write(int chip, uint16_t reg, uint16_t val);
/* MDIO to the RTL8201F on PB23/PB22, read only */
int mdio_read(uint8_t phy, uint8_t reg);

/* ---- switch (sw.c) ---- */
struct port_stat {
    uint8_t up, full, enabled;
    uint16_t speed;         /* Mbit/s */
    uint16_t at;            /* when the counters were read, ms */
    uint64_t rx_bytes, tx_bytes, rx_pkts, tx_pkts;
    uint32_t rx_err, tx_drop;
};
extern struct port_stat ports[NPORTS];
void sw_init(void);
void sw_poll(void);
int sw_port_enable(int port, int on);       /* 1..10 */
int sw_port_power(int port, int on);        /* without changing the settings */
int sw_port_speed(int port);                /* applies cfg.speed[] */
int sw_phy_read(int chip, int phy, int reg);
int sw_phy_write(int chip, int phy, int reg, uint16_t val);
int sw_ocp_read(int chip, int phy, uint16_t ocp);
int sw_ocp_write(int chip, int phy, uint16_t ocp, uint16_t val);

#define QOS_ON      1
#define QOS_WFQ     2
#define QOS_DOT1P   4
#define QOS_DSCP    8
enum { LAG_OFF, LAG_STATIC, LAG_ACTIVE, LAG_PASSIVE };

/* ---- switch features (swcfg.c) ---- */
#define SW_VLAN     1
#define SW_MIRROR   2
#define SW_ISO      4
#define SW_RATE     8
#define SW_STORM    16
#define SW_EEE      32
#define SW_LOOP     64
#define SW_JUMBO    128
#define SW_FLOW     256
#define SW_QOS      512
#define SW_LAG      1024
#define SW_IGMP     2048
#define SW_ACL      4096
#define SW_ALL      8191
#define ALL_PORTS   ((1u << NPORTS) - 1)
const char *sw_apply(int what);             /* 0, or why it was not done */
void sw_boot_apply(void);
void sw_internal(int chip, int *link, int *cpu);    /* -1 = not found */
int sw_front(int chip, int port);           /* front port 1..10, or 0 */
struct mac_entry { uint8_t mac[6]; uint16_t vid; uint8_t port, age; };
int sw_mac_next(int chip, uint16_t *addr, struct mac_entry *e);
void sw_mac_flush(void);
/* shared by swcfg.c, features.c and lacp.c */
int sw_chip_of(int i);                      /* i = front port - 1 */
int sw_port_of(int i);
uint16_t sw_local(int chip, uint16_t front);        /* front mask -> chip port mask */
void sw_rmw(int chip, uint16_t reg, uint16_t mask, uint16_t val);

/* ---- loop detection, cable test, QoS, IGMP, ACL (features.c) ---- */
void features_apply(int what);
void features_poll(void);
extern uint16_t loop_blocked, loop_seen;
extern uint8_t loop_internal;
enum { CABLE_IDLE, CABLE_RUNNING, CABLE_DONE, CABLE_FAILED };
enum { PAIR_UNKNOWN, PAIR_OK, PAIR_OPEN, PAIR_SHORT, PAIR_MISMATCH };
struct cable {
    uint8_t port, state, pair[4];
    uint16_t cm[4];
    uint32_t at;
};
extern struct cable cable;
int sw_cable_start(int port);
void cable_report(void);

/* ---- LACP (lacp.c) ---- */
extern uint16_t lacp_up;                    /* ports aggregated by LACP now */
void lacp_apply(void);
void lacp_poll(void);
void l2_rx(const uint8_t *frame, uint16_t len);     /* from the Ethernet interrupt */

/* ---- firmware update (update.c, installed by boot.c) ---- */
#define APP_BASE    0x400u      /* the program; boot.c sits below it */
/* above the program: the staging area of the same size, then (512-byte blocks)
 * 0x3D800 update record, 0x3DA00 password, 0x3DC00/0x3DE00 UniFi,
 * 0x3E000/0x3E400 the two copies of the settings; 0x3E800 data flash */
#define APP_MAX     0x1EA00u                    /* largest program */
#define STAGE_ADDR  (APP_BASE + APP_MAX)        /* where an upload waits to be installed */
#define RECORD_ADDR 0x3D800u    /* says that the upload is to be installed */
#define RECORD_MAGIC 0x44505547u                /* "GUPD" */
struct fw_record { uint32_t magic, len, crc, check; };          /* check = ~(len ^ crc) */
int fw_write(uint32_t off, const uint8_t *p, uint16_t len);     /* aligned chunks, in order */
const char *fw_check(uint32_t len, uint32_t crc);
void fw_apply(uint32_t len);    /* installs and restarts, does not return */

/* ---- settings (config.c) ---- */
#define NVLAN 8
struct vlan {
    uint16_t id;                /* 0 = free slot; slot 0 is always VLAN 1 */
    uint16_t members, untagged; /* bit n = front port n+1 */
    char name[12];
};

#define NACL 8
enum { ACL_DROP, ACL_PERMIT, ACL_PRIO };
#define ACL_M_SMAC  1
#define ACL_M_DMAC  2
#define ACL_M_TYPE  4
#define ACL_M_VLAN  8
#define ACL_M_SIP   16
#define ACL_M_DIP   32
#define ACL_M_PROTO 64
#define ACL_M_DPORT 128
struct acl_rule {
    uint16_t ports;             /* front ports it looks at, 0 = free slot */
    uint8_t action, prio;
    uint8_t match, proto;
    uint16_t etype, vid, dport;
    uint8_t smac[6], dmac[6], sip[4], dip[4];
    uint8_t slen, dlen;         /* prefix lengths */
};

/*
 * Saved as it is, followed by its CRC. To keep the settings of an earlier
 * version on an update: add new fields only at the end, never move or resize
 * one, and let zero mean "as before" in each of them.
 */
struct config {
    uint32_t magic;
    uint16_t size;
    uint16_t seq;           /* the newer of the two copies in flash */
    uint8_t dhcp;
    uint8_t unifi;          /* UniFi agent on */
    uint8_t ip[4], mask[4], gw[4];
    uint8_t ctrl_ip[4];     /* UniFi controller, 0.0.0.0 = the gateway */
    uint16_t ctrl_port;
    uint16_t poe_limit_w;   /* 0 = no limit */
    uint8_t poe_save;       /* apply poe_mask at boot */
    uint8_t poe_mask;
    uint8_t uplink;         /* front port towards the network */
    uint16_t port_off;      /* bit n = port n+1 disabled */
    uint8_t map[NPORTS];    /* front port -> chip << 4 | switch port */
    char user[16];
    char name[NPORTS][20];
    struct vlan vlan[NVLAN];
    uint16_t pvid[NPORTS];
    uint8_t vlan_on;
    uint8_t link_port[2];   /* switch port joining the two chips, 0xFF = find it */
    uint8_t cpu_port;       /* chip << 4 | switch port of this processor, 0xFF = find it */
    uint16_t mirror_src;    /* front port mask */
    uint8_t mirror_dst;     /* front port, 0 = off */
    uint8_t mirror_dir;     /* bit0 received, bit1 sent */
    uint16_t iso_block[NPORTS];         /* front ports each port may not send to */
    uint16_t rate_in[NPORTS], rate_out[NPORTS];     /* Mbit/s, 0 = no limit */
    uint16_t storm[3];      /* broadcast, multicast, unknown unicast; Mbit/s, 0 = off */
    uint16_t eee;           /* front port mask */
    uint8_t speed[NPORTS];  /* 0 auto, 1 1000, 2 100f, 3 100h, 4 10f, 5 10h */
    /* since 0.6.0 */
    uint8_t loop;           /* loop detection: 0 off, 1 report, 2 block the port */
    uint8_t jumbo;          /* 0 as the chips start, 1 standard frames, 2 jumbo */
    uint8_t igmp;           /* IGMP/MLD snooping */
    uint8_t qos;            /* QOS_* */
    uint8_t prio[NPORTS];   /* priority of what arrives on each port, 0..7 */
    uint16_t flow_on, flow_off;         /* front port masks, neither = as the chips start */
    uint16_t lag[2];        /* one group per switch chip, front port mask */
    uint8_t lag_mode[2];    /* LAG_* */
    struct acl_rule acl[NACL];
    uint16_t mgmt_vid;      /* VLAN of the management processor, 0 = VLAN 1; only with vlan_on */
    /* since 0.8.0 */
    char host[20];          /* the switch's name: page, DHCP, UniFi */
    /* since 0.9.0 */
    uint8_t numbering[4];   /* a longer copy: its ports are numbered as on the case */
};
#define HOST_DEFAULT "GPS208"
/* kept as a function of its own under -flto: the tests take hold of it by name */
#define SEAM __attribute__((noinline, used))
void host_set(const char *name);        /* cleaned; empty gives the default */
extern struct config cfg;
static inline int mgmt_vid(void) { return cfg.mgmt_vid ? cfg.mgmt_vid : 1; }

/* one password for the web page and the serial console; with the factory one
 * nothing can be done except choosing another */
#define FACTORY_PASS "admin"
#define PASS_MAX     24
#define PASS_BAD     1      /* not 6..23 printable characters without spaces */
#define PASS_FLASH   2      /* could not be stored */
#define SALT_LEN     8
#define KEY_LEN      32     /* derived from the password: this is what is kept */
#define MAC_LEN      16
void password_load(void);
int password_is_default(void);
int password_check(const char *pass);
int password_set(const char *pass);         /* stores it at once; 0 or PASS_* */
int password_set_key(const uint8_t *salt, const uint8_t *key);
void password_reset(void);                  /* back to the factory one */

/* signed web requests (auth.c) */
enum { SIG_NONE, SIG_NEW, SIG_OLD };        /* what the Authorization header carries */
enum { AUTH_OK, AUTH_BAD, AUTH_OLD, AUTH_PAUSED };
int unhex(const char *s, uint8_t *out, int n);
void auth_hello(char *out, int max, uint32_t ip);
int auth_parse(const char *s, uint32_t *count, uint8_t *mac);
int auth_mac(uint32_t count, const uint8_t *mac, const char *method, const char *path,
             const void *body, size_t len);
int auth_request(uint32_t ip, int sig, uint32_t count, const uint8_t *mac, const char *method,
                 const char *path, const char *body, size_t len);
void auth_unmask(uint32_t count, uint8_t *key);
void config_load(void);
void config_defaults(void);
int config_save(void);
uint32_t crc32_buf(const void *p, size_t n);
int cf_erase(uint32_t addr);                        /* one 512-byte block */
int cf_write(uint32_t addr, const void *p, uint16_t len);

/* ---- network (net.c) ---- */
struct netstate {
    uint8_t mac[6], ip[4], mask[4], gw[4];
    uint8_t up;             /* address usable */
    uint8_t link;
    uint8_t dhcp_ok;
};
extern struct netstate net;
void net_init(void);
void mac_load(uint8_t *mac);
void net_poll(void);
void net_rejoin(void);          /* the management VLAN changed: ask for an address again */
int net_tcp_send(uint8_t sock, const void *p, uint32_t len);   /* bytes accepted */

/* ---- web (web.c) ---- */
void web_open(uint8_t sock);
void web_input(uint8_t sock, const uint8_t *p, int len);
void web_closed(uint8_t sock);
void web_poll(void);
uint32_t web_idle_ms(void);
int web_vlan_pending(void);

/* ---- UniFi glue (unifi/uf_hw.c) ---- */
void unifi_start(void);
void unifi_poll(void);
void unifi_tcp_event(uint8_t sock, uint8_t ev);
void unifi_tcp_data(const uint8_t *p, int len);
extern int unifi_sock;
void unifi_status(void);
void unifi_forget(void);
void unifi_json(int *adopted, int *ok, int *fail, int *http, int *vlan);

#endif
