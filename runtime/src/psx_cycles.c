/* psx_cycles.c — PSX guest CPU cycle clock. */

#include "perf_devices.h"
#include "psx_cycles.h"
#include "psx_cycle_freeze.h"
#include "cpu_state.h"
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER)
#include <intrin.h>       /* MSVC intrinsics: _BitScanReverse (no __builtin_clz) */
#endif
#include "cdrom.h"
#include "dma.h"
#include "interrupts.h"
#include "sio.h"
#include "starvation_ring.h"
#include "timers.h"
#if defined(PSX_HAS_RECOMP_NET)
#include "psx_netplay.h"
#endif
#ifdef PSX_COSIM
#include "cosim_state.h"
#endif

uint64_t psx_cycle_count = 0;
uint32_t g_psx_gcs_recip_q16 = 65536u;
uint32_t g_psx_gcs_frac = 0u;
static uint32_t s_psx_gcs_cfg = 1u;     /* [timing] guest_cycle_scale */
static uint32_t s_psx_gcs_live = 1u;
static int      s_psx_gcs_gated = 0;    /* guest_cycle_scale_gated (mod gate) */
static int      s_psx_gcs_open = 0;     /* mod gate state */
/* [timing] guest_cycle_scale_gate: RAM predicates, all must hold. */
typedef struct { uint32_t phys, size, mask, value; } PsxGcsRamPred;
static PsxGcsRamPred s_psx_gcs_ram[PSX_GCS_RAM_GATE_MAX];
static uint32_t s_psx_gcs_ram_n = 0;
static int      s_psx_gcs_ram_open = 0; /* last VBlank's verdict */
static uint32_t (*s_psx_gcs_ram_read)(uint32_t phys, uint32_t size) = NULL;

static void psx_guest_cycle_scale_apply(void) {
    const int open = (!s_psx_gcs_gated || s_psx_gcs_open) &&
                     (s_psx_gcs_ram_n == 0u || s_psx_gcs_ram_open);
    uint32_t n = open ? s_psx_gcs_cfg : 1u;
    if (n == s_psx_gcs_live) return;
    s_psx_gcs_live = n;
    g_psx_gcs_recip_q16 = psx_gcs_recip_for(n);
    g_psx_gcs_frac = 0u;
}

void psx_guest_cycle_scale_set(uint32_t scale) {
    if (scale < 1u) scale = 1u;
    if (scale > 64u) scale = 64u;
    s_psx_gcs_cfg = scale;
    psx_guest_cycle_scale_apply();
}

void psx_guest_cycle_scale_set_gated(int gated) {
    s_psx_gcs_gated = gated ? 1 : 0;
    psx_guest_cycle_scale_apply();
}

void psx_guest_cycle_scale_gate_open(int open) {
    s_psx_gcs_open = open ? 1 : 0;
    psx_guest_cycle_scale_apply();
}

void psx_guest_cycle_scale_set_ram_reader(uint32_t (*read)(uint32_t phys, uint32_t size)) {
    s_psx_gcs_ram_read = read;
}

int psx_guest_cycle_scale_ram_gate_add(uint32_t addr, uint32_t size,
                                       uint32_t mask, uint32_t value) {
    const uint32_t phys = addr & 0x1FFFFFFFu;
    if (s_psx_gcs_ram_n >= (uint32_t)PSX_GCS_RAM_GATE_MAX) return 0;
    if (size != 1u && size != 2u && size != 4u) return 0;
    if ((phys & (size - 1u)) != 0u || phys >= 0x00800000u) return 0;  /* main RAM */
    if (size < 4u) mask &= (1u << (8u * size)) - 1u;
    s_psx_gcs_ram[s_psx_gcs_ram_n].phys = phys;
    s_psx_gcs_ram[s_psx_gcs_ram_n].size = size;
    s_psx_gcs_ram[s_psx_gcs_ram_n].mask = mask;
    s_psx_gcs_ram[s_psx_gcs_ram_n].value = value & mask;
    s_psx_gcs_ram_n++;
    s_psx_gcs_ram_open = 0;                 /* shut until the first VBlank */
    psx_guest_cycle_scale_apply();
    return 1;
}

void psx_guest_cycle_scale_ram_gate_clear(void) {
    s_psx_gcs_ram_n = 0u;
    s_psx_gcs_ram_open = 0;
    psx_guest_cycle_scale_apply();
}

/* VBlank edge (interrupts.c fire_vblank_edge): a guest-time point, so every
 * peer and every rollback re-simulation sees the same verdict. */
void psx_guest_cycle_scale_vblank(void) {
    if (s_psx_gcs_ram_n == 0u || !s_psx_gcs_ram_read) return;
    int open = 1;
    for (uint32_t i = 0; open && i < s_psx_gcs_ram_n; i++) {
        const PsxGcsRamPred *p = &s_psx_gcs_ram[i];
        open = (s_psx_gcs_ram_read(p->phys, p->size) & p->mask) == p->value;
    }
    if (open == s_psx_gcs_ram_open) return;
    s_psx_gcs_ram_open = open;
    psx_guest_cycle_scale_apply();
}

/* Public mod API (mod_plugins.h): the mod gate. */
void psx_mod_set_guest_cycle_scale_gate(int open) { psx_guest_cycle_scale_gate_open(open); }
uint32_t psx_mod_guest_cycle_scale(void) { return s_psx_gcs_live; }

void psx_guest_cycle_scale_snapshot(uint32_t out[3]) {
    out[0] = g_psx_gcs_frac;
    out[1] = (uint32_t)s_psx_gcs_open;
    out[2] = (uint32_t)s_psx_gcs_ram_open;
}

void psx_guest_cycle_scale_restore(const uint32_t in[3]) {
    s_psx_gcs_open = in[1] ? 1 : 0;
    s_psx_gcs_ram_open = in[2] ? 1 : 0;
    psx_guest_cycle_scale_apply();
    g_psx_gcs_frac = PSX_GCS_ACTIVE() ? (in[0] & 0xFFFFu) : 0u;
}

uint32_t psx_guest_cycle_scale(void) { return s_psx_gcs_live; }
uint32_t psx_guest_cycle_scale_config(void) { return s_psx_gcs_cfg; }
uint32_t g_psx_cyc_batch = 0;
uint32_t g_psx_cyc_batch_limit = 0;
int      g_psx_cyc_bb_defer = 0;
uint32_t *g_psx_cyc_local_acc = NULL;
static int      s_cycle_replay_active = 0;
static uint64_t s_cycle_replay_live = 0;

/* ---- guest-time freeze: render passes and uncharged calls
 * (see psx_cycle_freeze.h) ---- */
int g_psx_render_pass_active = 0;
int g_psx_guest_time_frozen = 0;
static uint64_t s_freeze_start = 0;
static uint64_t s_freeze_limit = 0;
static void   (*s_freeze_overrun)(void) = 0;
static int      s_uncharged_active = 0;
static int      s_uncharged_thawed = 0;

static void psx_cycle_freeze_tick(void) {
    extern uint64_t g_psx_cycle_fast_limit;
    /* Come back at most every 16K cycles for the watchdog; never service. */
    psx_next_service_cycle = psx_cycle_count + 16384u;
    g_psx_cycle_fast_limit = 0;
    if (!s_freeze_limit || psx_cycle_count - s_freeze_start <= s_freeze_limit)
        return;
    if (s_uncharged_active) {
        /* Over budget: the rest of the call runs on the live clock, and every
         * cycle it executed so far is charged. Devices catch up from where
         * they stopped at the next charge, in event-bounded steps. */
        g_psx_guest_time_frozen = 0;
        s_freeze_limit = 0;
        s_uncharged_thawed = 1;
        psx_next_service_cycle = 0;
        return;
    }
    if (s_freeze_overrun) {
        void (*overrun)(void) = s_freeze_overrun;
        s_freeze_overrun = 0;
        overrun();
    }
}

int psx_cycle_replay_begin(uint64_t start_cycle) {
    extern int g_ls_replay_active;
    if (!g_ls_replay_active || s_cycle_replay_active) return 0;
    s_cycle_replay_live = psx_cycle_count;
    psx_cycle_count = start_cycle;
    s_cycle_replay_active = 1;
    return 1;
}

uint64_t psx_cycle_replay_end(void) {
    uint64_t replay_cycle = psx_cycle_count;
    if (s_cycle_replay_active) {
        psx_cycle_count = s_cycle_replay_live;
        s_cycle_replay_active = 0;
    }
    return replay_cycle;
}

/* Throttle watchdog check to once per ~64K cycles (header hot path). */
uint32_t psx_watchdog_throttle = 0;
uint32_t psx_pc_sample_throttle = 0;

/* Conservative event-granularity diagnostic (set via debug cmd
 * overlay_native_event_granularity). Normally psx_advance_cycles charges a
 * whole basic block's cycles in ONE step, so every device advances N cycles at
 * once and any events that came due at sub-block cycles all fire together, in
 * the fixed device order below (sio,cdrom,dma,timers,interrupts) — NOT in true
 * due-cycle order. The dirty-RAM interpreter avoids this only because it calls
 * us with N=1 per instruction. When this flag is set, a batched (N>1) advance
 * is split into N single-cycle steps, so device events fire at their true
 * due-cycle in order — i.e. native execution gets the same event timeline the
 * interpreter produces. Diagnostic: if the village->overworld blue screen
 * clears with this on, the root cause is per-block event-ordering, and the
 * real fix is a due-cycle event scheduler (run-to-next-event), not this. */
int g_event_step_conservative = 0;

/* Env opt-in (PSX_EVENT_STEP_CONSERVATIVE=1) so the diagnostic is reachable in
 * production builds too, where the TCP setter doesn't exist — the determinism
 * A/B ("do the fast-limit and conservative paths present the same guest event
 * timeline?") needs the production binary to run BOTH ways. */
void psx_event_step_conservative_env_init(void) {
    const char *e = getenv("PSX_EVENT_STEP_CONSERVATIVE");
    if (e && e[0] == '1') g_event_step_conservative = 1;
}

static void advance_devices(uint32_t c) {
    PERF_DEVICE(advances);
    psx_cycle_count += (uint64_t)c;
    sio_advance(c);
    cdrom_advance(c);
    dma_advance(c);
    timers_advance(c);
    interrupts_advance_cycles(c);
    psx_spu_sample_event_service();
}

/* ===== Event-deadline device servicing (production fast path) =================
 *
 * The faithful core charges guest cycles PER INSTRUCTION (psx_cyc.h §1), and the
 * legacy path below walked EVERY device on EVERY charge — ~10 host calls per
 * guest instruction, ~300M calls/s: the whole prod build pegged a core inside
 * psx_advance_cycles (gdb-sampled 14/14, leaves = timers/cdrom/dma/interrupts).
 *
 * FAITHFUL_TIMING_PLAN.md's target architecture is the fix: cycles accumulate
 * into the ONE global counter cheaply; devices are only SERVICED when the next
 * event deadline is reached (cycles_to_next_event(): min over vblank / timer /
 * cdrom / dma / sio IRQ distances), or when guest code touches device MMIO
 * (memory.c calls psx_devices_mmio_sync() so reads see current state and writes
 * that re-arm a device force a deadline recompute).
 *
 * Guest-visible semantics are IDENTICAL: servicing rewinds psx_cycle_count to
 * the devices' synced position and re-plays the gap through the SAME
 * vblank-bounded chunk loop the legacy path used, so device code observes the
 * exact same cycle values it always did, and no event can fire late because the
 * deadline is by construction <= the earliest device event (hard-capped at
 * DEADLINE_HARD_CAP for IRQ-masked device progress + frame pacing).
 *
 * The exact per-charge path is kept verbatim for PSX_COSIM builds (oracle
 * determinism / checkpoint alignment) and for the g_event_step_conservative
 * diagnostic toggle. */
#define PSX_DEADLINE_HARD_CAP 16384u

static uint64_t s_devices_synced_cycle = 0;  /* devices are advanced up to here */
/* Exported for the inlined psx_advance_cycles / psx_cyc_charge hot path. */
uint64_t psx_next_service_cycle = 0;         /* absolute; 0 = dirty, recompute  */
int      psx_in_device_service  = 0;         /* re-entrancy guard               */
int      g_plp_cycle_diag       = 0;
uint64_t g_plp_adv_calls        = 0;
uint32_t g_plp_adv_max_chunk    = 0;
uint64_t g_plp_adv_sum          = 0;
uint64_t g_plp_svc_calls        = 0;
#define s_next_service_cycle psx_next_service_cycle
#define s_in_device_service  psx_in_device_service
static uint64_t s_next_watchdog        = 0;
static uint64_t s_next_pc_sample       = 0;

/* Guest-cycle profile sampler (guest_cycle_profile.c). Every `period` guest
 * cycles the installed hook records where the guest is. The next sample point
 * is folded into the service deadline, so a sample lands on the first charge
 * that crosses it -- not on whatever MMIO access or device event happened to
 * trigger servicing -- which keeps the attribution unbiased. A charge that
 * jumps several periods at once (idle skip, a long stall) reports the number
 * of periods crossed so those cycles stay credited to the code that spent
 * them. Period 0 or no hook = off; the unit tests that link this file
 * without the ring see NULL. */
uint32_t psx_cycle_sample_period = 0;
void   (*psx_cycle_sample_hook)(uint64_t cycle, uint32_t periods) = NULL;
static uint64_t s_next_cycle_sample    = 0;

static void psx_cycle_sample_check(uint64_t target) {
    const uint32_t period = psx_cycle_sample_period;
    if (!period || !psx_cycle_sample_hook) return;
    /* First use, or the clock was rewound (savestate / boot reset). */
    if (s_next_cycle_sample == 0u || s_next_cycle_sample > target + period) {
        s_next_cycle_sample = target + period;
        return;
    }
    if (target < s_next_cycle_sample) return;
    uint64_t n = (target - s_next_cycle_sample) / period + 1u;
    s_next_cycle_sample += n * (uint64_t)period;
    psx_cycle_sample_hook(target, n > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)n);
}

/* Absolute inclusive limit for dirty_ram_interp.c's exact one-cycle path.
 * Zero means that the next charge must visit psx_advance_cycles(). */
uint64_t g_psx_cycle_fast_limit = 0;

#ifdef PSX_PERF_FILE
/* Only a published deadline can trigger a service. Replay probes inside
 * that service and early MMIO syncs must not count as expired deadlines. */
static enum PerfDeviceCounter perf_nearest, perf_published;
static uint32_t perf_period;
static uint64_t perf_deadline;

static void perf_service(uint64_t target) {
    PERF_DEVICE(svc);
    if (!psx_next_service_cycle) {
        PERF_DEVICE(svc_dirty);
    } else if (target < psx_next_service_cycle) {
        PERF_DEVICE(svc_early);
    } else if (perf_deadline != psx_next_service_cycle) {
        PERF_DEVICE(svc_unknown);
    } else {
        perf_device_add(perf_published, 1);
        perf_device_add(PERF_due_cycles, perf_period);
        perf_device_add(perf_period == 1 ? PERF_due_1 :
                        perf_period < 16 ? PERF_due_2_15 :
                        perf_period < 256 ? PERF_due_16_255 :
                        perf_period < 4096 ? PERF_due_256_4095 : PERF_due_4096_plus, 1);
    }
}
#endif

/* Distance to the nearest INTERNAL device event, mask-blind (i_mask =
 * all-unmasked). This is the chunking bound for catch-up: the sio/cdrom/dma
 * *_advance() functions fire at most ONE event boundary per call (their
 * legacy caller stepped 1 cycle at a time), so every catch-up chunk must land
 * exactly ON the nearest event so chained sequences (SIO byte -> ack -> next
 * byte; CD sector trains) replay event-by-event, and so events armed while
 * their IRQ is masked in I_MASK still process on time (games poll I_STAT). */
static uint32_t devices_cycles_to_next_internal_event(void) {
    PERF_DEVICE(q_internal);
    uint32_t best = interrupts_cycles_to_vblank();   /* frame pacing always */
#ifdef PSX_PERF_FILE
    uint32_t interrupts_until = best;
#endif
    uint32_t t = timers_cycles_to_irq(0xFFFFFFFFu);  if (t < best) best = t;
    uint32_t c = cdrom_cycles_to_irq(0xFFFFFFFFu);   if (c < best) best = c;
    uint32_t d = dma_cycles_to_internal_event();     if (d < best) best = d;
    uint32_t s = sio_cycles_to_irq(0xFFFFFFFFu);     if (s < best) best = s;
    uint32_t a = psx_spu_sample_event_cycles_to_next(); if (a < best) best = a;
#ifdef PSX_PERF_FILE
    /* Strict minima above give ties to the first query. */
    perf_nearest = best == interrupts_until ? PERF_due_vblank :
                   best == t ? PERF_due_timers : best == c ? PERF_due_cd :
                   best == d ? psx_perf_dma_source : best == s ? PERF_due_sio : PERF_due_spu;
#endif
    if (best == 0) best = 1;    /* due/overdue: process within one cycle */
    return best;
}

/* Wait-loop observation boundary. Device catch-up remains mask-blind and
 * replays every intermediate timer/DMA/SIO transition, but a CPU loop with no
 * stores or MMIO cannot observe a masked IRQ until it becomes deliverable.
 * Stopping at every masked timer target turned a safe VBlank/CD wait skip into
 * tens of thousands of host-side re-detections per second. VBlank remains an
 * unconditional ceiling so frame pacing is never crossed in one jump. */
static uint32_t devices_cycles_to_next_idle_event(void) {
    PERF_DEVICE(q_idle);
    extern uint32_t i_mask;
    uint32_t best = interrupts_cycles_to_vblank();
    uint32_t t = timers_cycles_to_irq(i_mask);  if (t < best) best = t;
    uint32_t c = cdrom_cycles_to_irq(i_mask);   if (c < best) best = c;
    uint32_t d = dma_cycles_to_deliverable_irq(i_mask); if (d < best) best = d;
    uint32_t s = sio_cycles_to_irq(i_mask);     if (s < best) best = s;
    /* SPU IRQ9 is raised by the guest-clock sample scheduler, not by a device
     * *_advance(); a poll loop waiting on it must not be skipped across several
     * 768-cycle sample boundaries before it can acknowledge and re-arm. Only an
     * unmasked IRQ9 is observable, like the other sources above. */
    if (i_mask & (1u << IRQ_SPU)) {
        uint32_t a = psx_spu_sample_event_cycles_to_next(); if (a < best) best = a;
    }
    if (best == 0) best = 1;
    return best;
}

/* Test/diagnostic accessor for the idle-skip observation boundary above. */
uint32_t psx_idle_cycles_to_next_observable_event(void) {
    return devices_cycles_to_next_idle_event();
}

static void psx_devices_recompute_deadline(void) {
    uint32_t next = devices_cycles_to_next_internal_event();
#ifdef PSX_PERF_FILE
    perf_published = next > PSX_DEADLINE_HARD_CAP ? PERF_due_cap : perf_nearest;
#endif
    if (next > PSX_DEADLINE_HARD_CAP) next = PSX_DEADLINE_HARD_CAP;
    if (psx_cycle_sample_period && s_next_cycle_sample > psx_cycle_count) {
        uint64_t d = s_next_cycle_sample - psx_cycle_count;
        if (d < next) {
#ifdef PSX_PERF_FILE
            perf_published = PERF_due_sample;
#endif
            next = (uint32_t)d;
        }
    }
    psx_next_service_cycle = psx_cycle_count + (uint64_t)next;
#ifdef PSX_PERF_FILE
    perf_period = next;
    perf_deadline = psx_next_service_cycle;
#endif
}

/* ===== F6b: MDEC DMA-out fast path (PSX_F6B_MDEC_OUT, default ON) ============
 * The chunked catch-up loop below visits the devices once per DMA word (every
 * 14 cycles while an MDEC->RAM transfer runs): ~3.4 advances and six deadline
 * queries per word. When the whole remaining window ends STRICTLY before the
 * next event of every other device, nothing but ch1's own words happens in it,
 * so the words are written at their own cycles (dma.c) and every other device
 * is advanced ONCE over the window -- the same step the loop already takes when
 * a window holds no event. Anything else (tie or event inside the window, end
 * of transfer, drain of the MDEC output, another DMA channel moving, CD audio /
 * lid / queued command / pending response) returns 0 and the unchanged loop
 * runs from the start. PSX_F6B_MDEC_OUT=0 disables it (astra2 behaviour). */
static int s_f6b_mdec_out = -1;

static int f6b_mdec_out_enabled(void) {
    if (s_f6b_mdec_out < 0) {
        const char *e = getenv("PSX_F6B_MDEC_OUT");
        s_f6b_mdec_out = !(e && e[0] == '0');
    }
    return s_f6b_mdec_out;
}

/* advance_devices() minus dma_advance(): with every other DMA channel idle and
 * ch1 already moved by dma_mdec_out_fast_run(), dma_advance() has no effect. */
static void advance_devices_no_dma(uint32_t c) {
    PERF_DEVICE(advances);
    psx_cycle_count += (uint64_t)c;
    sio_advance(c);
    cdrom_advance(c);
    timers_advance(c);
    interrupts_advance_cycles(c);
    psx_spu_sample_event_service();
}

/* Cycles until the nearest event of every device except ch1, measured from the
 * device-sync point (mask-blind, as the chunked loop). */
static uint32_t f6b_foreign_horizon(void) {
    uint32_t m = interrupts_cycles_to_vblank();
    uint32_t t = timers_cycles_to_irq(0xFFFFFFFFu);  if (t < m) m = t;
    uint32_t c = cdrom_cycles_to_irq(0xFFFFFFFFu);   if (c < m) m = c;
    uint32_t s = sio_cycles_to_irq(0xFFFFFFFFu);     if (s < m) m = s;
    uint32_t a = psx_spu_sample_event_cycles_to_next(); if (a < m) m = a;
    return m;
}

/* Returns 1 if the service window [psx_cycle_count, +window) was fully done. */
static int mdec_out_fast_try(uint32_t window) {
    uint32_t first = 0, n = 0;
    switch (dma_mdec_out_fast_probe(window, &first, &n)) {
    case DMA_MO_OK: break;
    case DMA_MO_COMPETE:  PERF_DEVICE(mo_fb_compete);  return 0;
    case DMA_MO_NOTREADY: PERF_DEVICE(mo_fb_notready); return 0;
    case DMA_MO_ACCUM:    PERF_DEVICE(mo_fb_accum);    return 0;
    case DMA_MO_NOWORDS:  PERF_DEVICE(mo_fb_nowords);  return 0;
    case DMA_MO_END:      PERF_DEVICE(mo_fb_end);      return 0;
    default: return 0;                       /* no plain ch1 transfer */
    }
    if (!cdrom_window_is_plain()) { PERF_DEVICE(mo_fb_cd); return 0; }
    uint32_t m = f6b_foreign_horizon();
#ifdef PSX_PERF_FILE
    {
        uint32_t g = m > 4096u ? 4096u : m;
        PERF_DEVICE(mo_gap_n);
        perf_device_add(PERF_mo_gap_cycles, g);
        perf_device_add(m <= 14u ? PERF_mo_gap_le14 : m <= 28u ? PERF_mo_gap_15_28 :
                        m <= 100u ? PERF_mo_gap_29_100 : PERF_mo_gap_gt100, 1u);
    }
#endif
    if (m <= window) {
#ifdef PSX_PERF_FILE
        if (m >= first && (m - first) % 14u == 0u) PERF_DEVICE(mo_fb_tie);
        if (m <= first) PERF_DEVICE(mo_fb_other_first);
        else PERF_DEVICE(mo_fb_other_inside);
#endif
        return 0;
    }
    PERF_DEVICE(mo_fast_svc);
    dma_mdec_out_fast_run(window, n);
    advance_devices_no_dma(window);
    interrupts_service_scheduled_events();
    return 1;
}

void psx_devices_service_to_now(void) {
    if (g_psx_guest_time_frozen) { psx_cycle_freeze_tick(); return; }
    if (s_in_device_service) return;                 /* device code charged cycles: absorb */
#ifdef PSX_PERF_FILE
    perf_service(psx_cycle_count);
#endif
    if (g_plp_cycle_diag) g_plp_svc_calls++;
    g_psx_cycle_fast_limit = 0;
    s_in_device_service = 1;
    uint64_t target = psx_cycle_count;
    if (s_devices_synced_cycle < target) {
        /* Rewind and re-play the gap in event-bounded chunks so device
         * callbacks see the same incremental psx_cycle_count they always did
         * and no chunk ever skips OVER a device event boundary. */
        psx_cycle_count = s_devices_synced_cycle;
        interrupts_service_scheduled_events();
#ifdef PSX_PERF_FILE
        const uint32_t perf_w0 = dma_perf_mdec_out_words();
#endif
        const int mdec_out_fast = f6b_mdec_out_enabled() && !g_event_step_conservative;
        while (psx_cycle_count < target) {
            uint32_t remaining = (uint32_t)(target - psx_cycle_count);
            if (mdec_out_fast && mdec_out_fast_try(remaining)) continue;
            uint32_t step = remaining;
            uint32_t to_ev = devices_cycles_to_next_internal_event();
            if (to_ev > 0 && to_ev < step) step = to_ev;
            if (step == 0) step = 1;
            /* Preserve interval causality at an advertised event boundary.
             * Devices are advanced in a fixed dependency order (CD before DMA,
             * MDEC input before output). Passing the whole D-cycle interval to
             * each device lets a state created by an earlier device at cycle D
             * be treated by a later device as though it existed for all D
             * cycles. Advance the quiet prefix first, then the boundary cycle:
             * this is exactly the conservative timeline with O(events), not
             * O(cycles), host calls. */
            if (step > 1u && to_ev == step) {
                advance_devices(step - 1u);
                step = 1u;
            }
            advance_devices(step);
            interrupts_service_scheduled_events();
        }
#ifdef PSX_PERF_FILE
        {
            uint32_t w = dma_perf_mdec_out_words() - perf_w0;
            perf_device_add(w == 0 ? PERF_mo_svc_w0 : w == 1 ? PERF_mo_svc_w1 :
                            w == 2 ? PERF_mo_svc_w2 : PERF_mo_svc_w3p, 1u);
        }
#endif
        s_devices_synced_cycle = target;
    }
    psx_cycle_sample_check(target);
    psx_devices_recompute_deadline();
    psx_in_device_service = 0;

    /* Sparse host maintenance (was on every psx_advance_cycles). HARD_CAP
     * guarantees we land here at least every 16K guest cycles. */
    if (target >= s_next_watchdog) {
        s_next_watchdog = target + 65536ull;
        psx_cycles_watchdog_fire();
#if defined(PSX_HAS_RECOMP_NET)
        /* INPUT/CONFIRM retransmit during BIOS free-run (before vblank admit). */
        if (psx_netplay_active())
            psx_netplay_pump();
#endif
    }
    if (target >= s_next_pc_sample) {
        s_next_pc_sample = target + 1048576ull;
        psx_cycles_pc_sample_fire();
    }
}

/* memory.c hook: called at the top of every device-MMIO read/write wrapper.
 * Catch devices up so the handler sees current state, then recompute the
 * deadline immediately (a write may re-arm a shorter event). Previously this
 * set psx_next_service_cycle=0 ("dirty"), forcing the *next* per-instruction
 * advance through service_to_now even when already synced — MotK FMV pays
 * that on every GPU/CD/MDEC MMIO touch. Recompute here instead. */
void psx_devices_mmio_sync(void) {
    psx_cyc_batch_flush();
    if (g_psx_guest_time_frozen) { psx_cycle_freeze_tick(); return; }
    if (s_devices_synced_cycle != psx_cycle_count) {
        psx_devices_service_to_now();
    } else {
        psx_devices_recompute_deadline();
    }
}

/* F6b #1 (x86e): MMIO access whose register can neither observe nor re-arm a
 * scheduled device (GPU GP0/GP1/GPUREAD/GPUSTAT, memory control, RAM size,
 * expansion POST — the ranges are classified in memory.c mmio_pre_access()).
 * Same contract as psx_devices_mmio_sync() for the parts that matter here:
 * the deferred cycle batch is published first (so any cycle read is current)
 * and a frozen guest time still ticks the freeze watchdog. The device catch-up
 * itself is skipped: those registers do not read timer/CD/DMA/SIO/SPU state
 * and do not change any device deadline, so every event keeps firing at its
 * scheduled cycle through the deadline path — the state a normal instruction
 * boundary already has. PSX_OPT_F6B=0 is honoured by the caller, which then
 * uses the full psx_devices_mmio_sync(). Declared locally in memory.c: the
 * shared header psx_cycles.h is part of the codegen hash and must not move. */
void psx_devices_mmio_sync_fast(void) {
    psx_cyc_batch_flush();
    if (g_psx_guest_time_frozen) { psx_cycle_freeze_tick(); return; }
}

/* Exact per-charge path (legacy semantics). Used by PSX_COSIM builds and the
 * g_event_step_conservative diagnostic; also keeps the deadline-path state
 * coherent so the two can interleave (the runtime toggle flips mid-run). */
static void psx_advance_cycles_exact(uint32_t cycles) {
    PERF_DEVICE(svc);
    PERF_DEVICE(svc_exact);
#ifdef PSX_COSIM
    /* First-divergence oracle: the guest-cycle counter is the ONLY clock both backends
     * share identically, so it is the alignment point for the full-state hash. */
    cosim_tick();
#endif
    interrupts_service_scheduled_events();
    while (cycles > 0) {
        uint32_t step = cycles;
        if (g_event_step_conservative && step > 1u) {
            step = 1u;
        } else {
            uint32_t to_vblank = interrupts_cycles_to_vblank();
            if (to_vblank > 0 && to_vblank < step) step = to_vblank;
#ifdef PSX_COSIM
            uint32_t to_cp = cosim_cycles_to_next_checkpoint();
            if (to_cp > 0 && to_cp < step) step = to_cp;
#endif
        }
        if (step == 0) step = cycles;
        advance_devices(step);
        cycles -= step;
        interrupts_service_scheduled_events();
#ifdef PSX_COSIM
        cosim_tick();
#endif
    }
    s_devices_synced_cycle = psx_cycle_count;
    psx_next_service_cycle = 0;
}

void psx_cycles_watchdog_fire(void) {
    starvation_watchdog_check();
}

void psx_cycles_pc_sample_fire(void) {
    starvation_ring_pc_sample();
}

/* Slow path for the inlined psx_advance_cycles (COSIM / lockstep / conservative). */
void psx_advance_cycles_slow(uint32_t cycles) {
    { extern int g_ls_replay_active;
      if (g_ls_replay_active) {
          /* Replay owns a private-in-time view of the global clock. Advance it
           * so GTE/muldiv deadlines and memory wait states see the same time as
           * the authoritative pass, but never service devices or observers. */
          if (s_cycle_replay_active) psx_cycle_count += (uint64_t)cycles;
          return;
      }
    }
    if (cycles == 0) return;
    if (g_psx_guest_time_frozen) {
        psx_cycle_count += (uint64_t)cycles;
        if (psx_cycle_count >= psx_next_service_cycle) psx_cycle_freeze_tick();
        return;
    }
#ifdef PSX_COSIM
    psx_advance_cycles_exact(cycles);
#else
    if (g_event_step_conservative) {
        psx_advance_cycles_exact(cycles);
    } else if (psx_in_device_service) {
        psx_cycle_count += (uint64_t)cycles;
    } else {
        psx_cycle_count += (uint64_t)cycles;
        if (psx_next_service_cycle == 0 || psx_cycle_count >= psx_next_service_cycle) {
            psx_devices_service_to_now();
        }
    }
#endif
#if STARVATION_RING_ENABLED
    psx_watchdog_throttle += cycles;
    if (psx_watchdog_throttle >= 65536u) {
        psx_watchdog_throttle = 0;
        starvation_watchdog_check();
    }
    psx_pc_sample_throttle += cycles;
    if (psx_pc_sample_throttle >= 1048576u) {
        psx_pc_sample_throttle = 0;
        psx_cycles_pc_sample_fire();
    }
#endif
#if defined(PSX_HAS_RECOMP_NET)
    /* Independent of starvation ring (off in PSX_NO_DEBUG_TOOLS release).
     * Retransmit INPUT/CONFIRM during BIOS free-run before first vblank. */
    {
        static uint32_t s_net_pump_throttle;
        s_net_pump_throttle += cycles;
        if (s_net_pump_throttle >= 65536u) {
            s_net_pump_throttle = 0;
            if (psx_netplay_active())
                psx_netplay_pump();
        }
    }
#endif
}

uint64_t psx_get_cycle_count(void) {
    uint64_t n = psx_cycle_count + (uint64_t)g_psx_cyc_batch;
    if (g_psx_cyc_local_acc) n += (uint64_t)(*g_psx_cyc_local_acc);
    return n;
}

/* ===== Idle-loop cycle skip (wait-loop elision, 2026-07-06) ==================
 *
 * A pure poll loop (Tomba2 main loop: `do {} while (vbl_count < target)`)
 * burns its full guest-cycle budget at real emulation cost even though every
 * iteration is a provable no-op: no stores, no MMIO, and register state at
 * the loop's interrupt-check boundary identical each time. Nothing such a
 * loop can observe changes except via device servicing, which happens at
 * deterministic cycle deadlines. So time is fast-forwarded to the next
 * INTERNAL device event (mask-blind min over vblank pacing / timers / cdrom /
 * dma / sio — the full set of async guest-visible mutators) in whole loop
 * quanta, bit-exact vs executing the iterations:
 *   - real execution takes a deliverable IRQ at the first check boundary at
 *     or after the event cycle; the skip lands on exactly that boundary
 *     (k = ceil(dist / quantum) whole iterations).
 *   - device RAM writes (DMA) replay at their exact cycles inside
 *     psx_advance_cycles' deadline-servicing path either way.
 *   - if the event does not release the loop, the detector re-arms and
 *     skips to the next internal event.
 *
 * Detection is evidence-based; ALL gates must hold across IDLE_STREAK_MIN
 * consecutive interrupt checks at the SAME resume PC with a STABLE quantum:
 *   1. zero guest stores   (g_guest_store_count unchanged — covers RAM,
 *      scratchpad, MMIO and DMA writes; memory.c chokepoints)
 *   2. zero MMIO accesses  (g_mmio_access_count unchanged — an MMIO read can
 *      be side-effecting or time-varying, strictly disqualifying. I_STAT-
 *      polling kernel loops therefore never skip; whitelisting side-effect-
 *      free I_STAT reads is a possible later refinement.)
 *   3. identical GPR/hi/lo fingerprint at the check boundary — rules out
 *      progressing pure-load loops (strlen/memcmp-style scans) whose exit
 *      depends on register progress, not time. (COP0/GTE-held loop state is
 *      not fingerprinted; no realistic poll loop keys its exit on those.)
 *
 * Excluded contexts: exception delivery, bail unwinds, precise slicing,
 * lockstep record/replay, and PSX_COSIM builds entirely (the cosim oracle
 * compares per-instruction streams; elided iterations would false-diverge).
 *
 * Opt in: game config, PSX_IDLE_SKIP=1 (env), or the `idle_skip` TCP command.
 * The always-on counters below are the observability surface. */

enum {
    IDLE_STREAK_MIN      = 4,        /* stable same-PC windows before a skip */
    IDLE_QUANTUM_MAX     = 32768,    /* interp pump gap fits; junk deltas don't */
    IDLE_SKIP_MAX_CYCLES = 1200000   /* defensive cap (> one vblank interval)  */
};

int      g_idle_skip_enabled = -1;   /* -1 = read PSX_IDLE_SKIP once; TCP-togglable */
uint64_t g_idle_skip_count  = 0;     /* skips performed                */
uint64_t g_idle_skip_cycles = 0;     /* guest cycles fast-forwarded    */
uint32_t g_idle_skip_last_pc = 0;    /* loop PC of the last skip       */
uint32_t g_idle_skip_last_quantum = 0;
/* Overlay CPS code reports several interrupt-safe PCs per logical loop
 * iteration. The loader suppresses internal/return observations so they do not
 * erase evidence collected at the repeated external poll boundary; interrupt
 * delivery still runs normally. */
int g_idle_note_suppress = 0;

static uint32_t s_idle_pc = 0;
static uint32_t s_idle_quantum = 0;
static uint32_t s_idle_streak = 0;
static int      s_idle_have_snap = 0; /* GPR snapshot valid for s_idle_pc */
static uint32_t s_idle_gpr[32];
static uint32_t s_idle_hi = 0, s_idle_lo = 0;
static int      s_idle_progress_reg = -2; /* -2 unknown, -1 stable, 1..31 countdown */
static int32_t  s_idle_progress_delta = 0;
static uint64_t s_idle_last_cycle = 0;
static uint64_t s_idle_last_stores = 0;
static uint64_t s_idle_last_mmio = 0;

static void idle_snapshot_regs(const CPUState *cpu) {
    for (int i = 1; i < 32; i++) s_idle_gpr[i] = cpu->gpr[i];
    s_idle_hi = cpu->hi;
    s_idle_lo = cpu->lo;
}

static int idle_skip_on(void) {
    /* Cycle-skip is a host enhancement; under netplay it forks peers (detector
     * streak / skip quanta are not part of the shared snap). Same for the
     * solo resim self-check — keep the window on the faithful cycle path. */
    extern int psx_netplay_active(void);
    extern int psx_selfcheck_enabled(void);
    if (psx_netplay_active() || psx_selfcheck_enabled())
        return 0;
    if (g_idle_skip_enabled < 0) {
        /* No game config reached this process (for example a BIOS-only
         * runtime). Keep the enhancement inert unless the environment opts in;
         * normal game launches set g_idle_skip_enabled from RuntimeConfig. */
        const char *e = getenv("PSX_IDLE_SKIP");
        g_idle_skip_enabled = e ? (e[0] == '1') : 0;
    }
    return g_idle_skip_enabled;
}

int psx_idle_skip_is_enabled(void) { return idle_skip_on(); }

void psx_idle_note_check(CPUState *cpu, uint32_t check_pc) {
#ifdef PSX_COSIM
    (void)cpu; (void)check_pc;
    return;
#else
    extern int g_psx_call_bail, g_precise_mode, g_ls_mode, g_ls_replay_active;
    extern int psx_get_in_exception(void);
    extern uint64_t g_guest_store_count, g_mmio_access_count;

    /* A speculative replay must not clear or train the authoritative live idle
     * detector. Its clock/device view is transactional and cannot be skipped. */
    if (g_ls_replay_active) return;
    if (!idle_skip_on() || g_idle_note_suppress) return;
    if (check_pc == 0 || psx_get_in_exception() || g_psx_call_bail ||
        g_precise_mode || g_ls_mode != 0) {
        s_idle_pc = 0;
        s_idle_streak = 0;
        s_idle_have_snap = 0;
        return;
    }

    uint64_t cyc = psx_cycle_count;
    if (check_pc == s_idle_pc && s_idle_have_snap &&
        g_guest_store_count == s_idle_last_stores &&
        g_mmio_access_count == s_idle_last_mmio) {
        int changed = -1, changed_count = 0;
        for (int i = 1; i < 32; i++) {
            if (cpu->gpr[i] != s_idle_gpr[i]) {
                changed = i;
                changed_count++;
                if (changed_count > 1) break;
            }
        }
        if (cpu->hi != s_idle_hi || cpu->lo != s_idle_lo) changed_count = 2;
        int32_t progress_delta = changed_count == 1
            ? (int32_t)(cpu->gpr[changed] - s_idle_gpr[changed]) : 0;
        /* Besides the original invariant-register loop, accept exactly one
         * monotonically decrementing timeout register. Skipped iterations apply
         * the same decrements and stop before zero so the real exit branch still
         * executes. No stores/MMIO are allowed, so there is no hidden work. */
        int progress_reg = changed_count == 0 ? -1
                         : (changed_count == 1 && progress_delta == -1 ? changed : -2);
        uint32_t quantum = (uint32_t)(cyc - s_idle_last_cycle);
        if (progress_reg != -2 && quantum > 0 && quantum <= IDLE_QUANTUM_MAX) {
            if (quantum == s_idle_quantum &&
                progress_reg == s_idle_progress_reg &&
                progress_delta == s_idle_progress_delta) {
                if (s_idle_streak < 1000000u) s_idle_streak++;
            } else {
                s_idle_quantum = quantum;
                s_idle_progress_reg = progress_reg;
                s_idle_progress_delta = progress_delta;
                s_idle_streak = 1;
            }
        } else {
            s_idle_streak = 0;
            s_idle_quantum = 0;
            s_idle_progress_reg = -2;
            s_idle_progress_delta = 0;
        }
        idle_snapshot_regs(cpu);
    } else if (check_pc == s_idle_pc &&
               g_guest_store_count == s_idle_last_stores &&
               g_mmio_access_count == s_idle_last_mmio) {
        /* Second consecutive observation of this PC with no stores/MMIO —
         * take the baseline snapshot; the next hit can compare. Defers the
         * 31-GPR copy away from branchy VLC/decode edges that change resume
         * PC every check (pure host cost, never skipped). */
        idle_snapshot_regs(cpu);
        s_idle_have_snap = 1;
        s_idle_streak = 0;
        s_idle_quantum = 0;
        s_idle_progress_reg = -2;
        s_idle_progress_delta = 0;
    } else {
        s_idle_pc = check_pc;
        s_idle_streak = 0;
        s_idle_quantum = 0;
        s_idle_progress_reg = -2;
        s_idle_progress_delta = 0;
        s_idle_have_snap = 0;
    }
    s_idle_last_cycle  = cyc;
    s_idle_last_stores = g_guest_store_count;
    s_idle_last_mmio   = g_mmio_access_count;

    if (s_idle_streak < IDLE_STREAK_MIN) return;
    uint32_t q = s_idle_quantum;
    uint32_t dist = devices_cycles_to_next_idle_event();
    if (dist <= q) return;               /* one real iteration reaches it */
    uint32_t k = (dist + q - 1u) / q;    /* first check boundary >= event */
    if (s_idle_progress_reg > 0) {
        uint32_t value = cpu->gpr[s_idle_progress_reg];
        uint32_t max_k = value > 1u ? value - 1u : 0u;
        if (k > max_k) k = max_k;
        if (k == 0) return;
    }
    uint64_t skip = (uint64_t)k * q;
    if (skip > IDLE_SKIP_MAX_CYCLES) return;

    if (s_idle_progress_reg > 0)
        cpu->gpr[s_idle_progress_reg] -= k;

    g_idle_skip_count++;
    g_idle_skip_cycles += skip;
    g_idle_skip_last_pc = check_pc;
    g_idle_skip_last_quantum = q;
    psx_advance_cycles((uint32_t)skip);  /* replays device events exactly */

    /* Device servicing may have written RAM / raised I_STAT — the caller
     * (psx_check_interrupts) evaluates deliverability right after this with
     * the post-skip state. Re-detect from scratch either way. */
    s_idle_streak = 0;
    idle_snapshot_regs(cpu);
    s_idle_have_snap = 1;
    s_idle_last_cycle  = psx_cycle_count;
    s_idle_last_stores = g_guest_store_count;
    s_idle_last_mmio   = g_mmio_access_count;
#endif
}

/* ===== F6b: salto exacto de la espera de StGetNext (PSX_F6B_ST_WAIT) ===========
 * 0 = original, 1 = predice sin saltar y compara con lo que ocurre, 2 = salta
 * (por defecto). Bucle del overlay MOVIE.BIN (0x800E0000), funcion 0x800E1608:
 *   800E1624 jal StGetNext(0x800416AC) -> 80041708 -> 8004175C (jr ra, v0=1)
 *   -> 800E162C (beq v0,0; delay: s0--) -> 800E1634 (bne s0,0 -> 800E1624).
 * Solo el camino con estado de la entrada distinto de 1 y 2, sin escrituras.
 * Ancla: la llamada psx_check_interrupts_at(resume_pc = 0x800E1624) del borde
 * 1634->1624, con los ciclos ya publicados (la hace el codigo generado antes de
 * llamar) y sin IRQ entregable. Cada vuelta anota la secuencia de chequeos
 * (psx_check_interrupts_at) entre dos anclas.
 *
 * Por que el salto es exacto: la vuelta es una funcion determinista de (estado
 * de CPU incl. pipeline de cargas, icache, RAM leida). Si dos anclas seguidas
 * muestran el mismo estado salvo s0 (-1), mismo coste q de ciclos, la misma
 * secuencia, cero stores/MMIO/IRQ entregadas/cambios de etiquetas del icache y
 * la RAM leida coincide con los registros, la vuelta siguiente es identica.
 * Hasta el siguiente servicio de dispositivos (psx_next_service_cycle, que ya
 * incluye vblank, timers, CD, SIO, DMA, SPU, muestreo y tope duro) nada puede
 * cambiar la RAM ni I_STAT, asi que k = min(s0-1, floor((D-1)/q)) vueltas
 * completas dejan el reloj en <= plazo-1: en ejecucion real tampoco habria
 * servicio en ellas. Se resta k a s0, se cobra k*q con psx_advance_cycles (sin
 * servicio) y la vuelta que cruza el plazo o agota s0 corre de verdad. */
extern uint32_t g_psx_icache_mut;
uint32_t g_f6b_st_watch = 1u;   /* 0 apagado, 1 solo ancla, 2 siguiendo la vuelta */
static int s_st_mode = -1;      /* PSX_F6B_ST_WAIT: 0 original (defecto), 1 predice, 2 salta */
static int s_st_dma = 0;        /* PSX_F6B_WAIT_DMA efectivo: solo con ST_WAIT y MDEC_OUT */

#define ST_ANCHOR_PC 0x800E1624u
enum { ST_SEQ_MAX = 12, ST_MIN_STREAK = 2, ST_Q_MAX = 32768, ST_SKIP_CAP_CYCLES = 1200000 };
static const uint32_t k_st_seq6[6] = { 0x800416ACu, 0x80041708u, 0x8004175Cu,
                                       0x800E162Cu, 0x800E1634u, ST_ANCHOR_PC };
/* Igual, con el chequeo extra de la entrada del despachador (mismo PC dos veces). */
static const uint32_t k_st_seq7[7] = { 0x800416ACu, 0x800416ACu, 0x80041708u,
                                       0x8004175Cu, 0x800E162Cu, 0x800E1634u,
                                       ST_ANCHOR_PC };

/* Totales de la sesion, existan o no los contadores PSX_PERF_FILE. */
enum { ST_T_LAPS, ST_T_SKIP_N, ST_T_SKIP_LAPS, ST_T_PRED_OK, ST_T_PRED_BAD,
       ST_T_PRED_ABORT, ST_T_ONLY_CH1, ST_T_COUNT };
static uint64_t s_st_tot[ST_T_COUNT];
#define ST_T(i) (s_st_tot[(i)]++)

/* out[0..6] = ST_T_*, out[7] = escrituras de ch1 (ambas rutas). */
void psx_f6b_st_totals(uint64_t out[8]) {
    for (int i = 0; i < ST_T_COUNT; i++) out[i] = s_st_tot[i];
    out[ST_T_COUNT] = g_f6b_ch1_store_count;
}

typedef struct {
    uint32_t gpr[32], hi, lo, cop0[32], gte_data[32], gte_ctrl[32];
    uint64_t muldiv_ts_done, gte_ts_done;
    uint8_t  read_absorb[33], read_absorb_which, read_fudge, ld_which_t;
    uint32_t ld_absorb;
} StSnap;

static struct {
    int      track;                 /* 1 = siguiendo una vuelta */
    uint32_t n;                     /* chequeos anotados en la vuelta (sin el ancla) */
    uint32_t pcs[ST_SEQ_MAX];
    uint32_t prev_n;                /* secuencia de la vuelta anterior */
    uint32_t prev_pcs[ST_SEQ_MAX];
    StSnap   ref;                   /* estado en el ancla anterior */
    uint64_t ref_cycle, ref_stores, ref_ch1, ref_mmio, ref_irqs;
    uint32_t ref_mut, ref_maint;
    /* ch1 (solo con s_st_dma): estado servido en el ancla anterior */
    int      ref_dma_ok;
    uint32_t ref_srem, ref_smadr;
    int32_t  step;
    uint32_t q, streak;
    int      pred;                  /* modo 1: prediccion en curso */
    uint32_t pred_k, pred_i, pred_q, pred_s0, pred_checks;
    uint64_t pred_c0;
    int      pred_dma;              /* la prediccion incluye ch1 */
    uint32_t pv_rem, pv_acc, pv_madr;   /* ch1 al inicio de la prediccion */
} st;

#ifdef PSX_PERF_FILE
#define ST_ADD(name, v) perf_device_add(PERF_##name, (v))
#else
#define ST_ADD(name, v) ((void)(v))
#endif
#ifdef PSX_PERF_FILE
static uint32_t st_perf_svc0, st_perf_words0;
#define ST_PERF_MARK() do { \
        st_perf_svc0 = atomic_load_explicit(&psx_device_counts[PERF_svc], memory_order_relaxed); \
        st_perf_words0 = dma_perf_mdec_out_words(); } while (0)
#define ST_PERF_LAP() do { \
        perf_device_add(PERF_st_svc, atomic_load_explicit(&psx_device_counts[PERF_svc], \
                        memory_order_relaxed) - st_perf_svc0); \
        perf_device_add(PERF_st_words, dma_perf_mdec_out_words() - st_perf_words0); \
        ST_PERF_MARK(); } while (0)
#else
#define ST_PERF_MARK() do { } while (0)
#define ST_PERF_LAP() do { } while (0)
#endif

static void st_reset(void) {
    if (st.pred) { PERF_DEVICE(st_pred_abort); ST_T(ST_T_PRED_ABORT); }
    st.track = 0; st.n = 0; st.prev_n = 0; st.streak = 0; st.q = 0; st.pred = 0;
    g_f6b_st_watch = (s_st_mode == 0) ? 0u : 1u;
}

static void st_init(void) {
    const char *e = getenv("PSX_F6B_ST_WAIT");
    s_st_mode = 0;                                   /* por defecto: original */
    if (e && (e[0] == '3' || e[0] == '4') && !e[1]) s_st_mode = 2;
    if (e && e[0] >= '0' && e[0] <= '2' && e[1] == '\0') s_st_mode = e[0] - '0';
#ifdef PSX_COSIM
    s_st_mode = 0;
#endif
    s_st_dma = 0;
    if (s_st_mode > 0 && f6b_mdec_out_enabled()) {
        const char *d = getenv("PSX_F6B_WAIT_DMA");  /* por defecto: 0 */
        s_st_dma = (d && d[0] == '1' && d[1] == '\0');
    }
    st_reset();
}

static void st_snap(const CPUState *cpu, StSnap *s) {
    memcpy(s->gpr, cpu->gpr, sizeof s->gpr);
    s->hi = cpu->hi; s->lo = cpu->lo;
    memcpy(s->cop0, cpu->cop0, sizeof s->cop0);
    memcpy(s->gte_data, cpu->gte_data, sizeof s->gte_data);
    memcpy(s->gte_ctrl, cpu->gte_ctrl, sizeof s->gte_ctrl);
    s->muldiv_ts_done = cpu->muldiv_ts_done;
    s->gte_ts_done = cpu->gte_ts_done;
    memcpy(s->read_absorb, cpu->read_absorb, sizeof s->read_absorb);
    s->read_absorb_which = cpu->read_absorb_which;
    s->read_fudge = cpu->read_fudge;
    s->ld_which_t = cpu->ld_which_t;
    s->ld_absorb = cpu->ld_absorb;
}

/* Registros (salvo s0, que se compara aparte), HI/LO, COP0 y GTE. */
static int st_same_regs(const StSnap *a, const StSnap *b) {
    for (int i = 0; i < 32; i++)
        if (i != 16 && a->gpr[i] != b->gpr[i]) return 0;
    return a->hi == b->hi && a->lo == b->lo &&
           memcmp(a->cop0, b->cop0, sizeof a->cop0) == 0 &&
           memcmp(a->gte_data, b->gte_data, sizeof a->gte_data) == 0 &&
           memcmp(a->gte_ctrl, b->gte_ctrl, sizeof a->gte_ctrl) == 0;
}

/* Cargas pendientes del pipeline y completions de MULDIV/GTE. */
static int st_same_loads(const StSnap *a, const StSnap *b) {
    return a->muldiv_ts_done == b->muldiv_ts_done && a->gte_ts_done == b->gte_ts_done &&
           memcmp(a->read_absorb, b->read_absorb, sizeof a->read_absorb) == 0 &&
           a->read_absorb_which == b->read_absorb_which &&
           a->read_fudge == b->read_fudge && a->ld_which_t == b->ld_which_t &&
           a->ld_absorb == b->ld_absorb;
}

/* Entorno: todo lo que hace inexacto o inutil saltar. 1 = se puede.
 * g_psx_diag_store (registro de escrituras de la prueba estricta) no veta: las
 * vueltas saltadas no escriben, y las de ch1 pasan por psx_write_word igual. */
static int st_env_ok(void) {
    extern int g_ls_replay_active, g_ls_mode, g_precise_mode, g_psx_call_bail;
    extern int g_psx_precise_slice, g_psx_guest_time_frozen;
    extern volatile int g_ds_recording;
    extern int psx_get_in_exception(void);
    extern int psx_netplay_active(void);
    extern int psx_selfcheck_enabled(void);
    extern int psx_rewind_enabled(void);
    extern int device_trace_is_armed(void);
#ifndef PSX_NO_DEBUG_TOOLS
    extern volatile int g_psx_diag_block, g_psx_diag_call,
                        g_psx_diag_gp0, g_psx_diag_disp;
    if (g_psx_diag_block | g_psx_diag_call | g_psx_diag_gp0 | g_psx_diag_disp) return 0;
#endif
    if (g_ls_replay_active || g_event_step_conservative || g_psx_guest_time_frozen ||
        psx_in_device_service || s_in_device_service || s_cycle_replay_active ||
        PSX_GCS_ACTIVE() || g_psx_cyc_local_acc || g_ls_mode || g_ds_recording ||
        g_precise_mode || g_psx_call_bail || g_psx_precise_slice) return 0;
    if (psx_get_in_exception() || psx_netplay_active() || psx_selfcheck_enabled() ||
        psx_rewind_enabled() || device_trace_is_armed()) return 0;
    return 1;
}

static uint32_t st_ram_word(uint32_t addr) {
    uint32_t v;
    memcpy(&v, g_psx_ram + ((addr & 0x1FFFFFFFu) & g_psx_ram_mask), sizeof v);
    return v;
}

static uint32_t st_fnv(uint32_t lo, uint32_t hi) {
    uint32_t h = 0x811C9DC5u;
    for (uint32_t a = lo; a <= hi; a += 4u) {
        uint32_t w = st_ram_word(a);
        for (int b = 0; b < 4; b++) { h ^= (w >> (8 * b)) & 0xFFu; h *= 0x01000193u; }
    }
    return h;
}

/* Identidad del codigo (bytes del overlay MOVIE.BIN en 0x800E1608..163C y de
 * StGetNext en 0x800416AC..80041760, hashes FNV-1a de MOVIE.BIN / SLPM_870.56) y
 * relectura de los datos que la vuelta consulto (indice, base, estado). */
static int st_code_data_ok(const CPUState *cpu) {
    if (st_fnv(0x800E1608u, 0x800E163Cu) != 0xA6137E77u) return 0;
    if (st_fnv(0x800416ACu, 0x80041760u) != 0xF5714AD5u) return 0;
    uint32_t idx = st_ram_word(0x8007D360u), base = st_ram_word(0x8007EA54u);
    uint32_t entry = base + (idx << 5);
    if (entry != cpu->gpr[6] || (entry & 0x1FFFFFFFu) >= 0x00800000u) return 0;
    uint32_t w = st_ram_word(entry & ~3u);
    uint32_t state = (entry & 2u) ? (w >> 16) : (w & 0xFFFFu);
    if (state != cpu->gpr[3] || state == 1u || state == 2u) return 0;
    return cpu->gpr[2] == 1u && cpu->gpr[31] == 0x800E162Cu;
}

/* Tramo [lo,hi] (RAM canonica) que ocupan `count` palabras desde `start` con
 * paso `step`. 0 si da la vuelta de RAM. count 0 = tramo vacio. */
static int st_span(uint32_t start, int32_t step, uint32_t count, uint32_t *lo, uint32_t *hi) {
    if (count == 0u) { *lo = 1u; *hi = 0u; return 1; }
    const int64_t span = 4 * (int64_t)(count - 1u);
    const int64_t a = (int64_t)start;
    const int64_t l = step < 0 ? a - span : a;
    const int64_t h = (step < 0 ? a : a + span) + 3;
    if (l < 0 || h >= 0x200000) return 0;
    *lo = (uint32_t)l; *hi = (uint32_t)h;
    return 1;
}

/* 1 si [lo,hi] no toca el codigo de las dos rutinas, los datos que la vuelta
 * consulta (indice, base) ni la entrada de estado (a2). */
static int st_range_disjoint(const CPUState *cpu, uint32_t lo, uint32_t hi) {
    static const uint32_t ranges[4][2] = {
        { 0x0E1608u, 0x0E163Cu + 3u }, { 0x0416ACu, 0x041760u + 3u },
        { 0x07D360u, 0x07D360u + 3u }, { 0x07EA54u, 0x07EA54u + 3u } };
    for (int i = 0; i < 4; i++)
        if (lo <= ranges[i][1] && ranges[i][0] <= hi) return 0;
    const uint32_t e = (cpu->gpr[6] & 0x1FFFFFu) & ~3u;
    if (lo <= e + 3u && e <= hi) return 0;
    return 1;
}

/* Nuevo estado de referencia = el del ancla actual (la secuencia no se toca). */
static void st_ref_update(const CPUState *cpu) {
    extern uint64_t g_guest_store_count, g_mmio_access_count, g_irq_deliver_count;
    st_snap(cpu, &st.ref);
    st.ref_cycle = psx_cycle_count;
    st.ref_stores = g_guest_store_count;
    st.ref_ch1 = g_f6b_ch1_store_count;
    st.ref_mmio = g_mmio_access_count;
    st.ref_irqs = g_irq_deliver_count;
    st.ref_mut = g_psx_icache_mut;
    st.ref_maint = psx_interrupt_fast_maintenance();
    if (s_st_dma) {
        uint32_t acc = 0;
        st.ref_dma_ok = dma_mdec_out_virtual(0u, &st.ref_srem, &acc, &st.ref_smadr, &st.step);
    } else {
        st.ref_dma_ok = 0;
    }
    ST_PERF_MARK();
}

/* La vuelta anotada pasa a ser la secuencia de referencia; empieza otra. */
static void st_seq_commit(void) {
    st.prev_n = st.n;
    memcpy(st.prev_pcs, st.pcs, sizeof st.pcs);
    st.n = 0;
}

/* Modo 1 con ch1: la vuelta actual coincide con lo predicho para el DMA.
 * Estado previsto = estado al inicio + avance puro (con el atraso sin servir). */
static int st_pred_dma_ok(uint64_t cyc) {
    if (s_devices_synced_cycle > psx_cycle_count) return 0;
    const uint32_t lag = (uint32_t)(psx_cycle_count - s_devices_synced_cycle);
    uint32_t rem = 0, acc = 0, madr = 0;
    int32_t step = 0;
    if (!dma_mdec_out_virtual(lag, &rem, &acc, &madr, &step)) return 0;
    const uint64_t total = (uint64_t)st.pv_acc + (cyc - st.pred_c0);
    uint64_t exp_moved = total / DMA_MDEC_OUT_CYCLES_PER_WORD;
    if (exp_moved > st.pv_rem) exp_moved = st.pv_rem;
    const uint32_t moved = st.pv_rem - rem;
    if ((uint64_t)moved != exp_moved) return 0;
    if (exp_moved < st.pv_rem && acc != (uint32_t)(total % DMA_MDEC_OUT_CYCLES_PER_WORD)) return 0;
    return ((madr - st.pv_madr) & 0x1FFFFFu) == (((uint32_t)st.step * moved) & 0x1FFFFFu);
}

/* Vuelta con escrituras de ch1: 0 = aceptable, 1 = no es transferencia plana,
 * 2 = el tramo escrito toca el codigo o los datos de la vuelta. */
static int st_dma_lap_ok(const CPUState *cpu, uint64_t d_ch1) {
    uint32_t rem = 0, acc = 0, madr = 0, lo = 0, hi = 0;
    int32_t step = 0;
    if (!st.ref_dma_ok || !dma_mdec_out_virtual(0u, &rem, &acc, &madr, &step)) return 1;
    if (rem == 0u || st.ref_srem <= rem) return 1;      /* fin de canal o sin avance */
    const uint32_t moved = st.ref_srem - rem;
    if ((uint64_t)moved != d_ch1 || step != st.step) return 1;
    if (!st_span(st.ref_smadr, st.step, moved, &lo, &hi)) return 1;
    return st_range_disjoint(cpu, lo, hi) ? 0 : 2;
}

/* Vuelta valida con q estable: calcula k y predice (modo 1) o salta (modo 2).
 * Sin ch1 el plazo es el de dispositivos (como siempre). Con ch1 (WAIT_DMA) el
 * plazo es el primer evento ajeno (sin las palabras de ch1), descontado el
 * atraso sin servir; k*q + atraso se valida con dma_mdec_out_fast_probe y el
 * avance lo hace psx_advance_cycles una sola vez por la via habitual. */
static void st_try_skip(CPUState *cpu, uint32_t q, uint32_t checks) {
    uint32_t s0 = cpu->gpr[16];
    if (s0 < 2u) { PERF_DEVICE(st_rej_s0); return; }
    uint64_t D = 0;
    uint32_t lag = 0, maxw = 0, lo = 1u, hi = 0u;
    int dma = 0;
    if (s_st_dma && dma_mdec_out_skip_limits(&maxw, &lo, &hi)) {
        if (s_devices_synced_cycle > psx_cycle_count || !cdrom_window_is_plain()) {
            PERF_DEVICE(st_rej_dma); return;
        }
        lag = (uint32_t)(psx_cycle_count - s_devices_synced_cycle);
        const uint32_t m = f6b_foreign_horizon();
        if (m <= lag || maxw < lag) { PERF_DEVICE(st_rej_dma); return; }
        D = m - lag;                       /* ciclos hasta el evento ajeno, desde ahora */
        dma = 1;
    } else {
        if (psx_next_service_cycle == 0u || psx_next_service_cycle <= psx_cycle_count) {
            PERF_DEVICE(st_rej_dead); return;
        }
        D = psx_next_service_cycle - psx_cycle_count;
    }
    if (D <= (uint64_t)q) { PERF_DEVICE(st_rej_dead); return; }
    uint64_t kk = (D - 1u) / q;                        /* k <= floor((D-1)/q) */
    if (kk > (uint64_t)(s0 - 1u)) kk = s0 - 1u;
    if (kk > (uint64_t)(ST_SKIP_CAP_CYCLES / q)) kk = (uint64_t)(ST_SKIP_CAP_CYCLES / q);
    /* Mantenimiento (savestate_poll, depurador...): ninguna de las k*checks
     * pasadas saltadas puede cruzar el multiplo de 0x4000 que la dispara. */
    uint32_t room = 0x3FFFu - (psx_interrupt_fast_maintenance() & 0x3FFFu);
    if (kk > (uint64_t)(room / checks)) kk = room / checks;
    if (dma && kk > (uint64_t)((maxw - lag) / q)) kk = (maxw - lag) / q;
    const uint32_t k = (uint32_t)kk;
    if (k == 0u) {
        if (dma) { PERF_DEVICE(st_rej_dma); } else { PERF_DEVICE(st_rej_maint); }
        return;
    }
    if (!st_code_data_ok(cpu)) { PERF_DEVICE(st_rej_code); return; }
    if (dma) {
        uint32_t first = 0, nw = 0;
        if (dma_mdec_out_fast_probe(lag + k * q, &first, &nw) != DMA_MO_OK) {
            PERF_DEVICE(st_rej_probe); return;
        }
        if (!st_range_disjoint(cpu, lo, hi)) { PERF_DEVICE(st_rej_dest); return; }
    }
    ST_ADD(st_pred, k);
    if (s_st_mode == 1) {
        st.pred = 1; st.pred_k = k; st.pred_i = 0; st.pred_q = q;
        st.pred_s0 = s0; st.pred_checks = checks; st.pred_c0 = psx_cycle_count;
        st.pred_dma = 0;
        if (dma) {
            if (!dma_mdec_out_virtual(lag, &st.pv_rem, &st.pv_acc, &st.pv_madr, &st.step)) {
                st.pred = 0; PERF_DEVICE(st_rej_dma); return;
            }
            st.pred_dma = 1;
        }
        return;
    }
    PERF_DEVICE(st_skip_n);
    ST_T(ST_T_SKIP_N);
    s_st_tot[ST_T_SKIP_LAPS] += k;
    ST_ADD(st_skip, k);
    ST_ADD(st_skip_cyc, k * q);
    if (dma) PERF_DEVICE(st_skip_dma);
    cpu->gpr[16] = s0 - k;
    psx_interrupt_account_skipped_checks(k * checks);
    psx_advance_cycles(k * q);   /* sin DMA: no cruza el plazo. Con ch1: la ventana
                                    entera la sirve la ruta rapida de ch1 (dma.c) */
    st_ref_update(cpu);          /* nueva referencia = estado posterior al salto */
}

void psx_f6b_st_note(CPUState *cpu, uint32_t pc, int clean) {
    extern uint64_t g_guest_store_count, g_mmio_access_count, g_irq_deliver_count;
    if (s_st_mode < 0) st_init();
    if (s_st_mode == 0) { g_f6b_st_watch = 0u; return; }
    if (!st.track) {
        if (pc != ST_ANCHOR_PC) return;
        if (!clean) { PERF_DEVICE(st_rej_irq); return; }
        if (!st_env_ok()) { PERF_DEVICE(st_rej_env); return; }
        st.n = 0; st.streak = 0; st.q = 0; st.pred = 0; st.prev_n = 0;
        st_ref_update(cpu);
        st.track = 1;
        g_f6b_st_watch = 2u;
        return;
    }
    /* Siguiendo una vuelta. */
    if (!clean) { PERF_DEVICE(st_rej_irq); st_reset(); return; }
    if (pc != ST_ANCHOR_PC) {
        if (st.n >= ST_SEQ_MAX) { PERF_DEVICE(st_rej_seq); st_reset(); return; }
        st.pcs[st.n++] = pc;
        return;
    }
    /* Ancla: cierra la vuelta. */
    if (!st_env_ok()) { PERF_DEVICE(st_rej_env); st_reset(); return; }
    const uint32_t n = st.n;
    const int seq_ok =
        (n == 5u && memcmp(st.pcs, k_st_seq6, 5u * sizeof(uint32_t)) == 0) ||
        (n == 6u && memcmp(st.pcs, k_st_seq7, 6u * sizeof(uint32_t)) == 0);
    if (seq_ok) ST_PERF_LAP();   /* servicios y palabras de toda vuelta con secuencia valida */
    if (!seq_ok) {
        PERF_DEVICE(st_rej_seq);
        if (st.pred) { PERF_DEVICE(st_pred_bad); ST_T(ST_T_PRED_BAD); }
        st.streak = 0; st.q = 0; st.pred = 0;
        st_ref_update(cpu); st.n = 0; st.prev_n = 0;
        return;
    }
    StSnap now;
    st_snap(cpu, &now);
    const uint64_t cyc = psx_cycle_count;
    const uint64_t dq = cyc - st.ref_cycle;
    const uint32_t checks = n + 1u;
    const uint64_t d_store = g_guest_store_count - st.ref_stores;
    const uint64_t d_ch1 = g_f6b_ch1_store_count - st.ref_ch1;
    const int same_prev_seq = (st.streak == 0u) ||
        (st.prev_n == n && memcmp(st.prev_pcs, st.pcs, n * sizeof(uint32_t)) == 0);
    /* Una causa por vuelta, en este orden. */
    int ok = 1;
    if (!same_prev_seq) { ok = 0; PERF_DEVICE(st_rej_seq); }
    else if (!(dq > 0u && dq <= ST_Q_MAX)) { ok = 0; PERF_DEVICE(st_rej_cyc); }
    else if (now.gpr[16] != st.ref.gpr[16] - 1u || !st_same_regs(&st.ref, &now)) {
        ok = 0; PERF_DEVICE(st_rej_regs);
    }
    else if (!st_same_loads(&st.ref, &now)) { ok = 0; PERF_DEVICE(st_rej_load); }
    else if (g_psx_icache_mut != st.ref_mut) { ok = 0; PERF_DEVICE(st_rej_cache); }
    else if (g_mmio_access_count != st.ref_mmio) { ok = 0; PERF_DEVICE(st_rej_mmio); }
    else if (g_irq_deliver_count != st.ref_irqs) { ok = 0; PERF_DEVICE(st_rej_irq); }
    else if (psx_interrupt_fast_maintenance() - st.ref_maint != checks) {
        ok = 0; PERF_DEVICE(st_rej_maint);
    }
    else if (d_store != d_ch1) { ok = 0; PERF_DEVICE(st_rej_store); }
    else if (d_ch1 != 0u) {
        /* Solo escrituras de ch1: st_only_ch1. Sin WAIT_DMA no se aceptan. */
        PERF_DEVICE(st_only_ch1);
        ST_T(ST_T_ONLY_CH1);
        if (!s_st_dma) { ok = 0; PERF_DEVICE(st_rej_store); }
        else {
            const int why = st_dma_lap_ok(cpu, d_ch1);
            if (why == 1) { ok = 0; PERF_DEVICE(st_rej_dma); }
            else if (why == 2) { ok = 0; PERF_DEVICE(st_rej_dest); }
        }
    }
    if (!ok) {
        if (st.pred) { PERF_DEVICE(st_pred_bad); ST_T(ST_T_PRED_BAD); }
        st.streak = 0; st.q = 0; st.pred = 0;
        st_ref_update(cpu);
        st_seq_commit();              /* esta vuelta es la referencia de secuencia */
        return;
    }
    PERF_DEVICE(st_laps);
    ST_T(ST_T_LAPS);
    const uint32_t q = (uint32_t)dq;
    if (st.streak > 0u && q == st.q) st.streak++;
    else { st.q = q; st.streak = 1u; }
    if (st.pred) {   /* modo 1: compara con lo que de verdad ocurrio */
        int bad = 0;
        st.pred_i++;
        if (q != st.pred_q || cyc != st.pred_c0 + (uint64_t)st.pred_i * st.pred_q ||
            now.gpr[16] != st.pred_s0 - st.pred_i) bad = 1;
        if (!bad && st.pred_dma && !st_pred_dma_ok(cyc)) bad = 1;
        if (bad) { PERF_DEVICE(st_pred_bad); ST_T(ST_T_PRED_BAD); st.pred = 0; }
        else if (st.pred_i == st.pred_k) {
            PERF_DEVICE(st_pred_ok); ST_T(ST_T_PRED_OK);
            ST_ADD(st_pred_chk, st.pred_k * st.pred_checks);
            st.pred = 0;
        }
    }
    st_ref_update(cpu);
    st_seq_commit();
    if (st.streak >= ST_MIN_STREAK && !st.pred) st_try_skip(cpu, q, checks);
}

/* F6b: VSync_esperar. Train on two complete BBC -> C04 -> BBC laps.
 * There are no calls, stores besides BC8 or inputs besides the two RAM
 * words below. A whole lap must end strictly before the first deadline. */
enum { VS_ANCHOR = 0x80044BBCu, VS_MID = 0x80044C04u, VS_SW = 0x80044BC8u };
enum { VS_LAPS, VS_PRED, VS_OK, VS_BAD, VS_ABORT, VS_SKIP, VS_CYC, VS_WRITES };
static uint64_t vs_total[8];
void psx_f6b_vs_totals(uint64_t out[8]) { memcpy(out, vs_total, sizeof vs_total); }

extern uint32_t g_debug_last_store_pc;
extern uint64_t g_guest_store_count, g_mmio_access_count, g_irq_deliver_count;
extern int g_ram_read_watch_active, g_ls_suppress_record;
extern void psx_f6b_vs_account(uint32_t pc);
extern void psx_write_word(uint32_t addr, uint32_t value);
extern uint32_t psx_read_word(uint32_t addr);
uint32_t g_f6b_vs_watch = 1; /* 1 waits for the anchor, 2 tracks every edge */
CPUState *g_f6b_vs_store_cpu;
static int vs_mode = -1;
static struct {
    StSnap start, at_store, mid;
    uint64_t base, stores, mmio, irq, deadline;
    uint32_t pc, addr, count, global, mut, maintenance;
    uint32_t sw_offset, sw_batch, mid_offset, q, laps, predicted;
    int saw_store, saw_mid, defer;
} vs;

static void vs_reset(void) {
    if (vs.predicted) {
        ST_ADD(vs_pred_abort, vs.predicted);
        vs_total[VS_ABORT] += vs.predicted;
    }
    vs.predicted = 0;
    vs.laps = 0;
    g_f6b_vs_store_cpu = NULL;
    g_f6b_vs_watch = vs_mode == 0 ? 0u : 1u;
}

static void vs_fail(void) {
    if (vs.predicted) {
        PERF_DEVICE(vs_pred_bad);
        vs_total[VS_BAD]++;
        vs.predicted--;
    }
    vs_reset();
}

static int vs_code_ok(void) {
    /* The two executed spans including both branch-delay slots. */
    static const uint32_t first[] = {
        0x8FA20010u, 0, 0x2442FFFFu, 0xAFA20010u,
        0x8FA20010u, 0, 0x1443000Bu, 0
    };
    static const uint32_t second[] = {
        0x3C028006u, 0x8C420FC8u, 0, 0x0044102Au, 0x1440FFE9u, 0
    };
    return !memcmp(g_psx_ram + 0x44BBCu, first, sizeof first) &&
           !memcmp(g_psx_ram + 0x44C04u, second, sizeof second);
}

static int vs_env_ok(CPUState *cpu) {
    return st_env_ok() && !g_ram_read_watch_active && !g_ls_suppress_record &&
           !g_psx_render_pass_active && !g_psx_cyc_batch &&
           !(cpu->cop0[12] & 0x10000u) && cpu->read_word == psx_read_word &&
           cpu->write_word == psx_write_word && g_psx_ram_mask == 0x1FFFFFu;
}

static int vs_same(const StSnap *a, const StSnap *b) {
    return a->gpr[16] == b->gpr[16] && st_same_regs(a, b) && st_same_loads(a, b);
}

/* On the two inner observations v0 carries the decreasing counter. Check
 * it separately, then compare every other register to the anchor. */
static int vs_phase(CPUState *cpu, StSnap *phase, uint32_t *offset) {
    StSnap now;
    uint64_t d = psx_get_cycle_count() - vs.base;
    if (!d || d >= PSX_CYC_BATCH_SOFT || cpu->pc != vs.pc ||
        cpu->gpr[2] != vs.count - 1u) return 0;
    st_snap(cpu, &now);
    now.gpr[2] = 1;
    if (now.gpr[16] != vs.start.gpr[16] || !st_same_regs(&now, &vs.start)) return 0;
    if (!vs.laps) {
        *phase = now;
        *offset = (uint32_t)d;
        return 1;
    }
    return d == *offset && vs_same(&now, phase);
}

/* Called before the normal raw word store only while training/predicting. */
void psx_f6b_vs_store(uint32_t addr, uint32_t value, int dma) {
    if (dma || vs.saw_store || vs.saw_mid || g_debug_last_store_pc != VS_SW ||
        addr != vs.addr || value != vs.count - 1u ||
        !vs_phase(g_f6b_vs_store_cpu, &vs.at_store, &vs.sw_offset) ||
        (vs.laps && g_psx_cyc_batch != vs.sw_batch)) {
        PERF_DEVICE(vs_rej_store);
        vs_fail();
        return;
    }
    vs.sw_batch = g_psx_cyc_batch;
    vs.saw_store = 1;
}

static void vs_load_state(CPUState *cpu, const StSnap *s) {
    memcpy(cpu->read_absorb, s->read_absorb, sizeof s->read_absorb);
    cpu->read_absorb_which = s->read_absorb_which;
    cpu->read_fudge = s->read_fudge;
    cpu->ld_which_t = s->ld_which_t;
    cpu->ld_absorb = s->ld_absorb;
}

static void vs_apply(CPUState *cpu, uint32_t k) {
    g_f6b_vs_store_cpu = NULL;
    for (uint32_t i = 0; i < k; ++i) {
        psx_f6b_vs_account(VS_ANCHOR);
        /* A RAM write can observe both the published clock and its
         * pending charge. Reproduce the split measured at BC8. */
        psx_advance_cycles(vs.sw_offset - vs.sw_batch);
        psx_cyc_charge(vs.sw_batch);
        cpu->gpr[2] = --vs.count;
        vs_load_state(cpu, &vs.at_store);
        g_debug_last_store_pc = VS_SW;
        psx_store_cycle_barrier();
        cpu->write_word(vs.addr, vs.count);
        psx_advance_cycles(vs.mid_offset - vs.sw_offset);
        vs_load_state(cpu, &vs.mid);
        psx_f6b_vs_account(VS_MID);
        psx_advance_cycles(vs.q - vs.mid_offset);
        cpu->gpr[2] = 1;
        vs_load_state(cpu, &vs.start);
    }
    ST_ADD(vs_skip, k);
    ST_ADD(vs_skip_cyc, k * vs.q);
    ST_ADD(vs_writes, k);
    vs_total[VS_SKIP] += k;
    vs_total[VS_CYC] += k * vs.q;
    vs_total[VS_WRITES] += k;
    vs_reset();
}

static void vs_start(CPUState *cpu) {
    uint32_t addr = cpu->gpr[29] + 16u;
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (addr >= 0xC0000000u || (addr & 3u) || phys < 0x10000u ||
        phys > g_psx_ram_mask || phys == 0x60FC8u ||
        (phys >= 0x44B94u && phys < 0x44C2Cu)) {
        PERF_DEVICE(vs_rej_addr);
        return;
    }
    if (!vs_code_ok()) { PERF_DEVICE(vs_rej_code); return; }
    vs.addr = addr;
    vs.count = st_ram_word(addr);
    vs.global = st_ram_word(0x80060FC8u);
    if (!vs.count || vs.count > INT32_MAX || cpu->gpr[2] != 1u ||
        cpu->gpr[3] != UINT32_MAX || (int32_t)vs.global >= (int32_t)cpu->gpr[4]) {
        PERF_DEVICE(vs_rej_value);
        return;
    }
    vs.pc = cpu->pc;
    vs.defer = g_psx_cyc_bb_defer;
    vs.mut = g_psx_icache_mut;
    vs.mmio = g_mmio_access_count;
    vs.irq = g_irq_deliver_count;
    vs.deadline = psx_next_service_cycle;
    st_snap(cpu, &vs.start);
    g_f6b_vs_watch = 2u;
}

static void vs_next_lap(CPUState *cpu) {
    vs.saw_store = vs.saw_mid = 0;
    vs.base = psx_cycle_count;
    vs.stores = g_guest_store_count;
    vs.maintenance = psx_interrupt_fast_maintenance();
    g_f6b_vs_store_cpu = cpu;
}

void psx_f6b_vs_note(CPUState *cpu, uint32_t pc, int clean) {
    if (vs_mode < 0) {
        const char *v = getenv("PSX_F6B_VSYNC_WAIT");
        const char *s = getenv("PSX_F6B_ST_WAIT");
        vs_mode = 0;
        if (v && (*v == '1' || *v == '2') && !v[1]) vs_mode = *v - '0';
        if (!v && s && (*s == '3' || *s == '4') && !s[1]) vs_mode = *s == '3' ? 2 : 1;
#if defined(PSX_COSIM) || (defined(PSX_PGXP) && PSX_PGXP)
        vs_mode = 0;
#endif
        if (!vs_mode) { vs_reset(); return; }
    }
    if (!clean) { PERF_DEVICE(vs_rej_irq); vs_reset(); return; }
    if (!vs_env_ok(cpu)) { PERF_DEVICE(vs_rej_env); vs_reset(); return; }
    if (g_f6b_vs_watch == 1u) {
        if (pc != VS_ANCHOR) return;
        if (psx_next_service_cycle <= psx_cycle_count + 64u) {
            PERF_DEVICE(vs_rej_dead);
            return;
        }
        vs_start(cpu);
        if (g_f6b_vs_watch == 2u) vs_next_lap(cpu);
        return;
    }
    if (cpu != g_f6b_vs_store_cpu || cpu->pc != vs.pc || vs.defer != g_psx_cyc_bb_defer ||
        (vs.saw_mid ? pc != VS_ANCHOR : pc != VS_MID)) {
        PERF_DEVICE(vs_rej_seq); vs_reset(); return;
    }
    if (!vs.saw_store || g_guest_store_count != vs.stores + 1u ||
        st_ram_word(vs.addr) != vs.count - 1u || st_ram_word(0x80060FC8u) != vs.global) {
        PERF_DEVICE(vs_rej_store); vs_fail(); return;
    }
    if (g_psx_icache_mut != vs.mut || g_mmio_access_count != vs.mmio ||
        g_irq_deliver_count != vs.irq || psx_next_service_cycle != vs.deadline ||
        psx_interrupt_fast_maintenance() - vs.maintenance != (vs.saw_mid ? 2u : 1u)) {
        PERF_DEVICE(vs_rej_event); vs_fail(); return;
    }
    if (!vs.saw_mid) {
        if (!vs_phase(cpu, &vs.mid, &vs.mid_offset) || vs.mid_offset <= vs.sw_offset) {
            PERF_DEVICE(vs_rej_mid); vs_fail(); return;
        }
        vs.saw_mid = 1;
        return;
    }
    StSnap now;
    st_snap(cpu, &now);
    uint64_t q = psx_cycle_count - vs.base;
    if (!vs_same(&vs.start, &now) || q <= vs.mid_offset || q >= PSX_CYC_BATCH_SOFT ||
        (vs.laps && q != vs.q)) {
        PERF_DEVICE(vs_rej_state); vs_fail(); return;
    }
    vs.count--;
    vs.q = (uint32_t)q;
    ++vs.laps;
    if (vs.predicted) {
        vs.predicted--;
        vs_total[VS_OK]++;
        PERF_DEVICE(vs_pred_ok);
    }
    if (!vs.count) { vs_reset(); return; }
    if (vs.predicted || vs.laps < 2) { vs_next_lap(cpu); return; }
    uint64_t end = vs.deadline;
    /* guest_cycle_profile_install sets the period even when no hook is
     * armed. In that case zero is not an outstanding sample deadline. */
    if (psx_cycle_sample_period && psx_cycle_sample_hook && s_next_cycle_sample < end)
        end = s_next_cycle_sample;
    if (s_next_pc_sample < end) end = s_next_pc_sample;
    if (s_next_watchdog < end) end = s_next_watchdog;
    if (end <= psx_cycle_count + vs.q) {
        PERF_DEVICE(vs_rej_budget); vs_reset(); return;
    }
    uint64_t k = (end - psx_cycle_count - 1u) / vs.q;
    uint32_t room = 0x3FFFu - (psx_interrupt_fast_maintenance() & 0x3FFFu);
    if (k > room / 2u) k = room / 2u;
    if (k > vs.count) k = vs.count;
    if (!k) { PERF_DEVICE(vs_rej_maint); vs_reset(); return; }
    if (!vs_code_ok()) { PERF_DEVICE(vs_rej_code); vs_reset(); return; }
    ST_ADD(vs_eligible, k);
    vs_total[VS_LAPS] += k;
    if (vs_mode == 1) {
        vs.predicted = (uint32_t)k;
        ST_ADD(vs_pred, k);
        vs_total[VS_PRED] += k;
        vs_next_lap(cpu);
    } else {
        vs_apply(cpu, (uint32_t)k);
    }
}

/* Save-state restore: psx_cycle_count was just overwritten from the snapshot, so
 * the deadline-model bookkeeping (synced position + next deadline) is stale and
 * would try to replay a bogus gap. Re-anchor devices at the restored cycle and
 * force a fresh deadline on the next charge. */
void psx_cycles_resync_after_restore(CPUState *cpu) {
    if (g_psx_cyc_local_acc) *g_psx_cyc_local_acc = 0;
    g_psx_cyc_local_acc    = NULL;
    g_psx_cyc_batch        = 0;
    g_psx_cyc_batch_limit  = 0;
    g_psx_cyc_bb_defer     = 0;
    s_devices_synced_cycle = psx_cycle_count;
    psx_next_service_cycle = 0;   /* recompute on next charge */
    psx_in_device_service  = 0;
    /* Idle-skip detector latches absolute cycle/store counters from the
     * pre-load timeline; drop them so a rewound clock cannot false-train. */
    s_idle_pc = 0;
    s_idle_streak = 0;
    s_idle_have_snap = 0;
    s_idle_progress_reg = -2;
    s_idle_last_cycle = psx_cycle_count;
    vs_reset();
    st_reset();   /* F6b PSX_F6B_ST_WAIT: referencia de otra linea de tiempo */
    /* GTE/muldiv completion deadlines and load-absorb give-back are host-only
     * absolute cycle stamps (not in BS_SEC_CPU). After a warm load they still
     * hold the pre-load live timeline; the next psx_gte_stall / muldiv_stall
     * would then advance (live_ts - restored_cycle) in one shot — tens of
     * millions of cycles / N nested presents with zero IRQ checks (MotK
     * transform CTC2 path). Anchor them at the restored clock. */
    {
        /* A snap with BS_SEC_CPUTIM carried them relative to its clock --
         * keep those; older snaps anchor at the restored clock as before. */
        extern int g_boot_state_cpu_timing_restored;
        if (cpu && !g_boot_state_cpu_timing_restored) {
            cpu->gte_ts_done = psx_cycle_count;
            cpu->muldiv_ts_done = psx_cycle_count;
            memset(cpu->read_absorb, 0, sizeof(cpu->read_absorb));
            cpu->read_absorb_which = 0;
            cpu->read_fudge = 0x20u; /* no committed predecessor load */
            cpu->ld_which_t = 0x20u; /* no pending load dest */
            cpu->ld_absorb = 0;
        }
        g_boot_state_cpu_timing_restored = 0;
    }
    /* Dirty-RAM interpreter load-delay writebacks live in host statics, not
     * BS_SEC_CPU. Discard (do not flush): snap GPRs are already architectural.
     * A stale pending v0 write from the pre-load timeline was forking MotK
     * resim peers (countdown vs BIOS v0=1) at matched guest clocks. */
    {
        extern void dirty_ram_ld_delay_discard(void);
        dirty_ram_ld_delay_discard();
    }
    /* Entry-poll %%64 stride + 4096-insn pump gap are host-only; reset so
     * both peers take the first post-load dirty wait IRQ on the same phase. */
    {
        extern void dirty_ram_irq_ambient_resync_after_restore(void);
        dirty_ram_irq_ambient_resync_after_restore();
    }
}

void psx_cycles_reset_for_boot(void) {
    vs_reset();
    if (g_psx_cyc_local_acc) *g_psx_cyc_local_acc = 0;
    g_psx_cyc_local_acc    = NULL;
    g_psx_cyc_batch        = 0;
    g_psx_cyc_batch_limit  = 0;
    g_psx_cyc_bb_defer     = 0;
    psx_cycle_count        = 0;
    s_devices_synced_cycle = 0;
    s_next_service_cycle   = 0;
    s_in_device_service    = 0;
    g_psx_cycle_fast_limit = 0;
    s_next_watchdog        = 0;
    s_next_pc_sample       = 0;
    s_next_cycle_sample    = 0;
}

/* ---- Mult/div completion-stall timing (faithful R3000A; Beetle muldiv_ts_done) ----
 *
 * MULT/MULTU/DIV/DIVU don't stall at the op; they set a completion DEADLINE.
 * A later MFLO/MFHI that reads HI/LO before the deadline STALLS (advances guest
 * cycles) until it. Instructions executed in between absorb the latency — so the
 * stall is (deadline - now), not a flat charge (this is why div+2filler+mflo costs
 * the same as div+mflo: the fillers ran during the latency window). REQUIRES
 * per-instruction cycle charging (PSX_CODEGEN_CYCLE_PER_INSN / the interp), so
 * `now` is the true cycle position at the op — block-up-front charging breaks it.
 * Charges still pending in the batch or a local accumulator are part of `now`:
 * both helpers publish them before reading the clock (test_muldiv_deferred.c).
 *
 * Latencies transcribed from Beetle cpu.cpp: DIV/DIVU = 37 (fixed). MULT/MULTU =
 * MULT_Tab24 indexed by the leading-zero count of the (sign-folded, for signed)
 * first operand | 0x400 — i.e. 7 when it fits in 11 bits, 10 in 20 bits, 14
 * otherwise. The | 0x400 caps the index at 21 (never l==0). */

static const uint8_t PSX_MULT_TAB24[24] = {
    /* i<12: 7+4+3=14 */ 14,14,14,14,14,14,14,14,14,14,14,14,
    /* 12<=i<21: 7+3=10 */ 10,10,10,10,10,10,10,10,10,
    /* i>=21: 7 */ 7,7,7
};

static inline uint32_t psx_clz32(uint32_t v) {
    /* v is never 0 here (callers OR in 0x400). */
#if defined(_MSC_VER)
    unsigned long _idx;
    _BitScanReverse(&_idx, v);   /* index of highest set bit */
    return (uint32_t)(31u - _idx);
#else
    return (uint32_t)__builtin_clz(v);
#endif
}

uint32_t psx_mult_latency_s(uint32_t rs) {  /* MULT (signed): sign-fold magnitude */
    return PSX_MULT_TAB24[psx_clz32((rs ^ (uint32_t)((int32_t)rs >> 31)) | 0x400u)];
}
uint32_t psx_mult_latency_u(uint32_t rs) {  /* MULTU (unsigned) */
    return PSX_MULT_TAB24[psx_clz32(rs | 0x400u)];
}

/* DIV/DIVU latency is the fixed constant 37 — emitted directly at the op site. */

void psx_muldiv_set(CPUState* cpu, uint32_t latency) {
    /* The deadline belongs to this instruction, including unpublished CPU
     * work from generated blocks and local charge accumulators. */
    psx_cyc_batch_flush();
    latency = psx_cpu_cycles(latency);   /* [timing] guest_cycle_scale */
    cpu->muldiv_ts_done = psx_cycle_count + (uint64_t)latency;
}

void psx_muldiv_stall(CPUState* cpu) {
    /* Publish once before comparing; otherwise advance would add the pending
     * work a second time on top of a stall computed from a stale clock. */
    psx_cyc_batch_flush();
    /* MFLO/MFHI stall to the mult/div completion deadline (Beetle cpu.cpp:1723-1736).
     * While stalling it CONSUMES a pending load-delay give-back (read_absorb) — each
     * stalled cycle decrements read_absorb[read_absorb_which] — so cycles that would
     * have been "free" for following instructions are spent here instead. Plus the
     * off-by-one shortcut: a deadline exactly one cycle out just retracts (no stall).
     * (No-load code has read_absorb==0, so this reduces to a plain advance.) */
    if (cpu->muldiv_ts_done > psx_cycle_count) {
        if (cpu->muldiv_ts_done == psx_cycle_count + 1u) {
            cpu->muldiv_ts_done--;   /* off-by-one: retract the deadline, no advance */
            return;
        }
        uint32_t stall = (uint32_t)(cpu->muldiv_ts_done - psx_cycle_count);
        uint8_t w = cpu->read_absorb_which;          /* fixed during the stall */
        uint32_t give = cpu->read_absorb[w];
        cpu->read_absorb[w] = (uint8_t)(give > stall ? give - stall : 0u);  /* consume */
        psx_advance_cycles(stall);
    }
}

/* MFC2/CFC2 (GTE register read → GPR): stall to the GTE command completion deadline
 * AND hand the stall amount to the next instruction(s) as a load-delay give-back
 * (Beetle cpu.cpp:1332-1341: LDAbsorb = gte_ts_done - timestamp, LDWhich = rt). The
 * §1+DO_LDS that bracket this ran in the instruction's psx_cyc_step (COP2 is non-load).
 * MTC2/CTC2 (writes) use psx_gte_stall (stall only, no give-back). */
void psx_gte_read(CPUState* cpu, uint32_t rt) {
    /* Include deferred CPU work before computing a deadline or stall. A
     * later advance publishes it too, so using the old clock double-counts
     * that work in the stall and can arm a command deadline too early. */
    psx_cyc_batch_flush();
    if (cpu->gte_ts_done > psx_cycle_count) {
        uint32_t stall = (uint32_t)(cpu->gte_ts_done - psx_cycle_count);
        cpu->ld_absorb = stall;
        psx_advance_cycles(stall);
    } else {
        cpu->ld_absorb = 0u;
    }
    cpu->ld_which_t = (uint8_t)rt;
}

/* ---- GTE (COP2) per-command completion-stall timing ----
 *
 * Faithful R3000A/GTE model (Beetle cpu.cpp:1410-1412 + gte.cpp GTE_Instruction
 * return(ret-1)). Each GTE command takes `cost` cycles (gte.cpp per-op returns,
 * verified from source); the COP2 instruction's own +1 base is charged
 * separately by per-instruction charging, so the *added* deadline latency is
 * cost-1. A later COP2 register access (MFC2/CFC2/MTC2/CTC2/LWC2/SWC2) stalls
 * until the deadline. Back-to-back commands serialize: psx_gte_set stalls to the
 * prior deadline before arming the next (Beetle stalls timestamp to gte_ts_done
 * at the command site before computing the new gte_ts_done).
 *
 * Cost table = (cost-1), indexed by the 6-bit GTE command (instr & 0x3F).
 * cost values transcribed + verified from beetle-psx/mednafen/psx/gte.cpp op
 * returns: RTPS15 RTPT23 MVMVA8 SQR5 OP6 AVSZ3/4=5 NCLIP8 NCDS19 NCDT44 NCCS17
 * NCCT39 NCS14 NCT30 CC11 CDP13 DPCS8 DPCT17 DCPL8 INTPL8 GPF5 GPL5. Unknown/
 * undefined commands = 1 cycle (Beetle default ret=1) -> 0 added. */
static const uint8_t PSX_GTE_LAT_M1[64] = {
    [0x00] = 14, [0x01] = 14,            /* RTPS  */
    [0x06] = 7,                          /* NCLIP */
    [0x0C] = 5,                          /* OP    */
    [0x10] = 7,                          /* DPCS  */
    [0x11] = 7,                          /* INTPL */
    [0x12] = 7,                          /* MVMVA */
    [0x13] = 18,                         /* NCDS  */
    [0x14] = 12,                         /* CDP   */
    [0x16] = 43,                         /* NCDT  */
    [0x1A] = 7,                          /* DCPL (alt of 0x29) */
    [0x1B] = 16,                         /* NCCS  */
    [0x1C] = 10,                         /* CC    */
    [0x1E] = 13,                         /* NCS   */
    [0x20] = 29,                         /* NCT   */
    [0x28] = 4,                          /* SQR   */
    [0x29] = 7,                          /* DCPL  */
    [0x2A] = 16,                         /* DPCT  */
    [0x2D] = 4,                          /* AVSZ3 */
    [0x2E] = 4,                          /* AVSZ4 */
    [0x30] = 22,                         /* RTPT  */
    [0x3D] = 4,                          /* GPF   */
    [0x3E] = 4,                          /* GPL   */
    [0x3F] = 38,                         /* NCCT  */
};

uint32_t psx_gte_cmd_latency(uint32_t cmd) {
    return (uint32_t)PSX_GTE_LAT_M1[cmd & 0x3Fu];
}

void psx_gte_set(CPUState* cpu, uint32_t latency) {
    /* Include deferred CPU work before computing a deadline or stall. A
     * later advance publishes it too, so using the old clock double-counts
     * that work in the stall and can arm a command deadline too early. */
    psx_cyc_batch_flush();
    /* Back-to-back GTE ops serialize: finish the prior op first. */
    if (cpu->gte_ts_done > psx_cycle_count) {
        psx_advance_cycles((uint32_t)(cpu->gte_ts_done - psx_cycle_count));
    }
    latency = psx_cpu_cycles(latency);   /* [timing] guest_cycle_scale */
    cpu->gte_ts_done = psx_cycle_count + (uint64_t)latency;
}

void psx_gte_stall(CPUState* cpu) {
    /* Include deferred CPU work before computing a deadline or stall. A
     * later advance publishes it too, so using the old clock double-counts
     * that work in the stall and can arm a command deadline too early. */
    psx_cyc_batch_flush();
    if (cpu->gte_ts_done > psx_cycle_count) {
        psx_advance_cycles((uint32_t)(cpu->gte_ts_done - psx_cycle_count));
    }
}

static void freeze_save(PsxCycleFreeze *save) {
    extern uint64_t g_psx_cycle_fast_limit;
    save->cycle_count = psx_cycle_count;
    save->next_service = psx_next_service_cycle;
    save->fast_limit = g_psx_cycle_fast_limit;
    save->batch = g_psx_cyc_batch;
    save->batch_limit = g_psx_cyc_batch_limit;
    save->local_acc = g_psx_cyc_local_acc;
    save->local_acc_value = g_psx_cyc_local_acc ? *g_psx_cyc_local_acc : 0u;
    save->in_device_service = psx_in_device_service;
    save->bb_defer = g_psx_cyc_bb_defer;
    psx_guest_cycle_scale_snapshot(save->guest_cycle_scale);
    /* Pending deferred charges stay pending: they belong to the interrupted
     * guest code and are republished, unchanged, after the freeze. */
    g_psx_cyc_batch = 0;
    g_psx_cyc_batch_limit = 0;
    g_psx_cyc_local_acc = NULL;
    psx_in_device_service = 0;
    s_freeze_start = psx_cycle_count;
}

/* The interrupted code's deferred-charge state, which the frozen code never
 * owned, comes back in every case. */
static void freeze_restore_deferred(const PsxCycleFreeze *save) {
    g_psx_cyc_batch = save->batch;
    g_psx_cyc_batch_limit = save->batch_limit;
    g_psx_cyc_local_acc = save->local_acc;
    if (save->local_acc) *save->local_acc = save->local_acc_value;
    psx_in_device_service = save->in_device_service;
    g_psx_cyc_bb_defer = save->bb_defer;
}

static void freeze_restore_clock(const PsxCycleFreeze *save) {
    extern uint64_t g_psx_cycle_fast_limit;
    psx_cycle_count = save->cycle_count;
    psx_next_service_cycle = save->next_service;
#ifdef PSX_PERF_FILE
    perf_deadline = 0; /* restored deadlines have no recorded source */
#endif
    g_psx_cycle_fast_limit = save->fast_limit;
}

int psx_cycle_freeze_begin(PsxCycleFreeze *save, uint64_t watchdog_cycles,
                           void (*overrun)(void)) {
    if (!save || g_psx_guest_time_frozen) return 0;
    freeze_save(save);
    s_freeze_limit = watchdog_cycles;
    s_freeze_overrun = overrun;
    g_psx_render_pass_active = 1;
    g_psx_guest_time_frozen = 1;
    psx_cycle_freeze_tick();
    return 1;
}

void psx_cycle_freeze_end(const PsxCycleFreeze *save) {
    g_psx_render_pass_active = 0;
    g_psx_guest_time_frozen = 0;
    s_freeze_overrun = 0;
    s_freeze_limit = 0;
    if (!save) return;
    freeze_restore_clock(save);
    freeze_restore_deferred(save);
    psx_guest_cycle_scale_restore(save->guest_cycle_scale);
}

int psx_cycle_uncharged_begin(PsxCycleFreeze *save, uint64_t budget_cycles) {
    if (!save || g_psx_guest_time_frozen) return 0;
    freeze_save(save);
    s_freeze_limit = budget_cycles;
    s_freeze_overrun = 0;
    s_uncharged_active = 1;
    s_uncharged_thawed = 0;
    g_psx_guest_time_frozen = 1;
    psx_cycle_freeze_tick();
    return 1;
}

uint64_t psx_cycle_uncharged_counted(void) {
    if (!s_uncharged_active) return 0;
    return psx_cycle_count - s_freeze_start + g_psx_cyc_batch;
}

int psx_cycle_uncharged_end(const PsxCycleFreeze *save) {
    const int uncharged = !s_uncharged_thawed;
    g_psx_guest_time_frozen = 0;
    s_uncharged_active = 0;
    s_uncharged_thawed = 0;
    s_freeze_limit = 0;
    if (!save) return 0;
    if (uncharged) freeze_restore_clock(save);
    freeze_restore_deferred(save);
    return uncharged;
}
