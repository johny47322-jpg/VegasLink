// cpu_check.cpp - the program is built for x86-64-v3 CPUs (AVX2, BMI2, MOVBE, FMA: Intel 2013+,
// AMD 2015+; build.sh's MARCH). On an older one it would die with no word at its first such
// instruction, so before anything else runs this checks, compiled for the plain x86-64 baseline,
// and says what's wrong.
#if defined(__AVX2__)
#include <cpuid.h>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#endif

__attribute__((target("arch=x86-64"), constructor(101))) static void vegaslink_cpu_check() {
    unsigned a = 0, b = 0, c = 0, d = 0;
    bool ok = __get_cpuid(1, &a, &b, &c, &d) && (c >> 12 & 1) && (c >> 22 & 1);     // (FMA, MOVBE)
    ok = ok && __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b >> 5 & 1) && (b >> 8 & 1);   // (AVX2, BMI2)
    if (ok) return;
    static const char msg[] =
        "This VegasLink build needs a newer processor (one with AVX2: Intel 2013 or later, AMD 2015 or later).\n"
        "Get the build for older processors instead: VegasLink-compat.zip, from\n"
        "https://github.com/johny47322-jpg/VegasLink/releases";
#ifdef _WIN32
    MessageBoxA(nullptr, msg, "VegasLink", MB_OK | MB_ICONERROR);
#else
    fprintf(stderr, "%s\n", msg);
#endif
    _Exit(1);
}
#endif
