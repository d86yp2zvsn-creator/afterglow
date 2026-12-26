/* nn::swkbd: software keyboard HLE for text entry */
#include "hos.h"
#include "swkbd_text.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int hos_pad_attached(void);   /* nn_hid.c */
void hos_pad_poll_raw(void);  /* nn_hid.c */
void hos_pad_eat_until_release(void);   /* nn_hid.c */
int hos_pads_present(void);   /* nn_hid.c */

#define SWKBD_INITIAL_MAX_U16 257u   /* UTF-16 cap for SetInitialText (matches guideText[257]) */
#define SWKBD_ACK_TIMEOUT_NS 5000000000LL
#define SWKBD_HEARTBEAT_TIMEOUT_NS 15000000000LL

int hos_swkbd_on(void) {   /* HOS_SWKBD=1; nn_hid.c gates its OSK input handling on it */
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("HOS_SWKBD");
        v = e && *e && atoi(e) != 0;
    }
    return v;
}

static char swkbd_initial[1024];
static uint32_t swkbd_preset;
static int swkbd_right_key, swkbd_left_key;

static SRWLOCK swkbd_lk = SRWLOCK_INIT;
static int swkbd_seq, swkbd_pending_seq, swkbd_done, swkbd_result, swkbd_acked;   /* (seq counts prompts: 2^31 never happen) */
static char swkbd_req_initial[1024], swkbd_req_header[512], swkbd_req_sub[512], swkbd_req_guide[1024], swkbd_req_text[1024];
static int swkbd_req_max, swkbd_req_min;   /* UTF-16 units, from ShowKeyboardArg */
static int swkbd_req_kbd;   /* 1: the last input was keyboard/mouse, so the renderer shows a text box */
/* (written by the renderer thread in hos_swkbd_pending, read by the game thread's wait loop) */
static volatile LONG64 swkbd_last_poll_ns;

static void swkbd_copy(char *dst, size_t cap, const char *src) {
    if (!dst || !cap) return;
    if (!src) src = "";
    const size_t n = swkbd_utf8_fit(src, cap - 1);
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* Caller holds swkbd_lk exclusively. */
static int swkbd_take_done(int *result, char *text, size_t cap) {
    if (!swkbd_done) return 0;
    *result = swkbd_result;
    swkbd_copy(text, cap, swkbd_req_text);
    swkbd_done = 0;
    return 1;
}

/* Caller holds swkbd_lk exclusively. A completed request wins over a cancellation reason. */
static int swkbd_cancel_request(int seq, int *result, char *text, size_t cap) {
    if (swkbd_take_done(result, text, cap)) return 2;
    if (swkbd_pending_seq != seq) return 0;
    swkbd_pending_seq = 0;
    swkbd_acked = 0;
    swkbd_done = 0;
    *result = SWKBD_RESULT_CANCELED;
    if (text && cap) text[0] = 0;
    return 1;
}

int hos_swkbd_pending(void) {
    if (!hos_swkbd_on()) return 0;
    InterlockedExchange64(&swkbd_last_poll_ns, (LONG64)hos_now_ns());
    AcquireSRWLockShared(&swkbd_lk);
    const int seq = swkbd_pending_seq;
    ReleaseSRWLockShared(&swkbd_lk);
    return seq;
}

int hos_swkbd_request(char *initial, size_t initial_cap, char *header, size_t header_cap,
                      char *sub, size_t sub_cap, char *guide, size_t guide_cap, int *len_max, int *len_min, int *keyboard) {
    AcquireSRWLockExclusive(&swkbd_lk);
    const int seq = swkbd_pending_seq;
    if (seq) swkbd_acked = 1;
    swkbd_copy(initial, initial_cap, swkbd_req_initial);
    swkbd_copy(header, header_cap, swkbd_req_header);
    swkbd_copy(sub, sub_cap, swkbd_req_sub);
    swkbd_copy(guide, guide_cap, swkbd_req_guide);
    *len_max = swkbd_req_max;
    *len_min = swkbd_req_min;
    *keyboard = swkbd_req_kbd;
    ReleaseSRWLockExclusive(&swkbd_lk);
    return seq;
}

void hos_swkbd_finish(int seq, int result, const char *text) {
    AcquireSRWLockExclusive(&swkbd_lk);
    if (swkbd_seq_ok(swkbd_pending_seq, seq)) {   /* (a late finish of a canceled request is not the next one's) */
        swkbd_result = result;
        swkbd_copy(swkbd_req_text, sizeof swkbd_req_text, text);
        swkbd_done = 1;
        swkbd_pending_seq = 0;
    }
    ReleaseSRWLockExclusive(&swkbd_lk);
}

void hos_swkbd_style(int seq, int keyboard) {
    AcquireSRWLockExclusive(&swkbd_lk);
    if (swkbd_seq_ok(swkbd_pending_seq, seq)) swkbd_req_kbd = keyboard != 0;
    ReleaseSRWLockExclusive(&swkbd_lk);
}

HLE(_ZN2nn5swkbd10MakePresetEPNS0_14KeyboardConfigENS0_6PresetE) {
    uint64_t config_gva = ARG(0);
    uint32_t preset = (uint32_t)ARG(1);
    if (hos_swkbd_on()) swkbd_preset = preset;
    hos_log("swkbd: MakePreset(config=%#llx, preset=%u)", (unsigned long long)config_gva, preset);
}

HLE(_ZN2nn5swkbd25SetRightOptionalSymbolKeyEPNS0_14KeyboardConfigEDs) {
    if (hos_swkbd_on()) swkbd_right_key = (int)ARG(1);
    hos_log("swkbd: SetRightOptionalSymbolKey(key=%u)", (unsigned int)ARG(1));
}

HLE(_ZN2nn5swkbd24SetLeftOptionalSymbolKeyEPNS0_14KeyboardConfigEDs) {
    if (hos_swkbd_on()) swkbd_left_key = (int)ARG(1);
    hos_log("swkbd: SetLeftOptionalSymbolKey(key=%u)", (unsigned int)ARG(1));
}

HLE(_ZN2nn5swkbd25GetRequiredWorkBufferSizeEb) {
    hos_log("swkbd: GetRequiredWorkBufferSize(%d) -> 0x1000", (int)ARG(0));
    RET(0x1000);
}

HLE(_ZN2nn5swkbd27GetRequiredStringBufferSizeEv) {
    hos_log("swkbd: GetRequiredStringBufferSize() -> 0x1000");
    RET(0x1000);
}

HLE(_ZN2nn5swkbd14SetInitialTextEPNS0_15ShowKeyboardArgEPKDs) {
    hos_log("swkbd: SetInitialText(arg=%#llx, text=%#llx)", (unsigned long long)ARG(0), (unsigned long long)ARG(1));
    if (hos_swkbd_on()) {
        const uint64_t gva = ARG(1);
        swkbd_initial[0] = 0;
        if (gva && GP(gva))
            swkbd_utf16_to_utf8((const uint16_t *)GP(gva), SWKBD_INITIAL_MAX_U16, swkbd_initial, sizeof swkbd_initial);
    }
}

HLE(_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE) {
    uint64_t str_gva = ARG(0);
    uint64_t ptr = 0, buf_size = 0;
    if (str_gva && GP(str_gva)) {
        const uint64_t *so = (const uint64_t *)GP(str_gva);
        ptr = so[0];
        buf_size = so[1];
    }
    if (!hos_swkbd_on()) {
        const char *name = getenv("HOS_SWKBD_TEXT");
        if (!name || !*name) {
            name = "Hunter";
        }

        uint16_t *buf = NULL;
        if (str_gva && GP(str_gva)) {
            const uint64_t dest_gva = *(const uint64_t *)GP(str_gva);
            if (dest_gva != 0 && dest_gva != str_gva) buf = (uint16_t *)GP(dest_gva);
            else buf = (uint16_t *)GP(str_gva);
        }
        const size_t cap = swkbd_u16_cap(buf_size);
        if (buf && cap) {
            size_t i = 0;
            while (name[i] && i + 1 < cap) {
                buf[i] = (uint16_t)(uint8_t)name[i];
                i++;
            }
            buf[i] = 0;
        }

        hos_log("swkbd: ShowKeyboard -> \"%s\" (ResultSuccess)", name);
        RET(0);
        return;
    }

    const uint64_t arg_gva = ARG(1);
    char header[512] = {0}, sub[512] = {0}, guide[1024] = {0};
    const uint8_t *arg = (arg_gva && GP(arg_gva)) ? (const uint8_t *)GP(arg_gva) : NULL;
    if (arg) {
        swkbd_utf16_to_utf8((const uint16_t *)(arg + 36), 65, header, sizeof header);
        swkbd_utf16_to_utf8((const uint16_t *)(arg + 166), 129, sub, sizeof sub);
        swkbd_utf16_to_utf8((const uint16_t *)(arg + 424), 257, guide, sizeof guide);
    }
    /* stringLenMax/Min (libnx SwkbdArgCommon, 0x3AC/0x3B0), in UTF-16 units; 0 max: the String's room */
    const size_t room = swkbd_u16_cap(buf_size) ? swkbd_u16_cap(buf_size) - 1 : 0;
    const uint32_t arg_max = arg ? *(const uint32_t *)(arg + 0x3AC) : 0, arg_min = arg ? *(const uint32_t *)(arg + 0x3B0) : 0;
    const int len_max = (int)(arg_max && arg_max < room ? arg_max : room);
    const int len_min = (int)(arg_min < (uint32_t)len_max ? arg_min : (uint32_t)len_max);
    hos_log("swkbd: text length max %u min %u (in force: %d..%d)", arg_max, arg_min, len_min, len_max);

    static int logged;
    if (!logged) {
        logged = 1;
        hos_log("swkbd: TID %p (%s) String {ptr=%#llx, bufSize=%llu} header=\"%s\" sub=\"%s\" guide=\"%s\" initial=\"%s\" preset=%u right=%d left=%d",
                (void *)hos_self(), hos_thread_name(hos_self()), (unsigned long long)ptr, (unsigned long long)buf_size,
                header, sub, guide, swkbd_initial, (unsigned)swkbd_preset, swkbd_right_key, swkbd_left_key);
    }

    const char *fallback = getenv("HOS_SWKBD_TEXT");
    if (!fallback || !*fallback) fallback = "Hunter";
    int result = 0;
    char text[1024];
    swkbd_copy(text, sizeof text, fallback);
    /* the last device decides, as the button prompts do: a pad gets the grid, keyboard/mouse the text box */
    const int kbd = !hos_pad_attached();
    hos_log("swkbd: input style %s", kbd ? "text box (keyboard)" : "grid (controller)");
    {
        AcquireSRWLockExclusive(&swkbd_lk);
        const int seq = ++swkbd_seq;
        swkbd_pending_seq = seq;
        swkbd_done = 0;
        swkbd_result = 0;
        swkbd_acked = 0;
        swkbd_copy(swkbd_req_initial, sizeof swkbd_req_initial, swkbd_initial);
        swkbd_copy(swkbd_req_header, sizeof swkbd_req_header, header);
        swkbd_copy(swkbd_req_sub, sizeof swkbd_req_sub, sub);
        swkbd_copy(swkbd_req_guide, sizeof swkbd_req_guide, guide);
        swkbd_req_max = len_max;
        swkbd_req_min = len_min;
        swkbd_req_kbd = kbd;
        swkbd_req_text[0] = 0;
        InterlockedExchange64(&swkbd_last_poll_ns, (LONG64)hos_now_ns());
        ReleaseSRWLockExclusive(&swkbd_lk);
        const int64_t deadline = hos_now_ns() + SWKBD_ACK_TIMEOUT_NS;
        int got = 0;
        int grid_had_pad = 0;   /* a pad was counted while the grid was up */
        for (;;) {
            /* the game calls no read_input() while it waits here (thread SoftwareKeyboard.ShowKeyboard): keep
               pad_raw_now fresh for menu_tick. pads_read throttles itself to one read per 2 ms. */
            hos_pad_poll_raw();
            int done_now = 0;
            int acked = 0;
            AcquireSRWLockExclusive(&swkbd_lk);
            if (swkbd_take_done(&result, text, sizeof text)) done_now = 1;
            else acked = swkbd_acked;
            ReleaseSRWLockExclusive(&swkbd_lk);
            if (done_now) {
                got = 1;
                break;
            }
            const int64_t now = hos_now_ns();
            if (acked) {
                const int64_t last_poll = (int64_t)InterlockedCompareExchange64(&swkbd_last_poll_ns, 0, 0);
                if (last_poll && now - last_poll >= SWKBD_HEARTBEAT_TIMEOUT_NS) {
                    AcquireSRWLockExclusive(&swkbd_lk);
                    const int cr = swkbd_cancel_request(seq, &result, text, sizeof text);
                    ReleaseSRWLockExclusive(&swkbd_lk);
                    if (cr == 2) {
                        got = 1;
                        break;
                    }
                    if (cr == 1) {
                        got = 1;
                        hos_log("swkbd: renderer stopped polling for %lld ms; canceling",
                                (long long)((now - last_poll) / 1000000LL));
                        break;
                    }
                    Sleep(1);
                    continue;
                }
            }
            if (!acked && now >= deadline) {
                AcquireSRWLockExclusive(&swkbd_lk);
                if (swkbd_take_done(&result, text, sizeof text)) {
                    ReleaseSRWLockExclusive(&swkbd_lk);
                    got = 1;
                    break;
                }
                if (swkbd_pending_seq == seq) {
                    swkbd_pending_seq = 0;
                    swkbd_acked = 0;
                    swkbd_done = 0;
                }
                ReleaseSRWLockExclusive(&swkbd_lk);
                hos_log("swkbd: overlay timed out waiting for the menu; using fallback text");
                break;
            }
            AcquireSRWLockShared(&swkbd_lk);
            const int shown_kbd = swkbd_req_kbd;   /* (the overlay may have switched the box to the grid) */
            ReleaseSRWLockShared(&swkbd_lk);
            /* only the grid needs the pad (the box has the keys), and only a drop cancels: a grid with no pad we can
               count (a scripted press, an unseen device) stays until Esc, MINUS or CANCEL */
            if (swkbd_pad_drop(shown_kbd, shown_kbd ? 0 : hos_pads_present(), &grid_had_pad)) {
                AcquireSRWLockExclusive(&swkbd_lk);
                const int cr = swkbd_cancel_request(seq, &result, text, sizeof text);
                ReleaseSRWLockExclusive(&swkbd_lk);
                if (cr == 2) {
                    got = 1;
                    break;
                }
                if (cr == 1) {
                    got = 1;
                    hos_log("swkbd: controller count dropped to 0 while waiting for input; canceling");
                    break;
                }
                Sleep(1);
                continue;
            }
            Sleep(1);
        }
        if (!got) {
            result = 0;
            swkbd_copy(text, sizeof text, fallback);
        }
        /* the DONE/CANCEL button is often still held when WaitThread returns: keep it out of the game's
           first read_input() (read_input's after_menu swallows it until it is released). */
        hos_pad_eat_until_release();
    }

    if (str_gva && ptr) {
        uint16_t *dst = (uint16_t *)GP(ptr);
        const size_t cap = (size_t)len_max + 1;   /* (the overlay keeps to it; the fallback text too) */
        if (dst && swkbd_u16_cap(buf_size)) {
            if (result == SWKBD_RESULT_CANCELED) dst[0] = 0;
            else swkbd_utf8_to_utf16(text, dst, cap);
        }
    }
    hos_log("swkbd: ShowKeyboard -> result=%#x \"%s\" (String ptr=%#llx bufSize=%llu)", result, text,
            (unsigned long long)ptr, (unsigned long long)buf_size);
    swkbd_initial[0] = 0;
    swkbd_preset = 0;
    swkbd_right_key = swkbd_left_key = 0;
    RET(result);
}
