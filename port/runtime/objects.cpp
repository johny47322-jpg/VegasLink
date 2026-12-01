#include <algorithm>
#ifdef _WIN32
// (the few Win32 calls the profile needs, declared here: windows.h clashes with the guest kernel's types)
struct ProfFileTime { unsigned long lo, hi; };
extern "C" __declspec(dllimport) int __stdcall GetThreadTimes(void*, ProfFileTime*, ProfFileTime*, ProfFileTime*, ProfFileTime*);
extern "C" __declspec(dllimport) int __stdcall DuplicateHandle(void*, void*, void*, void**, unsigned long, int, unsigned long);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentProcess();
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall WaitOnAddress(volatile void*, void*, unsigned long long, unsigned long);
extern "C" __declspec(dllimport) void __stdcall WakeByAddressAll(void*);
extern "C" __declspec(dllimport) void __stdcall WakeByAddressSingle(void*);
typedef unsigned long DWORD;
#define INFINITE 0xFFFFFFFFul
#else
#include <pthread.h>
#include <time.h>
#endif
// objects.cpp - the kernel's objects and threads, on the host's: events,
// semaphores, mutants and timers, waiting on them, handles, critical
// sections, thread-local storage, and the game's threads as host threads.
//
// The 360 keeps a dispatcher object's state in guest memory (a
// DISPATCHER_HEADER: type, signal state, wait list), and the game creates
// some itself (the events in its critical sections, KeInitializeSemaphore).
// Here each object is a host record found by its guest address; the guest
// header's signal state is kept in step for code that reads it directly.
// Objects made through a handle (NtCreateEvent...) get a guest block too, so
// ObReferenceObjectByHandle can return a pointer the way the kernel does.
//
// Waiting: one lock and one condition variable for every object. A wait
// checks its objects under the lock and sleeps on the variable until a change
// or its timeout; any signal wakes every waiter to look again. Simple and
// correct; the game's threads are few.
#include <array>
#include <set>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#ifdef __linux__
#include <climits>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "ppc_recomp_shared.h"
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

extern thread_local PPCContext* CurrentGuestContext;

namespace {
// (thrown by ExTerminateThread, caught where the thread's function was called:
// the call never returns on the 360, and the code after it isn't meant to run)
struct ThreadExit {};
thread_local bool t_can_exit = false;

using Clock = std::chrono::steady_clock;

constexpr uint32_t STATUS_SUCCESS = 0, STATUS_ABANDONED = 0x80, STATUS_USER_APC = 0xC0, STATUS_ALERTED = 0x101,
                   STATUS_TIMEOUT = 0x102,
                   STATUS_INVALID_HANDLE = 0xC0000008, STATUS_INVALID_PARAMETER = 0xC000000D,
                   STATUS_NO_MEMORY = 0xC0000017, STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047,
                   STATUS_MUTANT_NOT_OWNED = 0xC0000046, STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024;
// DISPATCHER_HEADER.Type
enum : uint8_t { NOTIFICATION_EVENT = 0, SYNCHRONIZATION_EVENT = 1, MUTANT = 2, PROCESS = 3, QUEUE = 4,
                 SEMAPHORE = 5, THREAD = 6, NOTIFICATION_TIMER = 8, SYNCHRONIZATION_TIMER = 9 };
constexpr uint32_t CURRENT_PROCESS = 0xFFFFFFFF, CURRENT_THREAD = 0xFFFFFFFE;

// the processor control region and the thread object (as the 360's kernel lays them out)
constexpr uint32_t PCR_TLS = 0x000, PCR_SELF = 0x030, PCR_STACK_BASE = 0x070, PCR_STACK_END = 0x074,
                   PCR_THREAD = 0x100, PCR_CPU = 0x10C, PCR_SIZE = 0x2D8;
constexpr uint32_t KTHREAD_SIZE = 0x200, KTHREAD_ID = 0x14C, KTHREAD_LAST_ERROR = 0x160;
constexpr uint32_t DEFAULT_TLS_SLOTS = 64;

struct Thread;

struct Object {
    uint8_t type = NOTIFICATION_EVENT;
    int32_t signal = 0;              // events and timers: 0/1; semaphores: the count; mutants: 1 when free
    int32_t limit = 0;               // semaphores: the maximum
    uint32_t owner = 0;              // mutants: the owning thread's KTHREAD
    int32_t recursion = 0;
    uint32_t guest = 0;              // the DISPATCHER_HEADER in guest memory
    bool own_block = false;          // (the guest block is ours to free)
    int handles = 0;
    uint64_t pulses = 0;             // NtPulseEvent: wakes the waiters there now
    Thread* thread = nullptr;        // threads
    Clock::time_point due{};         // timers
    Clock::duration period{};
    bool armed = false;
};

struct Thread {
    Object* obj = nullptr;
    PPCContext ctx{};
    uint32_t kthread = 0, pcr = 0, stack = 0, stack_size = 0, host_stack = 0, tls_slots = 0;
    uint32_t id = 0;
    uint32_t start = 0, param = 0, xapi_startup = 0;
    int suspend = 0;
    uint32_t exit_code = 0;
    std::vector<uint32_t> apcs;      // KAPCs queued to it, run at its next alertable wait
    std::thread host;
    const char* const* last_import = nullptr;
    bool ended = false;
    uint64_t cpu_clock = 0;          // (the profile: the host thread's CPU clock - a handle on Windows, a clockid here)
    std::atomic<uint8_t> waiting{0}; // (the profile: 1 while it waits on an object - spinning or asleep)
};
std::vector<Thread*> g_all_threads;  // (for the stall report; under g_lock)

// A condition for many waiters on one mutex: a generation count that every
// change bumps, waited on as an address (a futex on Linux, WaitOnAddress on
// Windows). (glibc's condition variables before 2.41 can hang a broadcast
// for good when many threads wait and wake often, bug 25847: the game froze
// in KeSetEvent.) Waits can end early; every caller checks again.
// Before sleeping a waiter spins a little (VEGAS_SPIN_US, 100 us by
// default): the game hands work between its threads hundreds of times a
// frame, and a sleeping thread takes a scheduler's tick to wake.
std::atomic<int64_t> g_last_notify_ns{0};
thread_local std::atomic<uint8_t>* t_waiting = nullptr;   // (this thread's Thread::waiting, once registered)
struct WaitMark {                                         // (the profile's: waiting while one of these lives)
    WaitMark() { if (t_waiting) t_waiting->store(1, std::memory_order_relaxed); }
    ~WaitMark() { if (t_waiting) t_waiting->store(0, std::memory_order_relaxed); }
};
thread_local double t_wake_latency_ms = 0;    // (the last wait's: from the change that ended it to running again)
thread_local bool t_slept = false;
int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int spin_us() {
    static const int us = getenv("VEGAS_SPIN_US") ? atoi(getenv("VEGAS_SPIN_US")) : 100;
    return us;
}
// A waiting thread sleeps on a word of its own, listed with what it waits
// for: a change to an object wakes only the threads waiting on it (waking
// every sleeping thread at every change - some 25 of them - had them all
// queue for the lock and the CPU each time, hundreds of times a frame).
struct Sleeper {
    std::atomic<uint32_t> word{0};
    const void* keys[8];
    int n = 0;                       // (0: any change wakes it)
};
std::vector<Sleeper*> g_sleepers;    // (under g_lock)
class Changed {
public:
    // (under g_lock) the sleepers waiting on key woken; a null key: all of them
    void notify(const void* key) {
        g_last_notify_ns.store(now_ns(), std::memory_order_relaxed);
        m_gen.fetch_add(1, std::memory_order_release);
        for (Sleeper* sl : g_sleepers) {
            bool hit = !key || sl->n == 0;
            for (int i = 0; !hit && i < sl->n; i++) hit = sl->keys[i] == key;
            if (!hit) continue;
            sl->word.fetch_add(1, std::memory_order_release);
#ifdef __linux__
            syscall(SYS_futex, &sl->word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#else
            WakeByAddressSingle((void*)&sl->word);
#endif
        }
    }
    // (under g_lock, given up while asleep) until a change to one of keys, or ns pass (-1: no limit)
    void wait_keys(std::unique_lock<std::mutex>& lk, const void* const* keys, int n, long long ns) {
        thread_local Sleeper me;
        me.n = n > 8 ? 0 : n;
        for (int i = 0; i < me.n; i++) me.keys[i] = keys[i];
        const uint32_t w = me.word.load(std::memory_order_acquire);
        g_sleepers.push_back(&me);
        lk.unlock();
        WaitMark marked;
        t_slept = false;
        const int64_t start = now_ns(), spin_end = start + (int64_t)spin_us() * 1000;
        bool moved = false;
        for (int i = 0; ns != 0; i++) {
            if (me.word.load(std::memory_order_acquire) != w) { moved = true; break; }
            const int64_t t = now_ns();
            if (t >= spin_end || (ns > 0 && t - start >= ns)) break;
            if (i & 1) std::this_thread::yield();
        }
        if (!moved && ns != 0) {
            // (at most 5 ms asleep: an object the game changes with its own stores wakes no one)
            long long left = ns < 0 ? 5000000 : std::min<long long>(5000000, ns - (now_ns() - start));
            if (left > 0) {
                t_slept = true;
#ifdef __linux__
                timespec ts{(time_t)(left / 1000000000), (long)(left % 1000000000)};
                syscall(SYS_futex, &me.word, FUTEX_WAIT_PRIVATE, w, &ts, nullptr, 0);
#else
                uint32_t expect = w;
                WaitOnAddress((volatile void*)&me.word, &expect, sizeof expect, (DWORD)((left + 999999) / 1000000));
#endif
            }
        }
        lk.lock();
        g_sleepers.erase(std::find(g_sleepers.begin(), g_sleepers.end(), &me));
    }
    void notify_all() {
        notify(nullptr);
        g_last_notify_ns.store(now_ns(), std::memory_order_relaxed);
        m_gen.fetch_add(1, std::memory_order_release);
#ifdef __linux__
        syscall(SYS_futex, &m_gen, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
#else
        WakeByAddressAll((void*)&m_gen);
#endif
    }
    void wait(std::unique_lock<std::mutex>& lk) { wait_for_ns(lk, -1); }
    template <class Pred> void wait(std::unique_lock<std::mutex>& lk, Pred pred) {
        while (!pred()) wait(lk);
    }
    template <class TP> void wait_until(std::unique_lock<std::mutex>& lk, TP until) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(until - TP::clock::now()).count();
        wait_for_ns(lk, ns > 0 ? ns : 0);
    }

private:
    void wait_for_ns(std::unique_lock<std::mutex>& lk, long long ns) {
        const uint32_t gen = m_gen.load(std::memory_order_acquire);
        lk.unlock();
        WaitMark marked;
        t_slept = false;
        const int64_t start = now_ns();
        const int64_t spin_end = start + (int64_t)spin_us() * 1000;
        bool moved = false;
        if (ns != 0) {
            for (int i = 0;; i++) {
                if (m_gen.load(std::memory_order_acquire) != gen) { moved = true; break; }
                const int64_t t = now_ns();
                if (t >= spin_end || (ns > 0 && t - start >= ns)) break;
                if (i & 1) std::this_thread::yield();
            }
        }
        if (!moved && ns != 0) {
            long long left = ns < 0 ? -1 : ns - (now_ns() - start);
            if (ns < 0 || left > 0) {
                t_slept = true;
#ifdef __linux__
                if (left < 0) {
                    syscall(SYS_futex, &m_gen, FUTEX_WAIT_PRIVATE, gen, nullptr, nullptr, 0);
                } else {
                    timespec ts{(time_t)(left / 1000000000), (long)(left % 1000000000)};
                    syscall(SYS_futex, &m_gen, FUTEX_WAIT_PRIVATE, gen, &ts, nullptr, 0);
                }
#else
                uint32_t expect = gen;
                const DWORD ms = left < 0 ? INFINITE : (DWORD)((left + 999999) / 1000000);
                WaitOnAddress((volatile void*)&m_gen, &expect, sizeof expect, ms);
#endif
            }
        }
        if (m_gen.load(std::memory_order_acquire) != gen)
            t_wake_latency_ms = (double)(now_ns() - g_last_notify_ns.load(std::memory_order_relaxed)) / 1e6;
        lk.lock();
    }
    std::atomic<uint32_t> m_gen{0};
};

std::mutex g_lock;                   // every object's state, the handle table
Changed g_changed;                   // (any object's state changed)
std::map<uint32_t, Object*> g_by_guest;
std::map<uint32_t, Object*> g_handles;
uint32_t g_next_handle = 0xF8000004;
std::atomic<uint32_t> g_next_thread_id{1};
std::atomic<uint32_t> g_tls_next{0};
thread_local Thread* t_self = nullptr;

uint32_t self_kthread() { return t_self ? t_self->kthread : 0; }

void sync_guest(Object* o) {
    if (o->guest) g_w32(o->guest + 4, (uint32_t)o->signal);
}

// The guest's header is the object's state, as on the 360: the game sets
// up and resets some dispatcher objects with its own stores (an event
// inside a structure it reuses), so the record is read back from it each
// time it's used.
void refresh(Object* o) {
    if (!o->guest || o->type == THREAD) return;
    o->type = g_base[o->guest];
    o->signal = (int32_t)g_r32(o->guest + 4);
    if (o->type == SEMAPHORE) o->limit = (int32_t)g_r32(o->guest + 16);
    if (o->type == MUTANT && o->owner == 0 && o->signal <= 0) o->signal = 1;
}

// the record for a dispatcher object at a guest address (one the game set up
// itself is read from its header)
Object* object_at(uint32_t guest) {
    auto it = g_by_guest.find(guest);
    if (it != g_by_guest.end()) { refresh(it->second); return it->second; }
    auto* o = new Object;
    o->guest = guest;
    o->type = g_base[guest];
    o->signal = (int32_t)g_r32(guest + 4);
    if (o->type == SEMAPHORE) o->limit = (int32_t)g_r32(guest + 16);
    if (o->type == MUTANT && !o->signal) o->signal = 1;      // (KeInitializeMutant leaves it free)
    g_by_guest[guest] = o;
    return o;
}

// a new object with a guest block of its own
Object* new_object(uint8_t type, uint32_t block_size = 0x40) {
    auto* o = new Object;
    o->type = type;
    o->guest = guest_alloc(block_size);
    o->own_block = true;
    g_base[o->guest] = type;
    g_base[o->guest + 2] = (uint8_t)(block_size / 4);
    g_by_guest[o->guest] = o;
    return o;
}

uint32_t add_handle(Object* o) {
    const uint32_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = o;
    o->handles++;
    return h;
}

Object* from_handle(uint32_t h) {
    if (h == CURRENT_THREAD) return t_self ? t_self->obj : nullptr;
    auto it = g_handles.find(h);
    if (it == g_handles.end()) return nullptr;
    refresh(it->second);
    return it->second;
}

// ------------------------------------------------------------- waiting --
bool can_take(const Object* o, uint64_t pulses_then) {
    switch (o->type) {
        case MUTANT: return o->signal > 0 || o->owner == self_kthread();
        case NOTIFICATION_EVENT:
        case SYNCHRONIZATION_EVENT: return o->signal > 0 || o->pulses != pulses_then;
        default: return o->signal > 0;
    }
}

void take(Object* o) {
    switch (o->type) {
        case SYNCHRONIZATION_EVENT:
        case SYNCHRONIZATION_TIMER: o->signal = 0; break;
        case SEMAPHORE: o->signal--; break;
        case MUTANT:
            o->signal = 0;
            o->owner = self_kthread();
            o->recursion++;
            break;
        default: break;
    }
    sync_guest(o);
}

// (the armed timers, apart: every wait checks them, and the game polls some objects ~100,000 times a
// second - walking every object the game ever made, under the object lock, each time slowed the threads
// that did real work. Under g_lock.)
std::set<Object*> g_armed;
void fire_timers(Clock::time_point now) {
    for (auto it = g_armed.begin(); it != g_armed.end();) {
        Object* o = *it;
        if (!o->armed) { it = g_armed.erase(it); continue; }
        if (o->due <= now) {
            o->signal = 1;
            sync_guest(o);
            if (o->period.count()) o->due += o->period;
            else { o->armed = false; it = g_armed.erase(it); continue; }
        }
        ++it;
    }
}

Clock::time_point next_timer() {
    Clock::time_point t = Clock::time_point::max();
    for (Object* o : g_armed)
        if (o->armed && o->due < t) t = o->due;
    return t;
}

// a LARGE_INTEGER timeout (100 ns units: negative relative, positive
// absolute system time; no pointer: forever)
Clock::time_point deadline(uint32_t ptimeout) {
    if (!ptimeout) return Clock::time_point::max();
    const int64_t t = (int64_t)g_r64(ptimeout);
    if (t < 0) return Clock::now() + std::chrono::nanoseconds(-t * 100);
    using namespace std::chrono;
    const int64_t now = (int64_t)(duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() / 100) +
                        116444736000000000ll;
    return Clock::now() + nanoseconds(t > now ? (t - now) * 100 : 0);
}

// waits for one (any) or all of the objects; the result is the kernel's
// STATUS_WAIT_0 + index, or STATUS_TIMEOUT
void run_apcs();

uint32_t wait(std::vector<Object*> objs, bool all, Clock::time_point until, bool alertable = false) {
    std::unique_lock<std::mutex> lk(g_lock);
    std::vector<uint64_t> pulses(objs.size());
    for (size_t i = 0; i < objs.size(); i++) pulses[i] = objs[i]->pulses;
    for (;;) {
        for (Object* o : objs) refresh(o);
        fire_timers(Clock::now());
        if (all) {
            bool ok = true;
            for (size_t i = 0; i < objs.size(); i++) ok = ok && can_take(objs[i], pulses[i]);
            if (ok) {
                for (Object* o : objs) take(o);
                return STATUS_SUCCESS;
            }
        } else {
            for (size_t i = 0; i < objs.size(); i++)
                if (can_take(objs[i], pulses[i])) {
                    take(objs[i]);
                    return STATUS_SUCCESS + (uint32_t)i;
                }
        }
        if (alertable && t_self && !t_self->apcs.empty()) {   // (queued calls first: the wait ends)
            lk.unlock();
            run_apcs();
            return STATUS_USER_APC;
        }
        const Clock::time_point now = Clock::now();
        if (now >= until) {
            // (a poll that found nothing: every 32nd in a row gives the core to another ready thread - the
            // game's pollers spin at up to 180,000 a second, against the threads they wait for)
            thread_local uint32_t empty_polls = 0;
            if ((++empty_polls & 31) == 0) { lk.unlock(); std::this_thread::yield(); }
            return STATUS_TIMEOUT;
        }
        const Clock::time_point wake = std::min(until, next_timer());
        const void* keys[9];
        int nk = 0;
        for (Object* o : objs) if (nk < 8) keys[nk++] = o;
        if (alertable && t_self && nk < 8) keys[nk++] = t_self->obj;
        if (objs.size() > 8) nk = 0;
        long long ns = -1;
        if (wake != Clock::time_point::max()) {
            const auto d = std::chrono::duration_cast<std::chrono::nanoseconds>(wake - Clock::now()).count();
            ns = d > 0 ? d : 0;
        }
        if (ns == 0) continue;
        g_changed.wait_keys(lk, keys, nk, ns);
    }
}

void changed(const void* key = nullptr) { if (key) g_changed.notify(key); else g_changed.notify_all(); }

// KAPC: Type (16), ApcMode, Inserted, *Thread (+4), list links (+8), KernelRoutine (+0x10),
// RundownRoutine (+0x14), NormalRoutine (+0x18), NormalContext (+0x1C), SystemArgument1, 2 (+0x20, +0x24).
// The kernel routine gets pointers to the last four (it may change them), then the
// normal routine runs: NormalRoutine(NormalContext, SystemArgument1, SystemArgument2).
void run_apcs() {
    for (;;) {
        uint32_t apc;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            if (!t_self || t_self->apcs.empty()) return;
            apc = t_self->apcs.front();
            t_self->apcs.erase(t_self->apcs.begin());
            g_base[apc + 3] = 0;
        }
        PPCContext& ctx = *CurrentGuestContext;
        const PPCContext saved = ctx;
        if (const uint32_t kr = g_r32(apc + 0x10)) {
            ctx.r3.u64 = apc;
            ctx.r4.u64 = apc + 0x18;
            ctx.r5.u64 = apc + 0x1C;
            ctx.r6.u64 = apc + 0x20;
            ctx.r7.u64 = apc + 0x24;
            (PPC_LOOKUP_FUNC(g_base, kr))(ctx, g_base);
        }
        if (const uint32_t nr = g_r32(apc + 0x18)) {
            ctx.r3.u64 = g_r32(apc + 0x1C);
            ctx.r4.u64 = g_r32(apc + 0x20);
            ctx.r5.u64 = g_r32(apc + 0x24);
            (PPC_LOOKUP_FUNC(g_base, nr))(ctx, g_base);
        }
        ctx = saved;
    }
}

// ------------------------------------------------------------- threads --
// The thread's TLS, as the 360's kernel lays it out: the executable's
// thread-local variables (a copy of its TLS template: XEX_HEADER_TLS_INFO),
// then the slots KeTlsAlloc hands out. The PCR points at the first part.
uint32_t tls_slot_count() {
    const TlsInfo i = executable_tls();
    return i.slots ? i.slots : DEFAULT_TLS_SLOTS;
}
uint32_t new_tls_block(uint32_t& slots_at) {
    const TlsInfo i = executable_tls();
    const uint32_t total = i.data_size + tls_slot_count() * 4;
    const uint32_t b = guest_alloc(total ? total : 16);
    if (i.raw_size) memcpy(g_base + b, g_base + i.raw_address, i.raw_size);
    slots_at = b + i.data_size;
    return b;
}

// a thread's guest side: stack, PCR, thread object, TLS
void setup_thread(Thread* t, uint32_t stack_size) {
    if (!stack_size) stack_size = executable_stack_size();     // (the executable's default)
    t->stack_size = stack_size < 0x10000 ? 0x10000 : (stack_size + 0xFFF) & ~0xFFFu;
    t->stack = guest_alloc(t->stack_size, 0x1000);
    t->pcr = guest_alloc(PCR_SIZE + 0x28, 0x1000);
    t->kthread = t->obj ? t->obj->guest : guest_alloc(KTHREAD_SIZE);
    const uint32_t tls = new_tls_block(t->tls_slots);
    g_w32(t->pcr + PCR_TLS, tls);
    g_w32(t->pcr + PCR_SELF, t->pcr);
    g_w32(t->pcr + PCR_STACK_BASE, t->stack + t->stack_size);
    g_w32(t->pcr + PCR_STACK_END, t->stack);
    g_w32(t->pcr + PCR_THREAD, t->kthread);
    g_base[t->pcr + PCR_CPU] = 0;
    g_base[t->kthread] = THREAD;
    g_w32(t->kthread + 0x5C, t->stack + t->stack_size);    // StackBase, StackLimit, TlsData
    g_w32(t->kthread + 0x60, t->stack);
    g_w32(t->kthread + 0x68, tls);
    g_w32(t->kthread + KTHREAD_ID, t->id);
    t->ctx.r1.u64 = t->stack + t->stack_size - 0x100;
    t->ctx.r13.u64 = t->pcr;
    t->ctx.fpscr.loadFromHost();
}


void profile_register(Thread* t);
void thread_body(Thread* t) {
    {
        std::unique_lock<std::mutex> lk(g_lock);      // (created suspended: until resumed)
        g_changed.wait(lk, [t] { return t->suspend <= 0; });
    }
    t_self = t;
    t->last_import = last_import_slot();
    profile_register(t);
    CurrentGuestContext = &t->ctx;
    host_run_on_stack(g_base + t->host_stack, HOST_THREAD_STACK, [](void* p) {
        Thread* t = (Thread*)p;
        PPCContext& ctx = t->ctx;
        t_can_exit = true;
        try {
            if (t->xapi_startup) {                     // XAPI's startup routine runs the thread's function
                ctx.r3.u64 = t->start;
                ctx.r4.u64 = t->param;
                (PPC_LOOKUP_FUNC(g_base, t->xapi_startup))(ctx, g_base);
            } else {
                ctx.r3.u64 = t->param;
                (PPC_LOOKUP_FUNC(g_base, t->start))(ctx, g_base);
            }
            t->exit_code = ctx.r3.u32;
        } catch (const ThreadExit&) {                  // (ExTerminateThread: exit_code is set)
        }
    }, t);
    host_stack_release(t->host_stack, HOST_THREAD_STACK);   // (off it now: back on the OS thread's own stack)
    t->host_stack = 0;
    if (t->stack) guest_free(t->stack);                 // (its guest stack too: nothing runs on it now)
    std::lock_guard<std::mutex> lk(g_lock);
    t->ended = true;
    t->obj->signal = 1;                                // (a thread is signaled when it ends)
    sync_guest(t->obj);
    changed(t->obj);
}
}  // namespace

// The main thread (main.cpp): its guest side and its record.
PPCContext* thread_create_main_context() {
    std::lock_guard<std::mutex> lk(g_lock);
    auto* t = new Thread;
    t->obj = new_object(THREAD, KTHREAD_SIZE);
    t->obj->thread = t;
    t->id = g_next_thread_id++;
    g_all_threads.push_back(t);
    setup_thread(t, 0x100000);
    t_self = t;
    t->last_import = last_import_slot();
    profile_register(t);
    log_info("main thread: stack %08x..%08x, PCR %08x", t->stack, t->stack + t->stack_size, t->pcr);
    return &t->ctx;
}

// A host thread of the runtime's own that runs guest code (the GPU's
// interrupt callback): a guest side like the game's threads, on processor Cpu.
PPCContext* thread_attach_host(const char* name, uint8_t cpu) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto* t = new Thread;
    t->obj = new_object(THREAD, KTHREAD_SIZE);
    t->obj->thread = t;
    t->id = g_next_thread_id++;
    g_all_threads.push_back(t);
    setup_thread(t, 0x40000);
    g_base[t->pcr + PCR_CPU] = cpu;
    t_self = t;
    t->last_import = last_import_slot();
    profile_register(t);
    CurrentGuestContext = &t->ctx;
    log_info("thread %u: %s (the runtime's)", t->id, name);
    return &t->ctx;
}

// ExCreateThread(*Handle, StackSize, *ThreadId, XapiThreadStartup, StartAddress, StartContext, CreationFlags)
KERNEL_FUNC(ExCreateThread) {
    const uint32_t phandle = ctx.r3.u32, stack_size = ctx.r4.u32, pid = ctx.r5.u32;
    auto* t = new Thread;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        t->obj = new_object(THREAD, KTHREAD_SIZE);
        t->obj->thread = t;
        t->id = g_next_thread_id++;
        g_all_threads.push_back(t);
        t->xapi_startup = ctx.r6.u32;
        t->start = ctx.r7.u32;
        t->param = ctx.r8.u32;
        t->suspend = (ctx.r9.u32 & 1) ? 1 : 0;        // CREATE_SUSPENDED
        setup_thread(t, stack_size);
        g_base[t->pcr + PCR_CPU] = (uint8_t)((ctx.r9.u32 >> 24) % 6);   // (the processor it asked for)
        t->host_stack = host_stack_alloc(HOST_THREAD_STACK);
        if (phandle) g_w32(phandle, add_handle(t->obj));
        if (pid) g_w32(pid, t->id);
    }
    log_info("thread %u: start %08x (%08x), stack %08x..%08x, host stack %08x", t->id, t->start, t->param, t->stack,
             t->stack + t->stack_size, t->host_stack);
    t->host = std::thread(thread_body, t);
    t->host.detach();
    ctx.r3.u64 = STATUS_SUCCESS;
}

KERNEL_FUNC(ExTerminateThread) {
    log_info("thread %u: ExTerminateThread(%u)", t_self ? t_self->id : 0, ctx.r3.u32);
    {
        std::lock_guard<std::mutex> lk(g_lock);
        if (t_self) {
            t_self->exit_code = ctx.r3.u32;
            t_self->obj->signal = 1;
            sync_guest(t_self->obj);
        }
        changed();
    }
    if (t_can_exit) throw ThreadExit{};
}

static uint32_t resume(Thread* t) {
    const int prev = t->suspend;
    if (t->suspend > 0) t->suspend--;
    changed();
    return (uint32_t)prev;
}

// VEGAS_WAITS=1: every 10 s, how long the guest's threads waited, by where
// they called from (thread, lr), how often and how many waits timed out
namespace {
struct WaitStat { double ms = 0, wake_ms = 0; uint32_t n = 0, timeouts = 0, slept = 0; };
std::mutex g_wait_stat_lock;
std::map<std::pair<uint32_t, uint32_t>, WaitStat> g_wait_stats;
bool waits_on() { static const bool on = getenv("VEGAS_WAITS") != nullptr; return on; }
struct WaitTimer {
    PPCContext& ctx;
    uint32_t lr;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit WaitTimer(PPCContext& c) : ctx(c), lr((uint32_t)c.lr) {}
    ~WaitTimer() {
        if (!waits_on()) return;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        static auto last = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(g_wait_stat_lock);
        WaitStat& w = g_wait_stats[{t_self ? t_self->id : 0, lr}];
        w.ms += ms;
        w.n++;
        if (ctx.r3.u32 == STATUS_TIMEOUT) w.timeouts++;
        if (t_slept) w.slept++;
        if (ms > 0.0) w.wake_ms += std::min(t_wake_latency_ms, ms);
        t_wake_latency_ms = 0;
        const auto now = std::chrono::steady_clock::now();
        if (now - last > std::chrono::seconds(10)) {
            const double secs = std::chrono::duration<double>(now - last).count();
            last = now;
            std::vector<std::pair<double, std::pair<uint32_t, uint32_t>>> v;
            for (auto& [k, x] : g_wait_stats) v.push_back({x.ms, k});
            std::sort(v.rbegin(), v.rend());
            log_info("waits: %.1f s", secs);
            for (size_t i = 0; i < v.size() && i < 30; i++) {
                const WaitStat& x = g_wait_stats[v[i].second];
                log_info("  thread %u lr %08x: %.0f ms waited (%.0f%%), %u waits (%u slept), %u timed out, %.2f ms each, %.3f ms each waking",
                         v[i].second.first, v[i].second.second, x.ms, 100.0 * x.ms / (secs * 1000.0), x.n, x.slept, x.timeouts, x.ms / x.n,
                         x.wake_ms / x.n);
            }
            g_wait_stats.clear();
        }
    }
};
}  // namespace

// NtResumeThread(Handle, *SuspendCount)
KERNEL_FUNC(NtResumeThread) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = from_handle(ctx.r3.u32);
    if (!o || !o->thread) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    const uint32_t prev = resume(o->thread);
    if (ctx.r4.u32) g_w32(ctx.r4.u32, prev);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// KeResumeThread(*KTHREAD): the previous suspend count
KERNEL_FUNC(KeResumeThread) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = object_at(ctx.r3.u32);
    ctx.r3.u64 = o->thread ? resume(o->thread) : 0;
}
// NtSuspendThread(Handle, *SuspendCount): only a thread not started yet can be
// held (the game suspends its own threads before they run, if at all)
KERNEL_FUNC(NtSuspendThread) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = from_handle(ctx.r3.u32);
    if (!o || !o->thread) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    if (ctx.r4.u32) g_w32(ctx.r4.u32, (uint32_t)o->thread->suspend);
    o->thread->suspend++;
    ctx.r3.u64 = STATUS_SUCCESS;
}
// KeSetAffinityThread(*KTHREAD, Affinity, *PreviousAffinity): the host schedules
KERNEL_FUNC(KeSetAffinityThread) {
    if (ctx.r5.u32) g_w32(ctx.r5.u32, 0x3F);
    ctx.r3.u64 = STATUS_SUCCESS;
}
KERNEL_FUNC(KeSetBasePriorityThread) { ctx.r3.u64 = 0; }
// KeDelayExecutionThread(Mode, Alertable, *Interval)
KERNEL_FUNC(KeDelayExecutionThread) {
    WaitTimer wait_timer(ctx);
    if (ctx.r4.u8) {                                   // alertable: queued calls end the sleep
        ctx.r3.u64 = wait({}, false, deadline(ctx.r5.u32), true);
        if (ctx.r3.u32 == STATUS_TIMEOUT) ctx.r3.u64 = STATUS_SUCCESS;
        return;
    }
    if (!ctx.r5.u32 || g_r64(ctx.r5.u32) == 0) std::this_thread::yield();
    else std::this_thread::sleep_until(deadline(ctx.r5.u32));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---------------------------------------------------------------- APCs --
// KeInitializeApc(*KAPC, *Thread, KernelRoutine, RundownRoutine, NormalRoutine, ProcessorMode, NormalContext)
KERNEL_FUNC(KeInitializeApc) {
    const uint32_t a = ctx.r3.u32;
    memset(g_base + a, 0, 0x28);
    g_w16(a, 0x12);                                    // (ApcObject)
    g_base[a + 2] = ctx.r8.u8;
    g_w32(a + 4, ctx.r4.u32);
    g_w32(a + 0x10, ctx.r5.u32);
    g_w32(a + 0x14, ctx.r6.u32);
    g_w32(a + 0x18, ctx.r7.u32);
    g_w32(a + 0x1C, ctx.r9.u32);
}
// KeInsertQueueApc(*KAPC, SystemArgument1, SystemArgument2, PriorityIncrement): TRUE if queued
KERNEL_FUNC(KeInsertQueueApc) {
    const uint32_t a = ctx.r3.u32;
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = object_at(g_r32(a + 4));
    if (!o->thread || g_base[a + 3]) { ctx.r3.u64 = 0; return; }
    g_w32(a + 0x20, ctx.r4.u32);
    g_w32(a + 0x24, ctx.r5.u32);
    g_base[a + 3] = 1;
    o->thread->apcs.push_back(a);
    changed(o);
    ctx.r3.u64 = 1;
}
// (the kernel routine XAPI passes for APCs that need none)
KERNEL_FUNC(KiApcNormalRoutineNop) {}

// ----------------------------------------------------------------- TLS --
KERNEL_FUNC(KeTlsAlloc) {
    const uint32_t i = g_tls_next++;
    ctx.r3.u64 = i < tls_slot_count() ? i : 0xFFFFFFFFu;
}
KERNEL_FUNC(KeTlsFree) { ctx.r3.u64 = 1; }
KERNEL_FUNC(KeTlsGetValue) {
    ctx.r3.u64 = t_self && ctx.r3.u32 < tls_slot_count() ? g_r32(t_self->tls_slots + ctx.r3.u32 * 4) : 0;
}
KERNEL_FUNC(KeTlsSetValue) {
    const bool ok = t_self && ctx.r3.u32 < tls_slot_count();
    if (ok) g_w32(t_self->tls_slots + ctx.r3.u32 * 4, ctx.r4.u32);
    ctx.r3.u64 = ok;
}

// -------------------------------------------------------------- events --
// NtCreateEvent(*Handle, ObjectAttributes, EventType, InitialState)
KERNEL_FUNC(NtCreateEvent) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = new_object(ctx.r5.u32 ? SYNCHRONIZATION_EVENT : NOTIFICATION_EVENT);
    o->signal = ctx.r6.u8 ? 1 : 0;
    sync_guest(o);
    g_w32(ctx.r3.u32, add_handle(o));
    ctx.r3.u64 = STATUS_SUCCESS;
}

static uint32_t set_event(Object* o) {
    const uint32_t prev = (uint32_t)o->signal;
    o->signal = 1;
    sync_guest(o);
    changed(o);
    return prev;
}
static uint32_t reset_event(Object* o) {
    const uint32_t prev = (uint32_t)o->signal;
    o->signal = 0;
    sync_guest(o);
    return prev;
}

#define WITH_HANDLE(h)                                                \
    std::lock_guard<std::mutex> lk(g_lock);                           \
    Object* o = from_handle(h);                                       \
    if (!o) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }

// NtSetEvent(Handle, *PreviousState)
KERNEL_FUNC(NtSetEvent) {
    WITH_HANDLE(ctx.r3.u32)
    const uint32_t prev = set_event(o);
    if (ctx.r4.u32) g_w32(ctx.r4.u32, prev);
    ctx.r3.u64 = STATUS_SUCCESS;
}
KERNEL_FUNC(NtClearEvent) {
    WITH_HANDLE(ctx.r3.u32)
    reset_event(o);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtPulseEvent(Handle, *PreviousState): wakes who waits now, leaves it unset
KERNEL_FUNC(NtPulseEvent) {
    WITH_HANDLE(ctx.r3.u32)
    if (ctx.r4.u32) g_w32(ctx.r4.u32, (uint32_t)o->signal);
    o->pulses++;
    o->signal = 0;
    sync_guest(o);
    changed(o);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// KeSetEvent(*KEVENT, Increment, Wait): the previous state
KERNEL_FUNC(KeSetEvent) {
    std::lock_guard<std::mutex> lk(g_lock);
    ctx.r3.u64 = set_event(object_at(ctx.r3.u32));
}
KERNEL_FUNC(KeResetEvent) {
    std::lock_guard<std::mutex> lk(g_lock);
    ctx.r3.u64 = reset_event(object_at(ctx.r3.u32));
}

// ---------------------------------------------------------- semaphores --
// NtCreateSemaphore(*Handle, ObjectAttributes, InitialCount, MaximumCount)
KERNEL_FUNC(NtCreateSemaphore) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = new_object(SEMAPHORE);
    o->signal = (int32_t)ctx.r5.u32;
    o->limit = (int32_t)ctx.r6.u32;
    g_w32(o->guest + 16, (uint32_t)o->limit);
    sync_guest(o);
    g_w32(ctx.r3.u32, add_handle(o));
    ctx.r3.u64 = STATUS_SUCCESS;
}
// KeInitializeSemaphore(*KSEMAPHORE, Count, Limit)
KERNEL_FUNC(KeInitializeSemaphore) {
    std::lock_guard<std::mutex> lk(g_lock);
    const uint32_t s = ctx.r3.u32;
    memset(g_base + s, 0, 20);
    g_base[s] = SEMAPHORE;
    g_base[s + 2] = 5;
    g_w32(s + 4, ctx.r4.u32);
    g_w32(s + 8, s + 8);                               // (an empty wait list points at itself)
    g_w32(s + 12, s + 8);
    g_w32(s + 16, ctx.r5.u32);
    auto it = g_by_guest.find(s);
    if (it != g_by_guest.end()) { g_armed.erase(it->second); delete it->second; g_by_guest.erase(it); }
    object_at(s);
}
static uint32_t release_semaphore(Object* o, int32_t n, uint32_t& prev) {
    prev = (uint32_t)o->signal;
    if (n <= 0 || (o->limit && o->signal + n > o->limit)) return STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    o->signal += n;
    sync_guest(o);
    changed(o);
    return STATUS_SUCCESS;
}
// NtReleaseSemaphore(Handle, ReleaseCount, *PreviousCount)
KERNEL_FUNC(NtReleaseSemaphore) {
    WITH_HANDLE(ctx.r3.u32)
    uint32_t prev;
    ctx.r3.u64 = release_semaphore(o, (int32_t)ctx.r4.u32, prev);
    if (ctx.r5.u32) g_w32(ctx.r5.u32, prev);
}
// KeReleaseSemaphore(*KSEMAPHORE, Increment, Adjustment, Wait): the previous count
KERNEL_FUNC(KeReleaseSemaphore) {
    std::lock_guard<std::mutex> lk(g_lock);
    uint32_t prev;
    release_semaphore(object_at(ctx.r3.u32), (int32_t)ctx.r5.u32, prev);
    ctx.r3.u64 = prev;
}

// ------------------------------------------------------------- mutants --
// NtCreateMutant(*Handle, ObjectAttributes, InitialOwner)
KERNEL_FUNC(NtCreateMutant) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = new_object(MUTANT);
    o->signal = 1;
    if (ctx.r5.u8) take(o);
    sync_guest(o);
    g_w32(ctx.r3.u32, add_handle(o));
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtReleaseMutant(Handle, *PreviousCount)
KERNEL_FUNC(NtReleaseMutant) {
    WITH_HANDLE(ctx.r3.u32)
    if (o->owner != self_kthread()) { ctx.r3.u64 = STATUS_MUTANT_NOT_OWNED; return; }
    if (ctx.r4.u32) g_w32(ctx.r4.u32, (uint32_t)o->recursion);
    if (--o->recursion == 0) {
        o->owner = 0;
        o->signal = 1;
        sync_guest(o);
        changed(o);
    }
    ctx.r3.u64 = STATUS_SUCCESS;
}

// -------------------------------------------------------------- timers --
// NtCreateTimer(*Handle, ObjectAttributes, TimerType)
KERNEL_FUNC(NtCreateTimer) {
    std::lock_guard<std::mutex> lk(g_lock);
    Object* o = new_object(ctx.r5.u32 ? SYNCHRONIZATION_TIMER : NOTIFICATION_TIMER);
    g_w32(ctx.r3.u32, add_handle(o));
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtSetTimerEx(Handle, *DueTime, ApcRoutine, ApcMode, ApcContext, Resume, Period ms, *PreviousState)
KERNEL_FUNC(NtSetTimerEx) {
    const Clock::time_point due = deadline(ctx.r4.u32);
    WITH_HANDLE(ctx.r3.u32)
    if (ctx.r5.u32) log_info("NtSetTimerEx: a timer APC (%08x) isn't run", ctx.r5.u32);
    o->due = due;
    o->period = std::chrono::milliseconds((int32_t)ctx.r9.u32);
    o->armed = true;
    g_armed.insert(o);
    o->signal = 0;
    sync_guest(o);
    changed(o);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtCancelTimer(Handle, *CurrentState)
KERNEL_FUNC(NtCancelTimer) {
    WITH_HANDLE(ctx.r3.u32)
    if (ctx.r4.u32) g_base[ctx.r4.u32] = o->signal ? 1 : 0;
    o->armed = false;
    ctx.r3.u64 = STATUS_SUCCESS;
}


// -------------------------------------------------------------- waits --
// NtWaitForSingleObjectEx(Handle, WaitMode, Alertable, *Timeout)
KERNEL_FUNC(NtWaitForSingleObjectEx) {
    WaitTimer wait_timer(ctx);
    Object* o;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        o = from_handle(ctx.r3.u32);
    }
    if (!o) {
        log_info("NtWaitForSingleObjectEx(%08x): not a handle (lr %08x)", ctx.r3.u32, (uint32_t)ctx.lr);
        ctx.r3.u64 = STATUS_INVALID_HANDLE;
        return;
    }
    ctx.r3.u64 = wait({o}, false, deadline(ctx.r6.u32), ctx.r5.u8 != 0);
}
// NtWaitForMultipleObjectsEx(Count, *Handles, WaitType, WaitMode, Alertable, *Timeout)
KERNEL_FUNC(NtWaitForMultipleObjectsEx) {
    WaitTimer wait_timer(ctx);
    std::vector<Object*> objs;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (uint32_t i = 0; i < ctx.r3.u32; i++) {
            Object* o = from_handle(g_r32(ctx.r4.u32 + i * 4));
            if (!o) {
                log_info("NtWaitForMultipleObjectsEx: %08x is not a handle (lr %08x)", g_r32(ctx.r4.u32 + i * 4),
                         (uint32_t)ctx.lr);
                ctx.r3.u64 = STATUS_INVALID_HANDLE;
                return;
            }
            objs.push_back(o);
        }
    }
    ctx.r3.u64 = wait(objs, ctx.r5.u32 == 0, deadline(ctx.r8.u32), ctx.r7.u8 != 0);   // (WaitAll = 0, WaitAny = 1)
}
// KeWaitForSingleObject(*Object, WaitReason, WaitMode, Alertable, *Timeout)
KERNEL_FUNC(KeWaitForSingleObject) {
    WaitTimer wait_timer(ctx);
    Object* o;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        o = object_at(ctx.r3.u32);
    }
    ctx.r3.u64 = wait({o}, false, deadline(ctx.r7.u32), ctx.r6.u8 != 0);
}
// KeWaitForMultipleObjects(Count, *Objects[], WaitType, WaitReason, WaitMode, Alertable, *Timeout, *WaitBlocks)
KERNEL_FUNC(KeWaitForMultipleObjects) {
    WaitTimer wait_timer(ctx);
    std::vector<Object*> objs;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (uint32_t i = 0; i < ctx.r3.u32; i++) objs.push_back(object_at(g_r32(ctx.r4.u32 + i * 4)));
    }
    ctx.r3.u64 = wait(objs, ctx.r5.u32 == 0, deadline(ctx.r9.u32), ctx.r8.u8 != 0);
}

// ------------------------------------------------------------ handles --
KERNEL_FUNC(NtClose) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_handles.find(ctx.r3.u32);
    if (it == g_handles.end()) {
        ctx.r3.u64 = file_close(ctx.r3.u32) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
        return;
    }
    it->second->handles--;                             // (objects stay: a thread may still wait on one)
    g_handles.erase(it);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtDuplicateObject(SourceHandle, *TargetHandle, Options)
KERNEL_FUNC(NtDuplicateObject) {
    WITH_HANDLE(ctx.r3.u32)
    g_w32(ctx.r4.u32, add_handle(o));
    ctx.r3.u64 = STATUS_SUCCESS;
}
// ObReferenceObjectByHandle(Handle, ObjectType, *Object)
KERNEL_FUNC(ObReferenceObjectByHandle) {
    WITH_HANDLE(ctx.r3.u32)
    if (ctx.r5.u32) g_w32(ctx.r5.u32, o->guest);
    ctx.r3.u64 = STATUS_SUCCESS;
}
KERNEL_FUNC(ObReferenceObject) {}
KERNEL_FUNC(ObDereferenceObject) {}

// --------------------------------------------------- critical sections --
// RTL_CRITICAL_SECTION: a synchronization event (16 bytes), LockCount (+16,
// -1 when free), RecursionCount (+20), OwningThread (+24). The fields are kept
// as the 360 keeps them; the waiting is the host's.
namespace {
struct CritSec {
    uint32_t owner = 0;
    int32_t recursion = 0;
};
std::map<uint32_t, CritSec> g_cs;
void cs_publish(uint32_t a, const CritSec& c) {
    g_w32(a + 16, c.recursion ? (uint32_t)(c.recursion - 1) : 0xFFFFFFFFu);
    g_w32(a + 20, (uint32_t)c.recursion);
    g_w32(a + 24, c.owner);
}
void cs_init(uint32_t a) {
    memset(g_base + a, 0, 28);
    g_base[a] = SYNCHRONIZATION_EVENT;
    g_base[a + 2] = 4;
    std::lock_guard<std::mutex> lk(g_lock);
    g_cs[a] = {};
    cs_publish(a, g_cs[a]);
}
}  // namespace

KERNEL_FUNC(RtlInitializeCriticalSection) { cs_init(ctx.r3.u32); }
KERNEL_FUNC(RtlInitializeCriticalSectionAndSpinCount) { cs_init(ctx.r3.u32); ctx.r3.u64 = STATUS_SUCCESS; }
KERNEL_FUNC(RtlEnterCriticalSection) {
    WaitTimer wait_timer(ctx);
    const uint32_t a = ctx.r3.u32, me = self_kthread();
    std::unique_lock<std::mutex> lk(g_lock);
    CritSec& c = g_cs[a];
    while (!(c.owner == 0 || c.owner == me)) {
        const void* key = g_base + a;
        g_changed.wait_keys(lk, &key, 1, -1);
    }
    c.owner = me;
    c.recursion++;
    cs_publish(a, c);
}
KERNEL_FUNC(RtlTryEnterCriticalSection) {
    const uint32_t a = ctx.r3.u32, me = self_kthread();
    std::lock_guard<std::mutex> lk(g_lock);
    CritSec& c = g_cs[a];
    if (c.owner && c.owner != me) { ctx.r3.u64 = 0; return; }
    c.owner = me;
    c.recursion++;
    cs_publish(a, c);
    ctx.r3.u64 = 1;
}
KERNEL_FUNC(RtlLeaveCriticalSection) {
    const uint32_t a = ctx.r3.u32;
    std::lock_guard<std::mutex> lk(g_lock);
    CritSec& c = g_cs[a];
    if (c.recursion > 0 && --c.recursion == 0) {
        c.owner = 0;
        changed(g_base + a);
    }
    cs_publish(a, c);
}

// The stall report: each guest thread's last call site (lr), stack pointer,
// first two arguments and last system call. (Read without the lock when it
// can't be had: a stall may be holding it.)
// VEGAS_PROFILE=1: every 10 s, each guest thread's CPU use and where it was
// (its link register, sampled every millisecond: the return address of the
// last call it made, in the function that was running)
namespace {
double thread_cpu_ms(Thread* t) {
#ifdef _WIN32
    ProfFileTime a, b, k, u;
    if (!t->cpu_clock || !GetThreadTimes((void*)t->cpu_clock, &a, &b, &k, &u)) return 0;
    const uint64_t kk = (uint64_t)k.hi << 32 | k.lo, uu = (uint64_t)u.hi << 32 | u.lo;
    return (double)(kk + uu) / 10000.0;
#else
    timespec ts;
    if (!t->cpu_clock || clock_gettime((clockid_t)(t->cpu_clock - 1), &ts) != 0) return 0;
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
#endif
}
void profile_register(Thread* t) {
#ifdef _WIN32
    void* h = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0x0040 /* THREAD_QUERY_INFORMATION */, 0, 0);
    t->cpu_clock = (uint64_t)h;
    t_waiting = &t->waiting;
#else
    clockid_t c;
    if (pthread_getcpuclockid(pthread_self(), &c) == 0) t->cpu_clock = (uint64_t)c + 1;
    t_waiting = &t->waiting;
#endif
    static std::once_flag started;
    if (!getenv("VEGAS_PROFILE")) return;
    std::call_once(started, [] {
        std::thread([] {
            std::map<std::pair<uint32_t, uint32_t>, uint32_t> hits;   // (thread, lr) -> samples
            // (and the calls that led there: the stack's back chain, three callers deep - read while the
            // thread runs, so now and then a stale frame; good enough to say who called)
            std::map<std::pair<uint32_t, std::array<uint32_t, 4>>, uint32_t> chains;
            std::map<uint32_t, uint32_t> totals, waits;
            std::map<uint32_t, double> cpu0;
            auto t0 = Clock::now();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                {
                    std::unique_lock<std::mutex> lk(g_lock, std::try_to_lock);
                    if (lk.owns_lock())
                        for (Thread* t : g_all_threads)
                            if (!t->ended) {
                                totals[t->id]++;
                                if (t->waiting.load(std::memory_order_relaxed)) waits[t->id]++;
                                else {
                                    hits[{t->id, (uint32_t)t->ctx.lr}]++;
                                    std::array<uint32_t, 4> c{(uint32_t)t->ctx.lr, 0, 0, 0};
                                    uint32_t frame = t->ctx.r1.u32;
                                    for (int k = 1; k < 4; k++) {
                                        if (frame < 0x40000000u || frame > 0x7FFFFFF0u) break;
                                        const uint32_t back = g_r32(frame);
                                        if (back <= frame || back - frame > 0x100000u) break;
                                        c[k] = g_r32(back - 8);
                                        frame = back;
                                    }
                                    chains[{t->id, c}]++;
                                }
                            }
                }
                const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
                if (secs < 10) continue;
                std::lock_guard<std::mutex> lk(g_lock);
                log_info("profile: %.1f s", secs);
                for (Thread* t : g_all_threads) {
                    if (t->ended) continue;
                    const double c = thread_cpu_ms(t), used = c - cpu0[t->id];
                    cpu0[t->id] = c;
                    if (used < secs * 1000.0 * 0.05) continue;               // (threads busy at least 5%)
                    std::vector<std::pair<uint32_t, uint32_t>> top;
                    for (auto& [k, n] : hits)
                        if (k.first == t->id) top.push_back({n, k.second});
                    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
                    char line[600];
                    int at = snprintf(line, sizeof line, "  thread %u (start %08x): CPU %.0f%%, waiting %.0f%%, at", t->id, t->start,
                                      used / (secs * 10.0), 100.0 * waits[t->id] / std::max(1u, totals[t->id]));
                    for (size_t i = 0; i < top.size() && i < 10 && at < 560; i++)
                        at += snprintf(line + at, sizeof line - at, " %08x %.0f%%", top[i].second, 100.0 * top[i].first / std::max(1u, totals[t->id]));
                    log_info("%s", line);
                    if (used >= secs * 1000.0 * 0.5) {                              // (busy threads: who called)
                        std::vector<std::pair<uint32_t, std::array<uint32_t, 4>>> tc;
                        for (auto& [k, n] : chains)
                            if (k.first == t->id) tc.push_back({n, k.second});
                        std::sort(tc.begin(), tc.end(), [](auto& a, auto& b) { return a.first > b.first; });
                        for (size_t i = 0; i < tc.size() && i < 4; i++)
                            log_info("    %.0f%%: %08x <- %08x <- %08x <- %08x", 100.0 * tc[i].first / std::max(1u, totals[t->id]),
                                     tc[i].second[0], tc[i].second[1], tc[i].second[2], tc[i].second[3]);
                    }
                }
                hits.clear();
                chains.clear();
                totals.clear();
                waits.clear();
                t0 = Clock::now();
            }
        }).detach();
    });
}
}  // namespace

void threads_report() {
    std::unique_lock<std::mutex> lk(g_lock, std::defer_lock);
    bool locked = false;
    for (int i = 0; i < 50 && !(locked = lk.try_lock()); i++) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    log_info("stall: %zu threads%s", g_all_threads.size(), locked ? "" : " (the object lock is held)");
    for (Thread* t : g_all_threads) {
        if (t->ended) continue;
        log_info("  thread %u (start %08x): lr %08x r1 %08x r3 %08x r4 %08x, last call %s%s", t->id, t->start, (uint32_t)t->ctx.lr,
                 t->ctx.r1.u32, t->ctx.r3.u32, t->ctx.r4.u32, t->last_import && *t->last_import ? *t->last_import : "-",
                 t->suspend > 0 ? " (suspended)" : "");
    }
}
