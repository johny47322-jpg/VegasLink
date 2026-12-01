// bridge.h - the crossplay bridge: VegasLink as a PC player in a match a real
// (RGH) Xbox 360 hosts, through VegasLink's relay (crossplay/README.md). The
// game keeps talking to the 360 host's own
// address; this layer sends what is bound for a host (or the LAN broadcast)
// to the relay instead, with the 14-byte "XB" header in front, and presents
// what comes back from the relay as the host answering. A control channel
// says hello to the relay and learns the hosts behind it.
//
// The relay protocol (crossplay/README.md): the relay, the console plugin and
// this client speak it.
//
// vegaslink.env: VEGAS_BRIDGE=1, VEGAS_BRIDGE_ADDRESS=<relay host:port>,
// VEGAS_BRIDGE_KEY=<the relay's passphrase>, VEGAS_BRIDGE_PEER_IP=<the 360
// host's own LAN address, if the relay doesn't report it>. Inert otherwise.
//
// Host-side only (no guest memory): net.cpp calls it, and so does its test.
#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <netinet/in.h>
#endif

namespace bridge {

constexpr size_t HEADER = 14;

bool enabled();
// Starts the control channel (once); no-op when the bridge is off.
void start();
// An outgoing game datagram's destination: bound for a host or the LAN
// broadcast? Then it is rewritten to the relay, `slot` says which host, and
// the caller sends header() + the data. False: send as it is.
bool redirect(sockaddr_in& to, uint8_t& slot);
// Is this (network-order) address a 360 host's, and which game of the host's is current: the generation goes
// up when the host's game restarts or it is gone 10 s. net.cpp holds each host connection to the generation
// it was made in, so a PC left in a finished game sees the connection lost instead of talking into the void.
bool is_host(uint32_t addr);
uint32_t host_generation();
void header(uint8_t out[HEADER], uint16_t guest_port, bool vdp, uint8_t slot);
// Protocol 4: signs a whole datagram (header and payload) in place / checks one from the relay
void seal(uint8_t* pkt, size_t len);
bool verify(const uint8_t* pkt, size_t len);
// An incoming datagram on a socket bound to `local_port`: from the relay?
// Then `from` becomes the host it came from (its address, this socket's
// port) and the result is how many bytes of framing to drop; 0 otherwise.
// (DROP: a datagram from the relay's address that isn't signed with our passphrase - not delivered)
constexpr size_t DROP = (size_t)-1;
size_t map_source(sockaddr_in& from, uint16_t local_port, const uint8_t* data, size_t len);

// This PC's token in the XB header (random per run). With the bridge on, the
// PC's XNADDR carries it in abEnet as 02 56 <token>, so the host console's
// plugin knows the PC's XNADDR for its virtual peer (xbox360/plugin).
uint32_t own_token();
// The Xbox Live session the home host's console is hosting, as its plugin reported it (XSESSION_INFO: XNKID @0,
// XNADDR @8, XNKEY @44, 60 bytes), seen in a status in the last 15 s; false if none. VEGAS_FAKE_LIVE's search
// answers with it (xam_content.cpp): PCs join the host's session through the Xbox Live menu.
bool host_party(uint8_t info[60]);
// That session's QoS reply data (what its XNetQosListen set), if kid is that session; XNetQosLookup's answer.
// Its slots, contexts and properties (XUserSetContext / XUserSetPropertyEx on the console), as its plugin
// reported them: what a Live search result carries. False if none reported.
struct PartyAttr {
    uint32_t public_slots = 0, private_slots = 0;
    std::vector<std::pair<uint32_t, uint32_t>> contexts;
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> properties;
};
bool host_party_attr(PartyAttr& out);
bool host_party_qos(const uint8_t kid[8], std::vector<uint8_t>& data);

}  // namespace bridge
