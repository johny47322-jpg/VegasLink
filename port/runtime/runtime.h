// runtime.h - the VegasLink host runtime's shared declarations.
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

struct PPCContext;

extern uint8_t* g_base;                 // the guest's 4 GB address space
extern std::filesystem::path g_game_dir;

// host.cpp: the operating system side
void* host_reserve(uint64_t size);
std::filesystem::path host_exe_dir();
// where VegasLink keeps its own files (logs, settings, saves): beside the exe when the game's files are
// there too (a developer's folder, as before), otherwise %LOCALAPPDATA%\VegasLink - an installed copy's
// folder holds only VegasLink.exe, its FFmpeg DLLs and game\.
std::filesystem::path host_data_dir();
// VegasLink's setup and updater window (launcher.cpp): true to start the game, false to quit
bool launcher_run(int argc, char** argv);
// a problem that stops VegasLink: logged, and shown in a message box (there's no console)
[[noreturn]] void host_fatal(const char* fmt, ...);
void install_crash_handler();
void host_run_on_stack(uint8_t* lo, size_t size, void (*fn)(void*), void* arg);
uint32_t host_stack_alloc(uint32_t size);     // a host stack in the guest space, with a guard below it
void host_stack_release(uint32_t a, uint32_t size);   // (an ended thread's host stack, for the next thread)
constexpr uint32_t HOST_THREAD_STACK = 0x1000000;   // (16 MB: the recompiled code's frames are large)
void log_info(const char* fmt, ...);
bool net_enabled();                    // (net.cpp: the network is on - System Link)
void net_own_xnaddr(uint32_t p);       // (net.cpp: this PC's XNADDR, 36 bytes at p)
// interrupts: a guest thread that turns them off (mtmsrd without EE) holds
// this until it turns them on again; an interrupt runs holding it
const char* const* last_import_slot();
// every guest thread: its last call site, stack pointer and system call (a stall report)
void threads_report();
void interrupts_lock();
void interrupts_unlock();
void log_import(const char* name, PPCContext& ctx);    // a system call nobody implements yet

// guest memory (big-endian)
inline uint32_t g_r32(uint32_t a) { return __builtin_bswap32(*(uint32_t*)(g_base + a)); }
inline void g_w32(uint32_t a, uint32_t v) { *(uint32_t*)(g_base + a) = __builtin_bswap32(v); }
inline uint16_t g_r16(uint32_t a) { return __builtin_bswap16(*(uint16_t*)(g_base + a)); }
inline void g_w16(uint32_t a, uint16_t v) { *(uint16_t*)(g_base + a) = __builtin_bswap16(v); }
inline uint64_t g_r64(uint32_t a) { return __builtin_bswap64(*(uint64_t*)(g_base + a)); }
inline void g_w64(uint32_t a, uint64_t v) { *(uint64_t*)(g_base + a) = __builtin_bswap64(v); }

// memory.cpp: guest allocations (the kernel's virtual and physical heaps)
uint32_t guest_alloc(uint32_t size, uint32_t align = 16, bool physical = false);
void guest_free(uint32_t addr);
uint32_t guest_alloc_size(uint32_t addr);
bool guest_block_containing(uint32_t addr, uint32_t& start, uint32_t& size);   // the block an address is in

// kernel.cpp, objects.cpp, files.cpp
void kernel_init();
struct Image;
struct TlsInfo { uint32_t slots, raw_address, data_size, raw_size; };
TlsInfo executable_tls();
uint32_t executable_stack_size();          // variables.cpp: a thread's stack when the game asks for none (0: not given)                  // variables.cpp: the executable's TLS template (XEX_HEADER_TLS_INFO)
void patch_variable_imports(const uint8_t* xex, size_t size, const Image& img);   // variables.cpp: the import table
PPCContext* thread_create_main_context();    // (the calling thread's guest side)
PPCContext* thread_attach_host(const char* name, uint8_t cpu);   // a runtime thread that runs guest code
bool file_close(uint32_t handle);           // NtClose of a file handle
void files_mount(const std::string& device, const std::filesystem::path& dir);   // "device:\..." is Dir
void files_unmount(const std::string& device);
uint64_t player_xuid();                     // the signed-in player's XUID (xam.cpp)
std::filesystem::path files_user_root();    // where everything the game writes goes

// a call to a code address no recompiled function starts at
void missing_function(PPCContext& ctx, uint8_t* base);
