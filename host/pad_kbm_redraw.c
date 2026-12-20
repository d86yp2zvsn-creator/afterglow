/* pad_kbm_redraw.c: after pad_kbm_rt swaps the KG atlas, each view's next View::Advance marks it for a full redraw. */
#include "hos.h"
#include "pad_kbm.h"
#include <string.h>

#ifndef AFTERGLOW_GAME_LIB
void f_826b0930(Ctx *A64_NOESC c);
#endif   /* cohtml MarkForRedrawFromRT(View): posts the full view rect into View+496 */
uint32_t pad_kbm_rt_applied(void);   /* pad_kbm_rt.c: swaps done so far */

typedef struct { uint64_t key; uint32_t seen; } Slot;
enum { SLOTS = 64 };
static Slot views[SLOTS];
static unsigned evict;
static int lock;

/* caller holds lock; a full table evicts round-robin; a newcomer is due once there was a swap */
static int slot_due(uint64_t key, uint32_t n) {
    int i;
    for (i = 0; i < SLOTS && views[i].key != key; i++)
        if (!views[i].key) break;
    if (i == SLOTS) {
        static int said;
        if (!said++) hos_log("pad_kbm: redraw table full, evicting");
        i = (int)(evict++ % SLOTS);
        views[i].key = 0;
    }
    if (!views[i].key) views[i].key = key, views[i].seen = n ? n - 1 : 0;
    const int due = views[i].seen != n;
    views[i].seen = n;
    return due;
}

/* cohtml View::Advance (x0 = View, d0 = time), on the thread that advances that view */
ENTRY_HOOK(0x826b86a0) {
    if (!pad_kbm_on()) return 0;
    const uint64_t view = c->x[0];
    const uint32_t n = pad_kbm_rt_applied();
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
    const int due = slot_due(view, n);
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    if (!due) return 0;
    uint64_t x[9], lr = c->x[30], v[8][2];   /* Advance's arguments survive the call */
    memcpy(x, c->x, sizeof x);
    memcpy(v, c->vreg, sizeof v);
    c->x[0] = view;
    f_826b0930(c);
    memcpy(c->x, x, sizeof x);
    memcpy(c->vreg, v, sizeof v);
    c->x[30] = lr;
    static uint32_t said_n, said;
    if (__atomic_exchange_n(&said_n, n, __ATOMIC_RELAXED) != n && said++ < 64)
        hos_log("pad_kbm: views marked for redraw after swap %u", n);
    return 0;
}
