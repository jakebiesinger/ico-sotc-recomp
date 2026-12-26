/*
 * sotc_main.cpp -- Shadow of the Colossus (PS3, BCUS98259 / NPUA80677)
 * native PC port entry point.
 */

#include "ppu_recomp.h"
#include "bluepoint_hle.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

extern "C" {
void ppu_gcm_pump(void);
}

struct SotcLv2Table {
    int64_t (*handlers[1024])(ppu_context*);
};
extern "C" SotcLv2Table g_lv2_syscalls;

static int64_t (*s_orig_usleep)(ppu_context*) = nullptr;
static std::atomic<uint64_t> s_guest_callbacks{0};

static int64_t sotc_usleep_wrapper(ppu_context* ctx)
{
    /* Ensure queued RSX/GCM flip, vblank, and user handlers are delivered
     * even when Bluepoint's main thread spins on raw sys_timer_usleep. */
    ppu_gcm_pump();
    return s_orig_usleep ? s_orig_usleep(ctx) : 0;
}

static void sotc_on_syscalls_ready(void)
{
    s_orig_usleep = g_lv2_syscalls.handlers[141];
    g_lv2_syscalls.handlers[141] = sotc_usleep_wrapper;
}

static void sotc_on_guest_callback(uint32_t)
{
    s_guest_callbacks.fetch_add(1, std::memory_order_relaxed);
}

static void sotc_on_watchdog_dump(int)
{
    fprintf(stderr, "[sotc-WD]  guest callbacks dispatched=%llu\n",
            (unsigned long long)s_guest_callbacks.load());
}

int main(int argc, char** argv)
{
    BluepointGameHooks hooks{};
    hooks.title_tag         = "sotc";
    hooks.default_title     = "Shadow of the Colossus (PS3 Recomp)";
    hooks.ini_filename      = "sotc.ini";
    hooks.log_env_var       = "SOTC_LOG_FILE";
    hooks.default_elf_rel   = "data/SHADOW.elf";
    hooks.watchdog_env_var  = "SOTC_WATCHDOG";
    hooks.on_syscalls_ready = sotc_on_syscalls_ready;
    hooks.on_guest_callback = sotc_on_guest_callback;
    hooks.on_watchdog_dump  = sotc_on_watchdog_dump;
    return bp_runner_main(argc, argv, &hooks);
}
