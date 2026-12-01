// variables.cpp - the kernel's exported variables, and the executable's
// header the game reads through them.
//
// Besides functions, the game imports variables from xboxkrnl.exe: the
// module handle of its own executable (from which it reads its XEX header:
// RtlImageXexHeaderField), the hardware description, the clock the kernel
// keeps in memory, the kernel's version, the GPU's globals. The loader puts
// each one's address in the import's slot; here they are blocks of guest
// memory set up as the 360's kernel sets them up.
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "ppc_recomp_shared.h"
#include "image.h"                 // XenonUtils: the loaded image (its import thunks)
#include "xex.h"                   // XenonUtils: the XEX header's structures
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

extern std::unordered_map<size_t, const char*> XboxKernelExports;
extern std::unordered_map<size_t, const char*> XamExports;

namespace {
// the system's exported variables (xboxkrnl.exe and xam.xex); every other
// export is a function
const char* const VARIABLES[] = {
    "g_XuiAutomation", "XamSwapDiscPatchAddress", "ExConsoleGameRegion", "ExEventObjectType", "ExMutantObjectType",
    "ExSemaphoreObjectType", "ExThreadObjectType", "ExTimerObjectType", "IoCompletionObjectType", "IoDeviceObjectType",
    "IoFileObjectType", "KeDebugMonitorData", "KeTimeStampBundle", "KiBugCheckData", "Nls844UnicodeCaseTable",
    "ObDirectoryObjectType", "ObSymbolicLinkObjectType", "XboxHardwareInfo", "XboxKrnlBaseVersion", "XboxKrnlVersion",
    "XexExecutableModuleHandle", "ExLoadedCommandLine", "ExLoadedImageName", "VdGlobalDevice", "VdGlobalXamDevice",
    "VdGpuClockInMHz", "VdHSIOCalibrationLock", "HalFsbInterruptCount", "KeCertMonitorData", "VdHSIOTrainCount",
    "VdHSIOTrainingStatus", "RgcBindInfo", "HalFsbResetCount", "UsbdBootEnumerationDoneEvent", "StfsDeviceErrorEvent",
    "UsbdDriverLoadRequiredEvent", "XboxKrnlVersion4Digit"};

uint32_t g_header;                 // the XEX header, copied into guest memory
uint32_t g_time_bundle;

uint32_t block(uint32_t size) { return guest_alloc(size, 16); }

// KeTimeStampBundle: InterruptTime, SystemTime (100 ns), TickCount (ms), kept current
void keep_time(uint32_t b) {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    for (;;) {
        const uint64_t up = (uint64_t)duration_cast<nanoseconds>(steady_clock::now() - start).count() / 100;
        const uint64_t sys = (uint64_t)duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() / 100 +
                             116444736000000000ull;
        g_w64(b, up);
        g_w64(b + 8, sys);
        g_w32(b + 16, (uint32_t)(up / 10000));
        std::this_thread::sleep_for(milliseconds(1));
    }
}

uint32_t variable(const std::string& name, uint32_t xex_size) {
    if (name == "XexExecutableModuleHandle") {
        // a pointer to the module's loader entry; the game reads XexHeaderBase (+0x58)
        const uint32_t entry = block(0x100), handle = block(4);
        g_w32(entry + 0x58, g_header);
        g_w32(handle, entry);
        return handle;
    }
    if (name == "XboxHardwareInfo") {             // Flags, NumberOfProcessors, PCIBridgeRevisionID, ...
        const uint32_t b = block(16);
        g_w32(b, 0x00000020);
        g_base[b + 4] = 6;
        return b;
    }
    if (name == "KeTimeStampBundle") {
        g_time_bundle = block(24);
        std::thread(keep_time, g_time_bundle).detach();
        return g_time_bundle;
    }
    if (name == "XboxKrnlVersion") {              // Major, Minor, Build, Qfe
        const uint32_t b = block(8);
        g_w16(b, 2);
        g_w16(b + 2, 0);
        g_w16(b + 4, 1888);
        g_w16(b + 6, 0);
        return b;
    }
    if (name == "VdGpuClockInMHz") {
        const uint32_t b = block(4);
        g_w32(b, 500);
        return b;
    }
    if (name == "ExConsoleGameRegion") {
        const uint32_t b = block(4);
        g_w32(b, 0xFFFFFFFF);
        return b;
    }
    if (name == "ExLoadedImageName") {
        const uint32_t b = block(256);
        strcpy((char*)g_base + b, "\\Device\\Cdrom0\\default.xex");
        return b;
    }
    if (name == "ExLoadedCommandLine") {
        const uint32_t b = block(256);
        strcpy((char*)g_base + b, "\"default.xex\"");
        return b;
    }
    (void)xex_size;
    // the rest (object types, the debug monitor's data, the GPU's device
    // globals, locks): zeroed blocks, which is how they start
    return block(0x100);
}
}  // namespace

// Called by main.cpp once the image is in guest memory: fills every import
// table slot. A slot of a variable gets the variable's address; a slot of a
// function (they have one too, besides the thunk the code calls) gets the
// thunk's address. Xex: the executable file as read (its header comes first);
// Img: the loaded image, whose symbols name the thunks.
void patch_variable_imports(const uint8_t* xex, size_t xex_size, const Image& img) {
    std::unordered_map<std::string, uint32_t> thunks;      // function name -> its thunk
    std::unordered_set<uint32_t> thunk_at;
    for (const Symbol& s : img.symbols)
        if (s.type == Symbol_Function) {
            thunks[s.name] = (uint32_t)s.address;
            thunk_at.insert((uint32_t)s.address);
        }
    const std::unordered_set<std::string> variables(std::begin(VARIABLES), std::end(VARIABLES));
    const auto* hdr = (const Xex2Header*)xex;
    const uint32_t header_size = hdr->headerSize;   // (the headers, before the image data)
    g_header = block(header_size);
    memcpy(g_base + g_header, xex, header_size);

    const auto* imports = (const Xex2ImportHeader*)getOptHeaderPtr(xex, XEX_HEADER_IMPORT_LIBRARIES);
    if (!imports) return;
    std::vector<std::string> libs;
    const char* strings = (const char*)(imports + 1);
    for (size_t i = 0, off = 0; i < imports->numImports; i++) {
        libs.emplace_back(strings + off);
        off += ((libs.back().size() + 1) + 3) & ~size_t(3);
    }
    auto* library = (const Xex2ImportLibrary*)((const char*)imports + sizeof(Xex2ImportHeader) + imports->sizeOfStringTable);
    int n = 0;
    for (size_t i = 0; i < libs.size(); i++) {
        const auto* desc = (const Xex2ImportDescriptor*)(library + 1);
        const auto& names = libs[i] == "xboxkrnl.exe" ? XboxKernelExports : XamExports;
        for (size_t k = 0; k < library->numberOfImports; k++) {
            const uint32_t slot = desc[k].firstThunk;
            if (thunk_at.count(slot)) continue;       // (a function's thunk: the image loader made it code)
            uint32_t rec;
            memcpy(&rec, g_base + slot, 4);           // (the image loader left the record in host order)
            const uint32_t type = rec >> 24, ordinal = rec & 0xFFFF;
            if (type != 0) continue;                  // (a function: its thunk is code)
            auto it = names.find(ordinal);
            const std::string full = it != names.end() ? it->second : libs[i] + "#" + std::to_string(ordinal);
            auto th = thunks.find(full);
            if (th != thunks.end()) { g_w32(slot, th->second); continue; }   // (a function's table slot)
            const std::string name = full.rfind("__imp__", 0) == 0 ? full.substr(7) : full;
            if (!variables.count(name)) continue;     // (a function the game never calls: no thunk)
            g_w32(slot, variable(name, (uint32_t)xex_size));
            log_info("variable import %s at %08x", name.c_str(), slot);
            n++;
        }
        library = (const Xex2ImportLibrary*)((const char*)(library + 1) + library->numberOfImports * sizeof(Xex2ImportDescriptor));
    }
    log_info("%d variable imports set up; the XEX header at %08x", n, g_header);
}

// XEX_HEADER_DEFAULT_STACK_SIZE (the value is in the key's entry)
uint32_t executable_stack_size() {
    if (!g_header) return 0;
    const uint32_t count = g_r32(g_header + 0x14);
    for (uint32_t k = 0; k < count; k++)
        if (g_r32(g_header + 0x18 + k * 8) == 0x00020200) return g_r32(g_header + 0x18 + k * 8 + 4);
    return 0;
}

// XEX_HEADER_TLS_INFO: SlotCount, RawDataAddress, DataSize, RawDataSize
TlsInfo executable_tls() {
    static const TlsInfo info = [] {
        TlsInfo i{};
        if (!g_header) return i;
        const uint32_t count = g_r32(g_header + 0x14);
        for (uint32_t k = 0; k < count; k++) {
            const uint32_t e = g_header + 0x18 + k * 8;
            if (g_r32(e) == 0x00020104) {
                const uint32_t d = g_header + g_r32(e + 4);
                i = {g_r32(d), g_r32(d + 4), g_r32(d + 8), g_r32(d + 12)};
                log_info("TLS: %u slots, %u bytes of thread-local data (template at %08x, %u bytes)", i.slots,
                         i.data_size, i.raw_address, i.raw_size);
            }
        }
        return i;
    }();
    return info;
}

// RtlImageXexHeaderField(*XexHeader, Key): the field's value for keys whose
// low byte is 0, else the address of its data (inline for one dword)
KERNEL_FUNC(RtlImageXexHeaderField) {
    const uint32_t h = ctx.r3.u32, key = ctx.r4.u32, count = g_r32(h + 0x14);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t e = h + 0x18 + i * 8;
        if (g_r32(e) != key) continue;
        const uint32_t v = g_r32(e + 4);
        ctx.r3.u64 = (key & 0xFF) == 0 ? v : (key & 0xFF) == 1 ? e + 4 : h + v;
        return;
    }
    ctx.r3.u64 = 0;
}

// RtlNtStatusToDosError: the common ones
KERNEL_FUNC(RtlNtStatusToDosError) {
    static const std::unordered_map<uint32_t, uint32_t> map = {
        {0x00000000, 0},    {0x00000103, 997},  {0x80000005, 234},  {0x80000006, 18},   {0xC0000001, 31},
        {0xC0000002, 1},    {0xC0000008, 6},    {0xC000000D, 87},   {0xC000000F, 2},    {0xC0000011, 38},
        {0xC0000017, 8},    {0xC0000022, 5},    {0xC0000023, 122},  {0xC0000024, 6},    {0xC0000034, 2},
        {0xC0000035, 183},  {0xC000003A, 3},    {0xC0000043, 32},   {0xC0000046, 288},  {0xC0000047, 298},
        {0xC00000BA, 5},    {0xC0000102, 1392}, {0xC0000120, 995},  {0xC000009A, 1450}, {0xC0000225, 1168},
    };
    const uint32_t s = ctx.r3.u32;
    auto it = map.find(s);
    ctx.r3.u64 = it != map.end() ? it->second : (s & 0xFFFF0000) == 0x80070000 ? (s & 0xFFFF) : 317;   // (ERROR_MR_MID_NOT_FOUND)
}
