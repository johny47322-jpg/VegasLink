# Crossplay: PCs joining Xbox 360 hosts

An RGH or JTAG Xbox 360 hosts a Rainbow Six Vegas System Link match. PCs running VegasLink join it over
the internet through a relay. Nothing here talks to Microsoft's services.

```
 PC (VegasLink)                 relay                    RGH Xbox 360 (host)
 port/runtime/bridge.cpp  <-->  crossplay/relay/  <-->   xbox360/plugin + crossplay/console/
```

- **The console host** runs the DashLaunch plugin (`xbox360/plugin/`). It hooks the game's sockets and
  System Link address calls, and presents each PC player to the game as a peer on the LAN at a made-up
  address (198.18.0.x). Its protocol core is `console/xbx_host.c`, and every packet from a PC is checked by
  `console/xbx_filter.c` before the game sees it (sizes, per-port formats, flood limits, temporary blocks).
- **The relay** (`relay/`) routes datagrams between hosts and PCs, lists every registered host to the PCs'
  game browser, rate-limits each endpoint and keeps a decoded log of the traffic.
- **The PC** (`port/runtime/bridge.cpp`) sends what the game addresses to the host, or broadcasts on the
  LAN, to the relay instead, and presents the relay's replies as the host answering.

## The protocol

Every datagram starts with a 14-byte big-endian header:

| Bytes | Field |
|---|---|
| 0-1 | `'X' 'B'` |
| 2 | protocol version (4) |
| 3 | flags: `0x01` VDP (the game's voice/data protocol), `0x02` control; the high nibble is the host's slot |
| 4-5 | the game's port |
| 6-9 | the sender's instance token |
| 10-13 | the key tag: a hash of the relay key, so the relay turns away other keys' traffic early |

Game datagrams follow the header unchanged. Control datagrams carry text: a **hello** every 5 seconds
(who the sender is, the title, its address), answered by a **status** (the hosts behind the relay, the
client's home host, its slot) or a **reject** (wrong key, wrong title, relay full, host not authorised).
Hosts also report the Xbox Live session they host, so PCs can join it from the game's Xbox Live menu, and
the results of each match.

In protocol 4 every datagram is signed (HMAC-SHA256, `common/vlcrypto.c`). With a **host secret** set on
the relay, only consoles that know it can register as hosts: their hello carries a sequence number, a
timestamp and an HMAC of both, so a host can't be impersonated or replayed. PC players never get the host
secret: they get a **crossplay key** from whoever runs the relay.

## Building and testing

```
make            # the relay, the console simulator and the unit tests (Linux)
make test       # runs the tests, and checks the console code is C89 and C++98
make relay-win  # the relay as a Windows exe (i686-w64-mingw32)
```

The console code (`console/`, `common/`) has to compile with the Xbox 360 toolchain, so it stays C89 and
also compiles as C++. `port/runtime/tests/bridge_test.sh` runs the PC bridge against the relay and the
console simulator (`console/sim/xbx_sim.c`).

## Running a relay

`vegaslink_relay relay --port 31000 --key KEY --host-secret SECRET` (Linux or Windows).
`relay/server/install.sh` sets it up as a service on a Linux server.
