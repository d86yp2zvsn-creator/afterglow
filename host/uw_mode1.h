/* uw_mode1.h: the game's own menugf docs re-wrapped at run time -- mode 1 keeps the 16:9 anchoring on the wide
   canvas, mode 2 moves the HUD root into the band; the modal is centred, the toast inset, the markers edited. */
#ifndef UW_MODE1_H
#define UW_MODE1_H
#include <stddef.h>

/* The three marker replacements: they embed the picture's width, so the caller builds them once and owns them. */
typedef struct {
    char expr[96];
    size_t expr_len;
    char tight_let[64];
    size_t tight_let_len;
    char tight_expr[48];
    size_t tight_expr_len;
} UwMarker;

/* alt_files.c's weak hook: when a mode is on and `guest` is one of the docs that mode serves, build (or reuse) the
   re-wrapped copy under <user>/uw_mode1 and put its path in out. 1 when served, 0 when left as shipped. */
int uw_mode1_override(const char *guest, char *out, size_t cap);

/* The pure half: append `css` behind the member ending in `sheet`, edit the markers when `mk` says so, re-wrap and
   write the DCX to out.  No shared state, so two calls may run at once.  `why` names a refusal; 0 means off. */
size_t uw_mode1_rewrap(const unsigned char *dcx, size_t dcx_len, const unsigned char *css, size_t css_len,
                       const char *sheet, const UwMarker *mk, unsigned char *out, size_t out_cap, unsigned *written,
                       char *why, size_t why_cap);
#endif
