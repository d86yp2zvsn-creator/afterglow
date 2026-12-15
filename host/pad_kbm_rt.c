/* pad_kbm_rt.c: the KBM prompts at runtime: finds SB_UI0_KG_0's NVN storage and swaps its cells (pad_kbm_apply) when the
   last device changes between keyboard/mouse and pad. */
#include "hos.h"
#include "pad_kbm.h"
#include "pad_lastdev.h"

uint8_t *nvn_gpu_host(uint64_t gpu);

#define KG_FORMAT 0x4d   /* NVN BC7 unorm, as the renderer logs SB_UI0_KG_0 */
#define KG_SIZE 0x40000u /* 512x512 BC7, one level */
#define KG_SETTLE 30     /* presents after Initialize before the first swap: the game's texel copy lands first */
#define KG_PATIENCE 600  /* presents a new recording may differ from the served art before re-arming */

static uint64_t kg_gpu;
static int64_t kg_at, presents;   /* presents: counted here, on the one present thread */
static uint32_t kg_rec;   /* recordings so far: a re-record at the same address still resets the swap state */
static unsigned char snap[KG_SIZE];   /* the texture as last applied */
static int kg_lock;   /* kg_gpu, kg_at and kg_rec change together; held across the write so a release waits for it */
static void kg_take(void) { while (__atomic_exchange_n(&kg_lock, 1, __ATOMIC_ACQUIRE)) {} }
static void kg_drop(void) { __atomic_store_n(&kg_lock, 0, __ATOMIC_RELEASE); }
static uint32_t applied;          /* swaps done: pad_kbm_redraw.c redraws the views after each */
uint32_t pad_kbm_rt_applied(void) { return __atomic_load_n(&applied, __ATOMIC_ACQUIRE); }

/* nvnTextureInitialize: the first 512x512 one-level BC7 texture after pad_kbm_build; kg_same rejects a wrong one */
void pad_kbm_rt_texture(uint32_t w, uint32_t h, uint32_t levels, int format, uint64_t gpu) {
    if (__atomic_load_n(&kg_gpu, __ATOMIC_ACQUIRE) || w != 512 || h != 512 || levels != 1 || format != KG_FORMAT || !gpu ||
        !pad_kbm_on() || !pad_kbm_build())
        return;
    uint64_t none = 0;
    kg_take();
    const int won = __atomic_compare_exchange_n(&kg_gpu, &none, gpu, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (won) kg_at = __atomic_load_n(&presents, __ATOMIC_RELAXED), kg_rec++;
    kg_drop();
    if (won) hos_log("pad_kbm: SB_UI0_KG_0 storage at %#llx (present %lld)", (unsigned long long)gpu, (long long)kg_at);
}

/* nvnTextureFinalize (size 1) and nvnMemoryPoolFinalize: the recorded storage is gone */
void pad_kbm_rt_release(uint64_t gpu, uint64_t size) {
    uint64_t k = __atomic_load_n(&kg_gpu, __ATOMIC_ACQUIRE);
    if (!k || k - gpu >= size) return;
    kg_take();
    const int gone = __atomic_compare_exchange_n(&kg_gpu, &k, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    kg_drop();
    if (gone) hos_log("pad_kbm: SB_UI0_KG_0 storage %#llx released, re-arming", (unsigned long long)k);
}

/* The texture holds what was last applied; before the first apply, pad_set's cells (what pad_art served). */
static int kg_same(const unsigned char *tex, int have_snap) {
    if (!have_snap) {
        memcpy(snap, tex, KG_SIZE);
        if (pad_kbm_apply(snap, 0) < 0) return 0;
    }
    return !memcmp(snap, tex, KG_SIZE);
}

/* nvnQueuePresentTexture, the game's render thread: the one pad_kbm_apply caller */
static void present_locked(void) {
    static uint32_t armed, done_gen, miss, logged;
    static int done_dev = -1, have_snap;
    const uint64_t gpu = kg_gpu;
    if (!gpu || presents < kg_at + KG_SETTLE) return;
    if (kg_rec != armed) armed = kg_rec, done_dev = -1, have_snap = 0, miss = 0;   /* new recording: the served art */
    const uint32_t gen = pad_lastdev_gen();
    const int kbm = pad_lastdev() == PAD_LASTDEV_KBM;
    const int redo = kbm && done_dev == 1 && pad_kbm_dirty();   /* a rebind while the keys are up */
    if (done_dev >= 0 && gen == done_gen && !redo) return;
    if (done_dev < 0 && !kbm) { done_dev = 0, done_gen = gen; return; }   /* boot on a pad: the served art stands */
    if (done_dev == kbm && !redo) { done_gen = gen; return; }   /* a pad-to-pad switch: nothing to swap here */
    unsigned char *tex = nvn_gpu_host(gpu);
    if (!tex) return;
    if (!kg_same(tex, have_snap)) {
        if (have_snap && kg_same(tex, 0)) {   /* the game copied the served art back in: start over from it */
            hos_log("pad_kbm: SB_UI0_KG_0 reloaded with the pad art (present %lld)", (long long)presents);
            done_dev = -1, have_snap = 0;
            return;
        }
        if (!have_snap && ++miss < KG_PATIENCE) {   /* the game's texel copy has not landed yet */
            if (miss == 1)
                hos_log("pad_kbm: SB_UI0_KG_0 not the served art yet, waiting (present %lld)", (long long)presents);
            return;
        }
        __atomic_store_n(&kg_gpu, 0, __ATOMIC_RELEASE);
        hos_log("pad_kbm: SB_UI0_KG_0 moved or freed, re-arming (%#llx, present %lld)", (unsigned long long)gpu,
                (long long)presents);
        return;
    }
    miss = 0;
    const int n = pad_kbm_apply(tex, kbm);
    if (n < 0) return;
    memcpy(snap, tex, KG_SIZE);
    have_snap = 1;
    HOS_WRITTEN(tex, KG_SIZE);   /* whole texture: 256 KiB, one re-upload */
    done_dev = kbm, done_gen = gen;
    __atomic_add_fetch(&applied, 1, __ATOMIC_RELEASE);
    if (++logged <= 64)
        hos_log("pad_kbm: applied %s at present %lld (gen %u, %d blocks%s, swap %u)", kbm ? "kbm" : "pad",
                (long long)presents, gen, n, redo ? ", rebind" : "", logged);
}

void pad_kbm_rt_present(void) {
    __atomic_store_n(&presents, presents + 1, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&kg_gpu, __ATOMIC_ACQUIRE)) return;
    kg_take();
    present_locked();
    kg_drop();
}
