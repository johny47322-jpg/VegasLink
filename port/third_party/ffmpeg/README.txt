FFmpeg 7.1's headers (LGPL 2.1 or later), for the XMA decoder: VegasLink loads avcodec-61.dll and
avutil-59.dll at run time (dynamic linking: the DLLs ship next to VegasLink.exe and can be swapped).
Built by port/tools/build_ffmpeg.sh: only the XMA1/XMA2/WMA Pro decoders. Source: https://ffmpeg.org

Modified: the shipped DLLs are FFmpeg 7.1 with patches/xma-single-stream-no-hold.patch applied (a single XMA
stream's decoded samples are put out at once instead of 4096 being held back). tools/build_ffmpeg.sh applies
it before building.
