// fuzz.h - a stress test of the game's network code: VEGAS_FUZZ in vegaslink.env.
//
//   VEGAS_FUZZ=recv       damages some of the packets this PC receives from the host before the game reads
//                         them - safe: whatever breaks, breaks here, and the log says on which packet. The
//                         game's packet parsing is the same code on the console, so a crash found here is one
//                         the console's filter should stop.
//   VEGAS_FUZZ=send       damages some of the packets this PC sends to the 360 host - tests the console's
//                         filter (and, where a damaged packet passes it, the console's game). May freeze the
//                         console's game: only against your own console.
//   VEGAS_FUZZ=recv:20    one packet in 20 (default 50); VEGAS_FUZZ_SEED=n repeats a run.
// Every damaged packet is written to vegaslink_fuzz.log (flushed at once, so a crash can't lose it), and a
// crash names the last one.
#pragma once
#include <cstddef>
#include <cstdint>

namespace fuzz {
bool recv_on();
bool send_on();
// Maybe damages the packet in place (data holds up to cap bytes); returns its new length.
size_t mutate(bool receiving, uint16_t port, uint8_t* data, size_t len, size_t cap);
// The last damaged packet's number (0: none) - for the crash report.
uint32_t last_case();
}  // namespace fuzz
