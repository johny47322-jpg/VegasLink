# VegasLink

**A static recompilation of Tom Clancy's Rainbow Six Vegas (Xbox 360) for Windows**, with online play
against Xbox 360 hosts.

> [!IMPORTANT]
> **No game files are included.** VegasLink includes none of the game's files or assets. You need your
> own legally acquired copy of Rainbow Six Vegas for the Xbox 360: your disc image and the game's title
> update. VegasLink checks they are the exact versions it is built from and installs them on your PC; none
> of the game's files are ever downloaded or uploaded.

> [!WARNING]
> **Alpha.** VegasLink is in testing: expect bugs, and please report them (see below).

`VegasLink.exe` is the game's own PowerPC code, translated to C++ by
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and compiled for x86-64, running on VegasLink's
own platform layer: the Xbox's system calls, Direct3D 11 graphics, sound, input, saves and networking,
written for Windows. No emulator.

- Single player, and System Link between PCs
- Crossplay: PCs join matches hosted on RGH Xbox 360 consoles, through a relay
- An installer built into the exe, and automatic updates from this repository's releases

## What you need

- **Windows 10 or 11**, 64-bit
- **Your disc image** of Rainbow Six Vegas (Xbox 360) as an `.iso`, or the files copied from your disc
- **The game's title update** from your Xbox 360: the update package your console keeps, or `default.xexp`
- About **7 GB** of free disk space, and a controller (recommended)

[How to get your disc image and title update from your Xbox 360](docs/GAME-FILES.md)

## Install

1. Download **VegasLink.zip** from the [latest release](../../releases) and unpack it into the folder you
   want the game in. On a processor from before about 2013 (or if VegasLink says yours is too old), take
   **VegasLink-compat.zip** instead.
2. Start **VegasLink.exe**. Its setup asks for your disc image (or your disc's files) and your title
   update, checks them, and copies what the game needs into a `game` folder beside it.
3. Press **Play**.

Each time it starts, VegasLink checks this repository's releases and updates itself, checking every
download against the release's SHA-256 manifest before anything is replaced. Your folder holds
`VegasLink.exe`, its DLLs and `game\`; settings, logs and saves are in `%LOCALAPPDATA%\VegasLink` (the
**Saves & logs** button opens it).

## Crossplay

PCs join games hosted on Xbox 360 consoles from the game's **Xbox Live** menu, through the VegasLink relay.
To join, you need a **crossplay key**: ask for one in the
[Rainbow Six Vegas Xbox Discord](https://discord.gg/SkHGveJShN), then enter it in VegasLink under
**Settings**. It stays on your PC and is only sent to the relay. Nothing VegasLink does reaches
Microsoft's services. Consoles host with the plugin in `xbox360/` (RGH or JTAG consoles only).

## Known issues

- Some areas render wrongly: dark slabs and blocky shadows in places
- The minimap's colours can be off
- Frame rate can dip in busy scenes
- Not all hardware has been tested: older GPUs especially

## Reporting bugs

Open an issue here or ask in the [Discord](https://discord.gg/SkHGveJShN). Please include:
- what happened and what you expected, and where in the game;
- `vegaslink.log` from `%LOCALAPPDATA%\VegasLink` (the **Saves & logs** button opens it);
- your CPU and GPU.

## Building

You need your own copy of the game to build VegasLink: the build translates your `default.xex` (with your
title update applied), so it can't be built without them. On Linux, with
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) and XenonRecomp (with the patches in
`re/decomp/xenonrecomp/` applied):

```
TARGET=windows MINGW=/path/to/llvm-mingw port/build.sh GAME_DIR /path/to/XenonRecomp OUT_DIR
```

`GAME_DIR` holds your `default.xex` and `default.xexp`. `MARCH=x86-64-v2` builds for older processors,
`port/tools/build_ffmpeg.sh` builds the FFmpeg DLLs, and `port/tools/make_release.sh` packages a release.
More in [port/README.md](port/README.md); crossplay's relay and console code in
[crossplay/README.md](crossplay/README.md).

| Path | What |
|---|---|
| `port/` | The build, the runtime (system calls, graphics, sound, input, network), the setup and updater |
| `crossplay/` | The relay, the console host's protocol core and packet filter, their tests |
| `xbox360/` | The RGH console's host plugin |
| `re/decomp/` | XenonRecomp's patches and configuration, and the function list (addresses and sizes) |

## Contributing

Pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md).

## Legal

VegasLink is an unofficial fan project. It is not affiliated with, endorsed by or sponsored by Ubisoft,
Red Storm Entertainment or Microsoft. Tom Clancy's Rainbow Six Vegas, Rainbow Six, Ubisoft, Xbox, Xbox 360
and Xbox Live are trademarks of their respective owners. No game files or assets are distributed: players
supply their own, and VegasLink runs only with them. If you don't own the game, please don't use VegasLink.

VegasLink's code is under the [MIT license](LICENSE). It builds on other open-source projects, listed with
their licenses in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
