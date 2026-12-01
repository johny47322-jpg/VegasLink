// guest_runtime.cpp - glue between reconstructed code and the recompiled
// 360 image (XenonRecomp's runtime): guest calls, and adapters that let the
// image call reconstructed functions.
//
// Reconstructed code must run on a host stack that lies inside the guest
// address space, so the address of a local is a valid guest address (the
// natives pass &Temp to 360 code as their Result). The test harness and a
// port both arrange that (see RunOnGuestStack).
#if __has_include(<pthread.h>) && !defined(_WIN32)   // (the test; a port has its own way: port/runtime/host.cpp)
#include <pthread.h>
#define VEGAS_HAVE_PTHREAD 1
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include "ppc_recomp_shared.h"
#include "vegas/guest.h"

uint8_t* GuestBase;
thread_local PPCContext* CurrentGuestContext;
void (*GuestIndirectFallback)(PPCContext&, uint8_t*);
uint32_t GuestTLS() { return CurrentGuestContext->r13.u32; }
// The time base runs at 50 MHz on the 360 (KeQueryPerformanceFrequency says
// so, and the game's timing relies on it): the host's monotonic clock in
// those units.
uint64_t (*GuestTimeBaseHook)();
uint64_t GuestTimeBase() {
    if (GuestTimeBaseHook) return GuestTimeBaseHook();
    static const auto start = std::chrono::steady_clock::now();
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count() / 20;
}
uint32_t GuestStackPointer() { return CurrentGuestContext->r1.u32; }

GuestFrame::GuestFrame(uint32_t Size) {
    Saved = CurrentGuestContext->r1.u32;
    Base = (Saved - Size) & ~15u;
    CurrentGuestContext->r1.u64 = (Base - 0x100) & ~15u;   // (room for the callees' homes and stack arguments)
    memset(GuestBase + Base, 0, Saved - Base);
}
GuestFrame::~GuestFrame() { CurrentGuestContext->r1.u64 = Saved; }
// Arguments the most recent guest call passed: a mask of the integer
// registers (bit 0 = r3) | number of float registers << 8 | mask of
// output-only pointers << 16. For tests.
thread_local int GuestCallArity = -1;
thread_local uint32_t GuestCallTarget;   // the address those arguments are for (for tests)
// Size of what each pointer argument of that call points to (0: unknown).
thread_local uint32_t GuestCallSizes[8];
// Mask of the integer registers whose full 64 bits carry the argument.
thread_local int GuestCallWide;

// Arguments past the eighth position go in the caller's parameter area,
// 8 bytes per position from r1+0x10 (so the ninth is at r1+0x50), the value
// in the low-order bytes. A struct passed by value that does not fit in the
// registers has its memory image 16-byte aligned there: AttachComponent's
// RelativeScale starts in r10 and continues at r1+0x58, and the following
// argument moves up a slot (seen in USkeletalMeshComponent::execAttachComponent,
// AActor::execTakeRadiusDamage and AWorldInfo::execGetHitEffectOrientation).
// Any struct of more than 8 bytes has its home there 16-aligned, even when it
// is all in registers, so later stack arguments move up too (the callee
// AR6InteractiveWindow::DamageGlass spills its two vectors to r1+0x30/0x50
// and reads its ninth argument at r1+0x64).
thread_local int GuestCallNStack;
thread_local uint8_t GuestCallStackWidths[12];

// Places the arguments in ctx's registers and parameter area (and notes, for
// tests, what was passed).
void GuestPlaceArgs(PPCContext& ctx, const GuestArg* Args, int NumArgs) {
    PPCRegister* gpr[] = {&ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10};
    PPCRegister* fpr[] = {&ctx.f1, &ctx.f2, &ctx.f3, &ctx.f4, &ctx.f5, &ctx.f6, &ctx.f7,
                          &ctx.f8, &ctx.f9, &ctx.f10, &ctx.f11, &ctx.f12, &ctx.f13};
    int nf = 0, mask = 0, outmask = 0, wide = 0, nstack = 0;
    memset(GuestCallStackWidths, 0, sizeof GuestCallStackWidths);
    uint32_t moff = 0x10;                     // memory offset of the current position
    int i = 0;                                // the current position
    for (int k = 0; k < NumArgs; k++) {
        const GuestArg& A = Args[k];
        if (A.NoPosition) {                       // a float in the next f register only
            if (nf < 13) fpr[nf++]->f64 = A.F;
            continue;
        }
        if (A.Chunks && A.Chunk == 0 && (A.Chunks >= 2 || i + A.Chunks > 8))
            moff = (moff + 15) & ~15u;            // a struct of more than 8 bytes: 16-aligned home
        if (A.Unset) {                            // left as it is: neither set nor compared
            if (i < 8) GuestCallSizes[i] = 0;
            moff += 8; i++;
            continue;
        }
        if (A.IsFloat) {
            if (nf < 13) fpr[nf++]->f64 = A.F;
        } else if (i < 8) {
            gpr[i]->u64 = A.I; mask |= 1 << i;
            if (A.IsOut) outmask |= 1 << i;
            if (A.Wide) wide |= 1 << i;
        } else if (moff >= 0x50 && moff < 0xB0) {
            const uint64_t V = __builtin_bswap64(A.I);
            memcpy(GuestBase + ctx.r1.u32 + moff, &V, 8);
            const int s = (moff - 0x50) / 8;
            GuestCallStackWidths[s] = A.Wide ? 8 : A.Width ? A.Width : 4;
            nstack = s + 1;
        }
        if (i < 8) GuestCallSizes[i] = A.Size;
        moff += 8; i++;
    }
    GuestCallArity = mask | (nf << 8) | (outmask << 16);
    GuestCallWide = wide;
    GuestCallNStack = nstack;
}

// Bit 24 of GuestCallArity: the caller reads a floating-point result (f1).
static uint64_t Invoke(uint32_t Address, const GuestArg* Args, int NumArgs, bool FloatResult) {
    PPCContext& ctx = *CurrentGuestContext;
    GuestPlaceArgs(ctx, Args, NumArgs);
    if (FloatResult) GuestCallArity |= 1 << 24;
    GuestCallTarget = Address;
    ctx.ctr.u64 = Address;                    // as a bctrl would leave it
    // (an address outside the code, such as a slot of a vtable in test
    // memory, has no table entry: the test's fallback records it)
    if (GuestIndirectFallback && ((Address - (uint32_t)PPC_CODE_BASE) >= (uint32_t)PPC_CODE_SIZE || (Address & 3)))
        GuestIndirectFallback(ctx, GuestBase);
    else
        (PPC_LOOKUP_FUNC(GuestBase, Address))(ctx, GuestBase);
    return ctx.r3.u64;
}

uint64_t GuestInvoke(uint32_t Address, const GuestArg* Args, int NumArgs) {
    return Invoke(Address, Args, NumArgs, false);
}

double GuestInvokeF(uint32_t Address, const GuestArg* Args, int NumArgs) {
    Invoke(Address, Args, NumArgs, true);
    return CurrentGuestContext->f1.f64;
}

#ifdef VEGAS_HAVE_PTHREAD
// Runs Fn on a thread whose stack is the guest range [StackLo, StackLo+Size).
void RunOnGuestStack(uint32_t StackLo, size_t Size, void* (*Fn)(void*), void* Arg) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (pthread_attr_setstack(&attr, GuestBase + StackLo, Size) != 0) { fprintf(stderr, "setstack failed\n"); exit(1); }
    pthread_t t;
    if (pthread_create(&t, &attr, Fn, Arg) != 0) { fprintf(stderr, "pthread_create failed\n"); exit(1); }
    pthread_join(t, nullptr);
    pthread_attr_destroy(&attr);
}
#endif
