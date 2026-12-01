/*
 * bdisc.h - Demonware bdDiscovery (System Link discovery) messages as used by
 * Rainbow Six Vegas on both PC and Xbox 360. Reverse-engineered from the 360
 * image (bdDiscoveryClient::discover / bdDiscoveryServer::update) and verified
 * against a real PC capture; see re/FINDINGS.md.
 *
 * Wire: a Demonware bdBitBuffer WITHOUT type checking -- 1 header bit (0),
 * then fields packed LSB-first.
 *   request  [0][u8 0x1A][u64 nonce][u32 game id]        105 bits = 14 bytes
 *   reply    [0][u8 0x1B][u64 same nonce][bdGameInfo...] (game-specific)
 * Sent to UDP port 45000 (request broadcast, reply unicast to the sender).
 * A server ignores requests whose game id differs from its own.
 */
#ifndef BDISC_H
#define BDISC_H

#include "../common/vltypes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BDISC_PORT          45000
#define BDISC_REQUEST       0x1A
#define BDISC_REPLY         0x1B
#define BDISC_REQUEST_BYTES 14
#define BDISC_PAYLOAD_BIT   73  /* reply: bdGameInfo starts after hdr+type+nonce */

/* Reads n (<= 64) bits starting at bit `pos`, LSB-first. */
uint64_t bdisc_read_bits(const uint8_t *buf, int len, int pos, int n);

/* Builds a discovery request; returns its length (14) or 0 if cap is short. */
int bdisc_build_request(uint8_t *out, int cap, uint64_t nonce, uint32_t game_id);

/* Classifies a datagram. Returns BDISC_REQUEST, BDISC_REPLY or 0 (not one).
 * Fills nonce, and game_id for a request (else 0). */
int bdisc_parse(const uint8_t *buf, int len, uint64_t *nonce, uint32_t *game_id);

/* Copies the reply's bdGameInfo bits, re-aligned to bit 0, into out (bytes).
 * Returns the number of bytes written. */
int bdisc_reply_payload(const uint8_t *buf, int len, uint8_t *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* BDISC_H */
