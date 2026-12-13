#ifndef PSX_PERF_DEVICES_H
#define PSX_PERF_DEVICES_H

#ifdef PSX_PERF_FILE
#include <stdint.h>
#include <stdatomic.h>

/* One writer (emulation), one reader (sampler). Unsigned deltas handle
 * wraparound. Relaxed loads/stores avoid a locked increment per event. */
#define PSX_DEVICE_COUNTERS(X) \
    X(svc) X(svc_exact) X(svc_early) X(svc_dirty) \
    X(svc_unknown) X(due_vblank) X(due_timers) X(due_cd) \
    X(due_sio) X(due_spu) X(due_mdec_in) X(due_mdec_out) \
    X(due_dma_cd) X(due_dma_gpu) X(due_dma_other) X(due_cap) \
    X(due_sample) X(due_cycles) X(due_1) X(due_2_15) \
    X(due_16_255) X(due_256_4095) X(due_4096_plus) X(advances) \
    X(q_vblank) X(q_timers) X(q_cd) X(q_dma) \
    X(q_sio) X(q_spu) X(q_dma_irq) X(q_dma_visible) \
    X(q_gpu_ll) X(q_next_event) X(q_idle) X(q_internal) \
    X(mmio_mdec) X(mmio_dma) X(mmio_cd) X(mmio_timers) \
    X(mmio_spu) X(mmio_gpu) X(mmio_intc) X(mmio_other) \
    X(irq_checks) X(irq_at) X(irq_dispatch) X(irq_pending) \
    X(irq_delivered) \
    X(mo_words) X(mo_svc_w0) X(mo_svc_w1) X(mo_svc_w2) \
    X(mo_svc_w3p) X(mo_fast_svc) X(mo_fast_words) X(mo_fb_compete) \
    X(mo_fb_notready) X(mo_fb_accum) X(mo_fb_nowords) X(mo_fb_end) \
    X(mo_fb_cd) X(mo_fb_other_first) X(mo_fb_other_inside) X(mo_fb_tie) \
    X(mo_gap_n) X(mo_gap_cycles) X(mo_gap_le14) X(mo_gap_15_28) \
    X(mo_gap_29_100) X(mo_gap_gt100) \
    X(st_laps) X(st_pred) X(st_skip) X(st_skip_n) \
    X(st_skip_cyc) X(st_pred_ok) X(st_pred_bad) X(st_pred_abort) \
    X(st_pred_chk) X(st_skip_dma) X(st_only_ch1) X(st_rej_env) \
    X(st_rej_code) X(st_rej_irq) X(st_rej_seq) X(st_rej_regs) \
    X(st_rej_load) X(st_rej_cache) X(st_rej_cyc) X(st_rej_mmio) \
    X(st_rej_store) X(st_rej_dead) X(st_rej_s0) X(st_rej_maint) \
    X(st_rej_dma) X(st_rej_probe) X(st_rej_dest) X(st_svc) X(st_words) \
    X(vs_eligible) X(vs_pred) X(vs_pred_ok) X(vs_pred_bad) X(vs_pred_abort) \
    X(vs_skip) X(vs_skip_cyc) X(vs_writes) X(vs_rej_irq) X(vs_rej_env) \
    X(vs_rej_addr) X(vs_rej_code) X(vs_rej_value) X(vs_rej_seq) X(vs_rej_store) \
    X(vs_rej_event) X(vs_rej_mid) X(vs_rej_state) X(vs_rej_dead) X(vs_rej_maint) X(vs_rej_budget)
#define PERF_ID(name) PERF_##name,
enum PerfDeviceCounter { PSX_DEVICE_COUNTERS(PERF_ID) PERF_COUNT };
#undef PERF_ID
extern _Atomic(uint32_t) psx_device_counts[PERF_COUNT];
extern enum PerfDeviceCounter psx_perf_dma_source;

static inline void perf_device_add(enum PerfDeviceCounter id, uint32_t amount) {
    uint32_t n = atomic_load_explicit(&psx_device_counts[id], memory_order_relaxed);
    atomic_store_explicit(&psx_device_counts[id], n + amount, memory_order_relaxed);
}
#define PERF_DEVICE(name) perf_device_add(PERF_##name, 1u)

/* Hot guest blocks: block-entry counts per guest PC, kept by the emulation
 * thread only (psx_check_interrupts_at is the per-block call). The sampler
 * asks once a second (psx_blk_request); the emulation thread then extracts
 * the top 16, clears the table and publishes them (host_sampler.c). */
#define PERF_BLK_SLOTS 8192u
#define PERF_BLK_TOP   16u
extern uint32_t psx_blk_pc[PERF_BLK_SLOTS];
extern uint32_t psx_blk_cnt[PERF_BLK_SLOTS];     /* 0 = free slot */
extern uint32_t psx_blk_lost;                     /* hits with no free slot */
extern _Atomic(uint32_t) psx_blk_request;
void psx_perf_block_flush(void);                  /* emulation thread */

static inline void perf_block_hit(uint32_t pc) {
    if (atomic_load_explicit(&psx_blk_request, memory_order_relaxed))
        psx_perf_block_flush();
    uint32_t i = (pc * 2654435761u) >> 19;        /* 13 bits */
    for (uint32_t k = 0; k < 16u; k++, i = (i + 1u) & (PERF_BLK_SLOTS - 1u)) {
        if (psx_blk_cnt[i] == 0u) { psx_blk_pc[i] = pc; psx_blk_cnt[i] = 1u; return; }
        if (psx_blk_pc[i] == pc) { psx_blk_cnt[i]++; return; }
    }
    psx_blk_lost++;
}
#define PERF_BLOCK(pc) perf_block_hit((pc))
#define PERF_DMA_SOURCE(source) (psx_perf_dma_source = (source))
#else
#define PERF_DEVICE(name)
#define PERF_DMA_SOURCE(source)
#define PERF_BLOCK(pc)
#endif
#endif
