/*
 * Who may manage the switch.
 *
 * The password is never stored and, from the web page, never sent. Both sides
 * derive a key from it (a salted SHA-256, repeated PASS_ROUNDS times); the
 * flash holds that key, and the page signs every request with it:
 *
 *   mac = HMAC-SHA256(key, nonce "\n" counter "\n" method " " path "\n" body)
 *
 * The nonce changes at every start of this processor and the counter only goes
 * up, so a request seen on the wire cannot be sent again. The replies are not
 * signed and nothing is encrypted: that would be HTTPS, which does not fit.
 * The chip has no random generator; salt and nonce come from timing jitter.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CH57x_common.h"
#include "app.h"

#define PASS_ADDR       0x3DA00u
#define PASS_MAGIC      0x32534150u     /* "PAS2" */
#define PASS_ROUNDS     1000

#define NPEER           3
#define PEER_TRIES      5               /* wrong requests before a pause */
#define PEER_PAUSE_MS   30000u          /* doubled each time, up to 32 times */
#define ALL_TRIES       30              /* ...and from all addresses together */
#define ALL_PAUSE_MS    60000u

/* ---- SHA-256 ---- */
struct sha {
    uint32_t h[8], len;
    uint8_t buf[64];
};

#define ROR(x, n)   ((x) >> (n) | (x) << (32 - (n)))

static void compress(uint32_t *h, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
    uint32_t w[16], v[8], t, x;
    int i;

    for (i = 0; i < 16; i++, p += 4)
        w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    memcpy(v, h, sizeof(v));
    for (i = 0; i < 64; i++) {
        if (i >= 16) {
            x = w[(i + 1) & 15];
            t = w[(i + 14) & 15];
            w[i & 15] += (ROR(x, 7) ^ ROR(x, 18) ^ x >> 3) + w[(i + 9) & 15] +
                         (ROR(t, 17) ^ ROR(t, 19) ^ t >> 10);
        }
        t = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) +
            (v[6] ^ (v[4] & (v[5] ^ v[6]))) + k[i] + w[i & 15];
        x = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) | (v[2] & (v[0] | v[1])));
        /* word by word: the library's memmove goes a byte at a time */
        v[7] = v[6];
        v[6] = v[5];
        v[5] = v[4];
        v[4] = v[3] + t;
        v[3] = v[2];
        v[2] = v[1];
        v[1] = v[0];
        v[0] = t + x;
    }
    for (i = 0; i < 8; i++)
        h[i] += v[i];
}

static void sha_init(struct sha *s)
{
    static const uint32_t start[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

    memcpy(s->h, start, sizeof(start));
    s->len = 0;
}

static void sha_add(struct sha *s, const void *data, size_t n)
{
    const uint8_t *p = data;

    while (n--) {
        s->buf[s->len++ & 63] = *p++;
        if (!(s->len & 63))
            compress(s->h, s->buf);
    }
}

static void sha_text(struct sha *s, const char *t) { sha_add(s, t, strlen(t)); }

static void sha_end(struct sha *s, uint8_t *out)
{
    uint32_t bits = s->len * 8;
    uint8_t c = 0x80;
    int i;

    do {
        sha_add(s, &c, 1);
        c = 0;
    } while ((s->len & 63) != 56);
    for (i = 56; i >= 0; i -= 8) {      /* the length in bits, on 64 bits */
        c = (uint8_t)(i < 32 ? bits >> i : 0);
        sha_add(s, &c, 1);
    }
    for (i = 0; i < 32; i++)
        out[i] = (uint8_t)(s->h[i >> 2] >> (24 - 8 * (i & 3)));
}

/* HMAC with a 32 byte key: start, add the message, end */
static void hmac_pad(struct sha *s, const uint8_t *key, uint8_t with)
{
    uint8_t block[64];
    int i;

    for (i = 0; i < 64; i++)
        block[i] = (uint8_t)((i < KEY_LEN ? key[i] : 0) ^ with);
    sha_init(s);
    sha_add(s, block, sizeof(block));
}

static void hmac_end(struct sha *s, const uint8_t *key, uint8_t *out)
{
    sha_end(s, out);
    hmac_pad(s, key, 0x5C);
    sha_add(s, out, 32);
    sha_end(s, out);
}

/* ---- the stored key ---- */
struct secret {
    uint32_t magic;
    uint8_t salt[SALT_LEN], key[KEY_LEN];
    uint32_t crc;
};

/* of "admin": kept as a constant, not derived at every start */
static const struct secret factory = {
    PASS_MAGIC, { 'G', 'P', 'S', '2', '0', '8', 'V', '6' },
    { 0x09, 0xe8, 0x5d, 0xba, 0xe7, 0x7f, 0xc5, 0x95,
      0x25, 0x55, 0x60, 0xff, 0x7d, 0xa6, 0xe9, 0x20,
      0xef, 0x83, 0x19, 0xae, 0xa2, 0xfb, 0xfe, 0xce,
      0xa0, 0xf1, 0x9e, 0x89, 0xe6, 0xb2, 0x56, 0xe9 }, 0
};

static const struct secret *secret = &factory;     /* or the copy in flash */

void password_load(void)
{
    const struct secret *f = (const struct secret *)PASS_ADDR;

    secret = f->magic == PASS_MAGIC && f->crc == crc32_buf(f, sizeof(*f) - 4) ? f : &factory;
}

int password_is_default(void) { return secret == &factory; }

void password_reset(void)
{
    cf_erase(PASS_ADDR);
    secret = &factory;
}

int password_set_key(const uint8_t *salt, const uint8_t *key)
{
    struct secret s;

    s.magic = PASS_MAGIC;
    memcpy(s.salt, salt, SALT_LEN);
    memcpy(s.key, key, KEY_LEN);
    s.crc = crc32_buf(&s, sizeof(s) - 4);
    if (cf_erase(PASS_ADDR) || cf_write(PASS_ADDR, &s, sizeof(s)) ||
        memcmp((const void *)PASS_ADDR, &s, sizeof(s))) {
        password_load();
        return PASS_FLASH;
    }
    secret = (const struct secret *)PASS_ADDR;
    return 0;
}

static void derive(const uint8_t *salt, const char *pass, uint8_t *key)
{
    struct sha s;
    int i;

    sha_init(&s);
    sha_add(&s, salt, SALT_LEN);
    sha_text(&s, cfg.user);
    sha_text(&s, ":");
    sha_text(&s, pass);
    sha_end(&s, key);
    for (i = 1; i < PASS_ROUNDS; i++) {
        sha_init(&s);
        sha_add(&s, key, KEY_LEN);
        sha_end(&s, key);
    }
}

static int same(const uint8_t *a, const uint8_t *b, int n)
{
    uint8_t d = 0;

    while (n--)
        d |= *a++ ^ *b++;               /* as long for a near miss */
    return !d;
}

int password_check(const char *pass)
{
    uint8_t key[KEY_LEN];

    derive(secret->salt, pass, key);
    return same(key, secret->key, KEY_LEN);
}

/* 8 bytes that differ from one start to the next */
static void fresh(uint8_t *out)
{
    static uint8_t turn;
    uint8_t h[32];
    uint32_t t[3];
    struct sha s;

    t[0] = ms_now;
    t[1] = SysTick->VAL;
    t[2] = ++turn;
    sha_init(&s);
    sha_add(&s, t, sizeof(t));
    sha_add(&s, net.mac, sizeof(net.mac));
    sha_add(&s, secret->key, KEY_LEN);
    sha_end(&s, h);
    memcpy(out, h, SALT_LEN);
}

/* the same password on the serial console; 0 or PASS_* */
int password_set(const char *pass)
{
    uint8_t salt[SALT_LEN], key[KEY_LEN];
    size_t i, n = strlen(pass);

    if (n < 6 || n >= PASS_MAX)
        return PASS_BAD;
    for (i = 0; i < n; i++)
        if (pass[i] <= ' ' || pass[i] > '~')     /* must be typable on both sides */
            return PASS_BAD;
    fresh(salt);
    derive(salt, pass, key);
    return password_set_key(salt, key);
}

/* ---- the web ---- */
static char nonce[2 * SALT_LEN + 1];
static uint32_t last_count;

static struct {
    uint32_t ip, until;
    uint8_t fails;
} peer[NPEER];
static uint32_t good_ip, all_since;
static uint8_t all_fails;

static void hex(char *out, const uint8_t *p, int n)
{
    static const char d[] = "0123456789abcdef";

    while (n--) {
        *out++ = d[*p >> 4];
        *out++ = d[*p++ & 15];
    }
    *out = 0;
}

static void start_nonce(void)
{
    uint8_t n[SALT_LEN];

    if (!nonce[0]) {
        fresh(n);
        hex(nonce, n, SALT_LEN);
    }
}

/* milliseconds left of a pause; safe across the wrap of the counter */
static uint32_t left(uint32_t until)
{
    uint32_t d = until - ms_now;

    return d <= 32 * PEER_PAUSE_MS ? d : 0;
}

static int find_peer(uint32_t ip)
{
    int i;

    for (i = 0; i < NPEER; i++)
        if (peer[i].fails && peer[i].ip == ip)
            return i;
    return -1;
}

static uint32_t paused(uint32_t ip)
{
    int i = find_peer(ip);

    if (i >= 0 && peer[i].fails >= PEER_TRIES && left(peer[i].until))
        return left(peer[i].until);
    if (ip != good_ip && all_fails >= ALL_TRIES && ms_now - all_since < ALL_PAUSE_MS)
        return ALL_PAUSE_MS - (ms_now - all_since);
    return 0;
}

static void wrong(uint32_t ip)
{
    int i = find_peer(ip), k;

    if (i < 0) {                        /* the slot with the fewest misses */
        for (i = 0, k = 1; k < NPEER; k++)
            if (peer[k].fails < peer[i].fails)
                i = k;
        peer[i].ip = ip;
        peer[i].fails = 0;
    }
    if (peer[i].fails < 200)
        peer[i].fails++;
    if (peer[i].fails >= PEER_TRIES) {
        k = peer[i].fails - PEER_TRIES;
        peer[i].until = ms_now + (PEER_PAUSE_MS << (k < 5 ? k : 5));
    }
    if (ms_now - all_since >= ALL_PAUSE_MS) {
        all_since = ms_now;
        all_fails = 0;
    }
    if (all_fails < 255)
        all_fails++;
}

void auth_hello(char *out, int max, uint32_t ip)
{
    char salt[2 * SALT_LEN + 1];

    start_nonce();
    hex(salt, secret->salt, SALT_LEN);
    snprintf(out, (size_t)max, "{\"s\":\"%s\",\"n\":\"%s\",\"c\":%lu,\"wait\":%lu}",
             salt, nonce, (unsigned long)last_count, (unsigned long)((paused(ip) + 999) / 1000));
}

static void sign_start(struct sha *s, const char *what, uint32_t count)
{
    char num[12];

    hmac_pad(s, secret->key, 0x36);
    sha_text(s, what);
    sha_text(s, nonce);
    snprintf(num, sizeof(num), "\n%lu\n", (unsigned long)count);
    sha_text(s, num);
}

int unhex(const char *s, uint8_t *out, int n)
{
    int i, v;

    for (i = 0; i < 2 * n; i++) {
        char ch = s[i];

        if (ch >= '0' && ch <= '9')
            v = ch - '0';
        else if (ch >= 'a' && ch <= 'f')
            v = ch - 'a' + 10;
        else
            return -1;
        out[i >> 1] = (uint8_t)(out[i >> 1] << 4 | v);
    }
    return 0;
}

/* "<nonce>.<counter>.<mac>" of the Authorization header */
int auth_parse(const char *s, uint32_t *count, uint8_t *mac)
{
    char *end;

    start_nonce();
    if (strlen(s) < 2 * SALT_LEN + 1 || s[2 * SALT_LEN] != '.')
        return SIG_NONE;
    *count = (uint32_t)strtoul(s + 2 * SALT_LEN + 1, &end, 10);
    if (*end != '.' || unhex(end + 1, mac, MAC_LEN))
        return SIG_NONE;
    return memcmp(s, nonce, 2 * SALT_LEN) ? SIG_OLD : SIG_NEW;
}

int auth_mac(uint32_t count, const uint8_t *mac, const char *method, const char *path,
             const void *body, size_t len)
{
    uint8_t h[32];
    struct sha s;

    start_nonce();
    sign_start(&s, "", count);
    sha_text(&s, method);
    sha_text(&s, " ");
    sha_text(&s, path);
    sha_text(&s, "\n");
    sha_add(&s, body, len);
    hmac_end(&s, secret->key, h);
    return same(h, mac, MAC_LEN);
}

int auth_request(uint32_t ip, int sig, uint32_t count, const uint8_t *mac, const char *method,
                 const char *path, const char *body, size_t len)
{
    int i;

    if (paused(ip))
        return AUTH_PAUSED;
    if (sig != SIG_NEW)         /* not signed, or for a start before this one */
        return sig == SIG_OLD ? AUTH_OLD : AUTH_BAD;
    if (!auth_mac(count, mac, method, path, body, len)) {
        wrong(ip);
        return AUTH_BAD;
    }
    if (count <= last_count)    /* a repeat proves nothing: forgive nothing */
        return AUTH_OLD;
    last_count = count;
    i = find_peer(ip);
    if (i >= 0)
        peer[i].fails = 0;
    good_ip = ip;
    return AUTH_OK;
}

/* a new key comes hidden under a pad only the holder of the old one can make */
void auth_unmask(uint32_t count, uint8_t *key)
{
    uint8_t pad[32];
    struct sha s;
    int i;

    sign_start(&s, "pw\n", count);
    hmac_end(&s, secret->key, pad);
    for (i = 0; i < KEY_LEN; i++)
        key[i] ^= pad[i];
}
