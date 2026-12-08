/* (afterglow) HOS_DUSK_FULLMAP: the regulation with the full-map missions in Tutorials (dusk_fullmap.c) */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* src: regulation_nt.bin as shipped; key: the 32-byte regulation key; keep_cpus: 8000 keeps its 7 CPU players.
   Returns NULL and a malloc'd result in *out, or what went wrong (the caller keeps the original). */
const char *dusk_fullmap_build(const uint8_t key[32], const uint8_t *src, size_t n, int keep_cpus, uint8_t **out, size_t *outn);
