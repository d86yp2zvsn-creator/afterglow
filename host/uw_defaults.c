#include "uw_defaults.h"
#include "hos.h"
#include "hos_paths.h"
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static void uw_putenv(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/* The ini is parsed once: uw_mode1.c asks for the mode on every guest file open. */
int hos_uw_ini_mode(void) {
    static int cached = -2;
    if (cached == -2) {
        int v = hos_ini_option("ultrawide", -1);
        if (v >= 0) {
            if (v > 2) v = 0;
            const int ver = hos_ini_option("options_version", 0);
            if (ver < 4 && v == 1) v = 2;    /* 1 meant "on" before the row offered it */
            if (ver < 5 && v == 0) v = -1;   /* every save before 5 wrote ultrawide=0, chosen or not */
        }
        cached = v;
    }
    return cached;
}

static int hos_uw_ini_state(void) {
    const char *e = getenv("HOS_ULTRAWIDE");
    if (e) {
        const int v = atoi(e);
        return (v >= 0 && v <= 2) ? v : 0;
    }
    return hos_uw_ini_mode();
}

static int uw_auto_mode(void) {
    const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    return (w > 0 && h > 0 && (double)w / (double)h >= 2.0) ? 2 : 0;   /* the primary display, 2:1 or wider */
}

static int uw_resolve(void) {
    const int s = hos_uw_ini_state();
    if (s < 0) return uw_auto_mode();
    const char *m1 = getenv("HOS_UW_MODE1");
    return (s == 1 && m1 && atoi(m1) == 0) ? 2 : s;   /* mode 1 is the ultrawide default; HOS_UW_MODE1=0 opts out */
}

/* One mode for the session, latched by hos_uw_defaults_apply(): the canvas and the readers cannot disagree. */
static int uw_mode = -2;

int hos_uw_effective_mode(void) {
    if (uw_mode == -2) uw_mode = uw_resolve();
    return uw_mode;
}

static void uw_default(const char *name, const char *value, int mode) {
    if (getenv(name)) return;
    uw_putenv(name, value);
    hos_log("ultrawide: %s=%s (mode %d default)", name, value, mode);
}

void hos_uw_defaults_apply(void) {
    const int m = uw_resolve();
    if (m) {
        if (m == 1) uw_default("HOS_UW_MODE1", "1", m);
        uw_default("HOS_UW_HUD", "1", m);
        uw_default("HOS_UW_KEEP_RSW", "2", m);
        uw_default("RX_VK_UI_EDGE_FILL", "2", m);
        uw_default("HOS_UW_MARKER_FIX", "1", m);
        uw_default("HOS_UW_CENTRE", "1", m);   /* (U2-21) the Hall HUD's centring (R1-3m) */
        uw_default("RX_VK_MOVIE_BOX", "1", m);
        uw_default("HOS_MOVIE_PILLARBOX", "1", m);
    }
    uw_mode = uw_resolve();   /* the mode the session runs with, from here on */
}
