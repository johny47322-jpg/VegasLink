// audio.cpp - the audio hardware the game's XAudio drives: the render driver (a callback every 256
// samples, answered by a mixed frame) and the XMA decoder's contexts.
//
// Output (Windows): each frame the game submits - 6 channels of 256 big-endian floats, one channel after
// another (front left, front right, centre, LFE, back left, back right) - is mixed down to stereo and
// written to a WASAPI shared-mode stream. The game's callback is driven by that stream's clock: asked for
// a frame whenever the device has room, so the two never drift. Without a device (or on Linux) frames are
// asked for on a 5.33 ms timer and dropped, as before.
//
// XMA (Windows): each context's input - 2 KB XMA packets in two buffers the game fills in turn - is
// decoded by FFmpeg's XMA2 decoder (avcodec-61.dll / avutil-59.dll next to the program, loaded at run
// time) into its output ring of 256-byte blocks of 16-bit big-endian PCM (stereo interleaved), as the
// hardware does. Without the DLLs, contexts consume their input and produce silence.
//
// The context (XMA_CONTEXT_DATA, 64 bytes) is the hardware's layout: the game writes the input buffers'
// addresses and packet counts into it itself (the XDK's inline XMASetInputBuffer0/1), so it must match.
//   dword 0: input 0 packets (0,12), loop count (12,8), input 0 valid (20), input 1 valid (21),
//            output blocks (22,5), output write offset (27,5)
//   dword 1: input 1 packets (0,12), loop subframe start/end/skip (12,2 14,3 17,3), subframes per
//            decode (20,4), sample rate (27,2: 24/32/44.1/48 kHz), stereo (29), output valid (31)
//   dword 2: input read offset, bits (0,26), error (26,5)
//   dword 3: loop start, bits (0,26)    dword 4: loop end (0,26), current input buffer (31)
//   dword 5: input 0 address   dword 6: input 1 address   dword 7: output address   dword 8: work buffer
//   dword 9: output read offset (0,5)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}
#endif

#include "ppc_recomp_shared.h"
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

namespace {
constexpr uint32_t CONTEXT_SIZE = 64, PACKET = 2048, BLOCK = 256;
std::mutex g_lock;
std::set<uint32_t> g_contexts, g_enabled;          // XMA contexts (guest addresses)
std::atomic<uint32_t> g_callback{0}, g_callback_arg{0};
std::atomic<bool> g_started{false};
std::atomic<uint64_t> g_submitted{0};

uint32_t gva(uint32_t phys) { return 0xA0000000u + (phys & 0x1FFFFFFFu); }
bool phys_ok(uint32_t a, uint32_t n) { const uint32_t p = a & 0x1FFFFFFFu; return a && p + n <= 0x20000000u && p >= 0x1000; }

uint32_t field(uint32_t c, int word, int lo, int bits) { return (g_r32(c + word * 4) >> lo) & ((1u << bits) - 1); }
void set_field(uint32_t c, int word, int lo, int bits, uint32_t v) {
    const uint32_t m = (bits == 32 ? 0xFFFFFFFFu : ((1u << bits) - 1)) << lo;
    g_w32(c + word * 4, (g_r32(c + word * 4) & ~m) | ((v << lo) & m));
}
enum : int { W_IN0_COUNT = 0, W_IN1_COUNT = 1, W_READ = 2, W_LOOP_START = 3, W_LOOP_END = 4, W_IN0 = 5, W_IN1 = 6,
             W_OUT = 7, W_WORK = 8, W_OUT_READ = 9 };
bool in_valid(uint32_t c, int b) { return field(c, 0, b ? 21 : 20, 1); }
uint32_t in_count(uint32_t c, int b) { return field(c, b ? W_IN1_COUNT : W_IN0_COUNT, 0, 12); }
uint32_t in_addr(uint32_t c, int b) { return g_r32(c + (b ? W_IN1 : W_IN0) * 4); }

// ------------------------------------------------------------------ FFmpeg --
#ifdef _WIN32
struct FF {
    bool ok = false;
    const AVCodec* (*find_decoder)(enum AVCodecID);
    AVCodecContext* (*alloc_context3)(const AVCodec*);
    int (*open2)(AVCodecContext*, const AVCodec*, AVDictionary**);
    void (*free_context)(AVCodecContext**);
    int (*send_packet)(AVCodecContext*, const AVPacket*);
    int (*receive_frame)(AVCodecContext*, AVFrame*);
    AVPacket* (*packet_alloc)();
    AVFrame* (*frame_alloc)();
    void (*frame_unref)(AVFrame*);
    void* (*mallocz)(size_t);
    void (*ch_default)(AVChannelLayout*, int);
    void (*log_set_level)(int);
    void (*log_set_callback)(void (*)(void*, int, const char*, va_list));
};
// (FFmpeg's own messages, errors and warnings, into the log: the first 40)
void ff_log(void*, int level, const char* fmt, va_list a) {
    static std::atomic<int> n{0};
    if (level > AV_LOG_WARNING || n++ >= 40) return;
    char line[300];
    vsnprintf(line, sizeof line, fmt, a);
    size_t k = strlen(line);
    while (k && (line[k - 1] == '\n' || line[k - 1] == '\r')) line[--k] = 0;
    log_info("audio: FFmpeg: %s", line);
}
FF& ff() {
    static FF f = [] {
        FF f{};
        HMODULE u = LoadLibraryA("avutil-59.dll"), c = u ? LoadLibraryA("avcodec-61.dll") : nullptr;
        if (!u || !c) {
            log_info("audio: no FFmpeg (avcodec-61.dll, avutil-59.dll) next to the program: XMA sound stays silent");
            return f;
        }
        bool all = true;
        auto get = [&](HMODULE m, const char* n) { FARPROC p = GetProcAddress(m, n); if (!p) { all = false; log_info("audio: FFmpeg lacks %s", n); } return p; };
        f.find_decoder = (decltype(f.find_decoder))get(c, "avcodec_find_decoder");
        f.alloc_context3 = (decltype(f.alloc_context3))get(c, "avcodec_alloc_context3");
        f.open2 = (decltype(f.open2))get(c, "avcodec_open2");
        f.free_context = (decltype(f.free_context))get(c, "avcodec_free_context");
        f.send_packet = (decltype(f.send_packet))get(c, "avcodec_send_packet");
        f.receive_frame = (decltype(f.receive_frame))get(c, "avcodec_receive_frame");
        f.packet_alloc = (decltype(f.packet_alloc))get(c, "av_packet_alloc");
        f.frame_alloc = (decltype(f.frame_alloc))get(u, "av_frame_alloc");
        f.frame_unref = (decltype(f.frame_unref))get(u, "av_frame_unref");
        f.mallocz = (decltype(f.mallocz))get(u, "av_mallocz");
        f.ch_default = (decltype(f.ch_default))get(u, "av_channel_layout_default");
        f.log_set_level = (decltype(f.log_set_level))get(u, "av_log_set_level");
        f.log_set_callback = (decltype(f.log_set_callback))get(u, "av_log_set_callback");
        f.ok = all;
        if (all) {
            f.log_set_level(AV_LOG_WARNING);
            f.log_set_callback(ff_log);
            log_info("audio: XMA decoding with FFmpeg");
        }
        return f;
    }();
    return f;
}

// a context's decoder: FFmpeg's XMA2 (one stream of 1 or 2 channels) and its PCM not yet written out
// FFmpeg's XMA2 decoder for one stream of 1 or 2 channels
struct Codec {
    AVCodecContext* av = nullptr;
    int channels = 0;
    ~Codec() { close(); }
    void close() { if (av) ff().free_context(&av); channels = 0; }
    bool open(int ch, int hz) {
        FF& f = ff();
        close();
        const AVCodec* codec = f.find_decoder(AV_CODEC_ID_XMA2);
        if (!codec || !(av = f.alloc_context3(codec))) return false;
        f.ch_default(&av->ch_layout, ch);
        av->sample_rate = hz;
        // XMA2WAVEFORMATEX's tail as FFmpeg reads it: 34 bytes, the stream count (little-endian) first,
        // then the channel mask (0: in order)
        av->extradata = (uint8_t*)f.mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE);
        av->extradata_size = 34;
        av->extradata[0] = 1;
        // (FFmpeg's own 64-sample start trim left undone: the hardware gives every sample, and the game
        // counts them)
        av->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
        if (f.open2(av, codec, nullptr) < 0) {
            log_info("audio: the XMA decoder didn't open (%d channels, %d Hz)", ch, hz);
            f.free_context(&av);
            return false;
        }
        channels = ch;
        return true;
    }
};

// a context's decoder, and its PCM not yet written out
struct Decoder {
    Codec codec;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
    int out_channels = 0, rate = 0;            // (the context's: what its output ring holds)
    std::deque<int16_t> pcm;                   // (interleaved, host order)
    uint8_t buf[PACKET + AV_INPUT_BUFFER_PADDING_SIZE] = {};
    uint64_t packets = 0, errors = 0, frames = 0, samples = 0, blocks = 0, loops = 0;
    int last_error = 0;
    uint32_t first_header = 0;
    bool open(int ch, int hz) {
        if (!ff().ok) return false;
        if (codec.av && ch == out_channels && hz == rate) return true;
        out_channels = ch;
        rate = hz;
        pcm.clear();
        if (!pkt) pkt = ff().packet_alloc();
        if (!frame) frame = ff().frame_alloc();
        if (!pkt || !frame || !codec.open(ch, hz)) return false;
        // FFmpeg keeps a stream's first frame back (it only primes the overlap); the hardware puts it out,
        // and the game paces its input on the samples each packet yields - so a frame of silence stands in
        pcm.assign(512 * (size_t)ch, 0);
        return true;
    }
    void reset() {
        codec.close();
        out_channels = rate = 0;
        pcm.clear();
    }
    // a packet through the codec: the frames it gave (their samples to pcm) and whether it was refused
    int run(Codec& k, const uint8_t* packet, int* refused) {
        FF& f = ff();
        memcpy(buf, packet, PACKET);
        pkt->data = buf;
        pkt->size = PACKET;
        if (const int e = f.send_packet(k.av, pkt); e < 0) { if (refused) *refused = e; }
        int n_frames = 0;
        while (f.receive_frame(k.av, frame) == 0) {
            n_frames++;
            const int n = frame->nb_samples, have = frame->ch_layout.nb_channels;
            const float* L = (const float*)frame->extended_data[0];
            const float* R = have > 1 ? (const float*)frame->extended_data[1] : L;
            auto s16 = [](float v) { return (int16_t)std::lround(std::max(-1.0f, std::min(1.0f, v)) * 32767.0f); };
            for (int i = 0; i < n; i++) {
                if (out_channels == 2) { pcm.push_back(s16(L[i])); pcm.push_back(s16(R[i])); }
                else pcm.push_back(s16(have > 1 ? (L[i] + R[i]) * 0.5f : L[i]));
            }
            samples += (uint64_t)n;
            f.frame_unref(frame);
        }
        return n_frames;
    }
    // one 2 KB packet in; its samples (if a frame completed) out to pcm
    void feed(const uint8_t* packet) {
        if (!packets++) first_header = (uint32_t)packet[0] << 24 | packet[1] << 16 | packet[2] << 8 | packet[3];
        int refused = 0;
        frames += run(codec, packet, &refused);
        if (refused) { errors++; last_error = refused; }
    }
};
std::map<uint32_t, std::unique_ptr<Decoder>> g_decoders;     // (under g_lock)
#endif

// one step of a context: input decoded into its output ring's free blocks (or silence, without FFmpeg)
void step(uint32_t c) {
    if (!field(c, 1, 31, 1)) return;                         // (no output buffer)
    const uint32_t blocks = field(c, 0, 22, 5), out = g_r32(c + W_OUT * 4);
    if (!blocks || !phys_ok(out, blocks * BLOCK)) return;
    uint32_t w = field(c, 0, 27, 5) % blocks;
    const uint32_t r = field(c, W_OUT_READ, 0, 5) % blocks;
    auto free_blocks = [&] { return (r + blocks - w - 1) % blocks; };
    if (!free_blocks()) return;
    int cur = (int)field(c, W_LOOP_END, 31, 1);
#ifdef _WIN32
    if (ff().ok) {
        const int ch = field(c, 1, 29, 1) ? 2 : 1;
        static const int rates[4] = {24000, 32000, 44100, 48000};
        auto& d = g_decoders[c];
        if (!d) d = std::make_unique<Decoder>();
        if (!d->open(ch, rates[field(c, 1, 27, 2)])) return;
        const size_t per_block = BLOCK / 2;                  // (16-bit samples a block)
        int budget = 16;                                     // (packets a step at most)
        while (free_blocks()) {
            // enough PCM for a block: out it goes
            if (d->pcm.size() >= per_block) {
                uint8_t* o = g_base + gva(out) + w * BLOCK;
                for (size_t i = 0; i < per_block; i++) {
                    const uint16_t s = (uint16_t)d->pcm.front();
                    d->pcm.pop_front();
                    o[i * 2] = (uint8_t)(s >> 8);
                    o[i * 2 + 1] = (uint8_t)s;
                }
                w = (w + 1) % blocks;
                d->blocks++;
                continue;
            }
            // else the next packet of the current input buffer (switching buffers as one runs out)
            if (!budget--) break;
            if (!in_valid(c, cur)) {
                if (in_valid(c, cur ^ 1)) { cur ^= 1; set_field(c, W_READ, 0, 26, 32); }
                else break;                                  // (nothing to decode: waits for input)
            }
            const uint32_t count = in_count(c, cur), base = in_addr(c, cur);
            const uint32_t packet = field(c, W_READ, 0, 26) / (PACKET * 8);
            if (!count || !phys_ok(base, count * PACKET) || packet >= count) {
                set_field(c, 0, cur ? 21 : 20, 1, 0);        // (used up - or nothing usable: done with it)
                cur ^= 1;
                set_field(c, W_READ, 0, 26, 32);
                continue;
            }
            d->feed(g_base + gva(base) + packet * PACKET);
            // the hardware's loop: past the loop's end (in bits, within this buffer), back to its start, the
            // loop count's times (255: for ever) - here at packet granularity, the decoder started afresh
            const uint32_t loops = field(c, 0, 12, 8), loop_end = field(c, W_LOOP_END, 0, 26),
                           loop_start = field(c, W_LOOP_START, 0, 26);
            if (loops && loop_end > loop_start && loop_end <= count * PACKET * 8 && (packet + 1) * PACKET * 8 >= loop_end) {
                if (loops != 255) set_field(c, 0, 12, 8, loops - 1);
                set_field(c, W_READ, 0, 26, (loop_start / (PACKET * 8)) * PACKET * 8 + 32);
                d->loops++;
                std::deque<int16_t> held;
                held.swap(d->pcm);
                const int ch2 = d->out_channels, hz = d->rate;
                d->reset();
                d->open(ch2, hz);
                d->pcm.swap(held);
                continue;
            }
            if (packet + 1 >= count) {                       // (that buffer's last packet: the other's turn)
                set_field(c, 0, cur ? 21 : 20, 1, 0);
                cur ^= 1;
                set_field(c, W_READ, 0, 26, 32);
            } else {
                set_field(c, W_READ, 0, 26, (packet + 1) * PACKET * 8 + 32);
            }
        }
        set_field(c, W_LOOP_END, 31, 1, (uint32_t)cur);
        set_field(c, 0, 27, 5, w);
        return;
    }
#endif
    // (no decoder: the input is used up and the output's free blocks fill with silence)
    const bool in0 = in_valid(c, 0), in1 = in_valid(c, 1);
    if (!in0 && !in1) return;
    int made = 0;
    while (free_blocks() && made < 4) {
        memset(g_base + gva(out) + w * BLOCK, 0, BLOCK);
        w = (w + 1) % blocks;
        made++;
    }
    set_field(c, 0, 27, 5, w);
    if (made) set_field(c, 0, in0 ? 20 : 21, 1, 0);
    (void)cur;
}

void decoder() {
    auto last = std::chrono::steady_clock::now();
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(g_lock);
            for (uint32_t c : g_enabled) step(c);
#ifdef _WIN32
            // (every 10 s: what each voice decoded - for finding the silent ones)
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(10)) {
                last = std::chrono::steady_clock::now();
                int shown = 0, active = 0;
                for (auto& [c, d] : g_decoders) {
                    if (!d || !d->packets) continue;
                    active++;
                    if (shown++ < 12)
                        log_info("audio: voice %08x%s: %d ch %d Hz, %llu packets (first header %08x), %llu errors (last %d), %llu frames, "
                                 "%llu samples, %llu blocks out, %llu loops; loop count %u, in0 %u/%u in1 %u/%u, out %u/%u of %u",
                                 c, g_enabled.count(c) ? "" : " (off)", d->codec.channels, d->rate, (unsigned long long)d->packets,
                                 d->first_header, (unsigned long long)d->errors, d->last_error, (unsigned long long)d->frames,
                                 (unsigned long long)d->samples, (unsigned long long)d->blocks, (unsigned long long)d->loops,
                                 field(c, 0, 12, 8), in_valid(c, 0), in_count(c, 0), in_valid(c, 1), in_count(c, 1),
                                 field(c, 0, 27, 5), field(c, W_OUT_READ, 0, 5), field(c, 0, 22, 5));
                }
                log_info("audio: %d XMA voice(s) decoding, %zu enabled, %zu made; %llu frames to the speakers",
                         active, g_enabled.size(), g_contexts.size(), (unsigned long long)g_submitted.load());
            }
#endif
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

// -------------------------------------------------------------- output --
#ifdef _WIN32
struct Out {
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    UINT32 frames = 0;                        // (the device buffer's size, in sample frames)
    bool ok = false;
    bool open() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)))
            return false;
        const bool got = SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev));
        en->Release();
        if (!got) return false;
        const HRESULT a = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
        dev->Release();
        if (FAILED(a)) return false;
        // 48 kHz stereo float, converted by Windows to the device's own format if it differs
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = 48000;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = 48000 * 8;
        const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 60 * 10000, 0, &wf, nullptr))) return false;
        if (FAILED(client->GetBufferSize(&frames)) || FAILED(client->GetService(__uuidof(IAudioRenderClient), (void**)&render)))
            return false;
        if (FAILED(client->Start())) return false;
        ok = true;
        log_info("audio: output open (48 kHz stereo, a %u-frame device buffer)", frames);
        return true;
    }
    UINT32 queued() {
        UINT32 p = 0;
        if (client) client->GetCurrentPadding(&p);
        return p;
    }
    // one game frame: 6 planar channels of 256 big-endian floats, mixed down to stereo
    void write(const uint8_t* src) {
        BYTE* dst = nullptr;
        if (FAILED(render->GetBuffer(256, &dst))) return;
        auto at = [&](int ch, int i) {
            uint32_t b;
            memcpy(&b, src + (ch * 256 + i) * 4, 4);
            b = __builtin_bswap32(b);
            float f;
            memcpy(&f, &b, 4);
            return std::isfinite(f) ? f : 0.0f;
        };
        float* o = (float*)dst;
        constexpr float k = 0.7071f;
        for (int i = 0; i < 256; i++) {
            const float c = at(2, i) * k, lfe = at(3, i) * 0.5f;
            const float l = at(0, i) + c + at(4, i) * k + lfe, r = at(1, i) + c + at(5, i) * k + lfe;
            o[i * 2] = std::max(-1.0f, std::min(1.0f, l * 0.7f));
            o[i * 2 + 1] = std::max(-1.0f, std::min(1.0f, r * 0.7f));
        }
        render->ReleaseBuffer(256, 0);
    }
};
Out g_out;
std::mutex g_out_lock;
#endif

// the render driver: the game's callback every 256 samples (48 kHz) - kept to the device's clock when
// there is a device: asked for a frame whenever it has room for one with ~20 ms queued
void render_thread() {
    PPCContext& ctx = *thread_attach_host("audio", 3);
#ifdef _WIN32
    const bool dev = g_out.open();
    if (!dev) log_info("audio: no output device - sound off, the game's audio still runs");
#else
    const bool dev = false;
#endif
    auto next = std::chrono::steady_clock::now();
    for (;;) {
#ifdef _WIN32
        if (dev) {
            const UINT32 target = std::min<UINT32>(g_out.frames, 960);    // (20 ms)
            if (g_out.queued() + 256 > target) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
        } else
#endif
        {
            next += std::chrono::microseconds(5333);
            std::this_thread::sleep_until(next);
        }
        if (const uint32_t cb = g_callback) {
            ctx.r3.u64 = g_callback_arg;
            (PPC_LOOKUP_FUNC(g_base, cb))(ctx, g_base);
        }
    }
}

void start() {
    if (g_started.exchange(true)) return;
    std::thread(decoder).detach();
    const uint32_t stack = host_stack_alloc(HOST_THREAD_STACK);
    std::thread([stack] { host_run_on_stack(g_base + stack, HOST_THREAD_STACK, [](void*) { render_thread(); }, nullptr); })
        .detach();
}
}  // namespace

// ----------------------------------------------------------- render driver --
// XAudioRegisterRenderDriverClient(*{Callback, CallbackArg}, *Driver)
KERNEL_FUNC(XAudioRegisterRenderDriverClient) {
    g_callback_arg = g_r32(ctx.r3.u32 + 4);
    g_callback = g_r32(ctx.r3.u32);
    g_w32(ctx.r4.u32, 0x41550000);
    log_info("audio: render driver client %08x (%08x)", g_callback.load(), g_callback_arg.load());
    start();
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XAudioUnregisterRenderDriverClient) {
    g_callback = 0;
    ctx.r3.u64 = 0;
}
// XAudioSubmitRenderDriverFrame(Driver, *Samples): 6 channels x 256 floats, out to the device
KERNEL_FUNC(XAudioSubmitRenderDriverFrame) {
    g_submitted++;
#ifdef _WIN32
    if (g_out.ok && ctx.r4.u32) g_out.write(g_base + ctx.r4.u32);
#endif
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XAudioGetVoiceCategoryVolumeChangeMask) {   // (Driver, *Mask)
    g_w32(ctx.r4.u32, 0);
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XAudioGetVoiceCategoryVolume) {             // (Category, *Volume): full
    const float one = 1.0f;
    uint32_t bits;
    memcpy(&bits, &one, 4);
    g_w32(ctx.r4.u32, bits);
    ctx.r3.u64 = 0;
}

// ------------------------------------------------------------ XMA contexts --
// The contexts sit in one array, as the hardware's do: the game's XAudio library finds a context's index
// from it - (physical address - the array's, read from the XMA unit's register 0x7FEA1800) / 64 - and
// starts and stops its voices by writing that index's bit to the unit's registers itself (see the
// XAudio voice-group overrides below), not through XMAEnableContext.
static constexpr uint32_t XMA_REGS = 0x7FEA0000, CONTEXTS = 320;
static uint32_t g_array = 0;
static bool g_used[CONTEXTS] = {};
KERNEL_FUNC(XMACreateContext) {                         // (*Context)
    uint32_t c = 0;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        if (!g_array) {
            g_array = guest_alloc(CONTEXTS * CONTEXT_SIZE, 0x1000, true);
            // (the register read byte-reversed, lwbrx: so stored little-endian)
            if (g_array) g_w32(XMA_REGS + 0x1800, __builtin_bswap32(g_array & 0x1FFFFFFFu));
        }
        for (uint32_t i = 0; g_array && i < CONTEXTS; i++)
            if (!g_used[i]) {
                g_used[i] = true;
                c = g_array + i * CONTEXT_SIZE;
                memset(g_base + c, 0, CONTEXT_SIZE);
                g_contexts.insert(c);
                break;
            }
    }
    g_w32(ctx.r3.u32, c);
    start();
    ctx.r3.u64 = c ? 0 : 0xC0000017;
}
KERNEL_FUNC(XMAReleaseContext) {
    const uint32_t c = ctx.r3.u32;
    std::lock_guard<std::mutex> lk(g_lock);
    g_enabled.erase(c);
    g_contexts.erase(c);
#ifdef _WIN32
    g_decoders.erase(c);
#endif
    if (g_array && c >= g_array && c < g_array + CONTEXTS * CONTEXT_SIZE) g_used[(c - g_array) / CONTEXT_SIZE] = false;
    ctx.r3.u64 = 0;
}
// XMAInitializeContext(*Context, *XMA_CONTEXT_INIT): InputBuffer0, its packets, InputBuffer1, its packets,
// InputBufferReadOffset, OutputBuffer, its blocks, WorkBuffer, SubframeDecodeCount, Channels (less one:
// the game stores its sound's count minus 1), SampleRate,
// LoopData (start, end, count, subframe end, subframe skip)
KERNEL_FUNC(XMAInitializeContext) {
    const uint32_t c = ctx.r3.u32, in = ctx.r4.u32;
    std::lock_guard<std::mutex> lk(g_lock);
    memset(g_base + c, 0, CONTEXT_SIZE);
    set_field(c, 0, 0, 12, g_r32(in + 4));
    set_field(c, 0, 12, 8, g_base[in + 52]);
    set_field(c, 0, 22, 5, g_r32(in + 24));
    set_field(c, 1, 0, 12, g_r32(in + 12));
    set_field(c, 1, 14, 3, g_base[in + 53]);
    set_field(c, 1, 17, 3, g_base[in + 54]);
    set_field(c, 1, 20, 4, g_r32(in + 32));
    set_field(c, 1, 27, 2, g_r32(in + 40));
    set_field(c, 1, 29, 1, g_r32(in + 36) ? 1 : 0);          // (channels less one: 0 mono, 1 stereo)
    set_field(c, W_READ, 0, 26, g_r32(in + 16));
    set_field(c, W_LOOP_START, 0, 26, g_r32(in + 44));
    set_field(c, W_LOOP_END, 0, 26, g_r32(in + 48));
    g_w32(c + W_IN0 * 4, g_r32(in + 0));
    g_w32(c + W_IN1 * 4, g_r32(in + 8));
    g_w32(c + W_OUT * 4, g_r32(in + 20));
    g_w32(c + W_WORK * 4, g_r32(in + 28));
#ifdef _WIN32
    if (auto it = g_decoders.find(c); it != g_decoders.end()) it->second->reset();   // (a new sound)
#endif
    static int told = 0;
    if (told++ < 3)
        log_info("audio: XMA context %08x: %u channel(s), rate %u, input %08x (%u packets), output %08x (%u blocks), read offset %u",
                 c, g_r32(in + 36) + 1, g_r32(in + 40), g_r32(in + 0), g_r32(in + 4), g_r32(in + 20), g_r32(in + 24), g_r32(in + 16));
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XMAEnableContext) {
    std::lock_guard<std::mutex> lk(g_lock);
    g_enabled.insert(ctx.r3.u32);
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XMADisableContext) {                       // (*Context, Wait)
    std::lock_guard<std::mutex> lk(g_lock);
    g_enabled.erase(ctx.r3.u32);
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XMAIsInputBuffer0Valid) { std::lock_guard<std::mutex> lk(g_lock); ctx.r3.u64 = field(ctx.r3.u32, 0, 20, 1); }
KERNEL_FUNC(XMAIsInputBuffer1Valid) { std::lock_guard<std::mutex> lk(g_lock); ctx.r3.u64 = field(ctx.r3.u32, 0, 21, 1); }
KERNEL_FUNC(XMAIsOutputBufferValid) { std::lock_guard<std::mutex> lk(g_lock); ctx.r3.u64 = field(ctx.r3.u32, 1, 31, 1); }
// (the game set the buffer's address and packet count itself, in the context: the first few are logged,
// for checking the layout against what it wrote)
static void log_input(uint32_t c, int b) {
    static int told = 0;
    if (told++ >= 4) return;
    char line[200];
    int at = snprintf(line, sizeof line, "audio: XMA context %08x input %d ready:", c, b);
    for (int i = 0; i < 10 && at < 180; i++) at += snprintf(line + at, sizeof line - at, " %08x", g_r32(c + i * 4));
    log_info("%s", line);
}
KERNEL_FUNC(XMASetInputBuffer0Valid) { std::lock_guard<std::mutex> lk(g_lock); log_input(ctx.r3.u32, 0); set_field(ctx.r3.u32, 0, 20, 1, 1); ctx.r3.u64 = 0; }
KERNEL_FUNC(XMASetInputBuffer1Valid) { std::lock_guard<std::mutex> lk(g_lock); log_input(ctx.r3.u32, 1); set_field(ctx.r3.u32, 0, 21, 1, 1); ctx.r3.u64 = 0; }
KERNEL_FUNC(XMASetOutputBufferValid) { std::lock_guard<std::mutex> lk(g_lock); set_field(ctx.r3.u32, 1, 31, 1, 1); ctx.r3.u64 = 0; }
KERNEL_FUNC(XMAGetOutputBufferReadOffset) { std::lock_guard<std::mutex> lk(g_lock); ctx.r3.u64 = field(ctx.r3.u32, W_OUT_READ, 0, 5); }
KERNEL_FUNC(XMASetOutputBufferReadOffset) {
    std::lock_guard<std::mutex> lk(g_lock);
    set_field(ctx.r3.u32, W_OUT_READ, 0, 5, ctx.r4.u32);
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XMAGetOutputBufferWriteOffset) { std::lock_guard<std::mutex> lk(g_lock); ctx.r3.u64 = field(ctx.r3.u32, 0, 27, 5); }

// ------------------------------------------------- XAudio's voice groups --
// The game's XAudio library keeps its XMA voices in groups: +0 the count, +8 the voices (96 bytes each:
// a 48-byte copy of the context, then at +64 the context's address, at +80 its index). Each audio frame it
// stops a group (sub_83104A98: the index bits to the XMA unit's lock register), copies the contexts out,
// edits them (new input), copies them back and starts the group again (sub_83104D60: the bits to the kick
// register). Those registers are only memory here, so both functions also stop and start the decoder's
// contexts directly. (Each is checked against the code title update 1 has.)
extern "C" PPC_FUNC(__imp__sub_83104A98);
extern "C" PPC_FUNC(__imp__sub_83104D60);
namespace {
bool groups_expected() {
    static const bool ok = [] {
        // (mr r8,r3; lwz r11,4(r8) ... / mr r8,r3; lwz r5,0(r8))
        const bool b = g_r32(0x83104A98) == 0x7C681B78 && g_r32(0x83104A9C) == 0x81680004 &&
                       g_r32(0x83104D60) == 0x7C681B78 && g_r32(0x83104D64) == 0x80A80000;
        if (!b) log_info("audio: XAudio's voice groups aren't the expected code - its voices stay silent");
        return b;
    }();
    return ok;
}
void group_set(uint32_t group, bool on) {
    const uint32_t n = g_r32(group), voices = g_r32(group + 8);
    if (n > CONTEXTS || !voices) return;
    std::lock_guard<std::mutex> lk(g_lock);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t c = g_r32(voices + i * 96 + 64);
        if (!g_contexts.count(c)) continue;
        if (on) g_enabled.insert(c);
        else g_enabled.erase(c);
    }
    static std::atomic<int> told{0};
    if (on && told++ < 3) log_info("audio: XAudio started a group of %u voice(s)", n);
}
}  // namespace
PPC_FUNC(sub_83104A98) {                                // (group): stop
    const uint32_t group = ctx.r3.u32;
    if (groups_expected() && group) group_set(group, false);
    __imp__sub_83104A98(ctx, base);
}
PPC_FUNC(sub_83104D60) {                                // (group): contexts back, start
    const uint32_t group = ctx.r3.u32;
    __imp__sub_83104D60(ctx, base);
    if (groups_expected() && group) group_set(group, true);
}
