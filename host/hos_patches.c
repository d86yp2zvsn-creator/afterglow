/* Game patches (the owner allows them since 2026-12-05). Each one has its own knob (off by default) and its own lift hook
   file in scripts/hooks/, and says what retail does instead. A patch that puts the game in a state no retail console runs
   is a STAND-IN and is marked as one. With the knob unset, the hooked instruction runs as lifted. */
#include "hos.h"
#include <stdlib.h>
#include <string.h>

/* HOS_DLSS_OFF=1 (lift with scripts/hooks/dlss_off.txt: AT main+0x1c122ac): the game boots as a build without DLSS.
   STAND-IN: every retail Switch 2, docked or handheld, starts with DLSS on, and the game's own DLSS network runs there.
   The graphics setup f_81c11d30 sets +0x248 = 1 ("use DLSS") in the 0x404-byte block it hands GX init 8414aa40 (copied to
   GX+0x1f8, so GX+0x440). Nothing else writes that byte, and no setting, service answer or file feeds it. GX init reads it
   twice: into the NVN DLSS helper's config +0x168, which becomes [0x86b2df78+0x48] ("the DLSS slot is there"), and into
   the main render target's flags (0x800100 with it, 0x100 without). The knob skips the store, so the byte keeps the 0 of
   the block's memset. Then the slot query 84918a04 and the network setup 849185f0 answer 0xc at once (GX+0x1f2 = 0), no
   DLSS proc is called, and the upscaler manager 841f25d8 takes its failure branch: scale 1.0, mode 0. That is where it
   already ends today, when our DLSS stub fails the setup (host/nvn_native.c dlss_unavailable), but here it ends there
   with no DLSS state left behind. tests/win/dlss_off.cmd. */
#define DLSS_OFF_SITE 0x81c122acull
#define DLSS_OFF_WORD 0x390923ebu   /* strb w11, [sp, #0x248] (main 1.0.0) */
static int dlss_off = -1;

int hos_dlss_off_at(Ctx *A64_NOESC c) {
    (void)c;
    int on = __atomic_load_n(&dlss_off, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_DLSS_OFF");
        int want = v && strcmp(v, "1") == 0, was = -1;
        const uint32_t word = want ? G32(DLSS_OFF_SITE) : 0;
        if (want && word != DLSS_OFF_WORD) {
            hos_log("patch: HOS_DLSS_OFF=1 refused: the instruction at %#llx is %08x, not strb w11, [sp, #0x248] "
                    "(%08x): another game version; the game keeps DLSS on", (unsigned long long)DLSS_OFF_SITE, word,
                    DLSS_OFF_WORD);
            want = 0;
        }
        if (__atomic_compare_exchange_n(&dlss_off, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("patch: HOS_DLSS_OFF=1: the graphics setup's \"use DLSS\" byte left 0 (game patch at %#llx, a "
                    "stand-in: retail starts with DLSS on); no DLSS call follows", (unsigned long long)DLSS_OFF_SITE);
        on = __atomic_load_n(&dlss_off, __ATOMIC_RELAXED);
    }
    return on ? 1 : 0;   /* 1: skip the store; 0: run it */
}
