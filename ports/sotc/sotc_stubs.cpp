/*
 * sotc_stubs.cpp -- Shadow of the Colossus (PS3, BCUS98259 / NPUA80677)
 * HLE overrides and SPU overlay registration.
 *
 * Registers the shared Bluepoint HLE suite:
 *   - Cross-platform cellFiberPpuContext* (Win32 Fibers / POSIX ucontext)
 *   - Atomic _cellSpursLFQueuePushBody + taskset ownership tracking
 *   - Extended SPURS JobQueue 2.0 / Port2 NIDs (0xF244E799, 0xCF89F218,
 *     0xFACB3CED, and the six cellSpursJobQueueAttributeSet* NIDs)
 *   - cellSysutilAvconfExt (0xFAA275A4)
 *   - Auto-matched MultiStream DSP + flashATRAC SPU overlays
 */

#include "ppu_recomp.h"
#include "bluepoint_hle.h"

#include <cstdlib>

#ifdef BP_HAS_SPU_OVERLAYS
extern "C" void sotc_register_spu_overlays(void);
#endif

static bp_lifted_fn_t sotc_lookup_lifted(uint32_t code_addr)
{
    for (uint64_t i = 0; i < function_table_count; i++) {
        if (function_table[i].addr == code_addr) {
            return function_table[i].func;
        }
    }
    return nullptr;
}

extern "C" void ps3_load_prx_modules(void)
{
#ifdef BP_HAS_SPU_OVERLAYS
    sotc_register_spu_overlays();
#endif

    const char* quiet = getenv("SOTC_QUIET");

    BluepointHleOptions opts{};
    opts.title_tag          = "sotc";
    opts.lookup_fn          = sotc_lookup_lifted;
    opts.signal_filter      = nullptr;
    opts.quiet_spurs_signal = (quiet && atoi(quiet) > 0) ? 1 : 0;
    bp_hle_register_all(&opts);
}
