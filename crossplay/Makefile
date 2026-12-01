# VegasLink crossplay: the relay, the console host's core (shared with the RGH plugin, xbox360/plugin) and
# their tests.
#   make             the relay, the console simulator and the unit tests
#   make test        run the tests and the portability check
#   make relay-win   the relay as a Windows exe (needs an i686-w64-mingw32 toolchain)

CC     ?= gcc
CXX    ?= g++
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-function
CROSS  ?= i686-w64-mingw32-
BUILD  := build

CONSOLE := console/xbx_host.c console/xbx_filter.c
RELAYC  := relay/xbr_core.c relay/bdisc.c common/vlcrypto.c $(CONSOLE)

.PHONY: all test portability relay-win clean

all: $(BUILD)/test_xbx_host $(BUILD)/test_xbx_filter $(BUILD)/test_relay_core $(BUILD)/xbx_sim $(BUILD)/vegaslink_relay

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_xbx_host: console/tests/test_xbx_host.c $(CONSOLE) common/vlcrypto.c | $(BUILD)
	$(CC) -std=c99 $(CFLAGS) -o $@ $^

$(BUILD)/test_xbx_filter: console/tests/test_xbx_filter.c console/xbx_filter.c | $(BUILD)
	$(CC) -std=c99 $(CFLAGS) -o $@ $^

$(BUILD)/xbx_sim: console/sim/xbx_sim.c $(CONSOLE) common/vlcrypto.c | $(BUILD)
	$(CC) -std=c99 -D_DEFAULT_SOURCE $(CFLAGS) -o $@ $^

$(BUILD)/test_relay_core: relay/tests/test_relay_core.c $(RELAYC) | $(BUILD)
	$(CC) -std=c99 -D_DEFAULT_SOURCE $(CFLAGS) -o $@ $^

$(BUILD)/vegaslink_relay: relay/vlrelay_main.c $(RELAYC) | $(BUILD)
	$(CC) -std=c99 -D_DEFAULT_SOURCE $(CFLAGS) -pthread -o $@ $^

relay-win: | $(BUILD)
	$(CROSS)gcc -std=c99 -O2 -Wall -Wno-unused-function -s -o $(BUILD)/vegaslink_relay.exe \
		relay/vlrelay_main.c $(RELAYC) -lws2_32 -static-libgcc

# The code shared with the Xbox must stay C89 and also compile as C++.
portability:
	$(CC) -std=c89 -pedantic -Werror -Wall -Wno-long-long -fsyntax-only common/vlcrypto.c $(CONSOLE)
	$(CXX) -x c++ -std=c++98 -Werror -Wall -fsyntax-only common/vlcrypto.c $(CONSOLE)
	@echo "portability: ok (C89 + C++98)"

test: all portability
	./$(BUILD)/test_xbx_host
	./$(BUILD)/test_xbx_filter
	./$(BUILD)/test_relay_core

clean:
	rm -rf $(BUILD)
