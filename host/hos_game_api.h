/* The host <-> game boundary for the library build (AFTERGLOW_GAME_LIB).
   The host library is built without game data; every host reference to a game symbol goes through this table, which
   the game library fills in and hands to afterglow_host_set_api() before calling hos_main(). Fields are prefixed p_
   so the macros below cannot expand the field names. */
#ifndef HOS_GAME_API_H
#define HOS_GAME_API_H
#include <stdint.h>
#include "a64.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct AfterglowGameApi {
    uint8_t *p_a64_dirty;
    uint8_t *p_a64_dirty_sum;
    const uint32_t *p_a64_fn_addr;
    uint32_t p_a64_fn_count;
    const A64Fn *p_a64_fn_ptr;
    A64Fn (*p_a64_lookup)(uint64_t);
    void (*p_a64_icall)(Ctx *, uint64_t);
    uint64_t (*p_recomp_cntpct)(Ctx *);
    void (*p_f_81242e20)(Ctx *);
    void (*p_f_815f88a0)(Ctx *);
    void (*p_f_81623300)(Ctx *);
    void (*p_f_817729a0)(Ctx *);
    void (*p_f_817e0b20)(Ctx *);
    void (*p_f_818261c0)(Ctx *);
    void (*p_f_81c604c4)(Ctx *);
    void (*p_f_81c6f2c0)(Ctx *);
    void (*p_f_81c6f800)(Ctx *);
    void (*p_f_81c6fea0)(Ctx *);
    void (*p_f_826b0930)(Ctx *);
    void (*p_f_837af4a8)(Ctx *);
    void (*p_f_83b0ed20)(Ctx *);
    void (*p_f_83b95730)(Ctx *);
    uint64_t p_hos_entry_init_libc0;
    uint64_t p_hos_entry_init_libc1;
    uint64_t p_hos_entry_init_libc2;
    uint64_t p_hos_entry_nnMain;
    uint64_t p_hos_entry_nninitStartup;
    uint64_t p_hos_entry_nnosInitialize;
    uint64_t p_hos_image_base;
    uint64_t p_hos_image_end;
    const char *p_hos_main_build_id;
    uint64_t p_hos_main_stack_size;
    int p_hos_module_count;
    const uint64_t *p_hos_module_init;
    const char *const *p_hos_module_name;
    uint64_t p_hos_program_id;
    uint64_t p_hos_thread_exit_hook;
    uint64_t p_hos_thread_start_hook;
    uint32_t p_hos_plugin_module_count;
    const char *const *p_hos_plugin_module_name;
    const uint64_t *p_hos_plugin_module_base;
    const uint64_t *p_hos_plugin_module_size;
    const uint8_t (*p_hos_plugin_module_build_id)[32];
    uint32_t p_hos_site_count;
    const uint64_t *p_hos_site_addr;
    const uint32_t *p_hos_site_word;
    unsigned char *p_hos_site_armed;
} AfterglowGameApi;
/* the host library's private filled-in pointer; the game library exports its table as afterglow_game_api */
extern const AfterglowGameApi *afterglow_game_api_ptr;
void afterglow_host_set_api(const AfterglowGameApi *api);
int hos_main(int argc, char **argv);
#ifdef AFTERGLOW_GAME_LIB
#ifndef a64_dirty
#define a64_dirty (afterglow_game_api_ptr->p_a64_dirty)
#endif
#ifndef a64_dirty_sum
#define a64_dirty_sum (afterglow_game_api_ptr->p_a64_dirty_sum)
#endif
#define a64_fn_addr (afterglow_game_api_ptr->p_a64_fn_addr)
#define a64_fn_count (afterglow_game_api_ptr->p_a64_fn_count)
#define a64_fn_ptr (afterglow_game_api_ptr->p_a64_fn_ptr)
#define a64_lookup(addr) (afterglow_game_api_ptr->p_a64_lookup((addr)))
#define a64_icall(c, t) (afterglow_game_api_ptr->p_a64_icall((c), (t)))
#define recomp_cntpct(c) (afterglow_game_api_ptr->p_recomp_cntpct((c)))
static inline void f_81242e20(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_81242e20(c); }
static inline void f_815f88a0(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_815f88a0(c); }
static inline void f_81623300(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_81623300(c); }
static inline void f_817729a0(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_817729a0(c); }
static inline void f_817e0b20(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_817e0b20(c); }
static inline void f_818261c0(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_818261c0(c); }
static inline void f_81c604c4(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_81c604c4(c); }
static inline void f_81c6f2c0(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_81c6f2c0(c); }
static inline void f_81c6f800(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_81c6f800(c); }
static inline void f_81c6fea0(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_81c6fea0(c); }
static inline void f_826b0930(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_826b0930(c); }
static inline void f_837af4a8(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_837af4a8(c); }
static inline void f_83b0ed20(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_83b0ed20(c); }
static inline void f_83b95730(Ctx *A64_NOESC c) { afterglow_game_api_ptr->p_f_83b95730(c); }
#define hos_entry_init_libc0 (afterglow_game_api_ptr->p_hos_entry_init_libc0)
#define hos_entry_init_libc1 (afterglow_game_api_ptr->p_hos_entry_init_libc1)
#define hos_entry_init_libc2 (afterglow_game_api_ptr->p_hos_entry_init_libc2)
#define hos_entry_nnMain (afterglow_game_api_ptr->p_hos_entry_nnMain)
#define hos_entry_nninitStartup (afterglow_game_api_ptr->p_hos_entry_nninitStartup)
#define hos_entry_nnosInitialize (afterglow_game_api_ptr->p_hos_entry_nnosInitialize)
#define hos_image_base (afterglow_game_api_ptr->p_hos_image_base)
#define hos_image_end (afterglow_game_api_ptr->p_hos_image_end)
#define hos_main_build_id (afterglow_game_api_ptr->p_hos_main_build_id)
#define hos_main_stack_size (afterglow_game_api_ptr->p_hos_main_stack_size)
#define hos_module_count (afterglow_game_api_ptr->p_hos_module_count)
#define hos_module_init (afterglow_game_api_ptr->p_hos_module_init)
#define hos_module_name (afterglow_game_api_ptr->p_hos_module_name)
#define hos_program_id (afterglow_game_api_ptr->p_hos_program_id)
#define hos_thread_exit_hook (afterglow_game_api_ptr->p_hos_thread_exit_hook)
#define hos_thread_start_hook (afterglow_game_api_ptr->p_hos_thread_start_hook)
#define hos_plugin_module_count (afterglow_game_api_ptr->p_hos_plugin_module_count)
#define hos_plugin_module_name (afterglow_game_api_ptr->p_hos_plugin_module_name)
#define hos_plugin_module_base (afterglow_game_api_ptr->p_hos_plugin_module_base)
#define hos_plugin_module_size (afterglow_game_api_ptr->p_hos_plugin_module_size)
#define hos_plugin_module_build_id (afterglow_game_api_ptr->p_hos_plugin_module_build_id)
#define hos_site_count (afterglow_game_api_ptr->p_hos_site_count)
#define hos_site_addr (afterglow_game_api_ptr->p_hos_site_addr)
#define hos_site_word (afterglow_game_api_ptr->p_hos_site_word)
#define hos_site_armed (afterglow_game_api_ptr->p_hos_site_armed)
#endif
#ifdef __cplusplus
}
#endif
#endif
