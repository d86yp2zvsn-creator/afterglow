#include "hos.h"
#include <stdint.h>
#include <stddef.h>

void hos_commit_mapped(uint64_t a, uint64_t s) { (void)a; (void)s; }
int hos_cores(void) { return 1; }
uint64_t hos_heap_size, hos_program_size, hos_total_memory;
const uint64_t hos_program_id = 0;
int hos_ipc_dispatch(uint32_t h, uint32_t cmd, uint8_t *tls) { (void)h; (void)cmd; (void)tls; return 0; }
const char *hos_ipc_service_name(uint32_t h) { (void)h; return "?"; }
void hos_ipc_service_opened(uint32_t h, const char *n) { (void)h; (void)n; }
void hos_log_flush(void) {}
int hos_query_region(uint64_t a, uint64_t *b, uint64_t *s) { (void)a; if (b) *b = 0; if (s) *s = 0; return 0; }
void hos_thread_affinity(HosThread *t, int i, uint64_t m) { (void)t; (void)i; (void)m; }
int hos_thread_priority(HosThread *t, int set, int v) { (void)t; (void)set; (void)v; return 0; }
int hos_thread_core(HosThread *t) { (void)t; return 0; }
uint64_t hos_thread_id(HosThread *t) { (void)t; return 0; }
uint64_t hos_thread_mask(HosThread *t) { (void)t; return 0; }
void hos_thread_stack(HosThread *t, uint64_t *a, uint64_t *s) { (void)t; if (a) *a = 0; if (s) *s = 0; }
int hos_vcore_away(void) { return 0; }
void hos_ws_core(HosThread *t, int c) { (void)t; (void)c; }
uint64_t hos_ticks(void) { return 0; }
void hos_sleep_logged(int64_t ns, uint64_t lr) { (void)ns; (void)lr; }
uint64_t hos_sys_alloc(uint64_t size, uint64_t align) { (void)size; (void)align; return 0; }
int rx_guest_imported(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; return 0; }
