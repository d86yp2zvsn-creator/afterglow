/* HOS_PHASE_SOUND=89|82, HOS_PHASE_LOD=86, HOS_PHASE_CAM=1, HOS_PHASE_GRASS=1 (all off by default): more room for the four long
   jobs the main thread waits for at the phase barrier. Written into the game's phase table (99 phases x 6 columns, group numbers)
   before its only reader, f_81e08480, reads it at start-up. A group in one column over consecutive phases is one job that only the
   last of them waits for; the game uses that itself (groups 100, 101, 142). */
#include <stdlib.h>
#include "hos_worker_util.h"
#ifndef _WIN32
#include <sys/mman.h>
#endif

#define CELL(ph, col) (0x84c5475cull + 24u * (ph) + 4u * (col))
enum { NONE = 999999999, PHASES = 99 };

/* SoundStep (49), in 78 on column 2: until 89 on column 5. Two small jobs of column 5 go to column 2. Never past 95 (96 frees objects) */
static const HosPhaseEdit sound89[] = {{78, 2, 49, NONE}, {78, 5, NONE, 49}, {79, 5, NONE, 49}, {80, 5, NONE, 49}, {81, 5, NONE, 49},
    {82, 5, 106, 49}, {83, 5, NONE, 49}, {84, 5, NONE, 49}, {85, 5, 70, 49}, {86, 5, 76, 49}, {87, 5, 66, 49}, {88, 5, NONE, 49},
    {89, 5, NONE, 49}, {86, 2, NONE, 76}, {87, 2, NONE, 66}};
/* the same until 82: not beside phase 83, which works on characters while a match is joined or left */
static const HosPhaseEdit sound82[] = {{78, 2, 49, NONE}, {78, 5, NONE, 49}, {79, 5, NONE, 49}, {80, 5, NONE, 49}, {81, 5, NONE, 49}, {82, 5, 106, 49}};
/* LodUpdate, in 87: from 86 (the camera is written in 79). Not into 89: SfxUpdate deletes model instances there, which take
   themselves out of the LOD lists, and the game's own guard stops it (CSDebugPanicLock at [LodMan+0x68]) */
static const HosPhaseEdit lod[] = {{86, 2, NONE, 74}, {86, 4, 74, 118}};
static const HosPhaseEdit cam[] = {{71, 1, NONE, 134}};                   /* ChrCam, in 70: until 71; read in 76 */
static const HosPhaseEdit grass[] = {{22, 1, NONE, 9}, {23, 1, NONE, 9}}; /* Grass_BatchUpdate, in 24: from 22; read in 25 */

int hos_phase_edit_apply(const char *knob, const HosPhaseEdit *e, int n) {
    for (int i = 0; i < n; i++)
        if (G32(CELL(e[i].ph, e[i].col)) != e[i].was) {
            hos_log("phase table: %s refused: phase %d column %d holds %u, not %u; nothing of it changed", knob, e[i].ph, e[i].col,
                    G32(CELL(e[i].ph, e[i].col)), e[i].was);
            return 0;
        }
#ifndef _WIN32 /* (the table is in .rodata, which hos_main.c makes read-only on POSIX) */
    uint8_t *const a = (uint8_t *)((uintptr_t)&G32(CELL(0, 0)) & ~(uintptr_t)4095);
    const size_t len = (size_t)((uint8_t *)(&G32(CELL(PHASES - 1, 5)) + 1) - a);
    if (mprotect(a, len, PROT_READ | PROT_WRITE) != 0) {
        hos_log("phase table: %s: mprotect(RW) failed", knob);
        return 0;
    }
#endif
    for (int i = 0; i < n; i++) G32(CELL(e[i].ph, e[i].col)) = e[i].now;
#ifndef _WIN32
    mprotect(a, len, PROT_READ);
#endif
    hos_log("phase table: %s: %d cells changed", knob, n);
    return 1;
}

void hos_tail_cells(void); /* HOS_SOUND_TAIL, hos_tail_jobs.c */
static int knob(const char *name) { const char *v = getenv(name); return v ? atoi(v) : 0; }

ENTRY_HOOK(0x81e08480) {
    static int done;
    if (done) return 0;
    done = 1;
    hos_tail_cells();
    const int s = knob("HOS_PHASE_SOUND"), l = knob("HOS_PHASE_LOD"), m = knob("HOS_PHASE_CAM"), g = knob("HOS_PHASE_GRASS");
    if (!(s | l | m | g)) return 0;
    if (s == 89) hos_phase_edit_apply("HOS_PHASE_SOUND=89", sound89, sizeof sound89 / sizeof *sound89);
    else if (s == 82) hos_phase_edit_apply("HOS_PHASE_SOUND=82", sound82, sizeof sound82 / sizeof *sound82);
    else if (s) hos_log("phase table: HOS_PHASE_SOUND=%d refused: 82 or 89", s);
    if (l == 86) hos_phase_edit_apply("HOS_PHASE_LOD=86", lod, sizeof lod / sizeof *lod);
    else if (l) hos_log("phase table: HOS_PHASE_LOD=%d refused: only 86", l);
    if (m) hos_phase_edit_apply("HOS_PHASE_CAM", cam, sizeof cam / sizeof *cam);
    if (g) hos_phase_edit_apply("HOS_PHASE_GRASS", grass, sizeof grass / sizeof *grass);
    return 0;
}
