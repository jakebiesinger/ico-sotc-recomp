#include "ppu_recomp.h"

static void smoke_noop_fn(ppu_context* ctx)
{
    ctx->gpr[3] = 0;
}

extern "C" {
const ppu_func_entry function_table[] = {
    { 0x00010000u, smoke_noop_fn },
};
const uint64_t function_table_count = 1;
}
