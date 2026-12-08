/* host/nvn_devinfo.h without the game: nvnDeviceGetInteger's answers against the values read from the game's own NVN
   driver (2026-12-05), the ids past its tables, the HOS_NVN_SM_COUNT knob for the two scratch-scale ids, and which calls
   HOS_NVN_DEVINFO_LOG logs (each id once, a line cap).

   Build and run from the repo root (tests\win\nvn_devinfo.cmd does both):
     clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0 -Ihost
       tests/win/nvn_devinfo_test.c -fuse-ld=lld -o <folder>\nvn_devinfo_test.exe
     <folder>\nvn_devinfo_test.exe
   Prints PASS / FAIL per check and exits 0 only when all pass. Builds on Linux too (cc -Ihost ...). */
#include "nvn_devinfo.h"
#include <stdio.h>

static int failed, checks;
static void check(int ok, const char *what) {
    checks++;
    if (!ok) failed++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

int main(void) {
    char what[200];

    /* the ids changed from the old table (Switch 1 numbers) to the driver's */
    static const struct { unsigned id; int value; const char *name; } driver[] = {
        {0x30, 17, "GLSLC max GPU code minor version"},
        {0x31, 0, "GLSLC min GPU code minor version"},
        {0x37, 96, "compute scratch scale factor minimum (2 SMs per TPC x 48)"},
        {0x3D, 32768, "max texture size"},
        {0x3E, 268435456, "max buffer texture size"},
        {0x3F, 16384, "max 3D texture size"},
        {0x40, 32768, "max cube map texture size"},
        {0x41, 32768, "max rectangle texture size"},
        {0x62, 32, "chip table value"},
        {0x7D, 8, "SM version 8.8"},
        {0x87, 1, "device initialize constant"},
        {0x99, 2, "device initialize constant"},
        {0x9F, 17, "second code minor version"},
        {0xB1, 0, "past the driver's tables"},
    };
    for (size_t i = 0; i < sizeof driver / sizeof *driver; i++) {
        snprintf(what, sizeof what, "%#x (%s) = %d", driver[i].id, driver[i].name, driver[i].value);
        check(nvn_devinfo_value(driver[i].id, 0) == driver[i].value, what);
    }

    /* what the game's own calls ask for (static), unchanged ones included */
    static const struct { unsigned id; int value; } asked[] = {
        {0x03, 65536}, {0x04, 256}, {0x06, 32}, {0x0A, 16}, {0x0B, 4}, {0x0C, 4}, {0x0D, 4}, {0x0E, 32},
        {0x18, 256}, {0x19, 4096}, {0x1A, 16384}, {0x35, 4}, {0x38, 32}, {0x39, 128}, {0x3A, 65536},
        {0x3D, 32768}, {0x85, 32}, {0x92, 64}, {0x95, 24576},
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof asked / sizeof *asked; i++)
        if (nvn_devinfo_value(asked[i].id, 0) != asked[i].value) {
            printf("  id %#x answers %d, expected %d\n", asked[i].id, nvn_devinfo_value(asked[i].id, 0), asked[i].value);
            ok = 0;
        }
    check(ok, "the 19 ids the game's calls ask for (only 0x3D changes; 0x18 only with the knob; 0x85 stays 32 for DLSS)");
    check(nvn_devinfo_value(0x00, 0) == 231 && nvn_devinfo_value(0x01, 0) == 30, "API version 231.30 (the game needs minor 30)");

    /* past the table: 0, never a failure */
    ok = 1;
    for (unsigned id = 0xB1; id < 0x200; id++) ok &= nvn_devinfo_value(id, 0) == 0;
    check(ok && nvn_devinfo_value(0xFFFFFFFFu, 0) == 0, "every id from 0xB1 up answers 0");

    /* the knob */
    check(!nvn_devinfo_sm_text(NULL) && !nvn_devinfo_sm_text("") && !nvn_devinfo_sm_text("0") &&
              !nvn_devinfo_sm_text("129") && !nvn_devinfo_sm_text("-3") && !nvn_devinfo_sm_text("x"),
          "HOS_NVN_SM_COUNT: unset, empty, 0, out of 1..128 or not a number is off");
    check(nvn_devinfo_sm_text("12") == 12 && nvn_devinfo_sm_text("4") == 4 && nvn_devinfo_sm_text("128") == 128,
          "HOS_NVN_SM_COUNT: 12, 4 and 128 are taken");
    check(nvn_devinfo_value(0x17, 0) == 2 && nvn_devinfo_value(0x18, 0) == 256, "knob off: 0x17 / 0x18 keep 2 / 256");
    check(nvn_devinfo_value(0x17, 12) == 12 && nvn_devinfo_value(0x18, 12) == 576, "12 SMs (the console): 12 / 576");
    check(nvn_devinfo_value(0x17, 4) == 4 && nvn_devinfo_value(0x18, 4) == 192, "4 SMs (the emulator): 4 / 192");
    ok = 1;
    for (unsigned id = 0; id < 0x100; id++)
        if (id != 0x17 && id != 0x18) ok &= nvn_devinfo_value(id, 12) == nvn_devinfo_value(id, 0);
    check(ok, "the knob changes no other id (0x37 stays 96)");

    /* HOS_NVN_DEVINFO_LOG: each id once, ids from 0x100 up in one place, at most NVN_DEVINFO_LOG_CAP lines */
    static NvnDevinfoLog lg, cap;
    check(nvn_devinfo_log_pick(&lg, 20) == 1 && nvn_devinfo_log_pick(&lg, 20) == 0 && nvn_devinfo_log_pick(&lg, 20) == 0,
          "log: an id is logged at its first call only");
    check(nvn_devinfo_log_pick(&lg, 19) == 1 && nvn_devinfo_log_pick(&lg, 0) == 1 && nvn_devinfo_log_pick(&lg, 0xFF) == 1,
          "log: each other id gets its own first line (0, 19, 0xFF)");
    check(nvn_devinfo_log_pick(&lg, 0x100) == 1 && nvn_devinfo_log_pick(&lg, 0x12345) == 0 &&
              nvn_devinfo_log_pick(&lg, 0xFFFFFFFFu) == 0,
          "log: ids from 0x100 up share one place (the first of them only)");
    ok = 1;
    for (unsigned id = 0; id < NVN_DEVINFO_LOG_CAP - 1; id++) ok &= nvn_devinfo_log_pick(&cap, id) == 1;
    check(ok && nvn_devinfo_log_pick(&cap, NVN_DEVINFO_LOG_CAP - 1) == 2, "log: the line at the cap is marked the last one");
    ok = 1;
    for (unsigned id = NVN_DEVINFO_LOG_CAP; id < 0x200; id++) ok &= nvn_devinfo_log_pick(&cap, id) == 0;
    check(ok && nvn_devinfo_log_pick(&cap, 3) == 0, "log: no line after the cap, new ids included");

    printf("%s: %d of %d checks passed\n", failed ? "FAIL" : "PASS", checks - failed, checks);
    return failed ? 1 : 0;
}
