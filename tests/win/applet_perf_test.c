/* host/nn_applet.c's performance configuration without the game: the file as it is, driven through its HLE calls
   (nn::oe::SetPerformanceConfiguration, SetCpuBoostMode and both GetPerformanceConfiguration forms), and hos_output_size.
   Build and run from the repo root after scripts\win_env.cmd (<gen> = the lift's sa\gen, for a64.h):
     clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -DA64_HOST_BASE=0 -O1 -Ihost
       -I<gen> tests/win/applet_perf_test.c -fuse-ld=lld -Wl,/FORCE:UNRESOLVED -o <folder>\applet_perf_test.exe
     <folder>\applet_perf_test.exe
   (A64_HOST_BASE=0: a guest address is the host's. The rest of the host stays unresolved: never called.)
   Prints PASS / FAIL per check and exits 0 only when all pass. */
#include "nn_applet.c"

int hos_trace;
static int refused_lines, mode_lines;
void hos_log(const char *fmt, ...) {
    char line[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    refused_lines += strstr(line, "refused") != NULL;
    mode_lines += strstr(line, "of mode") != NULL;
    printf("  log: %s\n", line);
}

static Ctx c;
static int fails;
static void check(const char *what, uint64_t got, uint64_t want) {
    printf("%s %s: %#llx (want %#llx)\n", got == want ? "PASS" : "FAIL", what, (unsigned long long)got, (unsigned long long)want);
    fails += got != want;
}
static void args(uint64_t a0, uint64_t a1) { memset(&c, 0, sizeof c), c.x[0] = a0, c.x[1] = a1; }
static uint64_t get_ptr(uint64_t mode) {   /* (int *out, PerformanceMode): the out word, x0 must be 0, 4 bytes written */
    uint64_t out = 0xAAAAAAAAAAAAAAAAULL;
    args((uint64_t)(uintptr_t)&out, mode);
    imp__ZN2nn2oe27GetPerformanceConfigurationEPiNS0_15PerformanceModeE(&c);
    if (c.x[0] != 0 || out >> 32 != 0xAAAAAAAAULL) printf("FAIL get_ptr(%llu): x0 %#llx, out %#llx\n", (unsigned long long)mode,
                                                          (unsigned long long)c.x[0], (unsigned long long)out), fails++;
    return (uint32_t)out;
}
static uint64_t get_val(uint64_t mode) {   /* (PerformanceMode) -> int */
    args(mode, 0);
    imp__ZN2nn2oe27GetPerformanceConfigurationENS0_15PerformanceModeE(&c);
    return c.x[0];
}
static void set(uint64_t mode, uint64_t v) { args(mode, v), imp__ZN2nn2oe27SetPerformanceConfigurationENS0_15PerformanceModeEi(&c); }
static void boost(uint64_t m) { args(m, 0), imp__ZN2nn2oe15SetCpuBoostModeENS0_12CpuBoostModeE(&c); }

int main(void) {
    check("docked (Boost) before any set, out form", get_ptr(1), 0x00020003);
    check("Normal before any set, value form", get_val(0), 0x00020003);
    set(1, 0x92220009);
    check("Boost after set Config13", get_ptr(1), 0x92220009);
    check("Normal unchanged by Boost's set", get_val(0), 0x00020003);
    set(0, 0x00010001);
    check("Normal after set Config2", get_val(0), 0x00010001);
    set(0, 0x12345);
    check("Normal after an unknown value (kept)", get_val(0), 0x00010001);
    set(2, 0x00020003);
    check("an unknown mode changes nothing (Boost)", get_val(1), 0x92220009);
    check("one refused line for two refusals", refused_lines, 1);
    boost(2);
    check("Boost after SetCpuBoostMode Partial (Config15)", get_val(1), 0x9222000B);
    boost(0);
    check("Boost after SetCpuBoostMode Normal (Config7)", get_val(1), 0x00020003);
    boost(7);
    check("an unknown boost mode changes nothing", get_val(1), 0x00020003);
    check("an unknown mode reads the default", get_ptr(5), 0x00020003);
    check("one log line for all the reads", mode_lines, 1);
    check("hos_output_size: the game's picture width", hos_output_size(0), 1920);
    check("hos_output_size: the game's picture height", hos_output_size(1), 1080);
    printf("%s\n", fails ? "FAILED" : "ALL PASS");
    return fails != 0;
}
