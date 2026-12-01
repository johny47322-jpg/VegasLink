/* xbr_core.c - crossplay relay core. See xbr_core.h. */
#include "xbr_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/vlcrypto.h"
#include "../console/xbx_host.h"
#include "bdisc.h"

/* ------------------------------------------------------------- helpers */

static uint16_t be16(uint16_t v) {
    const uint8_t *p = (const uint8_t *)&v;
    return (uint16_t)((p[0] << 8) | p[1]);
}

void xbr_addr_str(xbr_addr a, char *out) {
    const uint8_t *ip = (const uint8_t *)&a.ip;
    sprintf(out, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], (unsigned)be16(a.port));
}

static int addr_eq(xbr_addr a, xbr_addr b) { return a.ip == b.ip && a.port == b.port; }
static uint32_t now_ms(xbr_core *c) { return c->now ? c->now(c->ctx) : 0; }

static void logf_(xbr_core *c, const char *line) {
    if (c->log) {
        c->log(c->ctx, line);
    }
}

static int field(const char *body, int len, const char *key, char *out, int cap) {
    int klen = (int)strlen(key);
    int i = 0;
    out[0] = '\0';
    while (i < len) {
        int j = i;
        while (j < len && body[j] != '\n') {
            j++;
        }
        if (j - i > klen && memcmp(body + i, key, (size_t)klen) == 0 && body[i + klen] == '=') {
            int n = j - (i + klen + 1);
            if (n >= cap) {
                n = cap - 1;
            }
            memcpy(out, body + i + klen + 1, (size_t)n);
            out[n] = '\0';
            return 1;
        }
        i = j + 1;
    }
    return 0;
}

static void bucket_init(xbr_core *c, xbr_bucket *b) {
    b->milli = c->burst * 1000u;
    b->last = now_ms(c);
}

static int bucket_take(xbr_core *c, xbr_bucket *b) {
    uint32_t now = now_ms(c), cap = c->burst * 1000u;
    uint32_t elapsed = (uint32_t)(now - b->last);
    uint32_t add;
    if (elapsed > 60000u) {
        elapsed = 60000u; /* a minute idle refills any sane bucket; avoids overflow */
    }
    add = elapsed * c->rate; /* ms * per-second = milli-tokens */
    b->last = now;
    b->milli = (cap - b->milli < add) ? cap : b->milli + add;
    if (b->milli >= 1000u) {
        b->milli -= 1000u;
        return 1;
    }
    return 0;
}

void xbr_host_mac(const char *secret, uint32_t token, const char *title, const char *ina,
                  uint32_t seq, uint32_t ts, char out[65]) {
    char msg[160];
    uint8_t mac[VL_SHA256_LEN];
    sprintf(msg, "vlhost1|%08X|%s|%s|%lu|%lu", (unsigned)token, title, ina,
            (unsigned long)seq, (unsigned long)ts);
    vl_hmac_sha256(secret, strlen(secret), msg, strlen(msg), NULL, 0, mac);
    vl_hex_encode(mac, sizeof(mac), out);
}

static void send_ctrl(xbr_core *c, uint32_t token, uint32_t tag, const char *body, xbr_addr to) {
    uint8_t pkt[2048];
    int n = (int)strlen(body);
    if (n > (int)sizeof(pkt) - XBX_HEADER_SIZE) {
        n = (int)sizeof(pkt) - XBX_HEADER_SIZE;
    }
    xbx_write_header(pkt, (uint8_t)XBX_FLAG_CONTROL, 0, token, tag);
    memcpy(pkt + XBX_HEADER_SIZE, body, (size_t)n);
    xbx_seal(pkt, XBX_HEADER_SIZE + n, c->auth);
    c->send(c->ctx, pkt, XBX_HEADER_SIZE + n, to);
}

static void send_reject(xbr_core *c, uint32_t token, uint32_t tag, const char *reason,
                        const char *text, xbr_addr to) {
    char body[256], msg[200];
    sprintf(body, "reject\nreason=%s\ntext=%s", reason, text);
    send_ctrl(c, token, tag, body, to);
    sprintf(msg, "reject %s token=%08X: %s", reason, (unsigned)token, text);
    logf_(c, msg);
}

static xbr_client *client_by_token(xbr_core *c, uint32_t token) {
    int i;
    for (i = 0; i < XBR_MAX_CLIENTS; i++) {
        if (c->clients[i].used && c->clients[i].token == token) {
            return &c->clients[i];
        }
    }
    return NULL;
}

int xbr_client_count(const xbr_core *c) {
    int i, n = 0;
    for (i = 0; i < XBR_MAX_CLIENTS; i++) {
        n += c->clients[i].used ? 1 : 0;
    }
    return n;
}

int xbr_host_count(const xbr_core *c) {
    int s, n = 0;
    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        n += c->hosts[s].used ? 1 : 0;
    }
    return n;
}

static int pick_home(xbr_core *c) {
    int load[XBR_MAX_SLOTS + 1];
    int s, i, best = 0;
    memset(load, 0, sizeof(load));
    for (i = 0; i < XBR_MAX_CLIENTS; i++) {
        if (c->clients[i].used && c->clients[i].home > 0) {
            load[c->clients[i].home]++;
        }
    }
    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        if (c->hosts[s].used && (!best || load[s] < load[best])) {
            best = s;
        }
    }
    return best;
}

static xbr_client *client_new(xbr_core *c, uint32_t token) {
    int i;
    if (xbr_client_count(c) >= c->max_players) {
        return NULL;
    }
    for (i = 0; i < XBR_MAX_CLIENTS; i++) {
        if (!c->clients[i].used) {
            memset(&c->clients[i], 0, sizeof(c->clients[i]));
            c->clients[i].used = 1;
            c->clients[i].token = token;
            c->clients[i].last = now_ms(c);
            c->clients[i].home = pick_home(c);
            bucket_init(c, &c->clients[i].bucket);
            return &c->clients[i];
        }
    }
    return NULL;
}

static void client_learn_port(xbr_client *cl, uint16_t gp, xbr_addr a) {
    int i;
    for (i = 0; i < cl->nports; i++) {
        if (cl->gp[i] == gp) {
            cl->gp_addr[i] = a;
            return;
        }
    }
    if (cl->nports < XBR_MAX_PORTS) {
        cl->gp[cl->nports] = gp;
        cl->gp_addr[cl->nports] = a;
        cl->nports++;
    }
}

static int client_port_addr(const xbr_client *cl, uint16_t gp, xbr_addr *out) {
    int i;
    for (i = 0; i < cl->nports; i++) {
        if (cl->gp[i] == gp) {
            *out = cl->gp_addr[i];
            return 1;
        }
    }
    if (cl->has_ctrl) {
        *out = cl->ctrl;
        return 1;
    }
    return 0;
}

static int is_discovery(const uint8_t *p, int n) {
    int off;
    if (n == 14 && !(p[0] & 1) && (((p[0] >> 1) | (p[1] << 7)) & 0xFF) == 0x1A) {
        return 1;
    }
    for (off = 0; off <= 2; off += 2) {
        if (n >= off + 11 && memcmp(p + off, "\xff\xff\xff\xffgetinfo", 11) == 0) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------- capture */

static void capture(xbr_core *c, const uint8_t *data, int len, xbr_addr from, int have_hdr,
                    uint8_t flags, uint16_t gp, uint32_t token, uint32_t tag) {
    char line[1400], a[24];
    int pos, i, payload_off, plen;
    uint64_t nonce = 0;
    uint32_t game = 0;
    int kind;
    if (!c->capture) {
        return;
    }
    xbr_addr_str(from, a);
    if (!have_hdr) {
        pos = sprintf(line, "<- %s non-XB %d bytes:", a, len);
        payload_off = 0;
    } else if (flags & XBX_FLAG_CONTROL) {
        pos = sprintf(line, "<- %s control token=%08X tag=%08X: ", a, (unsigned)token, (unsigned)tag);
        for (i = XBX_HEADER_SIZE; i < len && pos < (int)sizeof(line) - 4; i++) {
            line[pos++] = (data[i] == '\n') ? '|'
                          : ((data[i] >= 0x20 && data[i] < 0x7F) ? (char)data[i] : '.');
        }
        line[pos] = '\0';
        c->capture(c->ctx, line);
        return;
    } else {
        pos = sprintf(line, "<- %s game token=%08X gp=%u slot=%u%s %d bytes", a, (unsigned)token,
                      (unsigned)gp, (unsigned)(flags >> XBX_SLOT_SHIFT),
                      (flags & XBX_FLAG_VDP) ? " vdp" : "", len - XBX_HEADER_SIZE);
        payload_off = XBX_HEADER_SIZE;
    }
    plen = len - payload_off;
    kind = bdisc_parse(data + payload_off, plen, &nonce, &game);
    if (kind == BDISC_REQUEST) {
        pos += sprintf(line + pos, " [Vegas discovery REQUEST game_id=%08X nonce=%08X%08X]",
                       (unsigned)game, (unsigned)(nonce >> 32), (unsigned)nonce);
    } else if (kind == BDISC_REPLY) {
        pos += sprintf(line + pos, " [Vegas discovery REPLY nonce=%08X%08X]",
                       (unsigned)(nonce >> 32), (unsigned)nonce);
    }
    pos += sprintf(line + pos, " :");
    for (i = 0; i < plen && pos < (int)sizeof(line) - 4; i++) {
        pos += sprintf(line + pos, " %02x", data[payload_off + i]);
    }
    c->capture(c->ctx, line);
}

/* ------------------------------------------------------------- setup */

void xbr_init(xbr_core *c, const char *key, int max_players, xbr_send_fn send,
              xbr_log_fn log, xbr_log_fn cap, xbr_now_fn now, void *ctx) {
    memset(c, 0, sizeof(*c));
    c->key_tag = xbx_key_tag(key, key ? (int)strlen(key) : 0);
    xbx_auth_key(key, c->auth);
    {   /* (the cookies' key: from the passphrase's and this start's moment - unknown to anyone without both) */
        uint32_t t = now ? now(ctx) : 0;
        void *where = c;
        vl_hmac_sha256(c->auth, 32, &t, sizeof(t), &where, sizeof(where), c->cookie_key);
    }
    c->max_players = (max_players > 0 && max_players <= XBR_MAX_CLIENTS) ? max_players
                                                                          : XBR_MAX_CLIENTS;
    c->rate = 600;
    c->burst = 1200;
    c->send = send;
    c->log = log;
    c->capture = cap;
    c->now = now;
    c->ctx = ctx;
}

void xbr_set_host_secret(xbr_core *c, const char *secret) {
    snprintf(c->host_secret, sizeof(c->host_secret), "%s", secret ? secret : "");
}

void xbr_set_rate(xbr_core *c, uint32_t per_second, uint32_t burst) {
    c->rate = per_second;
    c->burst = burst;
}

void xbr_set_wallclock(xbr_core *c, xbr_now_fn unix_seconds) { c->wall = unix_seconds; }

/* ------------------------------------------------------------- control */

static xbr_host *host_by_token(xbr_core *c, uint32_t token) {
    int s;
    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        if (c->hosts[s].used && c->hosts[s].token == token) {
            return &c->hosts[s];
        }
    }
    return NULL;
}

static int host_slot(const xbr_core *c, const xbr_host *h) { return (int)(h - c->hosts); }

static void host_hello(xbr_core *c, const char *body, int blen, uint32_t token, xbr_addr from) {
    char title[16], ina[16], seqs[16], tss[16], auth[80], want[65], msg[200], status[256];
    uint32_t seq, ts;
    xbr_host *h;
    int s, i, homed = 0;

    field(body, blen, "title", title, sizeof(title));
    field(body, blen, "ina", ina, sizeof(ina));
    field(body, blen, "seq", seqs, sizeof(seqs));
    field(body, blen, "ts", tss, sizeof(tss));
    field(body, blen, "auth", auth, sizeof(auth));
    seq = (uint32_t)strtoul(seqs, NULL, 10);
    ts = (uint32_t)strtoul(tss, NULL, 10);
    h = host_by_token(c, token);

    if (c->host_secret[0]) {
        xbr_host_mac(c->host_secret, token, title, ina, seq, ts, want);
        for (i = 0; auth[i]; i++) {
            if (auth[i] >= 'A' && auth[i] <= 'F') {
                auth[i] = (char)(auth[i] - 'A' + 'a');
            }
        }
        if (strlen(auth) != 64 || !vl_ct_equal(want, auth, 64)) {
            send_reject(c, token, c->key_tag, "hostauth", "Host authentication failed.", from);
            return;
        }
        if (h && seq <= h->last_seq) {
            send_reject(c, token, c->key_tag, "hostauth", "Replayed host hello.", from);
            return;
        }
        if (ts && c->wall) {
            uint32_t w = c->wall(c->ctx);
            uint32_t d = w > ts ? w - ts : ts - w;
            if (d > XBR_HOST_TS_SKEW) {
                send_reject(c, token, c->key_tag, "hostauth", "Host clock is off.", from);
                return;
            }
        }
    }
    if (!h) {
        for (s = 1; s <= XBR_MAX_SLOTS && c->hosts[s].used; s++) {
        }
        if (s > XBR_MAX_SLOTS) {
            send_reject(c, token, c->key_tag, "hostfull", "No free host slots.", from);
            return;
        }
        h = &c->hosts[s];
        memset(h, 0, sizeof(*h));
        h->used = 1;
        h->token = token;
        bucket_init(c, &h->bucket);
        sprintf(msg, "host registered token=%08X slot=%d title=%s ina=%s", (unsigned)token, s,
                title, ina);
        logf_(c, msg);
    }
    snprintf(h->title, sizeof(h->title), "%s", title);
    snprintf(h->ina, sizeof(h->ina), "%s", ina);
    field(body, blen, "party_xnkid", h->party_kid, sizeof(h->party_kid));
    field(body, blen, "party_xnaddr", h->party_xnaddr, sizeof(h->party_xnaddr));
    field(body, blen, "party_xnkey", h->party_key, sizeof(h->party_key));
    field(body, blen, "party_qos", h->party_qos, sizeof(h->party_qos));
    field(body, blen, "party_attr", h->party_attr, sizeof(h->party_attr));
    h->ctrl = from;
    h->last = now_ms(c);
    if (seq > h->last_seq) {
        h->last_seq = seq;
    }
    s = host_slot(c, h);
    for (i = 0; i < XBR_MAX_CLIENTS; i++) {
        homed += (c->clients[i].used && c->clients[i].home == s) ? 1 : 0;
    }
    sprintf(status, "status\nhost=up\ntitle=%s\nplayers=%d\nmax=%d\nrelay_build=%d\nslot=%d",
            title, homed, c->max_players, XBR_RELAY_BUILD, s);
    send_ctrl(c, token, c->key_tag, status, from);
}

/* An address cookie: proof that a client's hello came from the address it says. A client's status is
 * far bigger than its hello, so it goes only to an address that has answered with its cookie - otherwise
 * a hello with someone else's address on it would have the relay send them the bigger reply. */
static void address_cookie(const xbr_core *c, xbr_addr a, uint32_t period, char out[17]) {
    uint8_t msg[10], mac[VL_SHA256_LEN];
    memcpy(msg, &a.ip, 4);
    memcpy(msg + 4, &a.port, 2);
    memcpy(msg + 6, &period, 4);
    vl_hmac_sha256(c->cookie_key, 32, msg, sizeof(msg), NULL, 0, mac);
    vl_hex_encode(mac, 8, out);
}

static int cookie_ok(xbr_core *c, const char *body, int blen, uint32_t token, xbr_addr from) {
    char have[24], want[17];
    const uint32_t period = now_ms(c) / 120000u;     /* (good for 2 to 4 minutes) */
    if (c->no_cookies) {
        return 1;
    }
    field(body, blen, "cookie", have, sizeof(have));
    address_cookie(c, from, period, want);
    if (have[0] && strcmp(have, want) == 0) {
        return 1;
    }
    address_cookie(c, from, period - 1, want);
    if (have[0] && strcmp(have, want) == 0) {
        return 1;
    }
    {
        char reply[40];
        address_cookie(c, from, period, want);
        sprintf(reply, "cookie\ncookie=%s", want);
        if (blen >= (int)strlen(reply)) {     /* (never bigger than the hello it answers) */
            send_ctrl(c, token, c->key_tag, reply, from);
        }
    }
    return 0;
}

static void client_hello(xbr_core *c, const char *body, int blen, uint32_t token, xbr_addr from) {
    char title[16], msg[160], status[2000], hosts[400];
    xbr_client *cl;
    xbr_host *home;
    int s, any_title = 0, match = 0, hp = 0;

    if (!cookie_ok(c, body, blen, token, from)) {
        return;
    }

    field(body, blen, "title", title, sizeof(title));
    if (title[0]) {
        for (s = 1; s <= XBR_MAX_SLOTS; s++) {
            if (c->hosts[s].used && c->hosts[s].title[0]) {
                any_title = 1;
                match |= strcmp(c->hosts[s].title, title) == 0;
            }
        }
        if (any_title && !match) {
            send_reject(c, token, c->key_tag, "title", "Host is running a different game.", from);
            return;
        }
    }
    cl = client_by_token(c, token);
    if (!cl) {
        cl = client_new(c, token);
        if (!cl) {
            send_reject(c, token, c->key_tag, "full", "Match is full.", from);
            return;
        }
        sprintf(msg, "client joined token=%08X title=%s home=%d", (unsigned)token, title, cl->home);
        logf_(c, msg);
    }
    if (cl->home <= 0 || !c->hosts[cl->home].used) {
        cl->home = pick_home(c);
    }
    snprintf(cl->title, sizeof(cl->title), "%s", title);
    cl->ctrl = from;
    cl->has_ctrl = 1;
    cl->last = now_ms(c);

    hosts[0] = '\0';
    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        if (c->hosts[s].used && c->hosts[s].ina[0]) {
            hp += sprintf(hosts + hp, "%s%d:%s", hp ? "," : "", s, c->hosts[s].ina);
        }
    }
    home = cl->home > 0 ? &c->hosts[cl->home] : NULL;
    sprintf(status, "status\nhost=%s\ntitle=%s\nplayers=%d\nmax=%d\nrelay_build=%d\nhome=%d%s%s",
            home ? "up" : "down", home ? home->title : "", xbr_client_count(c), c->max_players,
            XBR_RELAY_BUILD, cl->home, hosts[0] ? "\nhosts=" : "", hosts);
    if (home) {   /* (the host's instance: a new one when its game restarts - a PC still in the old game drops it) */
        sprintf(status + strlen(status), "\nhome_token=%08X", (unsigned)home->token);
    }
    if (home && home->party_kid[0] && home->party_xnaddr[0] && home->party_key[0]) {
        sprintf(status + strlen(status), "\nparty_xnkid=%s\nparty_xnaddr=%s\nparty_xnkey=%s\nparty_plv=1",
                home->party_kid, home->party_xnaddr, home->party_key);
        if (home->party_attr[0]) {
            sprintf(status + strlen(status), "\nparty_attr=%s", home->party_attr);
        }
        if (home->party_qos[0]) {
            sprintf(status + strlen(status), "\nparty_qos=%s", home->party_qos);
        }
    }
    send_ctrl(c, token, c->key_tag, status, from);
}

void xbr_set_match_handler(xbr_core *c, xbr_match_fn fn) { c->on_match = fn; }

/* Appends s (printable ASCII minus quote/backslash, at most max chars) as JSON. */
static int json_str(char *out, int pos, int cap, const char *s, int n, int max) {
    int i, k = 0;
    if (pos < cap) {
        out[pos++] = '"';
    }
    for (i = 0; i < n && k < max && pos < cap - 2; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch >= 0x20 && ch < 0x7F && ch != '"' && ch != '\\') {
            out[pos++] = (char)ch;
            k++;
        }
    }
    if (pos < cap) {
        out[pos++] = '"';
    }
    return pos;
}

static int parse_long(const char *s, int n, long *out) {
    char tmp[24];
    char *end;
    if (n <= 0 || n >= (int)sizeof(tmp)) {
        return 0;
    }
    memcpy(tmp, s, (size_t)n);
    tmp[n] = '\0';
    *out = strtol(tmp, &end, 10);
    return *end == '\0';
}

static void host_match(xbr_core *c, const char *body, int blen, uint32_t token, uint32_t tag,
                       xbr_addr from) {
    char report[49], mode[65], map[65], ranked[4], dur[16], rid[64], json[6000], ack[96], msg[160];
    int s, i, pos, nplayers = 0, line, seen = 0;
    xbr_host *h = NULL;

    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        xbr_host *x = &c->hosts[s];
        if (x->used && x->token == token &&
            (addr_eq(from, x->ctrl) || (x->has_game && addr_eq(from, x->game)))) {
            h = x;
        }
    }
    (void)tag;   /* (signed: checked in handle_control) */
    if (!h) {
        return; /* only a registered (authenticated) host may report */
    }
    field(body, blen, "report", report, sizeof(report));
    field(body, blen, "mode", mode, sizeof(mode));
    field(body, blen, "map", map, sizeof(map));
    field(body, blen, "ranked", ranked, sizeof(ranked));
    field(body, blen, "duration", dur, sizeof(dur));
    if (!report[0]) {
        return;
    }
    sprintf(rid, "%08x-%s", (unsigned)token, report);
    pos = sprintf(json, "{\"report_id\":");
    pos = json_str(json, pos, (int)sizeof(json), rid, (int)strlen(rid), 63);
    pos += sprintf(json + pos, ",\"mode\":");
    pos = json_str(json, pos, (int)sizeof(json), mode, (int)strlen(mode), 64);
    pos += sprintf(json + pos, ",\"map\":");
    pos = json_str(json, pos, (int)sizeof(json), map, (int)strlen(map), 64);
    pos += sprintf(json + pos, ",\"ranked\":%s,\"duration_s\":%ld,\"players\":[",
                   strcmp(ranked, "1") == 0 ? "true" : "false", strtol(dur, NULL, 10));

    for (line = 0; line < blen && nplayers < 32;) {
        int end = line, f[8], nf = 0, j; /* up to 7 starts + the sentinel */
        long kills, deaths, score;
        while (end < blen && body[end] != '\n') {
            end++;
        }
        if (end - line > 2 && body[line] == 'p' && body[line + 1] == '=') {
            f[nf++] = line + 2;
            for (j = line + 2; j < end && nf < 7; j++) {
                if (body[j] == '|') {
                    f[nf++] = j + 1;
                }
            }
            f[nf] = end + 1; /* sentinel: start of "next field" */
            if (nf == 6 && parse_long(body + f[2], f[3] - f[2] - 1, &kills) &&
                parse_long(body + f[3], f[4] - f[3] - 1, &deaths) &&
                parse_long(body + f[4], f[5] - f[4] - 1, &score) && pos < (int)sizeof(json) - 200) {
                int plen = f[1] - f[0] - 1;
                const char *plat =
                    (plen == 5 && memcmp(body + f[0], "xenia", 5) == 0) ? "xenia" : "x360";
                pos += sprintf(json + pos, "%s{\"platform\":\"%s\",\"name\":", nplayers ? "," : "", plat);
                pos = json_str(json, pos, (int)sizeof(json), body + f[1], f[2] - f[1] - 1, 20);
                pos += sprintf(json + pos, ",\"kills\":%ld,\"deaths\":%ld,\"score\":%ld,\"won\":%s}",
                               kills, deaths, score,
                               (f[6] - f[5] - 1 == 1 && body[f[5]] == '1') ? "true" : "false");
                nplayers++;
            }
        }
        line = end + 1;
    }
    sprintf(json + pos, "]}");
    if (!nplayers) {
        return;
    }
    for (i = 0; i < XBR_RECENT_REPORTS; i++) {
        seen |= strcmp(c->recent[i], rid) == 0;
    }
    if (!seen) { /* retries are acked, not re-posted */
        snprintf(c->recent[c->recent_next], sizeof(c->recent[0]), "%s", rid);
        c->recent_next = (c->recent_next + 1) % XBR_RECENT_REPORTS;
        sprintf(msg, "match report %s from slot %d: %d players, %s on %s", rid, (int)(h - c->hosts),
                nplayers, mode, map);
        logf_(c, msg);
        if (c->on_match) {
            c->on_match(c->ctx, rid, json);
        }
    }
    sprintf(ack, "matchack\nreport=%s", report);
    send_ctrl(c, token, c->key_tag, ack, from);
}

static void handle_control(xbr_core *c, const uint8_t *data, int len, xbr_addr from,
                           uint32_t token, uint32_t tag) {
    const char *body = (const char *)(data + XBX_HEADER_SIZE);
    int blen = len - XBX_HEADER_SIZE;
    char role[16];
    /* Not signed with this relay's passphrase (or an older protocol): no answer at all - an answer to a
     * datagram anyone can send, from any address it claims, would let the relay be aimed at others. */
    if (!xbx_verify(data, len, c->auth)) {
        c->stat_drop++;
        return;
    }
    if (blen > 6 && memcmp(body, "match\n", 6) == 0) {
        host_match(c, body, blen, token, tag, from);
        return;
    }
    if (blen < 5 || memcmp(body, "hello", 5) != 0 || (blen > 5 && body[5] != '\n')) {
        return;
    }
    field(body, blen, "role", role, sizeof(role));
    if (strcmp(role, "host") == 0) {
        host_hello(c, body, blen, token, from);
    } else {
        client_hello(c, body, blen, token, from);
    }
}

/* ------------------------------------------------------------- data */

static void forward(xbr_core *c, uint8_t flags, uint16_t gp, uint32_t token, const uint8_t *payload,
                    int plen, int slot, xbr_addr dest) {
    uint8_t out[1600];
    xbx_write_header(out, (uint8_t)((flags & XBX_FLAG_VDP) | (slot << XBX_SLOT_SHIFT)), gp, token,
                     c->key_tag);
    memcpy(out + XBX_HEADER_SIZE, payload, (size_t)plen);
    xbx_seal(out, XBX_HEADER_SIZE + plen, c->auth);
    c->send(c->ctx, out, XBX_HEADER_SIZE + plen, dest);
    c->stat_fwd++;
}

void xbr_handle(xbr_core *c, const uint8_t *data, int len, xbr_addr from) {
    uint8_t proto = 0, flags = 0;
    uint16_t gp = 0;
    uint32_t token = 0, tag = 0;
    const uint8_t *payload;
    xbr_client *cl;
    xbr_addr dest;
    int plen, s, slot;

    c->stat_in++;
    if (!xbx_read_header(data, len, &proto, &flags, &gp, &token, &tag)) {
        capture(c, data, len, from, 0, 0, 0, 0, 0);
        c->stat_drop++;
        return;
    }
    capture(c, data, len, from, 1, flags, gp, token, tag);
    if (flags & XBX_FLAG_CONTROL) {
        handle_control(c, data, len, from, token, tag);
        return;
    }
    payload = data + XBX_HEADER_SIZE;
    plen = len - XBX_HEADER_SIZE;
    (void)tag;
    if (!xbx_verify(data, len, c->auth) || plen < 0 || plen > 1600 - XBX_HEADER_SIZE) {
        c->stat_drop++;
        return;
    }

    /* host -> the client named by the header token */
    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        xbr_host *h = &c->hosts[s];
        if (h->used && (addr_eq(from, h->ctrl) || (h->has_game && addr_eq(from, h->game)))) {
            h->game = from;
            h->has_game = 1;
            h->last = now_ms(c);
            if (!bucket_take(c, &h->bucket)) {
                c->stat_drop++;
                return;
            }
            cl = client_by_token(c, token);
            if (!cl || !client_port_addr(cl, gp, &dest)) {
                c->stat_drop++;
                return;
            }
            forward(c, flags, gp, token, payload, plen, s, dest);
            return;
        }
    }

    /* client -> host(s) */
    cl = client_by_token(c, token);
    if (!cl && !(cl = client_new(c, token))) {
        c->stat_drop++;
        return;
    }
    if (!bucket_take(c, &cl->bucket)) {
        c->stat_drop++;
        return;
    }
    client_learn_port(cl, gp, from);
    cl->last = now_ms(c);
    slot = flags >> XBX_SLOT_SHIFT;
    if (slot) {
        if (slot <= XBR_MAX_SLOTS && c->hosts[slot].used) {
            xbr_host *h = &c->hosts[slot];
            forward(c, flags, gp, token, payload, plen, 0, h->has_game ? h->game : h->ctrl);
        } else {
            c->stat_drop++;
        }
        return;
    }
    if (is_discovery(payload, plen)) { /* list every lobby behind the relay */
        int sent = 0;
        for (s = 1; s <= XBR_MAX_SLOTS; s++) {
            xbr_host *h = &c->hosts[s];
            if (h->used) {
                forward(c, flags, gp, token, payload, plen, 0, h->has_game ? h->game : h->ctrl);
                sent++;
            }
        }
        if (!sent) {
            c->stat_drop++;
        }
        return;
    }
    if (cl->home <= 0 || !c->hosts[cl->home].used) {
        cl->home = pick_home(c);
    }
    if (cl->home <= 0) {
        c->stat_drop++; /* nobody hosting yet (still captured above) */
        return;
    }
    {
        xbr_host *h = &c->hosts[cl->home];
        forward(c, flags, gp, token, payload, plen, 0, h->has_game ? h->game : h->ctrl);
    }
}

void xbr_sweep(xbr_core *c) {
    uint32_t now = now_ms(c);
    char msg[96];
    int i, s;
    for (s = 1; s <= XBR_MAX_SLOTS; s++) {
        if (c->hosts[s].used && (uint32_t)(now - c->hosts[s].last) > XBR_HOST_TIMEOUT_MS) {
            sprintf(msg, "host slot=%d token=%08X timed out", s, (unsigned)c->hosts[s].token);
            logf_(c, msg);
            memset(&c->hosts[s], 0, sizeof(c->hosts[s]));
        }
    }
    for (i = 0; i < XBR_MAX_CLIENTS; i++) {
        if (c->clients[i].used && (uint32_t)(now - c->clients[i].last) > XBR_CLIENT_TIMEOUT_MS) {
            sprintf(msg, "client token=%08X timed out", (unsigned)c->clients[i].token);
            logf_(c, msg);
            memset(&c->clients[i], 0, sizeof(c->clients[i]));
        }
    }
}
