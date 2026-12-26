/*
 * bluepoint_runner.cpp -- Shared cross-platform PS3 static-recompilation runner
 * for The ICO & Shadow of the Colossus Collection (Windows x64 + Linux x64).
 *
 * Compiled into each game target (`ico`, `sotc`) alongside the lifted PPU tree
 * because it includes the per-game `ppu_recomp.h`.
 */

#include "ppu_recomp.h"
#include "bluepoint_hle.h"
#include "win32_compat.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#include <timeapi.h>
#else
#include "guest_arena.h"
#endif

extern "C" {
uint32_t ppu_load_elf(const char* path);
void     ppu_recomp_register(void);
void     ppu_hle_init(void);
void     ppu_sysprx_register(void);
void     ppu_fs_register(void);
void     lv2_init_syscalls(void);
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);
void     ps3_load_prx_modules(void);

extern const char* ppu_vfs_root;
extern uint32_t    g_ppu_main_stack_addr;
extern uint32_t    g_ppu_main_stack_size;
extern int         g_sys_process_exit_called;
extern int32_t     g_sys_process_exit_code;

uint8_t* vm_base = nullptr;
extern uint32_t ppu_vm_size;
extern uint32_t ppu_hle_inject_base;

void cellGame_init_from_paramsfo(const char* sfo_path);

typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t);

void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);
void     cellGcm_fifo_kick_wait(unsigned ms);
unsigned cellGcm_flip_request_count(void);

extern const char* g_hle_inflight[];
extern uint32_t    g_last_hle_nid;
extern const char* g_last_hle_name;
void ppu_report_guest_lrs(void);

/* RSX backends provided by ps3recomp_runtime */
#if defined(_WIN32)
int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
void rsx_d3d12_backend_present(void);
int  rsx_d3d12_backend_pump_messages(void);
#endif
#if defined(PS3RECOMP_RSX_VULKAN)
int  rsx_vulkan_backend_init(uint32_t w, uint32_t h, const char* title);
void rsx_vulkan_backend_present(void);
int  rsx_vulkan_backend_pump_messages(void);
#endif
int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
void rsx_null_backend_present(void);
int  rsx_null_backend_pump_messages(void);
}

#define BP_VM_SIZE       0x100010000ull
#define BP_STACK_TOP     0x0FF00000u
#define BP_STACK_SIZE    0x00100000u
#define BP_WINDOW_WIDTH  1280u
#define BP_WINDOW_HEIGHT 720u

static const BluepointGameHooks* g_hooks = nullptr;
static std::atomic<uint32_t>     g_frames_presented{0};

struct RsxBackendOps {
    const char* name;
    int  (*init)(uint32_t, uint32_t, const char*);
    void (*present)(void);
    int  (*pump)(void);
};

static RsxBackendOps select_rsx_backend(void)
{
    const char* req = getenv("PS3_RSX_BACKEND");
    if (req && strcmp(req, "null") == 0) {
        return { "null (headless)", rsx_null_backend_init, rsx_null_backend_present, rsx_null_backend_pump_messages };
    }
#if defined(_WIN32)
#  if defined(PS3RECOMP_RSX_VULKAN)
    if (req && strcmp(req, "vulkan") == 0) {
        return { "Vulkan", rsx_vulkan_backend_init, rsx_vulkan_backend_present, rsx_vulkan_backend_pump_messages };
    }
#  endif
    return { "D3D12", rsx_d3d12_backend_init, rsx_d3d12_backend_present, rsx_d3d12_backend_pump_messages };
#elif defined(PS3RECOMP_RSX_VULKAN)
    return { "Vulkan", rsx_vulkan_backend_init, rsx_vulkan_backend_present, rsx_vulkan_backend_pump_messages };
#else
    return { "null (headless)", rsx_null_backend_init, rsx_null_backend_present, rsx_null_backend_pump_messages };
#endif
}

extern "C" unsigned ppu_boot_frames_presented(void)
{
    return g_frames_presented.load(std::memory_order_relaxed);
}

static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    if (g_hooks && g_hooks->on_guest_callback) {
        g_hooks->on_guest_callback(opd);
    }
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

#if defined(_WIN32)
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base  = (uintptr_t)vm_base;
        if (vm_base && fault >= base && fault < base + BP_VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE)) {
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static bool alloc_guest_vm(void)
{
#if defined(_WIN32)
    AddVectoredExceptionHandler(1, vm_commit_veh);
    vm_base = (uint8_t*)VirtualAlloc(NULL, BP_VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;
#else
    vm_base = guest_arena_map(BP_VM_SIZE);
    ppu_vm_size = 0;
#endif
    return vm_base != nullptr;
}

static DWORD WINAPI frame_clock_thread(LPVOID)
{
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) {
        title = (g_hooks && g_hooks->default_title) ? g_hooks->default_title : "ICO & Shadow of the Colossus";
    }

    RsxBackendOps rsx = select_rsx_backend();
    int rsx_ok = (rsx.init(BP_WINDOW_WIDTH, BP_WINDOW_HEIGHT, title) == 0);
    if (!rsx_ok && rsx.init != rsx_null_backend_init) {
        fprintf(stderr, "[rsx] %s init failed -- falling back to null headless backend\n", rsx.name);
        rsx = { "null (headless)", rsx_null_backend_init, rsx_null_backend_present, rsx_null_backend_pump_messages };
        rsx_ok = (rsx.init(BP_WINDOW_WIDTH, BP_WINDOW_HEIGHT, title) == 0);
    }
    fprintf(stderr, "[rsx] %s backend init %s\n", rsx.name, rsx_ok ? "OK" : "FAILED");

    using steady = std::chrono::steady_clock;
    const auto t0 = steady::now();
    uint64_t tick_k = 0;
    unsigned last_flip = 0;

    for (;;) {
        cellGcm_fifo_kick_wait(4);
        const auto now = steady::now();
        const int64_t elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count();

        /* Exact 60 Hz vblank cadence (16,666,666.67 ns per tick). */
        int fired = 0;
        while (elapsed_ns >= (int64_t)((tick_k * 1000000000ull) / 60ull) && fired < 240) {
            cellGcmTickVBlank();
            cellGcmTickFlip();
            if (rsx_ok && cellGcm_take_flip_pending()) {
                rsx.present();
                g_frames_presented.fetch_add(1, std::memory_order_relaxed);
                last_flip = cellGcm_flip_request_count();
            }
            if (rsx_ok) cellGcm_rsx_process_fifo();
            tick_k++;
            fired++;
        }
        if (fired >= 240) {
            tick_k = (uint64_t)((elapsed_ns > 0 ? elapsed_ns : 0) * 60ull / 1000000000ull);
        }

        if (g_hooks && g_hooks->on_frame_tick) {
            g_hooks->on_frame_tick();
        }

        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                rsx.present();
                g_frames_presented.fetch_add(1, std::memory_order_relaxed);
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();

            if (rsx.pump() != 0) {
                fprintf(stderr, "[%s] window closed -- exiting\n",
                        g_hooks ? g_hooks->title_tag : "bp");
                bp_process_exit_now(0);
            }

            unsigned fc = cellGcm_flip_request_count();
            if (fc != last_flip) {
                rsx.present();
                g_frames_presented.fetch_add(1, std::memory_order_relaxed);
                last_flip = fc;
            } else if (fc == 0) {
                rsx.present();
            }
        }
    }
    return 0;
}

static DWORD WINAPI watchdog_thread(LPVOID arg)
{
    const DWORD delay_ms = (DWORD)(uintptr_t)arg;
    const char* tag = (g_hooks && g_hooks->title_tag) ? g_hooks->title_tag : "bp";
    Sleep(delay_ms);
    for (int pass = 1; pass <= 2; pass++) {
        fprintf(stderr, "[%s-WD] pass %d: flips=%u presented=%u last_hle=0x%08X (%s)\n",
                tag, pass, cellGcm_flip_request_count(), ppu_boot_frames_presented(),
                g_last_hle_nid, g_last_hle_name ? g_last_hle_name : "");
        for (unsigned t = 0; t < 64; t++) {
            if (g_hle_inflight[t]) {
                fprintf(stderr, "[%s-WD]   guest-tid %-3u inside %s\n", tag, t, g_hle_inflight[t]);
            }
        }
        ppu_report_guest_lrs();
        bp_fiber_dump_state(tag);
        bp_lfqueue_dump_state(tag);
        if (ppu_hle_inject_base) {
            const uint32_t ctl = ppu_hle_inject_base + 0x2000u;
            fprintf(stderr, "[%s-WD]   gcm control put=0x%08X get=0x%08X ref=0x%08X\n",
                    tag, vm_read32(ctl), vm_read32(ctl + 4), vm_read32(ctl + 8));
        }
        if (g_hooks && g_hooks->on_watchdog_dump) {
            g_hooks->on_watchdog_dump(pass);
        }
        fflush(stderr);
        if (pass == 1) Sleep(5000);
    }
    return 0;
}

extern "C" int bp_runner_main(int argc, char** argv, const BluepointGameHooks* hooks)
{
    g_hooks = hooks;
    const char* tag = (hooks && hooks->title_tag) ? hooks->title_tag : "bp";

    if (hooks && hooks->ini_filename) {
        bp_load_sibling_ini(hooks->ini_filename);
    }
    if (hooks && hooks->log_env_var) {
        bp_redirect_log_if_set(hooks->log_env_var);
    }

    static char s_default_elf[1200];
    char* fallback_argv[2] = { argv[0], s_default_elf };
    if (argc < 2 && hooks && hooks->default_elf_rel) {
        if (bp_resolve_default_elf(hooks->default_elf_rel, s_default_elf, sizeof(s_default_elf))) {
            argv = fallback_argv;
            argc = 2;
        }
    }

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <decrypted PPU ELF>\n", argv[0]);
        if (hooks && hooks->default_elf_rel) {
            fprintf(stderr, "Or place your decrypted binary at %s beside the executable.\n",
                    hooks->default_elf_rel);
        }
        return 2;
    }

#if defined(_WIN32)
#pragma comment(lib, "winmm.lib")
    timeBeginPeriod(1);
    setvbuf(stdout, NULL, _IONBF, 0);
#endif

    printf("=== %s (ps3recomp / Bluepoint Collection) ===\n",
           (hooks && hooks->default_title) ? hooks->default_title : tag);

    if (!alloc_guest_vm()) {
        fprintf(stderr, "ERROR: failed to allocate 4 GB guest address space\n");
        return 1;
    }

    const uint32_t entry = ppu_load_elf(argv[1]);
    if (!entry) {
        fprintf(stderr, "ERROR: failed to load PPU ELF: %s\n", argv[1]);
        return 1;
    }

    if (hooks && hooks->on_elf_loaded) {
        hooks->on_elf_loaded(argv[1], entry);
    }

    static char s_vfs_root[1024];
    bp_derive_vfs_root(argv[1], s_vfs_root, sizeof(s_vfs_root));
    ppu_vfs_root = s_vfs_root;
    printf("[boot] VFS root: %s\n", ppu_vfs_root);

    {
        char sfo[1200];
        snprintf(sfo, sizeof(sfo), "%s/PS3_GAME/PARAM.SFO", ppu_vfs_root);
        cellGame_init_from_paramsfo(sfo);
    }

    g_ppu_main_stack_addr = BP_STACK_TOP - BP_STACK_SIZE;
    g_ppu_main_stack_size = BP_STACK_SIZE;

    ppu_recomp_register();
    ps3_load_prx_modules();
    ppu_hle_init();
    ppu_sysprx_register();
    ppu_fs_register();
    lv2_init_syscalls();

    if (hooks && hooks->on_syscalls_ready) {
        hooks->on_syscalls_ready();
    }

    g_ps3_guest_caller = harness_guest_caller;
    CreateThread(NULL, 4u * 1024 * 1024, frame_clock_thread, NULL, 0, NULL);

    if (hooks && hooks->watchdog_env_var) {
        const char* wd = getenv(hooks->watchdog_env_var);
        if (wd && atoi(wd) > 0) {
            CreateThread(NULL, 0, watchdog_thread, (LPVOID)(uintptr_t)((unsigned)atoi(wd) * 1000u), 0, NULL);
        }
    }

    printf("[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n", entry, BP_STACK_TOP);
    const int rc = ppu_run(entry, BP_STACK_TOP);
    printf("[boot] ppu_run returned %d\n", rc);
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}
