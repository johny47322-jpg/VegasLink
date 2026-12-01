# VegasLink port (Windows)

VegasLink is a **static recompilation** of Tom Clancy's Rainbow Six Vegas (Xbox 360): XenonRecomp
translates the game's PowerPC executable into C++, which is compiled for x86-64 and run on VegasLink's
own runtime - the Xbox's system calls, graphics (Direct3D 11), sound, input and network, written for
Windows. No emulator, and no game files in the repository or in any release: the developer builds from
their own copy, and players install theirs with VegasLink's setup window.

## Building

`build.sh GAME_DIR XENONRECOMP_DIR OUT_DIR` (Linux, or `TARGET=windows MINGW=/path/to/llvm-mingw`), with
the developer's own `default.xex` and title update (`default.xexp`) in `GAME_DIR`:

1. `tools/xex_tool` applies the title update, and `tools/tu_map.py` carries the function list
   (`re/decomp/data/functions.tsv`, `extra_entries.tsv`: addresses and sizes only) over to the updated
   executable;
2. XenonAnalyse finds its jump tables, and XenonRecomp (patched: `re/decomp/xenonrecomp/`) recompiles
   every function to C++;
3. the generated code and the runtime are compiled (x86-64-v3 by default; `MARCH=x86-64-v2` for the
   build for older processors) and linked into `VegasLink.exe`.

`tools/make_release.sh` builds both and packages a release (see the main README).

**The decomp, for testing.** `DECOMP=1` (with the base game: the decomp is of the disc's executable, not
the title update) also compiles the decomp's verified functions in place of their recompiled versions.
`tools/gen_overrides.py` writes, for each, a `sub_XXXXXXXX` in the recompiler's calling convention that
reads the arguments from the guest registers and calls the decomp's C++; they are strong definitions, so
they replace the recompiled bodies' weak aliases. Which run is chosen when the game starts
(`native/decomp_switch.cpp`). Released builds don't include the decomp.

## Runtime (`runtime/`, `gpu/`)

| File | |
|---|---|
| `main.cpp` | the setup window first, then maps the 4 GB guest address space, loads `default.xex` (with the title update) and calls the entry point |
| `launcher.cpp`, `setup_core.h`, `setup_support.h` | the setup and updater window: installs the player's game files from their disc image and title update, updates VegasLink from the releases repository, crossplay settings |
| `kernel.cpp`, `objects.cpp`, `rtl.cpp`, `variables.cpp` | the 360's system calls: threads, waits, events, timers, memory, strings |
| `xam.cpp`, `xam_content.cpp` | XAM: the profile, settings, saves, the dashboard UI the game calls |
| `files.cpp` | the game folder (read-only) and saves (`userdata/`) |
| `memory.cpp` | the guest's virtual and physical heaps |
| `gpu.cpp` | the GPU's command processor: the ring buffer, fences, interrupts |
| `gpu/d3d11.cpp`, `gpu/xenos_*.cpp` | drawing on Direct3D 11: the game's Xenos shaders translated to HLSL, textures, render targets |
| `audio.cpp` | the XMA decoder contexts (FFmpeg) and the audio render driver (WASAPI) |
| `net.cpp`, `bridge.cpp` | the game's sockets, system link, and crossplay through the relay |
| `game_patches.cpp` | the few fixes made to the game's own functions |
| `host.cpp` | Windows/Linux specifics, logging, crash reports in guest addresses, the data folder |
| `cpu_check.cpp` | stops on processors without the instructions the default build uses |
