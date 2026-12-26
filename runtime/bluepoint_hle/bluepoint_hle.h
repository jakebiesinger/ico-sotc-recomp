#pragma once
/*
 * bluepoint_hle.h -- Shared cross-platform HLE extensions and runner hooks
 * for Bluepoint Games' PS3 HD remaster engine (The ICO & Shadow of the
 * Colossus Collection, BCUS98259).
 *
 * Supplies the PS3 firmware surfaces that both ICO and Shadow of the Colossus
 * depend on and that are not yet covered by upstream ps3recomp v0.20.0:
 *   - Low-level PPU fiber contexts (cellFiberPpuContext*): Win32 Fibers on
 *     Windows, POSIX ucontext_t with guarded mmap stacks on Linux.
 *   - Atomic SPURS lock-free queue push (_cellSpursLFQueuePushBody) synced
 *     with SPU GETLLAR/PUTLLC lock-line coherence and taskset waiter binding.
 *   - Extended SPURS JobQueue 2.0 / Port2 NIDs needed by Shadow of the
 *     Colossus (_cellSpursCreateJobQueue, Port2PushJobBody, Port2Sync,
 *     JobQueueAttributeSet*) and cellSysutilAvconfExt.
 *   - Cross-platform INI configuration loader, log rotation, and runner loop.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ppu_context;

/* Lookup callback returning the lifted PPU function pointer for a guest code EA. */
typedef void (*bp_lifted_fn_t)(struct ppu_context*);
typedef bp_lifted_fn_t (*bp_fn_lookup_t)(uint32_t code_addr);

/* Optional hook invoked by _cellSpursSendSignal before forwarding to the
 * runtime. Return non-zero to suppress the signal (e.g. ICO_SKIP_MLAA=1). */
typedef int (*bp_send_signal_filter_t)(uint32_t taskset_ea, uint32_t task_id);

typedef struct BluepointHleOptions {
    const char*             title_tag;          /* e.g. "ico" or "sotc" */
    bp_fn_lookup_t          lookup_fn;          /* guest code EA -> lifted fn */
    bp_send_signal_filter_t signal_filter;      /* optional _cellSpursSendSignal filter */
    int                     quiet_spurs_signal; /* suppress verbose _SendSignal printf */
} BluepointHleOptions;

/* Register all shared Bluepoint HLE overrides (fibers, LFQueue, SPURS2 taskset
 * tracking, JobQueue Port2, AvconfExt). Call from ps3_load_prx_modules() before
 * ppu_hle_init(). */
void bp_hle_register_all(const BluepointHleOptions* opts);

/* Individual registration entry points (also usable from unit tests). */
void bp_fiber_register(const char* tag, bp_fn_lookup_t lookup_fn);
void bp_spurs_register(const BluepointHleOptions* opts);

/* Diagnostics for port watchdogs. */
void bp_fiber_dump_state(const char* tag);
void bp_lfqueue_dump_state(const char* tag);

/* Direct C-callable wrappers for unit testing without going through the NID table. */
uint64_t bp_fiber_ctx_attr_init(uint64_t attr_ea, uint64_t sdk_ver);
uint64_t bp_fiber_ctx_init(uint64_t ctx_ea, uint64_t entry_opd, uint64_t arg,
                           uint64_t stack_ea, uint64_t stack_size, uint64_t attr_ea);
uint64_t bp_fiber_ctx_finalize(uint64_t ctx_ea);
uint64_t bp_fiber_ctx_run(uint64_t ctx_ea, uint64_t cause_ea, uint64_t from_ea, uint64_t option);
uint64_t bp_fiber_ctx_switch(uint64_t ctx_ea, uint64_t from_ea, uint64_t option);
void     bp_fiber_reset_all_for_test(void);

void     bp_spurs_taskset_remember(uint32_t spurs_ea, uint32_t taskset_ea);
uint64_t bp_spurs_lfqueue_push_body(uint64_t queue_ea, uint64_t buf_ea, uint64_t is_blocking);
void     bp_spurs_reset_all_for_test(void);

/* Cross-platform config & path helpers (bluepoint_config.cpp). */
int  bp_get_exe_dir(char* out_buf, size_t buf_size);
int  bp_load_ini_file(const char* ini_path);
void bp_load_sibling_ini(const char* ini_filename);
void bp_redirect_log_if_set(const char* env_var_name);
void bp_derive_vfs_root(const char* elf_path, char* out_buf, size_t buf_size);
int  bp_file_exists(const char* path);
int  bp_resolve_default_elf(const char* relative_subpath, char* out_buf, size_t buf_size);
void bp_process_exit_now(int code);

/* Per-game customization callbacks consumed by bp_runner_main(). */
typedef struct BluepointGameHooks {
    const char* title_tag;          /* "ico" / "sotc" */
    const char* default_title;      /* Window title fallback */
    const char* ini_filename;       /* "ico.ini" / "sotc.ini" */
    const char* log_env_var;        /* "ICO_LOG_FILE" / "SOTC_LOG_FILE" */
    const char* default_elf_rel;    /* "data/ICO.elf" / "data/SHADOW.elf" */
    const char* watchdog_env_var;   /* "ICO_WATCHDOG" / "SOTC_WATCHDOG" */

    /* Called after ppu_load_elf() and before guest execution starts. */
    void (*on_elf_loaded)(const char* elf_path, uint32_t entry_opd);
    /* Called after lv2_init_syscalls() so a port can wrap syscalls if desired. */
    void (*on_syscalls_ready)(void);
    /* Called on every host frame clock pass (~60 Hz + outer drain). */
    void (*on_frame_tick)(void);
    /* Called before guest callback dispatch (flip/vblank/user command). */
    void (*on_guest_callback)(uint32_t opd);
    /* Called by watchdog pass for game-specific telemetry. */
    void (*on_watchdog_dump)(int pass);
} BluepointGameHooks;

/* Shared entry point invoked by each port's main(). */
int bp_runner_main(int argc, char** argv, const BluepointGameHooks* hooks);

#ifdef __cplusplus
}
#endif
