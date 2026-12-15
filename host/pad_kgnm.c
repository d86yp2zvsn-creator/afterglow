/* pad_kgnm.c: IN79 -- hooks the other five MENU_Icon/HtmlKeyGuide formatters and the shared variadic formatter
   f_80977620 to log (HOS_PAD_KGLOG) and remap (HOS_PAD_SPLIT + HOS_PAD_KGMAP) icon ids; every hook returns 0. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "pad_kgnm.h"
#include "pad_kgmap.h"
#include "pad_ctx.h"
#include "pad_lastdev.h"

/* the icon-name formats, absolute guest addresses (g_module_base is 0: the image is mapped at its link address) */
#define NM_FMT_I05D    0x84b641a0ULL   /* "MENU_Icon_%05d"     -- IN78's f_80978b00, hooked in pad_kgmap.c */
#define NM_FMT_ID      0x84b4882aULL   /* "MENU_Icon_%d"       -- f_8097b1a0 */
#define NM_FMT_IDH4K   0x84b5396eULL   /* "MENU_Icon_%d_h4k"   -- f_8097b7e0 */
#define NM_FMT_I05DH4K 0x84b32e6cULL   /* "MENU_Icon_%05d_h4k" -- f_80978840 (and f_813a6220's markup) */
/* the TIF/sprite URL wrappers: a name only becomes a texture through one of these, so logging their %s (x2) names
   every icon the run actually fetches -- and a name that never shows up here is one that was never loaded. */
#define NM_FMT_TIF_PNG  0x84b288ceULL  /* "W:/PHX/data/Menu/Gameface/Tif/01_Common/SB_Icon_00/%s.png" (f_80979320) */
#define NM_FMT_URL_COMMA 0x84b7de6aULL /* ", url('%s')"  (f_80978d40) */
#define NM_FMT_URL      0x84b99b72ULL  /* "url('%s')"    (f_80978d40) */

static int nm_env_on(const char *name) {
    const char *e = getenv(name);
    char *end = NULL;
    long n;
    if (!e || !*e) return 0;
    n = strtol(e, &end, 0);
    return end && !*end && n != 0;
}
/* (HOS_PAD_KGMAP and HOS_PAD_KGROWS carry a grammar, not 0/1: only presence and a non-empty value mean on.) */
static int nm_env_set(const char *name) { const char *e = getenv(name); return e && *e; }

static int nm_log_knob(void) {
    static int v = -1;
    if (v < 0) v = nm_env_on("HOS_PAD_KGLOG");
    return v;
}

static int nm_remap_knob(void) {
    static int v = -1;
    if (v < 0) v = nm_env_on("HOS_PAD_SPLIT") && nm_env_set("HOS_PAD_KGMAP");
    return v && !pad_kbm_live();
}

/* ---- one line per distinct (function, id, site) ---- */
#define NM_SEEN 256
static struct { uint32_t fn, id, site; uint64_t x1, x2, x8; unsigned n; } nm_seen[NM_SEEN];
static unsigned nm_nseen, nm_calls, nm_over;

static void nm_sib_log(uint32_t fn, uint32_t id, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x8, uint32_t site) {
    unsigned i;
    nm_calls++;
    for (i = 0; i < nm_nseen; i++)
        if (nm_seen[i].fn == fn && nm_seen[i].id == id && nm_seen[i].site == site) { nm_seen[i].n++; return; }
    if (nm_nseen >= NM_SEEN) {
        if (!nm_over++) hos_log("pad_kgnm: sib log full (%u distinct pairs), further pairs not printed", NM_SEEN);
        return;
    }
    nm_seen[nm_nseen].fn = fn, nm_seen[nm_nseen].id = id, nm_seen[nm_nseen].site = site;
    nm_seen[nm_nseen].x1 = x1, nm_seen[nm_nseen].x2 = x2, nm_seen[nm_nseen].x8 = x8, nm_seen[nm_nseen].n = 1;
    nm_nseen++;
    hos_log("pad_kgnm: sib %08x id %u (0x%x) x0 %#llx x1 %#llx x2 %#llx x8 %#llx site 0x%08x [calls %u]",
            fn, id, id, (unsigned long long)x0, (unsigned long long)x1, (unsigned long long)x2,
            (unsigned long long)x8, site, nm_calls);
}

/* ---- one line per distinct (icon name, id, site) at the shared formatter ---- */
#define NM_FMT_SEEN 256
static struct { uint32_t fmt, id, site; unsigned n; } nm_fmt[NM_FMT_SEEN];
static unsigned nm_nfmt;

static void nm_fmt_log(uint32_t fmt, uint32_t id, uint32_t site) {
    unsigned i;
    for (i = 0; i < nm_nfmt; i++)
        if (nm_fmt[i].fmt == fmt && nm_fmt[i].id == id && nm_fmt[i].site == site) { nm_fmt[i].n++; return; }
    if (nm_nfmt >= NM_FMT_SEEN) {
        if (!nm_over++) hos_log("pad_kgnm: fmt log full (%u distinct triples), further triples not printed", NM_FMT_SEEN);
        return;
    }
    nm_fmt[nm_nfmt].fmt = fmt, nm_fmt[nm_nfmt].id = id, nm_fmt[nm_nfmt].site = site, nm_fmt[nm_nfmt].n = 1;
    nm_nfmt++;
    hos_log("pad_kgnm: fmt %s id %u (0x%x) site 0x%08x", fmt == 0x84b641a0u ? "MENU_Icon_%05d" :
            fmt == 0x84b4882au ? "MENU_Icon_%d" : fmt == 0x84b5396eu ? "MENU_Icon_%d_h4k" :
            "MENU_Icon_%05d_h4k", id, id, site);
}

/* the id argument of the three x0 formatters, remapped when asked */
static void nm_sib_remap(uint32_t fn, uint64_t *arg, uint32_t site) {
    const uint32_t id = (uint32_t)*arg, to = pad_kgmap_remap(id, site);
    if (to != id) {
        *arg = (uint64_t)to;   /* low 32 bits: the formatter tests bit 31 for its none case */
        hos_log("pad_kgnm: remap %08x id %u -> %u at site 0x%08x", fn, id, to, site);
    }
}

/* 0x8097b1a0: "MENU_Icon_%d". entry x0 = id, x8 = out object. */
ENTRY_HOOK(0x8097b1a0) {
    static int live;
    const uint32_t site = (uint32_t)c->x[30];
    if (!live) { live = 1; hos_log("pad_kgnm: sib hook live (MENU_Icon_%%d 0x8097b1a0)"); }
    if (nm_log_knob()) nm_sib_log(0x8097b1a0u, (uint32_t)c->x[0], c->x[0], c->x[1], c->x[2], c->x[8], site);
    if (nm_remap_knob()) nm_sib_remap(0x8097b1a0u, &c->x[0], site);
    return 0;
}

/* 0x8097b7e0: "MENU_Icon_%d_h4k". entry x0 = id, x8 = out object. */
ENTRY_HOOK(0x8097b7e0) {
    static int live;
    const uint32_t site = (uint32_t)c->x[30];
    if (!live) { live = 1; hos_log("pad_kgnm: sib hook live (MENU_Icon_%%d_h4k 0x8097b7e0)"); }
    if (nm_log_knob()) nm_sib_log(0x8097b7e0u, (uint32_t)c->x[0], c->x[0], c->x[1], c->x[2], c->x[8], site);
    if (nm_remap_knob()) nm_sib_remap(0x8097b7e0u, &c->x[0], site);
    return 0;
}

/* 0x80978840: "MENU_Icon_%05d_h4k". entry x0 = id, x8 = out object. (f_80978b00 calls it with the same id.) */
ENTRY_HOOK(0x80978840) {
    static int live;
    const uint32_t site = (uint32_t)c->x[30];
    if (!live) { live = 1; hos_log("pad_kgnm: sib hook live (MENU_Icon_%%05d_h4k 0x80978840)"); }
    if (nm_log_knob()) nm_sib_log(0x80978840u, (uint32_t)c->x[0], c->x[0], c->x[1], c->x[2], c->x[8], site);
    if (nm_remap_knob()) nm_sib_remap(0x80978840u, &c->x[0], site);
    return 0;
}

/* 0x813a6220: the 4208-byte markup builder (hands "MENU_Icon_%05d_h4k" to its helpers, calls f_80978840). entry
   x0 and x1 are both live; log both and the site -- this one has no single id argument to rewrite. */
ENTRY_HOOK(0x813a6220) {
    static int live;
    const uint32_t site = (uint32_t)c->x[30];
    if (!live) { live = 1; hos_log("pad_kgnm: sib hook live (markup builder 0x813a6220)"); }
    if (nm_log_knob()) nm_sib_log(0x813a6220u, (uint32_t)c->x[0], c->x[0], c->x[1], c->x[2], c->x[8], site);
    return 0;
}

/* IN82: guest UTF-16 strings, checked against gen/a64.h's 512 GB 64-bit window (A64_ADDR64 masks TBI tags).
   [0,HOS_SYSTEM_BASE) and [0x07000000,0x80000000) are PROT_NONE, so a read must also fit its own span. */
#define NM_SYSTEM_END 0x07000000ULL
static uint64_t nm_addr(const uint64_t p) { return p & 0x00FFFFFFFFFFFFFFULL; }

static int nm_guest_ok(const uint64_t p, const uint64_t len) {
    const uint64_t a = nm_addr(p);
    uint64_t end;
    if (a < HOS_SYSTEM_BASE) return 0;
    if (a >= NM_SYSTEM_END && a < 0x80000000ULL) return 0;
    if (a >= HOS_SPACE_END) return 0;
    end = a < 0x80000000ULL ? NM_SYSTEM_END : HOS_SPACE_END;
    return len <= end - a;
}

static void nm_u16(Ctx *c, char *out, const size_t outsz, const uint64_t p, size_t want) {
    size_t i;
    if (!p || !nm_guest_ok(p, (uint64_t)want * 2)) { snprintf(out, outsz, "<%#llx>", (unsigned long long)p); return; }
    if (want > outsz - 1) want = outsz - 1;
    for (i = 0; i < want; i++) {
        const unsigned ch = (unsigned)recomp_load16(c, p + (uint64_t)i * 2);
        if (!ch) break;
        out[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
    }
    out[i] = 0;
}

/* ---- the URL wrappers: one line per distinct (format, name, site) ---- */
#define NM_TIF_SEEN 64
static struct { uint32_t fmt, site; char name[44]; unsigned n; } nm_tif[NM_TIF_SEEN];
static unsigned nm_ntif, nm_tif_calls, nm_tif_over;

static void nm_tif_log(Ctx *c, const uint64_t fmt, const uint32_t site) {
    char name[44];
    unsigned i;
    nm_tif_calls++;
    nm_u16(c, name, sizeof name, c->x[2], 40);   /* x2 = the name handed to "%s" */
    for (i = 0; i < nm_ntif; i++)
        if (nm_tif[i].fmt == (uint32_t)fmt && nm_tif[i].site == site && strcmp(nm_tif[i].name, name) == 0) {
            nm_tif[i].n++;
            return;
        }
    if (nm_ntif >= NM_TIF_SEEN) {
        if (!nm_tif_over++) hos_log("pad_kgnm: tif log full (%u distinct), further names not printed", NM_TIF_SEEN);
        return;
    }
    nm_tif[nm_ntif].fmt = (uint32_t)fmt, nm_tif[nm_ntif].site = site, nm_tif[nm_ntif].n = 1;
    snprintf(nm_tif[nm_ntif].name, sizeof nm_tif[nm_ntif].name, "%s", name);
    nm_ntif++;
    hos_log("pad_kgnm: tif %s name \"%s\" site 0x%08x x0 %#llx [call %u]",
            fmt == NM_FMT_TIF_PNG ? "png" : fmt == NM_FMT_URL_COMMA ? "url," : "url", name, site,
            (unsigned long long)c->x[0], nm_tif_calls);
}

/* 0x80977620: the shared variadic formatter. Only calls that format an icon name are logged or remapped, so this
   hook fires for any producer of "MENU_Icon_*", whoever calls it. Its first icon-name call also arms the log. */
ENTRY_HOOK(0x80977620) {
    const uint64_t f = c->x[1];
    static int live;
    uint32_t id;
    if (f == NM_FMT_TIF_PNG || f == NM_FMT_URL_COMMA || f == NM_FMT_URL) {   /* the URL wrappers: x2 = the name */
        if (nm_log_knob()) nm_tif_log(c, f, (uint32_t)c->x[30]);
        return 0;                                                          /* read only, never remapped */
    }
    if (f != NM_FMT_I05D && f != NM_FMT_ID && f != NM_FMT_IDH4K && f != NM_FMT_I05DH4K) return 0;
    if (!live) { live = 1; hos_log("pad_kgnm: fmt hook live (icon name formatted through 0x80977620)"); }
    id = (uint32_t)c->x[2];
    if (nm_log_knob()) nm_fmt_log((uint32_t)f, id, (uint32_t)c->x[30]);
    if (nm_remap_knob()) {
        const uint32_t to = pad_kgmap_remap(id, (uint32_t)c->x[30]);
        if (to != id) {
            c->x[2] = (uint64_t)to;
            hos_log("pad_kgnm: remap fmt %#llx id %u -> %u at site 0x%08x", (unsigned long long)f, id, to,
                    (uint32_t)c->x[30]);
        }
    }
    return 0;
}

/* 0x81a2be18: the slot copier. x0 = the destination slot (+0/+64/+128), x1 = the source string object {data +0,
   size +24}; read only, it names every string the drawer appends, and the slot plus the site separate them. */
#define NM_COPY_SEEN 64
#define NM_COPY_LINES 600
#define NM_COPY_REPORT 200
static struct { uint32_t site, slot, size; char s[36]; unsigned n; } nm_copy[NM_COPY_SEEN];
static unsigned nm_ncopy, nm_copy_calls, nm_copy_over;

static const char *nm_slot_name(const uint32_t slot) {
    return slot == 0 ? "slot0" : slot == 64 ? "slot1" : slot == 128 ? "slot2" : "other";
}

static void nm_copy_log(Ctx *c) {
    const uint64_t dst = c->x[0], srcp = c->x[1];
    const uint32_t site = (uint32_t)c->x[30], slot = (uint32_t)(dst & 0xff);
    uint64_t sp = 0;
    uint32_t size = 0;
    char s[36];
    unsigned i;
    int dup = 0;
    nm_copy_calls++;
    if (srcp && nm_guest_ok(srcp, 40)) {   /* the string object: data ptr +0, size +24 */
        sp = recomp_load64(c, srcp);
        size = (uint32_t)recomp_load32(c, srcp + 24);
    }
    nm_u16(c, s, sizeof s, sp, 32);
    for (i = 0; i < nm_ncopy; i++)
        if (nm_copy[i].site == site && nm_copy[i].slot == slot && nm_copy[i].size == size &&
            strcmp(nm_copy[i].s, s) == 0) {
            nm_copy[i].n++;
            dup = 1;
            break;
        }
    if (!dup && nm_ncopy < NM_COPY_SEEN) {
        nm_copy[nm_ncopy].site = site, nm_copy[nm_ncopy].slot = slot, nm_copy[nm_ncopy].size = size;
        nm_copy[nm_ncopy].n = 1;
        snprintf(nm_copy[nm_ncopy].s, sizeof nm_copy[nm_ncopy].s, "%s", s);
        nm_ncopy++;
        hos_log("pad_kgnm: copy #%u new: %s (off %u) size %u chars \"%s\" dst %#llx src %#llx site 0x%08x [call %u]",
                nm_ncopy, nm_slot_name(slot), slot, size, s, (unsigned long long)dst, (unsigned long long)srcp, site,
                nm_copy_calls);
        return;
    }
    if (!dup && nm_ncopy >= NM_COPY_SEEN && !nm_copy_over++)
        hos_log("pad_kgnm: copy log full (%u distinct), further new tuples are counted only", NM_COPY_SEEN);
    if (nm_copy_calls <= NM_COPY_LINES)
        hos_log("pad_kgnm: copy %s (off %u) size %u chars \"%s\" site 0x%08x [call %u]", nm_slot_name(slot), slot,
                size, s, site, nm_copy_calls);
    if (nm_copy_calls % NM_COPY_REPORT == 0)
        hos_log("pad_kgnm: copy report calls %u distinct %u", nm_copy_calls, nm_ncopy);
}

ENTRY_HOOK(0x81a2be18) {
    if (nm_log_knob()) nm_copy_log(c);
    return 0;
}

/* IN89: the Html key-guide path -- f_81060ce0 (HtmlKeyGuideIcon) and f_81061004 (HtmlKeyAssignIcon) hand
   f_81a2c140 the two u32 they read through their x0 pointer; log both words and the caller. */
#define KGK_SEEN 192
static struct { uint32_t tag, a, b, site; unsigned n; } kgk_seen[KGK_SEEN];
static unsigned kgk_n, kgk_calls, kgk_full;

/* IN92: a trigger file (HOS_PAD_KGON, default "kgcode.on" in the game cwd) gates the kgcode log; each 0->1
   edge clears the dedup table and the call count, so one run can isolate gameplay / pause / settings / tutorial. */
static int kgk_gate(void) {
    static int state = -1;
    static uint64_t last_ms;
    struct timespec ts;
    struct stat st;
    static const char *path;
    if (!path) path = getenv("HOS_PAD_KGON");
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    if (now == last_ms) return state == 1;
    last_ms = now;
    if (stat(path ? path : "kgcode.on", &st) == 0) {
        if (state != 1) { state = 1; kgk_n = 0, kgk_full = 0, kgk_calls = 0; hos_log("pad_kgnm: kgcode gate ON (%s) table and count cleared, calls=%u", path ? path : "kgcode.on", kgk_calls); }
    } else if (state != 0) {
        if (state == 1) hos_log("pad_kgnm: kgcode gate OFF (table cleared) calls=%u", kgk_calls);
        state = 0, kgk_n = 0, kgk_full = 0;
    }
    return state == 1;
}

static void kgk_log(uint32_t tag, uint32_t a, uint32_t b, uint32_t site) {
    unsigned i;
    kgk_calls++;
    for (i = 0; i < kgk_n; i++)
        if (kgk_seen[i].tag == tag && kgk_seen[i].a == a && kgk_seen[i].b == b && kgk_seen[i].site == site) {
            kgk_seen[i].n++; return;
        }
    if (kgk_n >= KGK_SEEN) {
        if (!kgk_full++) hos_log("pad_kgnm: kgcode log full (%u distinct), further pairs not printed", KGK_SEEN);
        return;
    }
    kgk_seen[kgk_n].tag = tag, kgk_seen[kgk_n].a = a, kgk_seen[kgk_n].b = b, kgk_seen[kgk_n].site = site;
    kgk_seen[kgk_n].n = 1, kgk_n++;
    hos_log("pad_kgnm: kgcode %c code0 %u (0x%x) code1 %u (0x%x) site 0x%08x [calls %u]",
            (char)tag, a, a, b, b, site, kgk_calls);
}

/* the two u32 the html builders read through x0 (guest memory: recomp_load32, never a host dereference) */
static void kgk_ptr(uint32_t tag, Ctx *c, uint64_t p, uint32_t site) {
    if (!p || (p & 3) != 0 || !nm_guest_ok(p, 8)) {
        hos_log("pad_kgnm: kgcode %c ptr %#llx is not readable guest memory (site 0x%08x)",
                (char)tag, (unsigned long long)p, site);
        return;
    }
    kgk_log(tag, (uint32_t)recomp_load32(c, p), (uint32_t)recomp_load32(c, p + 4), site);
}

/* 0x81a2c140: x0 = key code -> the key-guide string (binary search over the 16-byte table). (IN96) the code here is
   a produced code, so kgr_map below remaps it by producing site; HOS_PAD_KGROWS="site:from:to;..." is the override. */
static uint32_t kgr_caller(Ctx *c) {
    const uint32_t site = (uint32_t)c->x[30];
    if (site == 0x8106103cu || site == 0x81061070u || site == 0x81061158u) {
        const uint64_t fp = c->x[29] + 8;
        if (nm_guest_ok(fp, 8)) return (uint32_t)recomp_load64(c, fp);
    }
    return site;
}
/* (IN96) produced-code rows {site, from, to}: keyed on the producing site, one per code a run has named. */
#define KGR_MAX 16
#define KGR_N ((int)(sizeof kgr_builtin / sizeof kgr_builtin[0]))
#define KGR_S ((int)(sizeof kgr_split / sizeof kgr_split[0]))
static const struct { uint32_t site, from, to; } kgr_builtin[] = {
    {0, 0, 0},   /* inert: add {site, from, to} once a run has named the produced code */
};
/* IN94a's measured key-code swaps (caller-keyed), proven in IN94b/V1/V2: HOS_PAD_SPLIT=1 must keep them. */
static const struct { uint32_t site, from, to; } kgr_split[] = {
    {0x81347cc4u, 100001u, 100002u}, {0x81347cc4u, 100002u, 100001u},
    {0x81347cc4u, 100010u, 100011u}, {0x81347cc4u, 100011u, 100010u},
    {0x813451e8u, 100001u, 100002u}, {0x813451e8u, 100002u, 100001u},
    {0x813451e8u, 100010u, 100011u}, {0x813451e8u, 100011u, 100010u},
    {0x813453fcu, 100011u, 100010u}, {0x813453fcu, 100010u, 100011u},
};
/* IN105: X<->Y runs in both latches (the tutorial modal reuses the world prompt site). A<->B stays site-keyed: the
   pause footer keeps its letters, and the world action prompt is the one place the pad's A/B needs naming. */
static const struct { uint32_t from, to; } kgr_game_swap[] = {
    {100010u, 100011u}, {100011u, 100010u},
};
/* IN105: A<->B only at f_81d103a0's four K sites (the world action prompt's rows), never at the footer trio or the
   Settings rows, which are not listed here. */
static const struct { uint32_t site, from, to; } kgr_prompt_ab[] = {
    {0x81d10a34u, 100001u, 100002u}, {0x81d10a34u, 100002u, 100001u},
    {0x81d11188u, 100001u, 100002u}, {0x81d11188u, 100002u, 100001u},
    {0x81d112e0u, 100001u, 100002u}, {0x81d112e0u, 100002u, 100001u},
    {0x81d113d4u, 100001u, 100002u}, {0x81d113d4u, 100002u, 100001u},
};
#define KGR_GS ((int)(sizeof kgr_game_swap / sizeof kgr_game_swap[0]))
#define KGR_AB ((int)(sizeof kgr_prompt_ab / sizeof kgr_prompt_ab[0]))
static unsigned char kgr_builtin_logged[KGR_N], kgr_split_logged[KGR_S];
static struct { uint32_t site, from, to; unsigned char logged; } kgr[KGR_MAX];
static int kgr_env_n = -1, kgr_table_live, kgr_split_live;

static void kgr_parse_env(void) {
    char buf[384], *tok, *sv = NULL;
    const char *e = getenv("HOS_PAD_KGROWS");
    kgr_env_n = 0;
    if (!e || !*e || strlen(e) >= sizeof buf) return;
    snprintf(buf, sizeof buf, "%s", e);
    for (tok = strtok_r(buf, ";,", &sv); tok && kgr_env_n < KGR_MAX; tok = strtok_r(NULL, ";,", &sv)) {
        char *a, *b, *d, *s2 = NULL;
        a = strtok_r(tok, ":", &s2), b = strtok_r(NULL, ":", &s2), d = strtok_r(NULL, ":", &s2);
        if (!a || !b || !d) continue;
        kgr[kgr_env_n].site = (uint32_t)strtoul(a, NULL, 0), kgr[kgr_env_n].from = (uint32_t)strtoul(b, NULL, 0);
        kgr[kgr_env_n].to = (uint32_t)strtoul(d, NULL, 0), kgr[kgr_env_n].logged = 0, kgr_env_n++;
    }
    hos_log("pad_kgnm: KGROWS %d entr%s", kgr_env_n, kgr_env_n == 1 ? "y" : "ies");
}
/* (IN104) the frame latch as the remap reads it: -1 the knob is off, 0 gameplay, 1 menu/UI. */
static int kgr_frame(void) { return pad_ctx_on() ? (pad_ctx_menu() ? 1 : 0) : -1; }

/* the two html builders' own f_81a2c140 calls: their pair word was rewritten at the builder's hook, so a gameplay swap
   here would flip it straight back (the A path's three are unwound by kgr_caller; the raw lr is what tells them apart). */
static int kgr_builder_lr(const uint32_t lr) {
    return lr == 0x81060d18u || lr == 0x81060db8u || lr == 0x81060ef0u ||   /* HtmlKeyGuideIcon 0x81060ce0 */
           lr == 0x8106103cu || lr == 0x81061070u || lr == 0x81061158u;      /* HtmlKeyAssignIcon 0x81061004 */
}
/* (IN105) the Settings sites are kgr_split's alone: the pair hook leaves their word raw and the K path applies one
   row, otherwise the pair write and the builder's own K call would cancel each other. */
static int kgr_split_site(const uint32_t site) {
    int i;
    for (i = 0; i < KGR_S; i++)
        if (kgr_split[i].site == site) return 1;
    return 0;
}

/* one line per (site, from): the acceptance reads it next to the kgcode line it explains */
static void kgr_swap_note(const char *what, const uint32_t site, const uint32_t from, const uint32_t to,
                          const int frame) {
    static struct { uint32_t site, from; } seen[32];
    static unsigned n;
    unsigned i;
    for (i = 0; i < n; i++)
        if (seen[i].site == site && seen[i].from == from) return;
    if (n < sizeof seen / sizeof seen[0]) seen[n].site = site, seen[n].from = from, n++;
    hos_log("pad_kgnm: %s site 0x%08x %u -> %u (latch %d)", what, site, from, to, frame);
}

static void kgr_note(const char *how, const uint32_t from, const uint32_t to, const uint32_t site) {
    hos_log("pad_kgnm: remap %s: %u -> %u at site 0x%08x", how, from, to, site);
}

/* (site, from) -> the code to use; pair = 1 on the G/A pair path, which only takes run-named rows. */
static uint32_t kgr_map(const uint32_t site, const uint32_t from, const char *how, const int pair) {
    int i;
    if (!from) return from;   /* the "none" word, not a code */
    if (pad_kbm_live()) return from;   /* (under KBM the cell names key_bind[guest button] in both contexts) */
    if (kgr_env_n < 0) kgr_parse_env();
    for (i = 0; i < kgr_env_n; i++)
        if (kgr[i].site == site && kgr[i].from == from) {
            if (!kgr[i].logged) { kgr[i].logged = 1; kgr_note(how, from, kgr[i].to, site); }
            return kgr[i].to;
        }
    /* (IN97) an env row that matches still wins, above; one that does not no longer hides the built-in tables, so a
       run can test a row while the measured swaps stay live (before: any HOS_PAD_KGROWS setting replaced both). */
    if (!pad_ctx_on()) return from;   /* not latched: the options file is read after the first key-guide call */
    if (!kgr_table_live) {
        int n = 0;
        kgr_table_live = 1;
        for (i = 0; i < KGR_N; i++)
            if (kgr_builtin[i].site) n++;
        hos_log("pad_kgnm: produced-code table: %d row%s (site:from:to)", n, n == 1 ? "" : "s");
    }
    for (i = 0; i < KGR_N; i++)
        if (kgr_builtin[i].site == site && kgr_builtin[i].from == from) {
            if (!kgr_builtin_logged[i]) { kgr_builtin_logged[i] = 1; kgr_note(how, from, kgr_builtin[i].to, site); }
            return kgr_builtin[i].to;
        }
    /* (IN105) the frame rule: X<->Y in either latch, except at the Settings sites (kgr_split owns those) and inside
       the two builders (already rewritten); A<->B in a gameplay frame only, at kgr_prompt_ab's sites. */
    {
        const int frame = kgr_frame();
        if (!kgr_split_site(site) && !kgr_builder_lr(site)) {
            for (i = 0; i < KGR_GS; i++)
                if (kgr_game_swap[i].from == from) {
                    kgr_swap_note("gameplay swap", site, from, kgr_game_swap[i].to, frame);
                    return kgr_game_swap[i].to;
                }
        }
        /* (IN105c, M10) split rows run before the gameplay early return: a Settings row can build at latch 0, and the pair
           hook leaves its word raw, so this builder's K call is the only writer and must see them in either latch. */
        if (!pair)
            for (i = 0; i < KGR_S; i++)
                if (kgr_split[i].site == site && kgr_split[i].from == from) {
                    if (!kgr_split_live) { kgr_split_live = 1; hos_log("pad_kgnm: split rows first hit: A<->B and X<->Y (%d rows)", KGR_S); }
                    if (!kgr_split_logged[i]) { kgr_split_logged[i] = 1; kgr_note(how, from, kgr_split[i].to, site); }
                    return kgr_split[i].to;
                }
        if (frame == 0) {
            for (i = 0; i < KGR_AB; i++)
                if (kgr_prompt_ab[i].site == site && kgr_prompt_ab[i].from == from) {
                    kgr_swap_note("prompt A<->B", site, from, kgr_prompt_ab[i].to, frame);
                    return kgr_prompt_ab[i].to;
                }
            return from;   /* gameplay frame: the menu rows do not apply here */
        }
    }
    return from;
}

/* 0x81a2c140: x0 is the code. */
static void kgr_code(Ctx *c) {
    const uint32_t raw = (uint32_t)c->x[30], site = kgr_caller(c), from = (uint32_t)c->x[0];
    uint32_t to;
    /* (IN105) the builders' own call: the pair word is already rewritten, so a second swap here would cancel it.
       The Settings sites are the exception -- their pair hook writes nothing, kgr_split does the one swap below. */
    if (kgr_builder_lr(raw) && !kgr_split_site(site)) return;
    to = kgr_map(site, from, "K x0", 0);
    if (to != from) c->x[0] = to;
}

/* 0x81060ce0 / 0x81061004: x0 points at the {code0, code1} pair; rewrite whichever word is the produced code. */
static void kgr_pair(Ctx *c, const char tag) {
    const uint64_t p = c->x[0];
    const uint32_t site = (uint32_t)c->x[30];
    char how[24];
    int k;
    if (!p || (p & 3) != 0 || !nm_guest_ok(p, 8)) return;   /* kgk_ptr has already logged an unreadable pointer */
    for (k = 0; k < 2; k++) {
        const uint64_t at = p + (uint64_t)k * 4;
        const uint32_t from = (uint32_t)recomp_load32(c, at);
        uint32_t to;
        if (!from) continue;   /* the "none" word */
        /* (IN97) run-named rows only; log the first pair so an unremapped icon is attributable
           (the split-row log is a first hit, not the table arming). */
        if (pad_ctx_on()) {
            if (kgr_env_n < 0) kgr_parse_env();
            if (!kgr_env_n && kgr_frame() != 0) {
                static int pair_skip;
                if (!pair_skip) {
                    pair_skip = 1;
                    hos_log("pad_kgnm: pair path skips the tables (site 0x%08x, code %u)", site, from);
                }
            }
        }
        snprintf(how, sizeof how, "%c pair word %d", tag, k);
        to = kgr_map(site, from, how, 1);
        if (to != from) recomp_store32(c, at, to);   /* guest memory: never a host dereference */
    }
}

ENTRY_HOOK(0x81a2c140) {
    static int live;
    if (!live) { live = 1; hos_log("pad_kgnm: keycode hook live (0x81a2c140)"); }
    if (nm_log_knob() && kgk_gate()) kgk_log('K', (uint32_t)c->x[0], 0, (uint32_t)c->x[30]);
    kgr_code(c);
    return 0;
}

/* 0x81060ce0: HtmlKeyGuideIcon -- x0 = pointer to the two code words. */
ENTRY_HOOK(0x81060ce0) {
    static int live;
    if (!live) { live = 1; hos_log("pad_kgnm: kgcode hook live (HtmlKeyGuideIcon 0x81060ce0)"); }
    if (nm_log_knob() && kgk_gate()) kgk_ptr('G', c, c->x[0], (uint32_t)c->x[30]);
    kgr_pair(c, 'G');
    return 0;
}

/* 0x81061004: HtmlKeyAssignIcon -- x0 = pointer to the two code words (its calls to f_81a2c140 return to
   0x81061040 / 0x81061070, the two xrefs next to 0x84b2e82c). */
ENTRY_HOOK(0x81061004) {
    static int live;
    if (!live) { live = 1; hos_log("pad_kgnm: kgcode hook live (HtmlKeyAssignIcon 0x81061004)"); }
    if (nm_log_knob() && kgk_gate()) kgk_ptr('A', c, c->x[0], (uint32_t)c->x[30]);
    kgr_pair(c, 'A');
    return 0;
}
