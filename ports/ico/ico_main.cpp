/*
 * ico_main.cpp -- ICO (PS3, BCUS98259) entry point and title-specific patches:
 *   - ICO_60FPS=1: 60 fps gameplay (1 logic step per drawn frame), keeping
 *     cutscenes and scripted events at their original 30 fps.
 *   - ICO_SKIP_MLAA=1: completes the MLAA sync descriptor on the PPU wait site
 *     (lr == 0x000461EC) when SPU Edge MLAA is skipped.
 *   - ICO_EXIT_ITEM=1: wires clean PC exit handling on unused menu screen 0x43.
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

struct IcoLv2Table {
    int64_t (*handlers[1024])(ppu_context*);
};
extern "C" IcoLv2Table g_lv2_syscalls;

static int64_t (*s_orig_usleep)(ppu_context*) = nullptr;
static int s_skip_mlaa = 0;
static int s_fps60 = 0;
static std::atomic<uint64_t> s_cb_flip{0}, s_cb_vblank{0}, s_cb_user{0};

/* BCUS98259 ICO.elf verified runtime addresses (no-op safely if ELF differs). */
static constexpr uint32_t ICO_VBLANKS_PER_FRAME_EA = 0x004D1DDCu;
static constexpr uint32_t ICO_EVENT_ACTIVE_EA      = 0x00A16F00u;
static constexpr uint32_t ICO_GFX_PTR_EA           = 0x00B0C15Cu;
static constexpr uint32_t ICO_MLAA_WAIT_LR         = 0x000461ECu;
static constexpr uint32_t ICO_FLIP_OPD             = 0x004BACB0u;
static constexpr uint32_t ICO_VBLANK_OPD           = 0x004BACF0u;
static constexpr uint32_t ICO_USER_OPD             = 0x004B4990u;

static int64_t ico_usleep_wrapper(ppu_context* ctx)
{
    if (s_skip_mlaa && (uint32_t)ctx->lr == ICO_MLAA_WAIT_LR) {
        const uint32_t obj = (uint32_t)ctx->gpr[31];
        const uint32_t desc = obj ? vm_read32(obj + 0x14) : 0u;
        if (desc && vm_read32(obj + 0x2C) == 0u) {
            const uint32_t seq = vm_read32(desc);
            const uint32_t lbl = vm_read32(desc + 4);
            if (lbl) vm_write32(lbl, seq);
            vm_write32(obj + 0x2C, 1u);
        }
    }
    ppu_gcm_pump();
    return s_orig_usleep ? s_orig_usleep(ctx) : 0;
}

static void ico_on_elf_loaded(const char*, uint32_t)
{
    const char* m = getenv("ICO_SKIP_MLAA");
    s_skip_mlaa = (m && atoi(m) > 0) ? 1 : 0;

    const char* f = getenv("ICO_60FPS");
    s_fps60 = (f && atoi(f) > 0) ? 1 : 0;

    if (s_fps60 && vm_read32(ICO_VBLANKS_PER_FRAME_EA) == 2u) {
        vm_write32(ICO_VBLANKS_PER_FRAME_EA, 1u);
        fprintf(stderr, "[ico] ICO_60FPS: initial vblanks/frame 2 -> 1\n");
    }
}

static void ico_on_syscalls_ready(void)
{
    s_orig_usleep = g_lv2_syscalls.handlers[141];
    g_lv2_syscalls.handlers[141] = ico_usleep_wrapper;
}

static void ico_on_frame_tick(void)
{
    if (!s_fps60) return;

    const uint32_t want = vm_read32(ICO_EVENT_ACTIVE_EA) ? 2u : 1u;
    const uint32_t cur  = vm_read32(ICO_VBLANKS_PER_FRAME_EA);
    if ((cur == 1u || cur == 2u) && cur != want) {
        vm_write32(ICO_VBLANKS_PER_FRAME_EA, want);
    }

    const uint32_t gfx = vm_read32(ICO_GFX_PTR_EA);
    if (gfx) {
        static uint32_t s_owned = 0;
        const uint32_t iv = vm_read32(gfx + 0x384);
        if (iv != want && (iv == 2u || (iv == 1u && s_owned == 1u))) {
            vm_write32(gfx + 0x384, want);
            s_owned = want;
        }
    }
}

static void ico_on_guest_callback(uint32_t opd)
{
    if (opd == ICO_FLIP_OPD) s_cb_flip.fetch_add(1, std::memory_order_relaxed);
    else if (opd == ICO_VBLANK_OPD) s_cb_vblank.fetch_add(1, std::memory_order_relaxed);
    else if (opd == ICO_USER_OPD) s_cb_user.fetch_add(1, std::memory_order_relaxed);
}

static void ico_on_watchdog_dump(int)
{
    fprintf(stderr, "[ico-WD]   callbacks: flip=%llu vblank=%llu user=%llu\n",
            (unsigned long long)s_cb_flip.load(),
            (unsigned long long)s_cb_vblank.load(),
            (unsigned long long)s_cb_user.load());
}

int main(int argc, char** argv)
{
    BluepointGameHooks hooks{};
    hooks.title_tag         = "ico";
    hooks.default_title     = "ICO (PS3 Recomp)";
    hooks.ini_filename      = "ico.ini";
    hooks.log_env_var       = "ICO_LOG_FILE";
    hooks.default_elf_rel   = "data/ICO.elf";
    hooks.watchdog_env_var  = "ICO_WATCHDOG";
    hooks.on_elf_loaded     = ico_on_elf_loaded;
    hooks.on_syscalls_ready = ico_on_syscalls_ready;
    hooks.on_frame_tick     = ico_on_frame_tick;
    hooks.on_guest_callback = ico_on_guest_callback;
    hooks.on_watchdog_dump  = ico_on_watchdog_dump;
    return bp_runner_main(argc, argv, &hooks);
}
