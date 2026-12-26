/*
 * bluepoint_spurs.cpp -- Shared SPURS 2.0, LFQueue, JobQueue Port2, and
 * AvconfExt HLE extensions for Bluepoint's ICO & Shadow of the Colossus engine.
 *
 * Bridges the remaining HLE gaps between upstream ps3recomp v0.20.0 and
 * Bluepoint's PS3 SDK 3.5.0 engine:
 *   1. Taskset -> SPURS ownership tracking across CreateTaskset,
 *      CreateTasksetWithAttribute, and CreateTaskset2.
 *   2. _cellSpursLFQueuePushBody (0x8A85674D): atomic guest-memory 128-byte
 *      CellSyncLFQueue push coordinated with spu_lockline_lock() and
 *      spu_coh_notify_write(), with taskset binding for SPURS | 1 signals.
 *   3. Shadow of the Colossus's SPURS JobQueue 2.0 / Port2 NIDs:
 *      _cellSpursCreateJobQueue (0xF244E799),
 *      _cellSpursJobQueuePort2PushJobBody (0xCF89F218),
 *      _cellSpursJobQueuePort2Sync (0xFACB3CED),
 *      and the six cellSpursJobQueueAttributeSet* NIDs.
 *   4. cellSysutilAvconfExt unnamed NID (0xFAA275A4) benign CELL_OK stub.
 *   5. Optional _cellSpursSendSignal filter/quiet override.
 */

#include "bluepoint_hle.h"

#include "ps3emu/error_codes.h"
#include "ps3emu/ps3types.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

extern "C" {
extern uint8_t* vm_base;
void ps3_hle_register(uint32_t nid, const char* name, void* handler);

/* SPU lock-line coherence & taskset signalling from ps3recomp_runtime */
void spu_lockline_lock(void);
void spu_lockline_unlock(void);
void spu_coh_notify_write(uint32_t ea);
void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);

/* Upstream ps3recomp v0.20.0 SPURS & JobQueue functions */
s32 cellSpursCreateTaskset(void* spurs, void* taskset, u64 args,
                           const u8* priority, u32 maxContention);
s32 cellSpursCreateTasksetWithAttribute(void* spurs, void* taskset, const void* attr);
s32 cellSpursCreateTaskset2(void* spurs, void* taskset, u64 attr_ea);

s32 cellSpursCreateJobQueue(void* spurs, void* jq, const void* attr,
                            const void* buf, u32 size);
s32 cellSpursJobQueuePort2PushSync(void* port, u32 tagMask, u32 isBlocking);
s32 cellSpursJobQueuePush(void* jq, const void* job, u32 sizeJob, u32 tag, void* id);
s32 cellSpursJobQueueWait(void* jq, u32 id);
}

static inline uint16_t g16(uint32_t ea)
{
    return (uint16_t)(((uint16_t)vm_base[ea] << 8) | vm_base[ea + 1]);
}

static inline uint32_t g32(uint32_t ea)
{
    return ((uint32_t)g16(ea) << 16) | g16(ea + 2);
}

static inline void p16(uint32_t ea, uint16_t v)
{
    vm_base[ea]     = (uint8_t)(v >> 8);
    vm_base[ea + 1] = (uint8_t)v;
}

static inline void p32(uint32_t ea, uint32_t v)
{
    p16(ea, (uint16_t)(v >> 16));
    p16(ea + 2, (uint16_t)v);
}

static const char*             g_spurs_tag     = "bp";
static bp_send_signal_filter_t g_signal_filter = nullptr;
static int                     g_quiet_signal  = 0;

/* ---------------------------------------------------------------------------
 * Taskset -> SPURS registry & LFQueue binding
 * -----------------------------------------------------------------------*/
static std::mutex s_ts_lock;
static struct { uint32_t taskset, spurs; } s_tasksets[64];
static unsigned s_ntasksets = 0;

static struct { uint32_t q, taskset; } s_qbind[32];
static unsigned s_nqbind = 0;

static uint32_t s_seen_q[16];
static unsigned s_seen_n[16];

extern "C" void bp_spurs_taskset_remember(uint32_t spurs_ea, uint32_t taskset_ea)
{
    std::lock_guard<std::mutex> g(s_ts_lock);
    for (unsigned i = 0; i < s_ntasksets; i++) {
        if (s_tasksets[i].taskset == taskset_ea) {
            s_tasksets[i].spurs = spurs_ea;
            return;
        }
    }
    if (s_ntasksets < 64) {
        s_tasksets[s_ntasksets++] = { taskset_ea, spurs_ea };
    }
}

static uint64_t bp_CreateTaskset(uint64_t spurs, uint64_t taskset, uint64_t args,
                                 uint64_t priority, uint64_t maxContention)
{
    s32 rc = cellSpursCreateTaskset((void*)(uintptr_t)spurs, (void*)(uintptr_t)taskset,
                                    args, (const u8*)(uintptr_t)priority, (u32)maxContention);
    if (rc == CELL_OK) bp_spurs_taskset_remember((uint32_t)spurs, (uint32_t)taskset);
    return (uint64_t)(int64_t)rc;
}

static uint64_t bp_CreateTasksetWithAttribute(uint64_t spurs, uint64_t taskset, uint64_t attr)
{
    s32 rc = cellSpursCreateTasksetWithAttribute((void*)(uintptr_t)spurs,
                                                 (void*)(uintptr_t)taskset,
                                                 (const void*)(uintptr_t)attr);
    if (rc == CELL_OK) bp_spurs_taskset_remember((uint32_t)spurs, (uint32_t)taskset);
    return (uint64_t)(int64_t)rc;
}

static uint64_t bp_CreateTaskset2(uint64_t spurs, uint64_t taskset, uint64_t attr_ea)
{
    s32 rc = cellSpursCreateTaskset2((void*)(uintptr_t)spurs, (void*)(uintptr_t)taskset, attr_ea);
    if (rc == CELL_OK) bp_spurs_taskset_remember((uint32_t)spurs, (uint32_t)taskset);
    return (uint64_t)(int64_t)rc;
}

/* ---------------------------------------------------------------------------
 * _cellSpursLFQueuePushBody (0x8A85674D)
 * -----------------------------------------------------------------------*/
static std::mutex s_push_lock;

static void lfqueue_signal(uint32_t q, uint32_t sig, uint16_t waiter_id)
{
    const uint32_t tid = waiter_id & 0xFFu;
    if (!(sig & 1u)) {
        spu_taskset_signal_task(sig, tid);
        return;
    }

    const uint32_t spurs = sig & ~0x7Fu;
    uint32_t hits[64];
    unsigned n = 0;
    uint32_t bound = 0;

    {
        std::lock_guard<std::mutex> g(s_ts_lock);
        for (unsigned i = 0; i < s_ntasksets; i++) {
            if (s_tasksets[i].spurs == spurs) hits[n++] = s_tasksets[i].taskset;
        }
        for (unsigned i = 0; i < s_nqbind; i++) {
            if (s_qbind[i].q == q) {
                bound = s_qbind[i].taskset;
                break;
            }
        }
        if (!bound && n == 1 && s_nqbind < 32) {
            s_qbind[s_nqbind++] = { q, hits[0] };
            bound = hits[0];
            fprintf(stderr, "[%s] LFQueue q=0x%08X bound to taskset 0x%08X\n",
                    g_spurs_tag, q, bound);
        }
    }

    if (bound) {
        spu_taskset_signal_task(bound, tid);
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        spu_taskset_signal_task(hits[i], tid);
    }
}

static void lfqueue_record(uint32_t q, uint32_t slot, uint32_t nh5, bool signalled)
{
    for (unsigned i = 0; i < 16; i++) {
        if (s_seen_q[i] && s_seen_q[i] != q) continue;
        s_seen_q[i] = q;
        if (s_seen_n[i]++ < 4) {
            fprintf(stderr, "[%s] LFQueuePush q=0x%08X slot=%u h5->%u%s\n",
                    g_spurs_tag, q, slot, nh5, signalled ? " (signalled waiter)" : "");
        }
        return;
    }
}

extern "C" uint64_t bp_spurs_lfqueue_push_body(uint64_t queue_ea, uint64_t buf_ea,
                                               uint64_t is_blocking)
{
    const uint32_t q = (uint32_t)queue_ea;
    const uint32_t src = (uint32_t)buf_ea;
    if (!q || !src) return (uint64_t)(int64_t)(s32)0x80410911u; /* TASK_ERROR_NULL_POINTER */
    if (q & 0x7Fu)  return (uint64_t)(int64_t)(s32)0x80410910u; /* TASK_ERROR_ALIGN */

    std::lock_guard<std::mutex> serial(s_push_lock);
    for (unsigned spins = 0;; spins++) {
        uint16_t waiter = 0;
        bool should_signal = false;
        uint32_t sig = 0;

        spu_lockline_lock();
        const uint32_t size  = g32(q + 0x10);
        const uint32_t depth = g32(q + 0x14);
        const uint32_t buf   = g32(q + 0x1C);
        if (!depth || depth > 0x7FFFu || !size) {
            spu_lockline_unlock();
            return (uint64_t)(int64_t)(s32)0x80410902u; /* TASK_ERROR_INVAL */
        }

        const uint32_t ring = depth * 2u;
        const uint32_t h1   = g16(q + 0x00);
        const uint32_t h4   = g16(q + 0x06);
        const uint32_t h5   = g16(q + 0x08);
        const uint32_t used = (h5 + ring - h1) % ring;

        if (used < depth) {
            const uint32_t slot = (h5 >= depth) ? (h5 - depth) : h5;
            memcpy(vm_base + buf + slot * size, vm_base + src, size);
            const uint32_t nh5 = (h5 + 1u == ring) ? 0u : (h5 + 1u);
            p16(q + 0x08, (uint16_t)nh5);

            const uint32_t pack_ea  = (g32(q + 0x24) == 3u) ? (q + 0x04) : (q + 0x30);
            const uint16_t pack     = g16(pack_ea);
            const uint32_t A        = (pack >> 10) & 31u;
            const uint32_t B        = (pack >> 5) & 31u;
            const uint32_t C        = pack & 31u;
            const uint32_t waiting  = (C + 30u - A) % 30u;
            const uint32_t signaled = (A + 30u - B) % 30u;
            const uint32_t avail    = (nh5 + ring - h4) % ring;
            if (waiting && signaled < avail) {
                waiter = g16(q + 0x32 + 2u * (A % 15u));
                const uint32_t nA = (A == 29u) ? 0u : (A + 1u);
                p16(pack_ea, (uint16_t)((pack & 0x83FFu) | (nA << 10)));
                should_signal = true;
                sig = g32(q + 0x74);
            }

            spu_coh_notify_write(q);
            spu_lockline_unlock();

            if (should_signal && sig) lfqueue_signal(q, sig, waiter);
            lfqueue_record(q, slot, nh5, should_signal);
            return CELL_OK;
        }
        spu_lockline_unlock();

        if (!is_blocking) return (uint64_t)(int64_t)(s32)0x80410901u; /* TASK_ERROR_AGAIN */
        if (spins < 64) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

extern "C" void bp_lfqueue_dump_state(const char* tag)
{
    const char* lbl = tag ? tag : g_spurs_tag;
    for (unsigned i = 0; i < 16 && s_seen_q[i]; i++) {
        const uint32_t q = s_seen_q[i];
        fprintf(stderr, "[%s-WD]   LFQueue 0x%08X: h1=%u h4=%u h5=%u depth=%u pack30=0x%04X dir=%u\n",
                lbl, q, g16(q), g16(q + 6), g16(q + 8), g32(q + 0x14), g16(q + 0x30), g32(q + 0x24));
    }
}

/* ---------------------------------------------------------------------------
 * Shadow of the Colossus SPURS JobQueue 2.0 / Port2 extended NIDs
 *
 * Documented in sp00nznet/shadowofthecolossus/docs/spurs2-wall.md:
 *   0xF244E799  _cellSpursCreateJobQueue
 *   0xCF89F218  _cellSpursJobQueuePort2PushJobBody
 *   0xFACB3CED  _cellSpursJobQueuePort2Sync
 *   0x0582338A  cellSpursJobQueueAttributeSetMaxSizeJobDescriptor
 *   0x0F03F712  cellSpursJobQueueAttributeSetGrabParameters
 *   0x1686957E  cellSpursJobQueueAttributeSetSubmitWithEntryLock
 *   0x742CEC0D  cellSpursJobQueueAttributeSetDoBusyWaiting
 *   0xE70F874E  cellSpursJobQueueAttributeSetIsHaltOnError
 *   0xFF03CC79  cellSpursJobQueueAttributeSetIsJobTypeMemoryCheck
 * -----------------------------------------------------------------------*/
static uint64_t bp_JqAttrSetU32(uint64_t attr_ea, uint64_t val, uint32_t field_off)
{
    const uint32_t a = (uint32_t)attr_ea;
    if (!a) return (uint64_t)(int64_t)(s32)0x80410A11u;
    p32(a + field_off, (uint32_t)val);
    return CELL_OK;
}

static uint64_t bp_JqAttrSetMaxSizeJobDesc(uint64_t attr, uint64_t val) { return bp_JqAttrSetU32(attr, val, 0x18); }
static uint64_t bp_JqAttrSetGrabParams(uint64_t attr, uint64_t maxGrab, uint64_t maxSize)
{
    const uint32_t a = (uint32_t)attr;
    if (!a) return (uint64_t)(int64_t)(s32)0x80410A11u;
    p32(a + 0x10, (uint32_t)maxGrab);
    p32(a + 0x14, (uint32_t)maxSize);
    return CELL_OK;
}
static uint64_t bp_JqAttrSetSubmitEntryLock(uint64_t attr, uint64_t v) { return bp_JqAttrSetU32(attr, v, 0x1C); }
static uint64_t bp_JqAttrSetDoBusyWaiting(uint64_t attr, uint64_t v)   { return bp_JqAttrSetU32(attr, v, 0x20); }
static uint64_t bp_JqAttrSetIsHaltOnError(uint64_t attr, uint64_t v)   { return bp_JqAttrSetU32(attr, v, 0x24); }
static uint64_t bp_JqAttrSetMemoryCheck(uint64_t attr, uint64_t v)     { return bp_JqAttrSetU32(attr, v, 0x28); }

static uint64_t bp_CreateJobQueueBody(uint64_t spurs, uint64_t jq, uint64_t attr,
                                      uint64_t buf, uint64_t size)
{
    s32 rc = cellSpursCreateJobQueue((void*)(uintptr_t)spurs, (void*)(uintptr_t)jq,
                                     (const void*)(uintptr_t)attr, (const void*)(uintptr_t)buf,
                                     (u32)size);
    return (uint64_t)(int64_t)rc;
}

/* _cellSpursJobQueuePort2PushJobBody(port, job, sizeJob, tag, id_out, isBlocking) */
static uint64_t bp_JqPort2PushJobBody(uint64_t port_ea, uint64_t job_ea, uint64_t size_job,
                                      uint64_t tag, uint64_t id_out_ea, uint64_t)
{
    if (!port_ea || !job_ea) return (uint64_t)(int64_t)(s32)0x80410A11u;
    /* Port stores parent job queue handle/pointer in its header. Forward through
     * upstream cellSpursJobQueuePush so registered SPU workloads execute. */
    const uint32_t jq_ea = g32((uint32_t)port_ea);
    void* jq_arg = (void*)(uintptr_t)(jq_ea ? jq_ea : (uint32_t)port_ea);
    s32 rc = cellSpursJobQueuePush(jq_arg, (const void*)(uintptr_t)job_ea,
                                   (u32)size_job, (u32)tag, (void*)(uintptr_t)id_out_ea);
    return (uint64_t)(int64_t)rc;
}

/* _cellSpursJobQueuePort2Sync(port, tagMask, isBlocking) */
static uint64_t bp_JqPort2Sync(uint64_t port_ea, uint64_t tag_mask, uint64_t is_blocking)
{
    if (!port_ea) return (uint64_t)(int64_t)(s32)0x80410A11u;
    s32 rc = cellSpursJobQueuePort2PushSync((void*)(uintptr_t)port_ea,
                                            (u32)tag_mask, (u32)is_blocking);
    return (uint64_t)(int64_t)rc;
}

/* cellSysutilAvconfExt unnamed NID 0xFAA275A4 (AV output gamma/ext query) */
static uint64_t bp_AvconfExt_FAA275A4(void)
{
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * _cellSpursSendSignal filter/quiet wrapper (0xE0A6DBE4)
 * -----------------------------------------------------------------------*/
static uint64_t bp_SendSignal(uint64_t taskset, uint64_t taskId)
{
    const uint32_t ts = (uint32_t)taskset;
    const uint32_t id = (uint32_t)taskId;
    if (g_signal_filter && g_signal_filter(ts, id)) {
        return CELL_OK;
    }
    if (!g_quiet_signal) {
        printf("[cellSpurs] _SendSignal(taskset=0x%08X id=%u)\n", ts, id);
    }
    if (ts) spu_taskset_signal_task(ts, id);
    return CELL_OK;
}

extern "C" void bp_spurs_reset_all_for_test(void)
{
    std::lock_guard<std::mutex> g(s_ts_lock);
    s_ntasksets = 0;
    s_nqbind = 0;
    memset(s_seen_q, 0, sizeof(s_seen_q));
    memset(s_seen_n, 0, sizeof(s_seen_n));
}

extern "C" void bp_spurs_register(const BluepointHleOptions* opts)
{
    if (opts) {
        if (opts->title_tag) g_spurs_tag = opts->title_tag;
        g_signal_filter = opts->signal_filter;
        g_quiet_signal  = opts->quiet_spurs_signal;
    }

    if (g_signal_filter || g_quiet_signal) {
        ps3_hle_register(0xE0A6DBE4u, "_cellSpursSendSignal", (void*)bp_SendSignal);
    }

    /* Taskset creation wrappers for LFQueue SPURS | 1 ownership resolution */
    ps3_hle_register(0x52CC6C82u, "cellSpursCreateTaskset", (void*)bp_CreateTaskset);
    ps3_hle_register(0xC10931CBu, "cellSpursCreateTasksetWithAttribute", (void*)bp_CreateTasksetWithAttribute);
    ps3_hle_register(0x4A6465E3u, "cellSpursCreateTaskset2", (void*)bp_CreateTaskset2);

    /* Atomic guest-memory LFQueue push */
    ps3_hle_register(0x8A85674Du, "_cellSpursLFQueuePushBody", (void*)bp_spurs_lfqueue_push_body);

    /* Extended SPURS JobQueue 2.0 / Port2 NIDs (Shadow of the Colossus) */
    ps3_hle_register(0xF244E799u, "_cellSpursCreateJobQueue", (void*)bp_CreateJobQueueBody);
    ps3_hle_register(0xCF89F218u, "_cellSpursJobQueuePort2PushJobBody", (void*)bp_JqPort2PushJobBody);
    ps3_hle_register(0xFACB3CEDu, "_cellSpursJobQueuePort2Sync", (void*)bp_JqPort2Sync);
    ps3_hle_register(0x0582338Au, "cellSpursJobQueueAttributeSetMaxSizeJobDescriptor", (void*)bp_JqAttrSetMaxSizeJobDesc);
    ps3_hle_register(0x0F03F712u, "cellSpursJobQueueAttributeSetGrabParameters", (void*)bp_JqAttrSetGrabParams);
    ps3_hle_register(0x1686957Eu, "cellSpursJobQueueAttributeSetSubmitWithEntryLock", (void*)bp_JqAttrSetSubmitEntryLock);
    ps3_hle_register(0x742CEC0Du, "cellSpursJobQueueAttributeSetDoBusyWaiting", (void*)bp_JqAttrSetDoBusyWaiting);
    ps3_hle_register(0xE70F874Eu, "cellSpursJobQueueAttributeSetIsHaltOnError", (void*)bp_JqAttrSetIsHaltOnError);
    ps3_hle_register(0xFF03CC79u, "cellSpursJobQueueAttributeSetIsJobTypeMemoryCheck", (void*)bp_JqAttrSetMemoryCheck);

    /* AV conf extension used by SotC */
    ps3_hle_register(0xFAA275A4u, "cellSysutilAvconfExt_FAA275A4", (void*)bp_AvconfExt_FAA275A4);
}

extern "C" void bp_hle_register_all(const BluepointHleOptions* opts)
{
    bp_spurs_register(opts);
    bp_fiber_register(opts ? opts->title_tag : "bp", opts ? opts->lookup_fn : nullptr);
}
