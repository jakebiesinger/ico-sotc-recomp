/*
 * test_bluepoint_hle.cpp -- Native unit tests for runtime/bluepoint_hle:
 *   1. Cross-platform cellFiberPpuContext* (init, run, ping-pong switch, exit,
 *      lifted thread-local state preservation, finalize)
 *   2. _cellSpursLFQueuePushBody (ring buffer writes, wrap-around, full-queue
 *      TASK_ERROR_AGAIN, waiter pack decoding, SPURS | 1 taskset binding)
 *   3. bluepoint_config INI parsing and VFS root derivation
 */

#include "bluepoint_hle.h"
#include "ppu_context.h"
#include "ppu_tls.h"
#include "ps3emu/error_codes.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

/* Minimal guest VM + scaffold stubs needed by bluepoint_fiber / bluepoint_spurs */
static uint8_t g_test_vm[4 * 1024 * 1024];

extern "C" {
uint8_t* vm_base = g_test_vm;

PPU_THREAD_LOCAL ppu_context* g_active_ctx    = nullptr;
PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*) = nullptr;

static thread_local int t_dispatch_depth = 0;
static thread_local int t_vcall_sp       = 0;

int* ps3_ppu_dispatch_depth_slot(void) { return &t_dispatch_depth; }
int* ps3_ppu_vcall_sp_slot(void)       { return &t_vcall_sp; }

static uint32_t rd32(uint32_t ea)
{
    return ((uint32_t)vm_base[ea] << 24) | ((uint32_t)vm_base[ea + 1] << 16) |
           ((uint32_t)vm_base[ea + 2] << 8) | vm_base[ea + 3];
}
static void wr16(uint32_t ea, uint16_t v)
{
    vm_base[ea] = (uint8_t)(v >> 8);
    vm_base[ea + 1] = (uint8_t)v;
}
static void wr32(uint32_t ea, uint32_t v)
{
    wr16(ea, (uint16_t)(v >> 16));
    wr16(ea + 2, (uint16_t)v);
}

int ppu_opd_resolve(uint32_t opd, uint32_t* code, uint32_t* toc)
{
    *code = rd32(opd);
    *toc  = rd32(opd + 4);
    return (*code != 0) ? 1 : 0;
}

void ps3_indirect_call(ppu_context*) {}

/* Capture NID registrations */
struct RegEntry { uint32_t nid; std::string name; void* handler; };
static std::vector<RegEntry> g_registered_nids;

void ps3_hle_register(uint32_t nid, const char* name, void* handler)
{
    g_registered_nids.push_back({ nid, name ? name : "", handler });
}

/* Capture SPU taskset signals from LFQueue tests (overrides weak/link if needed) */
struct SignalEvent { uint32_t taskset; uint32_t task_id; };
static std::vector<SignalEvent> g_signals;

void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t) {}
void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId)
{
    g_signals.push_back({ taskset_ea, taskId });
}

/* Stubs for upstream cellSpurs functions referenced by bluepoint_spurs.cpp */
int32_t cellSpursCreateTaskset(void*, void*, uint64_t, const uint8_t*, uint32_t) { return 0; }
int32_t cellSpursCreateTasksetWithAttribute(void*, void*, const void*) { return 0; }
int32_t cellSpursCreateTaskset2(void*, void*, uint64_t) { return 0; }
int32_t cellSpursCreateJobQueue(void*, void*, const void*, const void*, uint32_t) { return 0; }
int32_t cellSpursJobQueuePort2PushSync(void*, uint32_t, uint32_t) { return 0; }
int32_t cellSpursJobQueuePush(void*, const void*, uint32_t, uint32_t, void*) { return 0; }
int32_t cellSpursJobQueueWait(void*, uint32_t) { return 0; }
}

/* ---------------------------------------------------------------------------
 * Test 1: Cross-platform cellFiberPpuContext* ping-pong switching
 * -----------------------------------------------------------------------*/
static std::vector<int> g_fiber_trace;
static constexpr uint32_t FIB_A_EA    = 0x00100000u;
static constexpr uint32_t FIB_B_EA    = 0x00101000u;
static constexpr uint32_t OPD_A_EA    = 0x00102000u;
static constexpr uint32_t OPD_B_EA    = 0x00102010u;
static constexpr uint32_t CODE_A      = 0x00020000u;
static constexpr uint32_t CODE_B      = 0x00020100u;
static constexpr uint32_t FROM_OUT_EA = 0x00103000u;
static constexpr uint32_t CAUSE_EA    = 0x00103010u;

static void fiber_fn_a(ppu_context* ctx)
{
    assert(ctx->gpr[3] == 0xAAAA1111ull);
    assert(ctx->gpr[2] == 0x004CFEB0u);
    assert(g_active_ctx == ctx);

    *ps3_ppu_dispatch_depth_slot() = 7;
    g_fiber_trace.push_back(1);

    /* Switch to Fiber B */
    uint64_t rc = bp_fiber_ctx_switch(FIB_B_EA, FROM_OUT_EA, 0);
    assert(rc == CELL_OK);
    assert(rd32(FROM_OUT_EA) == FIB_B_EA);
    assert(g_active_ctx == ctx);
    assert(*ps3_ppu_dispatch_depth_slot() == 7);

    g_fiber_trace.push_back(3);
    /* Return -> exits Fiber A and returns control to bp_fiber_ctx_run */
}

static void fiber_fn_b(ppu_context* ctx)
{
    assert(ctx->gpr[3] == 0xBBBB2222ull);
    assert(g_active_ctx == ctx);
    assert(*ps3_ppu_dispatch_depth_slot() == 0);

    *ps3_ppu_dispatch_depth_slot() = 42;
    g_fiber_trace.push_back(2);

    /* Switch back to Fiber A */
    uint64_t rc = bp_fiber_ctx_switch(FIB_A_EA, FROM_OUT_EA, 0);
    assert(rc == CELL_OK);
}

static bp_lifted_fn_t test_lookup(uint32_t addr)
{
    if (addr == CODE_A) return fiber_fn_a;
    if (addr == CODE_B) return fiber_fn_b;
    return nullptr;
}

static void test_fibers()
{
    memset(g_test_vm, 0, sizeof(g_test_vm));
    bp_fiber_reset_all_for_test();
    g_fiber_trace.clear();

    bp_fiber_register("test", test_lookup);

    /* Write OPDs (code + TOC) in guest memory */
    wr32(OPD_A_EA, CODE_A);
    wr32(OPD_A_EA + 4, 0x004CFEB0u);
    wr32(OPD_B_EA, CODE_B);
    wr32(OPD_B_EA + 4, 0x004CFEB0u);

    uint32_t attr_ea = 0x00104000u;
    assert(bp_fiber_ctx_attr_init(attr_ea, 0x350001) == CELL_OK);
    assert(bp_fiber_ctx_init(FIB_A_EA, OPD_A_EA, 0xAAAA1111ull, 0x00110000u, 0x8000u, attr_ea) == CELL_OK);
    assert(bp_fiber_ctx_init(FIB_B_EA, OPD_B_EA, 0xBBBB2222ull, 0x00120000u, 0x8000u, attr_ea) == CELL_OK);

    ppu_context main_ctx{};
    main_ctx.thread_id = 99;
    main_ctx.gpr[13] = 0x00220000u;
    g_active_ctx = &main_ctx;
    *ps3_ppu_dispatch_depth_slot() = 3;

    wr32(CAUSE_EA, 0xDEADu);
    wr32(FROM_OUT_EA, 0xDEADu);

    uint64_t rc = bp_fiber_ctx_run(FIB_A_EA, CAUSE_EA, FROM_OUT_EA, 0);
    assert(rc == CELL_OK);
    assert(rd32(CAUSE_EA) == 0u);
    assert(rd32(FROM_OUT_EA) == FIB_A_EA);
    assert(g_active_ctx == &main_ctx);
    assert(*ps3_ppu_dispatch_depth_slot() == 3);
    assert((g_fiber_trace == std::vector<int>{ 1, 2, 3 }));

    assert(bp_fiber_ctx_finalize(FIB_A_EA) == CELL_OK);
    assert(bp_fiber_ctx_finalize(FIB_B_EA) == CELL_OK);
    printf("[PASS] test_fibers\n");
}

/* ---------------------------------------------------------------------------
 * Test 2: _cellSpursLFQueuePushBody ring + waiter wakeup + taskset binding
 * -----------------------------------------------------------------------*/
static void test_lfqueue_and_nids()
{
    memset(g_test_vm, 0, sizeof(g_test_vm));
    bp_spurs_reset_all_for_test();
    g_signals.clear();
    g_registered_nids.clear();

    BluepointHleOptions opts{};
    opts.title_tag = "test";
    opts.lookup_fn = test_lookup;
    opts.quiet_spurs_signal = 1;
    bp_hle_register_all(&opts);

    /* Verify key NIDs for ICO and SotC were registered */
    auto has_nid = [](uint32_t nid) {
        for (const auto& e : g_registered_nids) if (e.nid == nid) return true;
        return false;
    };
    assert(has_nid(0x8A85674Du)); /* _cellSpursLFQueuePushBody */
    assert(has_nid(0xF244E799u)); /* _cellSpursCreateJobQueue */
    assert(has_nid(0xCF89F218u)); /* _cellSpursJobQueuePort2PushJobBody */
    assert(has_nid(0xFACB3CEDu)); /* _cellSpursJobQueuePort2Sync */
    assert(has_nid(0xFAA275A4u)); /* cellSysutilAvconfExt */
    assert(has_nid(0x72086315u)); /* cellFiberPpuContextInitialize */
    assert(has_nid(0xABA1C563u)); /* cellFiberPpuContextRun */
    assert(has_nid(0xD0066B17u)); /* cellFiberPpuContextSwitch */

    /* Build a 128-byte aligned CellSpursLFQueue with depth=2, elem size=16 */
    const uint32_t q_ea      = 0x00200000u;
    const uint32_t buf_ea    = 0x00201000u;
    const uint32_t src_ea    = 0x00202000u;
    const uint32_t spurs_ea  = 0x00210000u;
    const uint32_t ts_ea     = 0x00220000u;

    bp_spurs_taskset_remember(spurs_ea, ts_ea);

    wr16(q_ea + 0x00, 0);        /* h1 (pops completed) */
    wr16(q_ea + 0x06, 0);        /* h4 (pops claimed) */
    wr16(q_ea + 0x08, 0);        /* h5 (pushes published) */
    wr32(q_ea + 0x10, 16);       /* elem size */
    wr32(q_ea + 0x14, 2);        /* depth */
    wr32(q_ea + 0x1C, buf_ea);   /* buffer EA */
    wr32(q_ea + 0x24, 1);        /* direction != 3 -> pack at +0x30 */
    /* Waiter pack: A=0, B=0, C=1 -> 1 waiting consumer (task id 5) */
    wr16(q_ea + 0x30, 1);
    wr16(q_ea + 0x32, 0x0005u);
    wr32(q_ea + 0x74, spurs_ea | 1u); /* eaSignal = SPURS | 1 */

    /* Push #1 */
    memcpy(vm_base + src_ea, "PAYLOAD_NUMBER_1", 16);
    assert(bp_spurs_lfqueue_push_body(q_ea, src_ea, 0) == CELL_OK);
    assert(memcmp(vm_base + buf_ea, "PAYLOAD_NUMBER_1", 16) == 0);
    assert(g_signals.size() == 1);
    assert(g_signals[0].taskset == ts_ea && g_signals[0].task_id == 5u);

    /* Push #2 */
    memcpy(vm_base + src_ea, "PAYLOAD_NUMBER_2", 16);
    assert(bp_spurs_lfqueue_push_body(q_ea, src_ea, 0) == CELL_OK);
    assert(memcmp(vm_base + buf_ea + 16, "PAYLOAD_NUMBER_2", 16) == 0);

    /* Push #3 on full queue (non-blocking) must return TASK_ERROR_AGAIN */
    uint64_t rc_full = bp_spurs_lfqueue_push_body(q_ea, src_ea, 0);
    assert((uint32_t)rc_full == 0x80410901u);

    /* Simulate consumer popping 1 item (h1=1, h4=1), then push wraps slot to 0 */
    wr16(q_ea + 0x00, 1);
    wr16(q_ea + 0x06, 1);
    memcpy(vm_base + src_ea, "PAYLOAD_NUMBER_3", 16);
    assert(bp_spurs_lfqueue_push_body(q_ea, src_ea, 0) == CELL_OK);
    assert(memcmp(vm_base + buf_ea, "PAYLOAD_NUMBER_3", 16) == 0);

    printf("[PASS] test_lfqueue_and_nids\n");
}

/* ---------------------------------------------------------------------------
 * Test 3: Config INI parser & VFS root derivation
 * -----------------------------------------------------------------------*/
static void test_config()
{
    const char* tmp_ini = "/tmp/test_bluepoint_hle.ini";
    {
        std::ofstream out(tmp_ini, std::ios::trunc);
        out << "; comment line\n"
            << "# hash comment\n"
            << "  BP_TEST_KEY_A = hello_world  \n"
            << "BP_TEST_KEY_B=42\n";
    }
    unsetenv("BP_TEST_KEY_A");
    setenv("BP_TEST_KEY_B", "already_set", 1);

    int loaded = bp_load_ini_file(tmp_ini);
    assert(loaded == 2);
    assert(std::string(getenv("BP_TEST_KEY_A")) == "hello_world");
    /* Existing environment variables must take precedence over INI */
    assert(std::string(getenv("BP_TEST_KEY_B")) == "already_set");
    remove(tmp_ini);

    unsetenv("PS3_VFS_ROOT");
    char vfs[256] = {0};
    bp_derive_vfs_root("/games/collection/PS3_GAME/USRDIR/ICO.elf", vfs, sizeof(vfs));
    assert(std::string(vfs) == "/games/collection");

    printf("[PASS] test_config\n");
}

int main()
{
    test_fibers();
    test_lfqueue_and_nids();
    test_config();
    printf("All bluepoint_hle unit tests passed.\n");
    return 0;
}
