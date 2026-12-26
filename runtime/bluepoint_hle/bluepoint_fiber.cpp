/*
 * bluepoint_fiber.cpp -- Cross-platform low-level PPU fiber contexts
 * (cellFiberPpuContext*) for Bluepoint's ICO & Shadow of the Colossus engine.
 *
 * ps3recomp's libs/spurs/cellFiber.c implements only the scheduler-level API
 * (cellFiberPpuInitializeScheduler / cellFiberPpuRunFibers). Bluepoint's engine
 * uses the lower-level context API (cellFiberPpuContextInitialize / Run / Switch
 * / Finalize) to drive its own cooperative fiber scheduler.
 *
 * Host backend:
 *   - Windows: Win32 Fibers (CreateFiberEx / ConvertThreadToFiberEx / SwitchToFiber)
 *   - Linux:   POSIX ucontext_t (getcontext / makecontext / swapcontext) with a
 *              64 KB-aligned mmap host stack and PROT_NONE guard page.
 *
 * Every fiber switch saves and restores the ps3recomp lifted-code thread locals
 * (g_active_ctx, g_trampoline_fn, indirect-call dispatch depth, and vcall SP).
 */

#include "bluepoint_hle.h"

#include "ppu_context.h"
#include "ppu_tls.h"
#include "ps3emu/error_codes.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#endif

extern "C" {
extern uint8_t* vm_base;
void ps3_hle_register(uint32_t nid, const char* name, void* handler);
extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
int* ps3_ppu_dispatch_depth_slot(void);
int* ps3_ppu_vcall_sp_slot(void);
int  ppu_opd_resolve(uint32_t opd, uint32_t* code, uint32_t* toc);
void ps3_indirect_call(ppu_context* ctx);
}

static inline uint32_t bp_be32_read(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void bp_be32_write(uint32_t ea, uint32_t v)
{
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static const uint64_t BP_FIBER_ERR_INVAL = (uint64_t)(int64_t)(int32_t)0x80760002u;
static const uint64_t BP_FIBER_ERR_PERM  = (uint64_t)(int64_t)(int32_t)0x80760009u;

static const char*    g_fiber_tag    = "bp";
static bp_fn_lookup_t g_fiber_lookup = nullptr;

struct BpLiftedState {
    ppu_context* active;
    void (*tramp)(void*);
    int depth;
    int vcall;
};

static void lifted_save(BpLiftedState& s)
{
    s.active = g_active_ctx;
    s.tramp  = g_trampoline_fn;
    s.depth  = *ps3_ppu_dispatch_depth_slot();
    s.vcall  = *ps3_ppu_vcall_sp_slot();
}

static void lifted_restore(const BpLiftedState& s)
{
    g_active_ctx                   = s.active;
    g_trampoline_fn                = s.tramp;
    *ps3_ppu_dispatch_depth_slot() = s.depth;
    *ps3_ppu_vcall_sp_slot()       = s.vcall;
}

struct BpFiber {
    ppu_context   ctx{};
    uint32_t      ea         = 0;
    uint32_t      code       = 0;
    uint32_t      toc        = 0;
    uint64_t      arg        = 0;
    uint32_t      stack_ea   = 0;
    uint32_t      stack_size = 0;
    bool          prepared   = false;
    bool          started    = false;
    bool          exited     = false;
    BpLiftedState saved{};
    uint32_t      from       = 0;

#if defined(_WIN32)
    LPVOID        host       = nullptr;
#else
    ucontext_t    uctx{};
    uint8_t*      stack_map  = nullptr;
    size_t        stack_map_size = 0;
#endif
};

static std::mutex s_fib_lock;
static std::unordered_map<uint32_t, BpFiber*> s_fibers;

#if defined(_WIN32)
static thread_local LPVOID      t_home = nullptr;
#else
static thread_local ucontext_t  t_home{};
static thread_local bool        t_home_valid = false;
#endif
static thread_local BpFiber*      t_cur = nullptr;
static thread_local BpLiftedState t_thread_saved{};
static thread_local uint32_t      t_exit_from = 0;

static BpFiber* fiber_find(uint32_t ea)
{
    std::lock_guard<std::mutex> g(s_fib_lock);
    auto it = s_fibers.find(ea);
    return it == s_fibers.end() ? nullptr : it->second;
}

static void fiber_destroy_host(BpFiber* f)
{
    if (!f) return;
#if defined(_WIN32)
    if (f->host) {
        DeleteFiber(f->host);
        f->host = nullptr;
    }
#else
    if (f->stack_map) {
        munmap(f->stack_map, f->stack_map_size);
        f->stack_map = nullptr;
        f->stack_map_size = 0;
    }
#endif
}

static void fiber_body(BpFiber* f)
{
    f->started = true;
    bp_lifted_fn_t fn = g_fiber_lookup ? g_fiber_lookup(f->code) : nullptr;
    if (fn) {
        fn(&f->ctx);
    } else {
        f->ctx.ctr = f->code;
        ps3_indirect_call(&f->ctx);
    }
    while (g_trampoline_fn) {
        void (*tf)(void*) = g_trampoline_fn;
        g_trampoline_fn = nullptr;
        tf(&f->ctx);
    }

    f->exited = true;
    t_exit_from = f->ea;
    t_cur = nullptr;
    fprintf(stderr, "[%s] fiber 0x%08X exited -> returning to host thread\n", g_fiber_tag, f->ea);
#if defined(_WIN32)
    SwitchToFiber(t_home);
#else
    setcontext(&t_home);
#endif
}

#if defined(_WIN32)
static void WINAPI fiber_trampoline_win(LPVOID param)
{
    fiber_body(static_cast<BpFiber*>(param));
}
#else
static void fiber_trampoline_posix(uint32_t lo, uint32_t hi)
{
    uintptr_t ptr = ((uintptr_t)hi << 32) | (uintptr_t)lo;
    fiber_body(reinterpret_cast<BpFiber*>(ptr));
}
#endif

static bool fiber_alloc_host(BpFiber* f)
{
#if defined(_WIN32)
    f->host = CreateFiberEx(64 * 1024, 64u * 1024 * 1024, FIBER_FLAG_FLOAT_SWITCH,
                            fiber_trampoline_win, f);
    return f->host != nullptr;
#else
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const size_t stack_bytes = 8u * 1024 * 1024;
    const size_t total = page + stack_bytes;
    void* mem = mmap(nullptr, total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return false;
    mprotect(mem, page, PROT_NONE); /* guard page at bottom of stack */
    f->stack_map = static_cast<uint8_t*>(mem);
    f->stack_map_size = total;

    if (getcontext(&f->uctx) != 0) {
        fiber_destroy_host(f);
        return false;
    }
    f->uctx.uc_stack.ss_sp = f->stack_map + page;
    f->uctx.uc_stack.ss_size = stack_bytes;
    f->uctx.uc_link = nullptr;
    const uintptr_t ptr = reinterpret_cast<uintptr_t>(f);
    const uint32_t lo = (uint32_t)(ptr & 0xFFFFFFFFu);
    const uint32_t hi = (uint32_t)((uint64_t)ptr >> 32);
    makecontext(&f->uctx, reinterpret_cast<void (*)()>(fiber_trampoline_posix), 2, lo, hi);
    return true;
#endif
}

static void fiber_prepare(BpFiber* f, const ppu_context* starter)
{
    if (f->prepared) return;
    memset(&f->ctx, 0, sizeof(f->ctx));
    uint32_t sp = ((f->stack_ea + f->stack_size) & ~0xFu) - 0x80u;
    memset(vm_base + sp, 0, 0x80);
    f->ctx.gpr[1]    = sp;
    f->ctx.gpr[2]    = f->toc;
    f->ctx.gpr[3]    = f->arg;
    f->ctx.gpr[13]   = starter ? starter->gpr[13] : 0;
    f->ctx.thread_id = starter ? starter->thread_id : 0;
    f->ctx.cia       = f->code;
    f->prepared      = true;
}

static void fiber_enter_from_thread(BpFiber* g)
{
    if (g->started) lifted_restore(g->saved);
    else lifted_restore(BpLiftedState{ &g->ctx, nullptr, 0, 0 });
    t_cur = g;
#if defined(_WIN32)
    SwitchToFiber(g->host);
#else
    swapcontext(&t_home, &g->uctx);
#endif
}

static void fiber_enter_from_fiber(BpFiber* from, BpFiber* to)
{
    if (to->started) lifted_restore(to->saved);
    else lifted_restore(BpLiftedState{ &to->ctx, nullptr, 0, 0 });
    t_cur = to;
#if defined(_WIN32)
    (void)from;
    SwitchToFiber(to->host);
#else
    swapcontext(&from->uctx, &to->uctx);
#endif
}

static uint64_t bp_fiber_ppu_init(void)
{
    return CELL_OK;
}

extern "C" uint64_t bp_fiber_ctx_attr_init(uint64_t attr_ea, uint64_t)
{
    if (!attr_ea) return BP_FIBER_ERR_INVAL;
    memset(vm_base + (uint32_t)attr_ea, 0, 0x40);
    return CELL_OK;
}

extern "C" uint64_t bp_fiber_ctx_init(uint64_t ctx_ea, uint64_t entry_opd, uint64_t arg,
                                      uint64_t stack_ea, uint64_t stack_size, uint64_t)
{
    const uint32_t ea = (uint32_t)ctx_ea;
    if (!ea || !entry_opd || !stack_ea || !stack_size) return BP_FIBER_ERR_INVAL;
    if (ea & 0xFu) return BP_FIBER_ERR_INVAL;

    uint32_t code = 0, toc = 0;
    ppu_opd_resolve((uint32_t)entry_opd, &code, &toc);
    if (!code) return BP_FIBER_ERR_INVAL;

    BpFiber* f = new BpFiber();
    f->ea         = ea;
    f->code       = code;
    f->toc        = toc;
    f->arg        = arg;
    f->stack_ea   = (uint32_t)stack_ea;
    f->stack_size = (uint32_t)stack_size;
    if (!fiber_alloc_host(f)) {
        delete f;
        return BP_FIBER_ERR_INVAL;
    }

    {
        std::lock_guard<std::mutex> g(s_fib_lock);
        BpFiber*& slot = s_fibers[ea];
        if (slot && slot != t_cur) {
            fiber_destroy_host(slot);
            delete slot;
        }
        slot = f;
    }
    static int logged = 0;
    if (logged++ < 16) {
        fprintf(stderr, "[%s] fiber init ctx=0x%08X entry=0x%08X (code 0x%08X) arg=0x%016llX stack=0x%08X+0x%X\n",
                g_fiber_tag, ea, (uint32_t)entry_opd, code, (unsigned long long)arg,
                (uint32_t)stack_ea, (uint32_t)stack_size);
    }
    return CELL_OK;
}

extern "C" uint64_t bp_fiber_ctx_finalize(uint64_t ctx_ea)
{
    std::lock_guard<std::mutex> g(s_fib_lock);
    auto it = s_fibers.find((uint32_t)ctx_ea);
    if (it == s_fibers.end()) return CELL_OK;
    BpFiber* f = it->second;
    if (f == t_cur) return BP_FIBER_ERR_PERM;
    fiber_destroy_host(f);
    delete f;
    s_fibers.erase(it);
    return CELL_OK;
}

extern "C" uint64_t bp_fiber_ctx_run(uint64_t ctx_ea, uint64_t cause_ea,
                                     uint64_t from_ea, uint64_t)
{
    BpFiber* f = fiber_find((uint32_t)ctx_ea);
    if (!f || f->exited) return BP_FIBER_ERR_INVAL;
    if (t_cur) return BP_FIBER_ERR_PERM;

#if defined(_WIN32)
    if (!t_home) {
        t_home = IsThreadAFiber() ? GetCurrentFiber()
                                  : ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
    }
    if (!t_home) return BP_FIBER_ERR_PERM;
#else
    t_home_valid = true;
#endif

    lifted_save(t_thread_saved);
    fiber_prepare(f, g_active_ctx);
    f->from = 0;
    fiber_enter_from_thread(f);

    lifted_restore(t_thread_saved);
    if ((uint32_t)cause_ea) bp_be32_write((uint32_t)cause_ea, 0);
    if ((uint32_t)from_ea)  bp_be32_write((uint32_t)from_ea, t_exit_from);
    return CELL_OK;
}

extern "C" uint64_t bp_fiber_ctx_switch(uint64_t ctx_ea, uint64_t from_ea, uint64_t)
{
    BpFiber* f = t_cur;
    if (!f) return BP_FIBER_ERR_PERM;
    BpFiber* g = fiber_find((uint32_t)ctx_ea);
    if (!g || g->exited) return BP_FIBER_ERR_INVAL;
    if (g != f) {
        lifted_save(f->saved);
        fiber_prepare(g, &f->ctx);
        g->from = f->ea;
        fiber_enter_from_fiber(f, g);
    }
    if ((uint32_t)from_ea) bp_be32_write((uint32_t)from_ea, f->from);
    return CELL_OK;
}

extern "C" void bp_fiber_dump_state(const char* tag)
{
    const char* lbl = tag ? tag : g_fiber_tag;
    std::lock_guard<std::mutex> g(s_fib_lock);
    for (const auto& kv : s_fibers) {
        const BpFiber* f = kv.second;
        fprintf(stderr, "[%s-WD]   fiber 0x%08X %s lr=0x%08X sp=0x%08X from=0x%08X\n",
                lbl, f->ea, f->exited ? "exited" : (f->started ? "started" : "new"),
                (uint32_t)f->ctx.lr, (uint32_t)f->ctx.gpr[1], f->from);
        if (f->started && !f->exited) {
            uint32_t sp = (uint32_t)f->ctx.gpr[1];
            fprintf(stderr, "[%s-WD]     chain:", lbl);
            for (int k = 0; k < 10 && sp && sp < 0xF0000000u; k++) {
                const uint32_t back = bp_be32_read(sp + 4);
                if (!back || back <= sp) break;
                fprintf(stderr, " 0x%X", bp_be32_read(back + 20));
                sp = back;
            }
            fprintf(stderr, "\n");
        }
    }
}

extern "C" void bp_fiber_reset_all_for_test(void)
{
    std::lock_guard<std::mutex> g(s_fib_lock);
    for (auto& kv : s_fibers) {
        fiber_destroy_host(kv.second);
        delete kv.second;
    }
    s_fibers.clear();
    t_cur = nullptr;
    t_exit_from = 0;
}

extern "C" void bp_fiber_register(const char* tag, bp_fn_lookup_t lookup_fn)
{
    if (tag) g_fiber_tag = tag;
    g_fiber_lookup = lookup_fn;

    ps3_hle_register(0x55870804u, "_cellFiberPpuInitialize", (void*)bp_fiber_ppu_init);
    ps3_hle_register(0x31252EC3u, "_cellFiberPpuContextAttributeInitialize", (void*)bp_fiber_ctx_attr_init);
    ps3_hle_register(0x72086315u, "cellFiberPpuContextInitialize", (void*)bp_fiber_ctx_init);
    ps3_hle_register(0xB3A48079u, "cellFiberPpuContextFinalize", (void*)bp_fiber_ctx_finalize);
    ps3_hle_register(0xABA1C563u, "cellFiberPpuContextRun", (void*)bp_fiber_ctx_run);
    ps3_hle_register(0xD0066B17u, "cellFiberPpuContextSwitch", (void*)bp_fiber_ctx_switch);
}
