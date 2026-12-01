/*
 * xbx_host.c - console (host) side of VegasLink's crossplay relay protocol.
 * See xbx_host.h and crossplay/README.md. C89; also compiles as C++98.
 */
#include "xbx_host.h"

#include <string.h>

#include "../common/vlcrypto.h"

/* ----------------------------------------------------------------- helpers */

uint32_t xbx_key_tag(const void *key, int len) {
    const unsigned char *p = (const unsigned char *)key;
    uint32_t h = 2166136261u;
    int i;
    for (i = 0; i < len; i++) {
        h = (uint32_t)((h ^ (uint32_t)p[i]) * 16777619u);
    }
    return h;
}

void xbx_auth_key(const char *passphrase, uint8_t out[32]) {
    static const char label[] = "vegaslink-xb4";
    vl_hmac_sha256(label, sizeof(label) - 1, passphrase ? passphrase : "", passphrase ? strlen(passphrase) : 0,
                   NULL, 0, out);
}

static void xbx_mac(const uint8_t *pkt, int len, const uint8_t auth[32], uint8_t out[4]) {
    uint8_t hdr[XBX_HEADER_SIZE], mac[VL_SHA256_LEN];
    memcpy(hdr, pkt, XBX_HEADER_SIZE);
    hdr[10] = hdr[11] = hdr[12] = hdr[13] = 0;
    vl_hmac_sha256(auth, 32, hdr, XBX_HEADER_SIZE, pkt + XBX_HEADER_SIZE, (size_t)(len - XBX_HEADER_SIZE), mac);
    memcpy(out, mac, 4);
}

void xbx_seal(uint8_t *pkt, int len, const uint8_t auth[32]) {
    if (len >= XBX_HEADER_SIZE) {
        xbx_mac(pkt, len, auth, pkt + 10);
    }
}

int xbx_verify(const uint8_t *pkt, int len, const uint8_t auth[32]) {
    uint8_t want[4];
    if (len < XBX_HEADER_SIZE || pkt[2] != XBX_PROTO) {
        return 0;
    }
    xbx_mac(pkt, len, auth, want);
    return vl_ct_equal(want, pkt + 10, 4);
}

void xbx_write_header(uint8_t *out, uint8_t flags, uint16_t guest_port,
                      uint32_t token, uint32_t key_tag) {
    out[0] = 'X';
    out[1] = 'B';
    out[2] = (uint8_t)XBX_PROTO;
    out[3] = flags;
    out[4] = (uint8_t)(guest_port >> 8);
    out[5] = (uint8_t)(guest_port & 0xFF);
    out[6] = (uint8_t)(token >> 24);
    out[7] = (uint8_t)(token >> 16);
    out[8] = (uint8_t)(token >> 8);
    out[9] = (uint8_t)(token & 0xFF);
    out[10] = (uint8_t)(key_tag >> 24);
    out[11] = (uint8_t)(key_tag >> 16);
    out[12] = (uint8_t)(key_tag >> 8);
    out[13] = (uint8_t)(key_tag & 0xFF);
}

int xbx_read_header(const uint8_t *buf, int len, uint8_t *proto, uint8_t *flags,
                    uint16_t *guest_port, uint32_t *token, uint32_t *key_tag) {
    if (len < XBX_HEADER_SIZE || buf[0] != 'X' || buf[1] != 'B') {
        return 0;
    }
    if (proto) {
        *proto = buf[2];
    }
    if (flags) {
        *flags = buf[3];
    }
    if (guest_port) {
        *guest_port = (uint16_t)(((uint16_t)buf[4] << 8) | buf[5]);
    }
    if (token) {
        *token = ((uint32_t)buf[6] << 24) | ((uint32_t)buf[7] << 16) |
                 ((uint32_t)buf[8] << 8) | (uint32_t)buf[9];
    }
    if (key_tag) {
        *key_tag = ((uint32_t)buf[10] << 24) | ((uint32_t)buf[11] << 16) |
                   ((uint32_t)buf[12] << 8) | (uint32_t)buf[13];
    }
    return 1;
}

static int xbx_append(char *dst, int pos, int cap, const char *s) {
    int i = 0;
    while (s[i] != '\0' && pos < cap) {
        dst[pos++] = s[i++];
    }
    return pos;
}

static int xbx_append_hex8(char *dst, int pos, int cap, uint32_t v) {
    static const char hexd[] = "0123456789ABCDEF";
    int shift;
    for (shift = 28; shift >= 0 && pos < cap; shift -= 4) {
        dst[pos++] = hexd[(v >> shift) & 0xF];
    }
    return pos;
}

static int xbx_append_dec(char *dst, int pos, int cap, uint32_t v) {
    char tmp[12];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v && n < (int)sizeof(tmp));
    while (n > 0 && pos < cap) {
        dst[pos++] = tmp[--n];
    }
    return pos;
}

static void xbx_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (src) {
        for (; src[i] && i < cap - 1; i++) {
            dst[i] = src[i];
        }
    }
    dst[i] = '\0';
}

static uint32_t xbx_now(xbx_host *h) {
    return h->plat.now_ms ? h->plat.now_ms(h->plat.ctx) : 0;
}

static void xbx_log(xbx_host *h, const char *msg) {
    if (h->plat.log) {
        h->plat.log(h->plat.ctx, msg);
    }
}

/* ----------------------------------------------------------------- peers */

int xbx_host_peer_for_token(const xbx_host *h, uint32_t token) {
    int i;
    for (i = 0; i < (int)h->max_peers; i++) {
        if (h->peers[i].used && h->peers[i].token == token) {
            return i;
        }
    }
    return -1;
}

int xbx_host_peer_for_vaddr(const xbx_host *h, uint32_t vaddr) {
    int i;
    for (i = 0; i < (int)h->max_peers; i++) {
        if (h->peers[i].used && h->peers[i].vaddr == vaddr) {
            return i;
        }
    }
    return -1;
}

int xbx_host_peer_count(const xbx_host *h) {
    int i, n = 0;
    for (i = 0; i < (int)h->max_peers; i++) {
        if (h->peers[i].used) {
            n++;
        }
    }
    return n;
}

static int xbx_peer_get(xbx_host *h, uint32_t token) {
    int i = xbx_host_peer_for_token(h, token);
    if (i >= 0) {
        return i;
    }
    for (i = 0; i < (int)h->max_peers; i++) {
        if (!h->peers[i].used) {
            h->peers[i].used = 1;
            h->peers[i].token = token;
            h->peers[i].vaddr = h->vaddr_base + (uint32_t)i;
            h->peers[i].last_rx = xbx_now(h);
            if (h->plat.peer_event) {
                h->plat.peer_event(h->plat.ctx, token, h->peers[i].vaddr, 1);
            }
            xbx_log(h, "xbx: PC peer opened");
            return i;
        }
    }
    return -1; /* table full */
}

uint32_t xbx_host_peer_open(xbx_host *h, uint32_t token) {
    int i = xbx_peer_get(h, token);
    return i < 0 ? 0 : h->peers[i].vaddr;
}

/* ----------------------------------------------------------------- init */

void xbx_host_init(xbx_host *h, const xbx_platform *p, const char *key,
                   uint32_t vaddr_base, uint32_t title_id, uint32_t host_token,
                   uint16_t console_port, uint16_t max_peers) {
    memset(h, 0, sizeof(*h));
    h->plat = *p;
    h->key_tag = xbx_key_tag(key, key ? (int)strlen(key) : 0);
    xbx_auth_key(key, h->auth);
    h->title_id = title_id;
    h->host_token = host_token;
    h->slot = 0;
    h->vaddr_base = vaddr_base;
    h->console_port = console_port;
    h->max_peers = (max_peers && max_peers <= XBX_MAX_PEERS) ? max_peers
                                                             : XBX_MAX_PEERS;
    (void)xbx_append_hex8(h->title_hex, 0, 8, title_id);
    h->title_hex[8] = '\0';
}

/* ----------------------------------------------------------------- control */

void xbx_host_set_secret(xbx_host *h, const char *secret) {
    xbx_copy(h->secret, (int)sizeof(h->secret), secret);
}

void xbx_host_set_ina(xbx_host *h, const char *dotted) {
    xbx_copy(h->ina, (int)sizeof(h->ina), dotted);
}

static void xbx_hex(char *out, const uint8_t *in, int n) {
    static const char hexd[] = "0123456789abcdef";
    int i;
    for (i = 0; i < n; i++) {
        out[2 * i] = hexd[in[i] >> 4];
        out[2 * i + 1] = hexd[in[i] & 0xF];
    }
    out[2 * n] = '\0';
}

void xbx_host_set_party(xbx_host *h, const uint8_t *kid8, const uint8_t *xnaddr36, const uint8_t *key16) {
    if (!kid8) {
        h->party_kid[0] = h->party_xnaddr[0] = h->party_key[0] = '\0';
        return;
    }
    xbx_hex(h->party_kid, kid8, 8);
    xbx_hex(h->party_xnaddr, xnaddr36, 36);
    xbx_hex(h->party_key, key16, 16);
}

void xbx_host_set_party_attr(xbx_host *h, const uint8_t *data, int len) {
    if (!data || len <= 0) {
        h->party_attr[0] = '\0';
        return;
    }
    if (len > XBX_ATTR_MAX) {
        len = XBX_ATTR_MAX;
    }
    xbx_hex(h->party_attr, data, len);
}

void xbx_host_set_party_qos(xbx_host *h, const uint8_t *data, int len) {
    if (!data || len <= 0) {
        h->party_qos[0] = '\0';
        return;
    }
    if (len > XBX_QOS_MAX) {
        len = XBX_QOS_MAX;
    }
    xbx_hex(h->party_qos, data, len);
}

int xbx_host_build_hello(const xbx_host *h, char *out, int cap) {
    int pos = 0;
    uint32_t ts = h->plat.unix_time ? h->plat.unix_time(h->plat.ctx) : 0;
    pos = xbx_append(out, pos, cap, "hello\nrole=host\nproto=3\ntitle=");
    pos = xbx_append(out, pos, cap, h->title_hex);
    pos = xbx_append(out, pos, cap, "\nbuild=1\nina=");
    pos = xbx_append(out, pos, cap, h->ina);
    pos = xbx_append(out, pos, cap, "\nseq=");
    pos = xbx_append_dec(out, pos, cap, h->seq);
    pos = xbx_append(out, pos, cap, "\nts=");
    pos = xbx_append_dec(out, pos, cap, ts);
    if (h->secret[0]) {
        char msg[160];
        char hex[2 * VL_SHA256_LEN + 1];
        uint8_t mac[VL_SHA256_LEN];
        int m = 0;
        static const char hexd[] = "0123456789ABCDEF";
        int shift;
        m = xbx_append(msg, m, (int)sizeof(msg), "vlhost1|");
        for (shift = 28; shift >= 0; shift -= 4) {
            msg[m++] = hexd[(h->host_token >> shift) & 0xF];
        }
        m = xbx_append(msg, m, (int)sizeof(msg), "|");
        m = xbx_append(msg, m, (int)sizeof(msg), h->title_hex);
        m = xbx_append(msg, m, (int)sizeof(msg), "|");
        m = xbx_append(msg, m, (int)sizeof(msg), h->ina);
        m = xbx_append(msg, m, (int)sizeof(msg), "|");
        m = xbx_append_dec(msg, m, (int)sizeof(msg), h->seq);
        m = xbx_append(msg, m, (int)sizeof(msg), "|");
        m = xbx_append_dec(msg, m, (int)sizeof(msg), ts);
        vl_hmac_sha256(h->secret, strlen(h->secret), msg, (size_t)m, NULL, 0, mac);
        vl_hex_encode(mac, sizeof(mac), hex);
        pos = xbx_append(out, pos, cap, "\nauth=");
        pos = xbx_append(out, pos, cap, hex);
    }
    if (h->party_kid[0]) {
        pos = xbx_append(out, pos, cap, "\nparty_xnkid=");
        pos = xbx_append(out, pos, cap, h->party_kid);
        pos = xbx_append(out, pos, cap, "\nparty_xnaddr=");
        pos = xbx_append(out, pos, cap, h->party_xnaddr);
        pos = xbx_append(out, pos, cap, "\nparty_xnkey=");
        pos = xbx_append(out, pos, cap, h->party_key);
        pos = xbx_append(out, pos, cap, "\nparty_plv=1");
        if (h->party_attr[0]) {
            pos = xbx_append(out, pos, cap, "\nparty_attr=");
            pos = xbx_append(out, pos, cap, h->party_attr);
        }
        if (h->party_qos[0]) {
            pos = xbx_append(out, pos, cap, "\nparty_qos=");
            pos = xbx_append(out, pos, cap, h->party_qos);
        }
    }
    return pos;
}

static void xbx_send_match(xbx_host *h) {
    uint8_t pkt[XBX_HEADER_SIZE + sizeof(h->match_body)];
    xbx_write_header(pkt, (uint8_t)XBX_FLAG_CONTROL, 0, h->host_token, h->key_tag);
    memcpy(pkt + XBX_HEADER_SIZE, h->match_body, (size_t)h->match_len);
    xbx_seal(pkt, XBX_HEADER_SIZE + h->match_len, h->auth);
    if (h->plat.send_relay) {
        h->plat.send_relay(h->plat.ctx, pkt, XBX_HEADER_SIZE + h->match_len);
    }
    h->match_last = xbx_now(h);
    h->match_tries++;
}

int xbx_host_report_match(xbx_host *h, const char *report_id, const char *fields) {
    int pos = 0, cap = (int)sizeof(h->match_body);
    if (h->match_pending || !report_id || !report_id[0] || !fields) {
        return -1;
    }
    if ((int)(strlen(report_id) + strlen(fields)) + 16 > cap) {
        return -1;
    }
    xbx_copy(h->match_report, (int)sizeof(h->match_report), report_id);
    pos = xbx_append(h->match_body, pos, cap, "match\nreport=");
    pos = xbx_append(h->match_body, pos, cap, h->match_report);
    pos = xbx_append(h->match_body, pos, cap, "\n");
    pos = xbx_append(h->match_body, pos, cap, fields);
    h->match_len = pos;
    h->match_pending = 1;
    h->match_tries = 0;
    xbx_send_match(h);
    xbx_log(h, "xbx: match report sent");
    return 0;
}

void xbx_host_tick(xbx_host *h) {
    uint32_t now = xbx_now(h);
    uint8_t pkt[1400];
    int body;
    if (h->match_pending && (now - h->match_last) >= XBX_MATCH_RESEND_MS) {
        if (h->match_tries >= XBX_MATCH_MAX_TRIES) {
            h->match_pending = 0;
            xbx_log(h, "xbx: match report never acknowledged; dropped");
        } else {
            xbx_send_match(h);
        }
    }
    if (h->hello_sent && (now - h->last_hello) < XBX_HELLO_INTERVAL_MS) {
        return;
    }
    h->seq++; /* every hello is new: the relay refuses a repeated seq */
    xbx_write_header(pkt, (uint8_t)XBX_FLAG_CONTROL, 0, h->host_token, h->key_tag);
    body = xbx_host_build_hello(h, (char *)(pkt + XBX_HEADER_SIZE),
                                (int)sizeof(pkt) - XBX_HEADER_SIZE);
    xbx_seal(pkt, XBX_HEADER_SIZE + body, h->auth);
    if (h->plat.send_relay) {
        h->plat.send_relay(h->plat.ctx, pkt, XBX_HEADER_SIZE + body);
    }
    h->last_hello = now;
    h->hello_sent = 1;
}

/* ----------------------------------------------------------------- rx/tx */

void xbx_host_on_relay_packet(xbx_host *h, const uint8_t *data, int len) {
    uint8_t proto = 0, flags = 0;
    uint16_t gp = 0;
    uint32_t token = 0, tag = 0;
    int idx;
    uint16_t dst;

    if (!xbx_read_header(data, len, &proto, &flags, &gp, &token, &tag)) {
        h->stat_drop++;
        return;
    }
    if (!xbx_verify(data, len, h->auth)) {
        h->stat_drop++; /* not signed with our passphrase (or an older protocol) */
        return;
    }
    if (flags & XBX_FLAG_CONTROL) {
        /* matchack report=<id> clears the pending report; status/reject are
         * informational (the plugin's own state drives the game). */
        const char *body = (const char *)(data + XBX_HEADER_SIZE);
        int blen = len - XBX_HEADER_SIZE;
        if (h->match_pending && blen > 16 && memcmp(body, "matchack\nreport=", 16) == 0) {
            int idlen = (int)strlen(h->match_report);
            if (blen - 16 >= idlen && memcmp(body + 16, h->match_report, (size_t)idlen) == 0 &&
                (blen - 16 == idlen || body[16 + idlen] == '\n')) {
                h->match_pending = 0;
                xbx_log(h, "xbx: match report acknowledged");
                return;
            }
        }
        /* (status/reject: informational; not logged, it comes every few seconds) */
        return;
    }
    /* Game datagram for one of our PC peers. */
    idx = xbx_peer_get(h, token);
    if (idx < 0) {
        h->stat_drop++;
        return;
    }
    h->peers[idx].last_rx = xbx_now(h);
    dst = h->console_port ? h->console_port : gp;
    if (h->plat.inject) {
        h->plat.inject(h->plat.ctx, h->peers[idx].vaddr, gp, dst,
                       data + XBX_HEADER_SIZE, len - XBX_HEADER_SIZE);
    }
    h->stat_in++;
}

int xbx_host_on_game_send(xbx_host *h, uint32_t dst_vaddr, uint16_t dst_port,
                          uint16_t src_port, const void *data, int len) {
    int idx = xbx_host_peer_for_vaddr(h, dst_vaddr);
    uint8_t pkt[1600];
    uint8_t flags;
    (void)src_port; /* the PC presents replies on its own socket port */
    if (idx < 0) {
        return 0; /* not a virtual peer: an ordinary LAN packet */
    }
    if (len < 0 || len > (int)sizeof(pkt) - XBX_HEADER_SIZE) {
        h->stat_drop++;
        return 1; /* consumed (too big to relay); don't let the game send it */
    }
    flags = (uint8_t)((h->slot & 0x0F) << XBX_SLOT_SHIFT);
    xbx_write_header(pkt, flags, dst_port, h->peers[idx].token, h->key_tag);
    if (len > 0) {
        memcpy(pkt + XBX_HEADER_SIZE, data, (size_t)len);
    }
    xbx_seal(pkt, XBX_HEADER_SIZE + len, h->auth);
    if (h->plat.send_relay) {
        h->plat.send_relay(h->plat.ctx, pkt, XBX_HEADER_SIZE + len);
    }
    h->stat_out++;
    return 1;
}
