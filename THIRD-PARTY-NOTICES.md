# Third-party notices

VegasLink's own code is under the MIT license (LICENSE). These projects' code is part of what VegasLink
builds or ships, under their own licenses.

## Compiled into VegasLink.exe

### XenonRecomp and XenonUtils (hedge-dev)

XenonRecomp translates the game's PowerPC code to C++ when VegasLink is built, and a few of its XenonUtils
files (the executable loader and patcher) are compiled into VegasLink.exe.
https://github.com/hedge-dev/XenonRecomp

```
MIT License

Copyright (c) 2025 hedge-dev and contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

- The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

- THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### SIMDE (Evan Nemerson and contributors)

Portable SIMD intrinsics, used by the generated code. https://github.com/simd-everywhere/simde

```
Copyright (c) 2017 Evan Nemerson <evan@nemerson.com>

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

### TinySHA1 (Saurav Mohapatra; modified for Xenia)

SHA-1, used by the executable loader. https://github.com/mohaps/TinySHA1

```
Copyright (c) 2012-22 SAURAV MOHAPATRA <mohaps@gmail.com>

Permission to use, copy, modify, and distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
```

### tiny-AES-c

AES, used by the executable loader. Released into the public domain (the Unlicense).
https://github.com/kokke/tiny-AES-c

## Shipped beside VegasLink.exe, as separate DLLs

These are separate files so you can replace them with your own builds. Each release's `licenses` folder
holds the GNU Lesser General Public License 2.1 text and how they were built.

- **FFmpeg 7.1** (`avcodec-61.dll`, `avutil-59.dll`): decodes the game's XMA audio. LGPL 2.1.
  https://ffmpeg.org - VegasLink's one change is `port/third_party/ffmpeg/patches/`, and
  `port/tools/build_ffmpeg.sh` builds it.
- **libmspack 0.11alpha** (`mspack-lzx.dll`): its LZX decompressor (`lzxd.c`, unmodified) reads the game
  executable's compressed image. LGPL 2.1. https://www.cabextract.org.uk/libmspack/

## The RGH console plugin (xbox360/plugin)

The plugin is built with **xsdk** (MIT, Copyright (c) 2026 Mena), whose library includes code from
**libxenon** (free60.org) and **Xenia** under the 3-clause BSD license. Their notices are in
`xbox360/xsdk-THIRD_PARTY_NOTICES.md`, and ship with the plugin.
