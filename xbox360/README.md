# VegasLink on a real Xbox 360: the host plugin

`plugin/vegaslink.xex` is a DashLaunch plugin. It runs on an RGH or JTAG console and lets that console host a
Rainbow Six Vegas System Link match that PCs running VegasLink join over the internet, through a relay
(`crossplay/README.md`).

**Status:** hosting PC players on RGH consoles.

## How it works

- The console hosts a System Link match the ordinary way.
- The plugin hooks the game's imports from `xam.xex`: `bind`, `sendto`, `recvfrom`, `select`, plus the
  secure-address calls `XNetXnAddrToInAddr`, `XNetInAddrToXnAddr`, `XNetConnect`, `XNetGetConnectStatus` and
  `XNetUnregisterInAddr`.
- **How the console sees each PC:** each PC shows up as a peer at `198.18.0.x`.
- **How a PC is recognised:** a VegasLink PC with the bridge on puts `02 56 <bridge token>` in its XNADDR's `abEnet`
  (`port/runtime/net.cpp`). The plugin knows the PC by that.
- **Packets to a PC:** packets the game sends to a PC go to the relay with the 14-byte XB header in front. A
  broadcast goes both to the LAN and to every PC.
- **Packets from a PC:** packets from the relay wait in a queue. The game's `recvfrom` returns them as if the PC
  had sent them, and `select` reports that socket as readable.
- **The plugin's own socket:** its socket to the relay is opened as a system app (`XNCALLER_SYSAPP`) and marked
  insecure.

## Install (Hdd:)

1. Make the folder `Hdd:\vegaslink\` and copy `vegaslink.xex` into it.
2. In that same folder, create these files:
   - `relay.txt`: the relay, as `A.B.C.D:PORT` or a name, `relay.example.com:PORT` (looked up with XAM's DNS, again every 5 minutes)
   - `key.txt`: the shared passphrase (the PCs' `VEGAS_BRIDGE_KEY`)
   - `secret.txt` (optional): the relay's `--host-secret`
3. Add the plugin to DashLaunch's `launch.ini`, in `[Plugins]`:
   `plugin2 = Hdd:\vegaslink\vegaslink.xex` (use a free plugin slot).
4. Reboot, start Rainbow Six Vegas, and host a System Link match.
5. The plugin logs to `Hdd:\vegaslink\vegaslink.log`.

Each PC sets `VEGAS_BRIDGE=1`, `VEGAS_BRIDGE_ADDRESS=<relay>` and `VEGAS_BRIDGE_KEY=<passphrase>`, then searches for
System Link games.

## Build

```
xbox360/toolchain.sh ~/xsdk-work            # GCC for the console + xsdk, once (about an hour)
make -C xbox360/plugin XSDK=~/xsdk-work/src/xsdk TOOLCHAIN=~/xsdk-work/xsdk-gcc/bin/powerpc-xsdk-elf-
```

## Open questions (for the hardware)

- Whether the game polls its sockets (the queue answers at once) or blocks in `recvfrom`. If it blocks, a PC's
  packet waits until a LAN packet wakes it, so the queue would need a loopback.
- Whether import patching takes effect before the game opens its sockets. If not, a socket's port is read back
  with `getsockname`.
- Whether `XNCALLER_SYSAPP` networking starts inside a title on retail XAM. If not, the next thing to try is the
  title's own caller.
