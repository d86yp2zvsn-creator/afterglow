/* pad_kgmap.c: IN78 -- the key-guide letters' icon id is an integer, formatted by f_80978b00 (two direct callers:
   the bind setter, the markup builder); HOS_PAD_KGLOG / HOS_PAD_SPLIT+HOS_PAD_KGMAP log or remap it. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _MSC_VER
#define strtok_r strtok_s
#endif
#include "pad_kgmap.h"
#include "pad_ctx.h"
#include "pad_lastdev.h"

static int kg_env_on(const char *name) {
    const char *e = getenv(name);
    char *end = NULL;
    long n;
    if (!e || !*e) return 0;
    n = strtol(e, &end, 0);
    return end && !*end && n != 0;
}
static int kg_map_set(void) { const char *e = getenv("HOS_PAD_KGMAP"); return e && *e; }
static int kg_log_on(void)   { static int v = -1; if (v < 0) v = kg_env_on("HOS_PAD_KGLOG"); return v; }
static int kg_split_on(void) { static int v = -1; if (v < 0) v = pad_split_on(); return v; }

/* ---- one line per distinct (id, site) pair ---- */
#define KG_SEEN 256
static struct { uint32_t id, site; unsigned n; } kg_seen[KG_SEEN];
static unsigned kg_nseen, kg_calls, kg_overflow;

static void kg_log_seen(uint32_t id, uint32_t site) {
    unsigned i;
    kg_calls++;
    for (i = 0; i < kg_nseen; i++)
        if (kg_seen[i].id == id && kg_seen[i].site == site) { kg_seen[i].n++; return; }
    if (kg_nseen >= KG_SEEN) { kg_overflow++; return; }
    kg_seen[kg_nseen].id = id, kg_seen[kg_nseen].site = site, kg_seen[kg_nseen].n = 1, kg_nseen++;
    hos_log("pad_kgmap: kgicon id %u (0x%x) site 0x%08x  [call %u]", id, id, site, kg_calls);
}

/* ---- HOS_PAD_KGMAP ---- */
#define KG_MAP 32
static struct { uint32_t site, from, to; int any_site, any_from, fired; } kg_map[KG_MAP];
static int kg_nmap = -1;

static int kg_num(const char *s, uint32_t *out) {
    char *end = NULL;
    unsigned long long v;
    if (!s || !*s) return 0;
    v = strtoull(s, &end, 0);
    if (end == s || *end) return 0;
    *out = (uint32_t)v;
    return 1;
}

static void kg_parse(void) {
    const char *s = getenv("HOS_PAD_KGMAP");
    char buf[512], *tok, *save = NULL;
    kg_nmap = 0;
    if (!s || strlen(s) >= sizeof buf) { hos_log("pad_kgmap: KGMAP empty or too long -- no remap"); return; }
    snprintf(buf, sizeof buf, "%s", s);
    for (tok = strtok_r(buf, ";,", &save); tok && kg_nmap < KG_MAP; tok = strtok_r(NULL, ";,", &save)) {
        char *a, *b, *c, *sv = NULL;
        a = strtok_r(tok, ":", &sv);
        b = strtok_r(NULL, ":", &sv);
        c = strtok_r(NULL, ":", &sv);
        if (!a || !b || !c) { hos_log("pad_kgmap: KGMAP token '%s' is not site:from:to -- ignored", tok); continue; }
        kg_map[kg_nmap].any_site = (strcmp(a, "any") == 0 || strcmp(a, "*") == 0);
        kg_map[kg_nmap].any_from = (strcmp(b, "any") == 0 || strcmp(b, "*") == 0);
        if (!kg_map[kg_nmap].any_site && !kg_num(a, &kg_map[kg_nmap].site)) { hos_log("pad_kgmap: bad site '%s'", a); continue; }
        if (!kg_map[kg_nmap].any_from && !kg_num(b, &kg_map[kg_nmap].from)) { hos_log("pad_kgmap: bad id '%s'", b); continue; }
        if (!kg_num(c, &kg_map[kg_nmap].to)) { hos_log("pad_kgmap: bad target '%s'", c); continue; }
        kg_map[kg_nmap].fired = 0;
        kg_nmap++;
    }
    hos_log("pad_kgmap: KGMAP %d entr%s", kg_nmap, kg_nmap == 1 ? "y" : "ies");
}

static uint32_t kg_remap(uint32_t id, uint32_t site) {
    int i;
    if (kg_nmap < 0) kg_parse();
    for (i = 0; i < kg_nmap; i++) {
        if (!kg_map[i].any_site && kg_map[i].site != site) continue;
        if (!kg_map[i].any_from && kg_map[i].from != id) continue;
        if (!kg_map[i].fired++)
            hos_log("pad_kgmap: kgmap id %u -> %u at site 0x%08x", id, kg_map[i].to, site);
        return kg_map[i].to;
    }
    return id;
}

/* 0x80978b00: x0 = icon id -> "MENU_Icon_%05d" (the only id-to-name formatter; two call sites). */
ENTRY_HOOK(0x80978b00) {
    static int live;
    const uint32_t id = (uint32_t)c->x[0], site = (uint32_t)c->x[30];
    if (!live) { live = 1; hos_log("pad_kgmap: hook live (kgicon 0x80978b00, bind 0x81232b4c)"); }
    if (kg_log_on()) kg_log_seen(id, site);
    if (kg_split_on() && kg_map_set() && !pad_kbm_live()) {
        const uint32_t to = kg_remap(id, site);
        if (to != id) c->x[0] = (uint64_t)to;   /* low 32 bits: the function tests bit 31 for its none case */
    }
    return 0;
}

/* 0x81232b4c: the bind setter ([obj+88] = x1). One line per distinct (value, site): the five call sites'
   roles are what this names, and the id it later formats shows up on the kgicon line for site 0x81232ba8. */
static struct { uint32_t val, site; unsigned n; } kg_bind[64];
static unsigned kg_nbind;
ENTRY_HOOK(0x81232b4c) {
    unsigned i;
    if (!kg_log_on()) return 0;
    for (i = 0; i < kg_nbind; i++)
        if (kg_bind[i].val == (uint32_t)c->x[1] && kg_bind[i].site == (uint32_t)c->x[30]) { kg_bind[i].n++; return 0; }
    if (kg_nbind >= 64) return 0;
    kg_bind[kg_nbind].val = (uint32_t)c->x[1], kg_bind[kg_nbind].site = (uint32_t)c->x[30], kg_bind[kg_nbind].n = 1;
    kg_nbind++;
    hos_log("pad_kgmap: kgbind obj 0x%llx val %u (0x%x) site 0x%08x",
            (unsigned long long)c->x[0], (uint32_t)c->x[1], (uint32_t)c->x[1], (uint32_t)c->x[30]);
    return 0;
}

/* ---- the same knobs, for pad_kgnm.c (IN79): one KGMAP grammar and one "seen" filter for every hooked site ---- */
int pad_kgmap_log_on(void) { return kg_log_on(); }
int pad_kgmap_remap_on(void) { return kg_split_on() && kg_map_set(); }
uint32_t pad_kgmap_remap(uint32_t id, uint32_t site) { return kg_remap(id, site); }
