// guest.h - access to Xbox 360 memory from reconstructed code.
//
// Reconstructed functions run on the game's own memory layout: the 360's
// 4 GB address space is mapped at GuestBase, values are big-endian and
// pointers are 32-bit guest addresses. be<T> and gptr<T> hide both, so code
// reads normally:  Weapon->m_iNbBullets = Weapon->m_iNbBullets - 1;
//
// This is what lets a reconstructed function replace its recompiled twin one
// at a time, sharing memory with the rest of the (recompiled) game.
#pragma once
#include <stdint.h>
#include <string.h>
#include <type_traits>

extern uint8_t* GuestBase;

namespace guest_detail {
template <typename T> inline T swap(T v) {
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8, "be<T> size");
    if constexpr (sizeof(T) == 1) return v;
    else {
        uint8_t b[sizeof(T)];
        memcpy(b, &v, sizeof(T));
        for (size_t i = 0; i < sizeof(T) / 2; i++) { uint8_t t = b[i]; b[i] = b[sizeof(T) - 1 - i]; b[sizeof(T) - 1 - i] = t; }
        memcpy(&v, b, sizeof(T));
        return v;
    }
}
}  // namespace guest_detail

// A big-endian value as stored in 360 memory.
#pragma pack(push, 1)
template <typename T> struct be {
    T raw;
    be() = default;
    be(T v) : raw(guest_detail::swap(v)) {}
    operator T() const { return guest_detail::swap(raw); }
    T get() const { return guest_detail::swap(raw); }
    be& operator=(T v) { raw = guest_detail::swap(v); return *this; }
    be& operator+=(T v) { return *this = get() + v; }
    be& operator-=(T v) { return *this = get() - v; }
    be& operator*=(T v) { return *this = get() * v; }
    be& operator|=(T v) { return *this = get() | v; }
    be& operator&=(T v) { return *this = get() & v; }
    be& operator++() { return *this = (T)(get() + 1); }
    be& operator--() { return *this = (T)(get() - 1); }
    T operator++(int) { T o = get(); *this = (T)(o + 1); return o; }
    T operator--(int) { T o = get(); *this = (T)(o - 1); return o; }
};

// Host pointer <-> guest address.
inline uint32_t GuestAddr(const void* p) { return p ? (uint32_t)((const uint8_t*)p - GuestBase) : 0; }
// A member the class layouts don't name (C++-only state): Base + Offset.
// The address wraps at 32 bits, as on the 360.
template <typename T> inline T& FieldAt(uint32_t Base, uint32_t Offset) { return *(T*)(GuestBase + (uint32_t)(Base + Offset)); }
template <typename T> inline T& FieldAt(const void* Base, uint32_t Offset) {
    return FieldAt<T>((uint32_t)((const uint8_t*)Base - GuestBase), Offset);
}
template <typename T> inline T* HostPtr(uint32_t a) { return a ? (T*)(GuestBase + a) : nullptr; }

// A pointer as stored in 360 memory: a big-endian 32-bit guest address.
template <typename T> struct gptr {
    be<uint32_t> addr;
    gptr() = default;
    gptr(T* p) : addr(GuestAddr(p)) {}
    T* get() const { return HostPtr<T>(addr); }
    operator T*() const { return get(); }
    T* operator->() const { return get(); }
    gptr& operator=(T* p) { addr = GuestAddr(p); return *this; }
};
#pragma pack(pop)

// A global variable at a fixed address in the 360 image.
template <typename T> struct GuestGlobal {
    uint32_t Address;
    T& operator*() const { return *HostPtr<T>(Address); }
    T* operator->() const { return HostPtr<T>(Address); }
};

// A string constant at a fixed address in the 360 image. The text is kept
// alongside for readers; the address is what the original code passes.
struct GuestText {
    uint32_t Address;
    const char16_t* Text;
};
#define TEXT_AT(addr, s) (GuestText{(addr), u##s})

// ------------------------------------------------------------------ calls --
// Calls a function of the 360 image (recompiled or reconstructed) at a guest
// address. Arguments follow the 360 calling convention: each argument has a
// position; integers and pointers go in r3+position, floating-point values in
// the next free f1..f13 (their r register is left unused). Implemented by the
// runtime glue.
struct GuestArg {
    uint64_t I; double F; bool IsFloat; bool IsOut = false;
    uint32_t Size = 0;      // of the pointee, for tests
    bool Wide = false;      // all 64 bits are meaningful (part of a struct passed by value)
    uint8_t Width = 0;      // bytes of an integer value (for tests; 0: 4)
    uint8_t Chunk = 0, Chunks = 0;   // a struct passed by value: which 8-byte piece of how many
    bool Unset = false;     // a position the caller leaves as it is (see GuestUnset)
    bool NoPosition = false;  // a float in the next f register that takes no position (see GuestFReg)
};
// A floating-point argument in the next free f register that takes no
// argument position: the integer arguments around it keep r3, r4, ... in
// order (how the decompiler lists a call's registers).
struct GuestFReg { double V; };
// An argument position the 360 caller skips: it sets neither the register
// nor the stack slot (whatever was there stays). Tests don't compare it.
struct GuestUnset {};
// The first N bytes of a struct passed by value, for a call whose remaining
// pieces the 360 caller copies into the parameter area itself (see the
// natives that memcpy them to GuestStackPointer() + offset).
template <int N> struct GuestStructHead { uint8_t Bytes[N]; };
template <int N> inline GuestStructHead<N> StructHead(const void* P) { GuestStructHead<N> H; memcpy(H.Bytes, P, N); return H; }
uint64_t GuestInvoke(uint32_t Address, const GuestArg* Args, int NumArgs);
double GuestInvokeF(uint32_t Address, const GuestArg* Args, int NumArgs);
// The 360 thread's TLS block (r13): per-thread engine state such as the
// scratch memory stack lives at fixed offsets from the pointer at its start.
uint32_t GuestTLS();
// The 360's time base (mftb): 50 MHz ticks of the host's monotonic clock, or
// what the differential test sets (GuestTimeBaseHook), so both runs read the same.
uint64_t GuestTimeBase();
extern uint64_t (*GuestTimeBaseHook)();
// The guest stack pointer (r1) at this point: a call's parameter area is at
// +0x50 (arguments past the eighth position), for code that fills it itself.
uint32_t GuestStackPointer();
// A frame on the guest stack for locals that guest code sees (their
// addresses are passed on), as the 360 function had: Size bytes at Base,
// below the caller's frame; calls made meanwhile get theirs below it.
struct GuestFrame {
    uint32_t Base, Saved;
    explicit GuestFrame(uint32_t Size);
    ~GuestFrame();
    GuestFrame(const GuestFrame&) = delete;
    GuestFrame& operator=(const GuestFrame&) = delete;
};

template <typename T> struct gptr;
namespace guest_detail {
template <typename T> struct is_be : std::false_type {};
template <typename T> struct is_be<be<T>> : std::true_type { using inner = T; };
template <typename T> struct is_gptr : std::false_type {};
template <typename T> struct is_gptr<gptr<T>> : std::true_type {};
}  // namespace guest_detail

// An output-only pointer argument (a return slot): the callee writes it, so
// tests compare that it points at a stack slot, not what it holds.
template <typename T> struct GuestOutPtr { T* P; };
template <typename T> inline GuestOutPtr<T> GuestOut(T* P) { return {P}; }
namespace guest_detail {
template <typename T> struct is_out : std::false_type {};
template <typename T> struct is_out<GuestOutPtr<T>> : std::true_type {};
template <typename T, typename = void> struct size_of { static constexpr uint32_t value = 0; };   // incomplete: unknown
template <typename T> struct size_of<T, std::void_t<decltype(sizeof(T))>> { static constexpr uint32_t value = sizeof(T); };
}  // namespace guest_detail

template <typename T> inline GuestArg MakeGuestArg(const T& X) {
    if constexpr (guest_detail::is_out<T>::value)
        return {GuestAddr(X.P), 0, false, true, guest_detail::size_of<std::remove_pointer_t<decltype(X.P)>>::value};
    else
    if constexpr (guest_detail::is_be<T>::value) return MakeGuestArg((typename guest_detail::is_be<T>::inner)X);
    else if constexpr (guest_detail::is_gptr<T>::value) return {(uint32_t)X.addr, 0, false};
    else if constexpr (std::is_floating_point_v<T>) return {0, (double)X, true};
    else if constexpr (std::is_null_pointer_v<T> || std::is_void_v<std::remove_pointer_t<T>>) return {GuestAddr(X), 0, false};
    else if constexpr (std::is_pointer_v<T>) return {GuestAddr(X), 0, false, false, guest_detail::size_of<std::remove_pointer_t<T>>::value};
    else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>)
        return {(uint64_t)(int64_t)X, 0, false, false, 0, false, (uint8_t)sizeof(T)};
    else { static_assert(sizeof(T) == 4, "pass 4-byte structs (FName) by value"); uint32_t V; memcpy(&V, &X, 4);
           return {guest_detail::swap(V), 0, false}; }
}

// The argument list of a guest call, one entry per register position. A
// struct larger than 4 bytes passed by value occupies consecutive integer
// registers holding its 360 memory image, 8 bytes each (a 12-byte FVector:
// X:Y in the first, Z in the high half of the second).
struct GuestArgList {
    GuestArg A[24];
    int N = 0;
    template <typename T> void Add(const T& X) {
        if constexpr (std::is_class_v<T> && sizeof(T) > 4 && !guest_detail::is_be<T>::value &&
                      !guest_detail::is_gptr<T>::value && !guest_detail::is_out<T>::value &&
                      !std::is_same_v<T, GuestFReg> && !std::is_same_v<T, GuestUnset>) {   // (not the markers below)
            const uint8_t* B = (const uint8_t*)&X;
            for (size_t o = 0; o < sizeof(T); o += 8) {
                uint64_t V = 0;
                for (size_t k = 0; k < 8; k++) V = V << 8 | (o + k < sizeof(T) ? B[o + k] : 0);
                A[N++] = {V, 0, false, false, 0, true, 0, (uint8_t)(o / 8), (uint8_t)((sizeof(T) + 7) / 8)};
            }
        } else if constexpr (std::is_same_v<T, GuestFReg>) {
            GuestArg F{0, X.V, true};
            F.NoPosition = true;
            A[N++] = F;
        } else if constexpr (std::is_same_v<T, GuestUnset>) {
            GuestArg U{0, 0, false};
            U.Unset = true;
            A[N++] = U;
        } else {
            A[N++] = MakeGuestArg(X);
        }
    }
};

// CallGuest<R>(Address, args...): R is void, an integer type, a float type or
// a pointer type (converted from the guest address in r3).
template <typename R = void, typename... A> inline R CallGuest(uint32_t Address, A... Args) {
    GuestArgList L;
    (L.Add(Args), ...);
    if constexpr (std::is_floating_point_v<R>) return (R)GuestInvokeF(Address, L.A, L.N);
    else {
        const uint64_t V = GuestInvoke(Address, L.A, L.N);
        if constexpr (std::is_void_v<R>) return;
        else if constexpr (std::is_pointer_v<R>) return HostPtr<std::remove_pointer_t<R>>((uint32_t)V);
        else return (R)V;
    }
}

// A virtual call: the function at byte offset Slot of Self's vtable, with
// Self as the first argument.
template <typename R = void, typename O, typename... A> inline R CallVirtual(O* Self, uint32_t Slot, A... Args) {
    const uint32_t VTable = *(const be<uint32_t>*)Self;
    return CallGuest<R>(*HostPtr<be<uint32_t>>(VTable + Slot), Self, Args...);
}

// A virtual call returning a struct by value: the 360 passes a return slot
// first (r3), then Self, and the callee returns the slot's address.
template <typename T, typename O, typename... A> inline T* CallVirtualSRet(T* Ret, O* Self, uint32_t Slot, A... Args) {
    const uint32_t VTable = *(const be<uint32_t>*)Self;
    return CallGuest<T*>(*HostPtr<be<uint32_t>>(VTable + Slot), GuestOut(Ret), Self, Args...);
}
