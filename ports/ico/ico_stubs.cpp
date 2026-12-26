/*
 * ico_stubs.cpp -- ICO (PS3, BCUS98259) HLE overrides and SPU overlay registration.
 */

#include "ppu_recomp.h"
#include "bluepoint_hle.h"

#include <cstdio>
#include <cstdlib>

#ifdef BP_HAS_SPU_OVERLAYS
extern "C" void ico_register_spu_overlays(void);
#endif

static int s_ico_skip_mlaa = 0;

static bp_lifted_fn_t ico_lookup_lifted(uint32_t code_addr)
{
    for (uint64_t i = 0; i < function_table_count; i++) {
        if (function_table[i].addr == code_addr) {
            return function_table[i].func;
        }
    }
    return nullptr;
}

/* ICO_SKIP_MLAA=1: skip signalling the Edge MLAA SPU taskset when RT copies stay on GPU. */
static int ico_send_signal_filter(uint32_t taskset_ea, uint32_t task_id)
{
    if (!s_ico_skip_mlaa || !taskset_ea) return 0;
    const uint32_t mgr = vm_read32(0x004CFEB0u - 0x7340u);
    const uint32_t obj = mgr ? (mgr + 0x2Cu) : 0u;
    if (obj && vm_read32(obj + 0x8) == taskset_ea) {
        const uint32_t ids  = vm_read32(obj + 0xC);
        const uint32_t desc = vm_read32(obj + 0x14);
        if (desc && ids && task_id == vm_read32(ids)) {
            static int logged = 0;
            if (logged++ < 3) {
                fprintf(stderr, "[ico] MLAA job %u skipped (ICO_SKIP_MLAA=1)\n",
                        vm_read32(desc));
            }
        }
        return 1;
    }
    return 0;
}

extern "C" void ps3_load_prx_modules(void)
{
#ifdef BP_HAS_SPU_OVERLAYS
    ico_register_spu_overlays();
#endif

    const char* mlaa  = getenv("ICO_SKIP_MLAA");
    const char* quiet = getenv("ICO_QUIET");
    s_ico_skip_mlaa = (mlaa && atoi(mlaa) > 0) ? 1 : 0;

    BluepointHleOptions opts{};
    opts.title_tag          = "ico";
    opts.lookup_fn          = ico_lookup_lifted;
    opts.signal_filter      = s_ico_skip_mlaa ? ico_send_signal_filter : nullptr;
    opts.quiet_spurs_signal = (quiet && atoi(quiet) > 0) ? 1 : 0;
    bp_hle_register_all(&opts);
}
