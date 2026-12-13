/* host_sampler.c - host CPU sampler for the emulation thread.
 *
 * Two modes:
 *  - debug-tools builds: a ring of the emulation thread's instruction
 *    pointers (TCP host_profile, tools/host_profile.py).
 *  - PSX_PERF_FILE builds (x86b/x86d): the same 1 kHz SuspendThread loop
 *    samples every registered thread (emulation, render, present, SDL audio)
 *    straight into perfil/perfil_FECHA.bin and writes perfil_FECHA.tsv once
 *    per second. Since x86d each sample also names the loaded module it is in
 *    (perfil_FECHA_modulos.tsv), the .tsv carries the GL call counters of the
 *    second, and perfil_FECHA_info.txt records the active renderer, its GL
 *    strings and why it is active. Works with PSX_DEBUG_TOOLS=OFF.
 *
 * A background thread samples the emulation thread's instruction pointer
 * every millisecond into a ring, tagged with the guest frame and whether a
 * render pass was running. The ring covers the last ~65 seconds, so a probe
 * asks for a window that already happened instead of arming a profiler
 * before a workload. Addresses are stored relative to the executable's load
 * base; tools/host_profile.py maps them to functions with the image's own
 * symbol table (nm), so no debug info is needed.
 *
 * Windows: SuspendThread / GetThreadContext / ResumeThread from a sampler
 * thread. POSIX: the process CPU-time timer (SIGPROF) delivered to the
 * emulation thread, which reads its own interrupted PC from the ucontext.
 * Other hosts, and builds without debug tools, report the sampler as
 * unsupported. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1   /* REG_RIP, dladdr */
#endif
#include "host_sampler.h"
#include "perf_devices.h"
#ifdef PSX_PERF_FILE
_Atomic(uint32_t) psx_device_counts[PERF_COUNT];
enum PerfDeviceCounter psx_perf_dma_source;
/* Hot-block table (perf_devices.h): written by the emulation thread only. */
uint32_t psx_blk_pc[PERF_BLK_SLOTS];
uint32_t psx_blk_cnt[PERF_BLK_SLOTS];
uint32_t psx_blk_lost;
_Atomic(uint32_t) psx_blk_request;
#endif

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern int g_psx_render_pass_active;
extern uint64_t s_frame_count;

static HostSample s_ring[HOST_SAMPLER_CAP];
static volatile uint64_t s_seq;
static uintptr_t s_image_base;
static int s_supported;

#if !defined(PSX_NO_DEBUG_TOOLS) && !defined(PSX_PERF_FILE)
static void record(uintptr_t pc) {
    const uint64_t n = s_seq;
    HostSample *e = &s_ring[n % HOST_SAMPLER_CAP];
    e->rva = (pc >= s_image_base) ? (uint64_t)(pc - s_image_base) : 0;
    e->frame = (uint32_t)s_frame_count;
    e->in_pass = g_psx_render_pass_active ? 1u : 0u;
    s_seq = n + 1;
}
#endif

#if defined(PSX_NO_DEBUG_TOOLS) && !defined(PSX_PERF_FILE)
/* Production builds carry no sampler: it reports unsupported. */
void host_sampler_start(void) {}

#elif defined(_WIN32)
#include <windows.h>
#ifdef PSX_PERF_FILE
#include <stdio.h>
#include <time.h>
#include <mmsystem.h>
#include "render_thread.h"
#include "present_thread.h"

/* ---- x86b/x86d whole-session profiler -----------------------------------
 * Layout of perfil_FECHA.bin (all little-endian, no padding: 64-byte header
 * then samples appended in time order).
 *   v1 (PSXPRF1): PerfHeader, then { u32 rva; u8 role; u8 flags; u16 second; }
 *                 x N.  rva = pc - base of the .exe.
 *   v2 (PSXPRF2, x86d): PerfHeader (reserved = sample size, 12), then
 *                 { u32 module_rva; u16 module; u8 role; u8 flags; u16 second;
 *                   u16 reserved; } x N.
 *                 module indexes perfil_FECHA_modulos.tsv; module_rva is the
 *                 offset inside that module. 0xFFFF = no module.
 * flags bit0: a render pass was active on that thread when sampled. */
#define PERF_MAX_THREADS 8
#define PERF_STAGE_COUNT 6
#define PERF_HDR_SIZE    64
#define PERF_BUF_SAMPLES 8192
#define PERF_SAMPLE_SIZE 12          /* v2 record, see perf_emit */
#define PERF_MAX_MODULES 128
#define PERF_NO_MODULE   0xFFFFu

typedef struct PerfHeader {
    char     magic[8];        /* "PSXPRF2\0" */
    uint32_t version;         /* 2 */
    uint32_t header_size;     /* PERF_HDR_SIZE */
    uint64_t image_base;      /* base del .exe (compatibilidad) */
    uint64_t qpc_freq;        /* ticks per second */
    uint64_t start_unix;      /* time(NULL) at start */
    uint64_t samples_count;   /* samples written (patched as we flush) */
    uint32_t guest_hz_milli;  /* guest refresh rate * 1000 (59600) */
    uint32_t period_us;       /* sampler period */
    uint32_t nthreads;        /* registered threads at last flush */
    uint32_t sample_size;     /* bytes per sample (12; v1 files have no field) */
} PerfHeader;

/* Loaded-module table (x86d). A sample names its module by index and its RVA
 * inside it; the .tsv keeps one section per change, keyed by second. */
typedef struct PerfModule {
    uintptr_t base;
    uint32_t  size;
    char      name[96];
} PerfModule;

typedef struct PerfModuleSnap {
    uint16_t desde;           /* primer segundo que usa esta tabla */
    int      count;
    PerfModule mods[PERF_MAX_MODULES];
} PerfModuleSnap;

typedef struct PerfThread {
    HANDLE handle;
    int    role;
} PerfThread;

static PerfThread s_pt[PERF_MAX_THREADS];
static volatile LONG s_pt_count;
static FILE *s_perf_bin;
static FILE *s_perf_tsv;
static PerfHeader s_perf_hdr;
static uint64_t s_perf_freq = 10000000ull;
static uint64_t s_perf_t0;
static uint64_t s_perf_samples;
static double s_perf_guest_hz = 59.94;
static int s_perf_period_ms = 1;
static volatile uint64_t s_perf_stage[PERF_STAGE_COUNT];
static uint8_t s_perf_buf[PERF_BUF_SAMPLES * PERF_SAMPLE_SIZE];
static size_t s_perf_buf_len;
static uint16_t s_perf_sec = 0xFFFF;
static uint64_t s_perf_last_frames;
static uint64_t s_perf_last_render_ns;
static uint64_t s_perf_last_pt_ns;
static uint64_t s_perf_last_wall;
static uint64_t s_perf_last_guest;
static uint64_t s_perf_last_pacer;
static uint64_t s_perf_last_audio;
static uint64_t s_perf_last_present;
static PsxGlCounters s_perf_last_gl;
static CRITICAL_SECTION s_perf_lock;
static volatile LONG s_perf_done;

/* x86d: modules, GL counters and the renderer sheet. */
static FILE *s_perf_info;
static FILE *s_perf_mods;
static FILE *s_perf_blk;                 /* perfil_FECHA_bloques.tsv */
static struct { uint32_t pc, cnt; } s_blk_top[PERF_BLK_TOP];
static uint32_t s_blk_n, s_blk_total, s_blk_distinct, s_blk_lost_out;
static uint16_t s_blk_sec;
static _Atomic(uint32_t) s_blk_ready;    /* 1 = s_blk_* published, writer owns it */
static PerfModuleSnap s_pmod;          /* tabla vigente */
static int s_pmod_snapshot;            /* 1, 2, ... */
static uint16_t s_pmod_desde;          /* segundo del ultimo snapshot */
static PsxGlCounters s_gl;
static DWORD s_perf_emu_tid;           /* hilo de emulacion (la muestra role EMU) */
static int s_perf_emu_tid_set;
/* psapi.dll / kernel32 K32* entry points, resolved at runtime so the build
 * gains no new import (Win7 has both). */
typedef BOOL  (WINAPI *PerfEnumModulesFn)(HANDLE, HMODULE *, DWORD, LPDWORD);
typedef BOOL  (WINAPI *PerfModuleInfoFn)(HANDLE, HMODULE, void *, DWORD);
typedef DWORD (WINAPI *PerfModuleNameFn)(HANDLE, HMODULE, LPSTR, DWORD);
typedef struct PerfModuleInfo {
    void  *base;
    DWORD  size;
    void  *entry;
} PerfModuleInfo;
static PerfEnumModulesFn s_p_enum_mods;
static PerfModuleInfoFn  s_p_mod_info;
static PerfModuleNameFn  s_p_mod_name;

/* main.cpp: guest execution and pacer ticks already measured by the
 * runtime-perf counters (this build forces them on). */
extern void psx_perf_main_stats(uint64_t *guest_ticks, uint64_t *pacer_ticks);

/* 64-bit tick counters written by other threads: read until stable so a
 * torn 32-bit load cannot invent a huge stage time. */
static uint64_t perf_stage_read(int i)
{
    uint64_t a = s_perf_stage[i], b;
    do {
        b = a;
        a = s_perf_stage[i];
    } while (a != b);
    return a;
}

static uint64_t perf_frames_read(void)
{
    uint64_t a = s_frame_count, b;
    do {
        b = a;
        a = s_frame_count;
    } while (a != b);
    return a;
}

/* ---- x86d helpers -------------------------------------------------------- */

uint64_t psx_perf_now(void)
{
    LARGE_INTEGER c;
    if (!QueryPerformanceCounter(&c))
        return 0;
    return (uint64_t)c.QuadPart;
}

/* Counters are updated from the emulation, render and present threads. They
 * are 64-bit and only ever grow; a torn read is filtered by the loop and the
 * worst a simultaneous increment can do is lose one tick of one counter for
 * one second, which the profiler's resolution does not care about. */
static uint64_t perf_gl_read(const volatile uint64_t *p)
{
    uint64_t a = *p, b;
    do {
        b = a;
        a = *p;
    } while (a != b);
    return a;
}

static void perf_gl_emu_ticks(uint64_t ticks)
{
    if (ticks && s_perf_emu_tid_set && GetCurrentThreadId() == s_perf_emu_tid)
        s_gl.emu_ticks += ticks;
}

void psx_perf_gl_draw(void) { s_gl.draws++; }

void psx_perf_gl_tex(uint64_t bytes, uint64_t ticks)
{
    s_gl.tex_calls++;
    s_gl.tex_bytes += bytes;
    s_gl.tex_ticks += ticks;
    perf_gl_emu_ticks(ticks);
}

void psx_perf_gl_buf(uint64_t bytes, uint64_t ticks)
{
    s_gl.buf_calls++;
    s_gl.buf_bytes += bytes;
    s_gl.buf_ticks += ticks;
    perf_gl_emu_ticks(ticks);
}

void psx_perf_gl_read(uint64_t bytes, uint64_t ticks)
{
    s_gl.read_calls++;
    s_gl.read_bytes += bytes;
    s_gl.read_ticks += ticks;
    perf_gl_emu_ticks(ticks);
}

void psx_perf_gl_sync(int kind, uint64_t ticks)
{
    if (kind == 0)      { s_gl.finish_calls++; s_gl.finish_ticks += ticks; }
    else if (kind == 1) { s_gl.flush_calls++;  s_gl.flush_ticks  += ticks; }
    else                { s_gl.wait_calls++;   s_gl.wait_ticks   += ticks; }
    perf_gl_emu_ticks(ticks);
}

void psx_perf_gl_state(int kind)
{
    if (kind == 0) s_gl.fbo_changes++;
    else           s_gl.program_changes++;
}

void psx_perf_gl_swap(uint64_t ticks)
{
    s_gl.swap_calls++;
    s_gl.swap_ticks += ticks;
    perf_gl_emu_ticks(ticks);
}

void psx_perf_gl_snapshot(PsxGlCounters *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof *out);
    out->draws           = perf_gl_read(&s_gl.draws);
    out->tex_calls       = perf_gl_read(&s_gl.tex_calls);
    out->tex_bytes       = perf_gl_read(&s_gl.tex_bytes);
    out->tex_ticks       = perf_gl_read(&s_gl.tex_ticks);
    out->buf_calls       = perf_gl_read(&s_gl.buf_calls);
    out->buf_bytes       = perf_gl_read(&s_gl.buf_bytes);
    out->buf_ticks       = perf_gl_read(&s_gl.buf_ticks);
    out->read_calls      = perf_gl_read(&s_gl.read_calls);
    out->read_bytes      = perf_gl_read(&s_gl.read_bytes);
    out->read_ticks      = perf_gl_read(&s_gl.read_ticks);
    out->finish_calls    = perf_gl_read(&s_gl.finish_calls);
    out->finish_ticks    = perf_gl_read(&s_gl.finish_ticks);
    out->flush_calls     = perf_gl_read(&s_gl.flush_calls);
    out->flush_ticks     = perf_gl_read(&s_gl.flush_ticks);
    out->wait_calls      = perf_gl_read(&s_gl.wait_calls);
    out->wait_ticks      = perf_gl_read(&s_gl.wait_ticks);
    out->fbo_changes     = perf_gl_read(&s_gl.fbo_changes);
    out->program_changes = perf_gl_read(&s_gl.program_changes);
    out->swap_calls      = perf_gl_read(&s_gl.swap_calls);
    out->swap_ticks      = perf_gl_read(&s_gl.swap_ticks);
    out->emu_ticks       = perf_gl_read(&s_gl.emu_ticks);
}

void psx_perf_info(const char *key, const char *value)
{
    if (!s_perf_info || !key)
        return;
    EnterCriticalSection(&s_perf_lock);
    fprintf(s_perf_info, "%s=%s\n", key, value ? value : "");
    fflush(s_perf_info);
    LeaveCriticalSection(&s_perf_lock);
}

/* psapi.dll or kernel32 K32* (Win7). Resolved lazily: no new import. */
static void perf_modules_api(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    {
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        if (k) {
            s_p_enum_mods = (PerfEnumModulesFn)(void *)GetProcAddress(k, "K32EnumProcessModules");
            s_p_mod_info  = (PerfModuleInfoFn)(void *)GetProcAddress(k, "K32GetModuleInformation");
            s_p_mod_name  = (PerfModuleNameFn)(void *)GetProcAddress(k, "K32GetModuleBaseNameA");
        }
        if (!s_p_enum_mods || !s_p_mod_info || !s_p_mod_name) {
            HMODULE p = LoadLibraryW(L"psapi.dll");
            if (!p)
                return;
            s_p_enum_mods = (PerfEnumModulesFn)(void *)GetProcAddress(p, "EnumProcessModules");
            s_p_mod_info  = (PerfModuleInfoFn)(void *)GetProcAddress(p, "GetModuleInformation");
            s_p_mod_name  = (PerfModuleNameFn)(void *)GetProcAddress(p, "GetModuleBaseNameA");
        }
    }
}

/* Fill `out` with the modules loaded right now; returns the count. */
static int perf_modules_enum(PerfModule *out, int cap)
{
    HMODULE mods[PERF_MAX_MODULES * 2];
    DWORD needed = 0;
    int i, n, k = 0;
    HANDLE hp = GetCurrentProcess();

    perf_modules_api();
    if (!s_p_enum_mods || !s_p_mod_info || !s_p_mod_name)
        return 0;
    if (!s_p_enum_mods(hp, mods, sizeof mods, &needed))
        return 0;
    n = (int)(needed / sizeof(HMODULE));
    if (n > (int)(sizeof mods / sizeof mods[0]))
        n = (int)(sizeof mods / sizeof mods[0]);
    for (i = 0; i < n && k < cap; i++) {
        PerfModuleInfo mi;
        char name[sizeof out[k].name];
        if (!s_p_mod_info(hp, mods[i], &mi, sizeof mi))
            continue;
        name[0] = '\0';
        if (!s_p_mod_name(hp, mods[i], name, (DWORD)sizeof name) || !name[0])
            continue;
        name[sizeof name - 1] = '\0';
        out[k].base = (uintptr_t)mi.base;
        out[k].size = (uint32_t)mi.size;
        memcpy(out[k].name, name, sizeof out[k].name);
        k++;
    }
    return k;
}

/* Re-read the module list; write a new section of perfil_FECHA_modulos.tsv
 * only when something changed (loaded/unloaded/rebased). */
static void perf_modules_refresh(uint16_t sec)
{
    PerfModule now[PERF_MAX_MODULES];
    int n = perf_modules_enum(now, PERF_MAX_MODULES);
    int same = (n == s_pmod.count);
    int i;

    if (n == 0)
        return;
    for (i = 0; same && i < n; i++) {
        const PerfModule *a = &now[i], *b = &s_pmod.mods[i];
        if (a->base != b->base || a->size != b->size ||
            strcmp(a->name, b->name) != 0)
            same = 0;
    }
    if (same)
        return;
    s_pmod.count = n;
    memcpy(s_pmod.mods, now, (size_t)n * sizeof now[0]);
    s_pmod.desde = sec;
    s_pmod_snapshot++;
    if (!s_perf_mods)
        return;
    EnterCriticalSection(&s_perf_lock);
    fprintf(s_perf_mods, "# PSXPRF2 modulos snapshot=%d desde_segundo=%u modulos=%d\n",
            s_pmod_snapshot, (unsigned)sec, n);
    for (i = 0; i < n; i++)
        fprintf(s_perf_mods, "%d\t0x%llX\t0x%X\t%s\n", i,
                (unsigned long long)s_pmod.mods[i].base,
                (unsigned)s_pmod.mods[i].size, s_pmod.mods[i].name);
    fflush(s_perf_mods);
    LeaveCriticalSection(&s_perf_lock);
}

/* Module index and RVA inside it for a sampled PC. */
static uint16_t perf_module_for(uintptr_t pc, uint32_t *rva)
{
    int i;
    if (pc >= s_image_base && pc - s_image_base <= 0xFFFFFFFFu) {
        /* The .exe is always index 0 in the table below; keep its offsets
         * relative to the same base the v1 files used. Only PCs INSIDE the
         * image (coordinator fix 2026-12-08: without the size check every DLL
         * above the .exe base, ntdll/atioglxx included, was filed as .exe). */
        for (i = 0; i < s_pmod.count; i++)
            if (s_pmod.mods[i].base == s_image_base &&
                pc - s_image_base < (uintptr_t)s_pmod.mods[i].size) {
                *rva = (uint32_t)(pc - s_image_base);
                return (uint16_t)i;
            }
    }
    for (i = 0; i < s_pmod.count; i++) {
        uintptr_t b = s_pmod.mods[i].base;
        if (pc >= b && pc - b < (uintptr_t)s_pmod.mods[i].size) {
            *rva = (uint32_t)(pc - b);
            return (uint16_t)i;
        }
    }
    *rva = (uint32_t)(pc & 0xFFFFFFFFu);
    return PERF_NO_MODULE;
}

void psx_perf_add_ticks(int stage, uint64_t ticks)
{
    if (stage >= 0 && stage < PERF_STAGE_COUNT)
        s_perf_stage[stage] += ticks;
}

void psx_perf_configure(uint64_t qpc_freq, double guest_hz)
{
    if (qpc_freq)
        s_perf_freq = qpc_freq;
    if (guest_hz > 1.0)
        s_perf_guest_hz = guest_hz;
}

static void perf_flush(void)
{
    if (!s_perf_bin)
        return;
    EnterCriticalSection(&s_perf_lock);
    if (s_perf_buf_len) {
        fwrite(s_perf_buf, 1, s_perf_buf_len, s_perf_bin);
        s_perf_buf_len = 0;
    }
    fflush(s_perf_bin);
    s_perf_hdr.samples_count = s_perf_samples;
    s_perf_hdr.nthreads = (uint32_t)s_pt_count;
    if (fseek(s_perf_bin, 0, SEEK_SET) == 0) {
        fwrite(&s_perf_hdr, 1, sizeof s_perf_hdr, s_perf_bin);
        fflush(s_perf_bin);
        fseek(s_perf_bin, 0, SEEK_END);
    }
    if (s_perf_tsv)
        fflush(s_perf_tsv);
    LeaveCriticalSection(&s_perf_lock);
}

static void perf_finish(void)
{
    /* Let the sampler leave its current iteration before closing the files. */
    InterlockedExchange(&s_perf_done, 1);
    Sleep((DWORD)s_perf_period_ms * 2u + 20u);
    if (!s_perf_bin && !s_perf_tsv) {
        timeEndPeriod((UINT)s_perf_period_ms);
        return;
    }
    EnterCriticalSection(&s_perf_lock);
    if (s_perf_bin) {
        if (s_perf_buf_len) {
            fwrite(s_perf_buf, 1, s_perf_buf_len, s_perf_bin);
            s_perf_buf_len = 0;
        }
        s_perf_hdr.samples_count = s_perf_samples;
        s_perf_hdr.nthreads = (uint32_t)s_pt_count;
        if (fseek(s_perf_bin, 0, SEEK_SET) == 0) {
            fwrite(&s_perf_hdr, 1, sizeof s_perf_hdr, s_perf_bin);
            fflush(s_perf_bin);
        }
        fclose(s_perf_bin);
        s_perf_bin = NULL;
    }
    if (s_perf_tsv) { fflush(s_perf_tsv); fclose(s_perf_tsv); s_perf_tsv = NULL; }
    if (s_perf_mods) { fflush(s_perf_mods); fclose(s_perf_mods); s_perf_mods = NULL; }
    if (s_perf_info) { fflush(s_perf_info); fclose(s_perf_info); s_perf_info = NULL; }
    if (s_perf_blk) { fflush(s_perf_blk); fclose(s_perf_blk); s_perf_blk = NULL; }
    LeaveCriticalSection(&s_perf_lock);
    timeEndPeriod((UINT)s_perf_period_ms);
}

static void perf_emit(uintptr_t pc, int role, int in_pass, uint16_t sec)
{
    uint8_t rec[PERF_SAMPLE_SIZE];
    uint32_t rva = 0;
    uint16_t mod = perf_module_for(pc, &rva);
    if ((s_perf_buf_len + sizeof rec) > sizeof s_perf_buf)
        return;   /* flushed at the next second boundary, never mid-suspend */
    rec[0] = (uint8_t)(rva & 0xFF);
    rec[1] = (uint8_t)((rva >> 8) & 0xFF);
    rec[2] = (uint8_t)((rva >> 16) & 0xFF);
    rec[3] = (uint8_t)((rva >> 24) & 0xFF);
    rec[4] = (uint8_t)(mod & 0xFF);
    rec[5] = (uint8_t)(mod >> 8);
    rec[6] = (uint8_t)role;
    rec[7] = (uint8_t)(in_pass ? 1u : 0u);
    rec[8] = (uint8_t)(sec & 0xFF);
    rec[9] = (uint8_t)(sec >> 8);
    rec[10] = 0;
    rec[11] = 0;
    /* Only memcpy here: a fwrite would need the CRT lock that a suspended
     * thread may be holding. The sampler flushes after resuming them all. */
    memcpy(s_perf_buf + s_perf_buf_len, rec, sizeof rec);
    s_perf_buf_len += sizeof rec;
    s_perf_samples++;
}

/* One line per second: FPS, "juego %", frames, and the frame-stage split.
 * Stage times are milliseconds spent in that stage during the second. */
static void perf_device_line(FILE *out, double wall_ms)
{
    static uint32_t previous[PERF_COUNT];
    uint32_t delta[PERF_COUNT];
    for (int i = 0; i < PERF_COUNT; ++i) {
        uint32_t n = atomic_load_explicit(&psx_device_counts[i], memory_order_relaxed);
        delta[i] = n - previous[i];
        previous[i] = n;
        fprintf(out, "\t%u", (unsigned)delta[i]);
    }
    uint32_t due = 0;
    for (int i = PERF_due_1; i <= PERF_due_4096_plus; ++i)
        due += delta[i];
    fprintf(out, "\t%.3f\t%.3f\n", due ? (double)delta[PERF_due_cycles] / due : 0.0, wall_ms);
}

/* Emulation thread: the sampler asked (psx_blk_request) for the last second.
 * Extract the top PERF_BLK_TOP blocks, clear the table, publish. */
void psx_perf_block_flush(void)
{
    if (atomic_load_explicit(&s_blk_ready, memory_order_acquire))
        return;                           /* previous result not written yet */
    uint32_t n = 0, total = 0, distinct = 0;
    for (uint32_t i = 0; i < PERF_BLK_SLOTS; ++i) {
        uint32_t c = psx_blk_cnt[i];
        if (!c) continue;
        total += c;
        distinct++;
        if (n < PERF_BLK_TOP || c > s_blk_top[n - 1].cnt) {
            uint32_t j = n < PERF_BLK_TOP ? n++ : PERF_BLK_TOP - 1u;
            while (j > 0 && s_blk_top[j - 1].cnt < c) {
                s_blk_top[j] = s_blk_top[j - 1];
                --j;
            }
            s_blk_top[j].pc = psx_blk_pc[i];
            s_blk_top[j].cnt = c;
        }
    }
    s_blk_n = n;
    s_blk_total = total;
    s_blk_distinct = distinct;
    s_blk_lost_out = psx_blk_lost;
    memset(psx_blk_cnt, 0, sizeof psx_blk_cnt);
    psx_blk_lost = 0;
    atomic_store_explicit(&psx_blk_request, 0, memory_order_relaxed);
    atomic_store_explicit(&s_blk_ready, 1, memory_order_release);
}

/* Sampler thread: write a published top-16 (one line per block). */
static void perf_block_write(void)
{
    if (!s_perf_blk || !atomic_load_explicit(&s_blk_ready, memory_order_acquire))
        return;
    EnterCriticalSection(&s_perf_lock);
    for (uint32_t i = 0; i < s_blk_n; ++i)
        fprintf(s_perf_blk, "%u\t%u\t0x%08X\t%u\t%.2f\t%u\t%u\t%u\n",
                (unsigned)s_blk_sec, (unsigned)(i + 1u), (unsigned)s_blk_top[i].pc,
                (unsigned)s_blk_top[i].cnt,
                s_blk_total ? 100.0 * s_blk_top[i].cnt / s_blk_total : 0.0,
                (unsigned)s_blk_total, (unsigned)s_blk_distinct,
                (unsigned)s_blk_lost_out);
    fflush(s_perf_blk);
    LeaveCriticalSection(&s_perf_lock);
    atomic_store_explicit(&s_blk_ready, 0, memory_order_release);
}

/* Sampler thread, once per second: ask the emulation thread for the table. */
static void perf_block_request(uint16_t sec)
{
    if (!s_perf_blk || atomic_load_explicit(&s_blk_ready, memory_order_acquire) ||
        atomic_load_explicit(&psx_blk_request, memory_order_relaxed))
        return;
    s_blk_sec = sec;
    atomic_store_explicit(&psx_blk_request, 1, memory_order_relaxed);
}

static void perf_second_line(uint16_t sec, uint64_t now)
{
    uint64_t guest = 0, pacer = 0;
    uint64_t frames = perf_frames_read();
    double fps = 0.0, pct = 0.0, wall_ms = 0.0;
    double emu_ms, wait_ms, audio_ms, present_ms, gpu_ms, pthr_ms = 0.0;
    double render_ms = 0.0, gl_ms;
    RtStats rs;
    PtStats ps;
    PsxGlCounters gc;

    if (s_perf_last_wall && now > s_perf_last_wall) {
        double dt = (double)(now - s_perf_last_wall) / (double)s_perf_freq;
        if (dt > 0.0) {
            fps = (double)(frames - s_perf_last_frames) / dt;
            pct = 100.0 * fps / s_perf_guest_hz;
            wall_ms = dt * 1000.0;
        }
    }
    psx_perf_main_stats(&guest, &pacer);
    emu_ms = (double)(guest - s_perf_last_guest) * 1000.0 /
             (double)s_perf_freq;
    wait_ms = (double)(pacer - s_perf_last_pacer) * 1000.0 /
              (double)s_perf_freq;
    audio_ms = (double)(perf_stage_read(PSX_PERF_STAGE_AUDIO) -
                        s_perf_last_audio) * 1000.0 / (double)s_perf_freq;
    present_ms = (double)(perf_stage_read(PSX_PERF_STAGE_PRESENT) -
                          s_perf_last_present) * 1000.0 / (double)s_perf_freq;
    s_perf_last_guest = guest;
    s_perf_last_pacer = pacer;
    s_perf_last_audio = perf_stage_read(PSX_PERF_STAGE_AUDIO);
    s_perf_last_present = perf_stage_read(PSX_PERF_STAGE_PRESENT);

    memset(&rs, 0, sizeof rs);
    rt_get_stats(&rs);
    if (rs.running && rs.render_busy_ns >= s_perf_last_render_ns)
        render_ms = (double)(rs.render_busy_ns - s_perf_last_render_ns) / 1.0e6;
    s_perf_last_render_ns = rs.render_busy_ns;
    memset(&ps, 0, sizeof ps);
    pt_get_stats(&ps);
    if (ps.present_ns >= s_perf_last_pt_ns)
        pthr_ms = (double)(ps.present_ns - s_perf_last_pt_ns) / 1.0e6;
    s_perf_last_pt_ns = ps.present_ns;

    /* x86d: GL work measured inside the renderer. When no render thread runs,
     * every GL call happens on the emulation thread, so that time was counted
     * as "juego" only; gpu(dibujo) now adds it (and gl_ms shows it apart). */
    memset(&gc, 0, sizeof gc);
    psx_perf_gl_snapshot(&gc);
    {
        PsxGlCounters d;   /* deltas of this second */
        memset(&d, 0, sizeof d);
        d.draws           = gc.draws           - s_perf_last_gl.draws;
        d.tex_calls       = gc.tex_calls       - s_perf_last_gl.tex_calls;
        d.tex_bytes       = gc.tex_bytes       - s_perf_last_gl.tex_bytes;
        d.tex_ticks       = gc.tex_ticks       - s_perf_last_gl.tex_ticks;
        d.buf_calls       = gc.buf_calls       - s_perf_last_gl.buf_calls;
        d.buf_bytes       = gc.buf_bytes       - s_perf_last_gl.buf_bytes;
        d.buf_ticks       = gc.buf_ticks       - s_perf_last_gl.buf_ticks;
        d.read_calls      = gc.read_calls      - s_perf_last_gl.read_calls;
        d.read_bytes      = gc.read_bytes      - s_perf_last_gl.read_bytes;
        d.read_ticks      = gc.read_ticks      - s_perf_last_gl.read_ticks;
        d.finish_calls    = gc.finish_calls    - s_perf_last_gl.finish_calls;
        d.finish_ticks    = gc.finish_ticks    - s_perf_last_gl.finish_ticks;
        d.flush_calls     = gc.flush_calls     - s_perf_last_gl.flush_calls;
        d.flush_ticks     = gc.flush_ticks     - s_perf_last_gl.flush_ticks;
        d.wait_calls      = gc.wait_calls      - s_perf_last_gl.wait_calls;
        d.wait_ticks      = gc.wait_ticks      - s_perf_last_gl.wait_ticks;
        d.fbo_changes     = gc.fbo_changes     - s_perf_last_gl.fbo_changes;
        d.program_changes = gc.program_changes - s_perf_last_gl.program_changes;
        d.swap_calls      = gc.swap_calls      - s_perf_last_gl.swap_calls;
        d.swap_ticks      = gc.swap_ticks      - s_perf_last_gl.swap_ticks;
        d.emu_ticks       = gc.emu_ticks       - s_perf_last_gl.emu_ticks;
        s_perf_last_gl = gc;
        gc = d;
    }
    gl_ms = (double)gc.emu_ticks * 1000.0 / (double)s_perf_freq;
    gpu_ms = render_ms + gl_ms;

    double other_ms = wall_ms - (emu_ms + wait_ms + audio_ms + present_ms);
    if (other_ms < 0.0)
        other_ms = 0.0;
    if (s_perf_tsv && wall_ms > 0.0) {
        EnterCriticalSection(&s_perf_lock);
        fprintf(s_perf_tsv,
                "%u\t%.2f\t%.1f\t%llu\t%llu\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f"
                "\t%llu\t%llu\t%.1f\t%llu\t%.1f\t%.1f\t%llu\t%.1f"
                "\t%llu\t%llu\t%llu\t%.1f\t%llu\t%llu"
                "\t%llu\t%.1f\t%.1f",
                (unsigned)sec, fps, pct,
                (unsigned long long)frames,
                (unsigned long long)(frames - s_perf_last_frames),
                emu_ms, gpu_ms, present_ms, wait_ms, audio_ms, other_ms,
                render_ms, pthr_ms,
                (unsigned long long)gc.draws,
                (unsigned long long)gc.tex_calls,
                (double)gc.tex_bytes / 1024.0,
                (unsigned long long)gc.buf_calls,
                (double)gc.buf_bytes / 1024.0,
                (double)gc.read_ticks * 1000.0 / (double)s_perf_freq,
                (unsigned long long)gc.read_calls,
                (double)gc.read_bytes / 1024.0,
                (unsigned long long)gc.finish_calls,
                (unsigned long long)gc.flush_calls,
                (unsigned long long)gc.wait_calls,
                (double)gc.wait_ticks * 1000.0 / (double)s_perf_freq,
                (unsigned long long)gc.fbo_changes,
                (unsigned long long)gc.program_changes,
                (unsigned long long)gc.swap_calls,
                (double)gc.swap_ticks * 1000.0 / (double)s_perf_freq,
                gl_ms);
        perf_device_line(s_perf_tsv, wall_ms);
        fflush(s_perf_tsv);
        LeaveCriticalSection(&s_perf_lock);
    }
    s_perf_last_wall = now;
    s_perf_last_frames = frames;
}

void host_sampler_register_role(int role)
{
    LONG i = InterlockedIncrement(&s_pt_count) - 1;
    HANDLE dup = NULL;
    if (i < 0 || i >= PERF_MAX_THREADS) {
        InterlockedDecrement(&s_pt_count);
        return;
    }
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &dup,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                             THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        InterlockedDecrement(&s_pt_count);
        return;
    }
    s_pt[i].handle = dup;
    s_pt[i].role = role;
}

static void perf_open_files(void)
{
    wchar_t path[MAX_PATH];
    wchar_t dir[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    SYSTEMTIME st;
    char tsv[512];
    DWORD i;

    InitializeCriticalSection(&s_perf_lock);
    s_perf_buf_len = 0;
    if (!n || n >= MAX_PATH)
        return;
    for (i = n; i > 0; i--) {
        if (path[i - 1] == L'\\' || path[i - 1] == L'/')
            break;
    }
    if (i == 0)
        return;
    memcpy(dir, path, i * sizeof(wchar_t));
    dir[i] = L'\0';
    {
        wchar_t sub[MAX_PATH + 8];
        _snwprintf(sub, MAX_PATH + 8, L"%lsperfil", dir);
        sub[MAX_PATH + 7] = L'\0';
        CreateDirectoryW(sub, NULL);
        GetLocalTime(&st);
        _snwprintf(path, MAX_PATH,
                   L"%lsperfil\\perfil_%04u%02u%02u_%02u%02u%02u.bin",
                   dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                   st.wSecond);
        path[MAX_PATH - 1] = L'\0';
        s_perf_bin = _wfopen(path, L"wb");
        _snwprintf(sub, MAX_PATH + 8,
                   L"%lsperfil\\perfil_%04u%02u%02u_%02u%02u%02u.tsv",
                   dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                   st.wSecond);
        sub[MAX_PATH + 7] = L'\0';
        s_perf_tsv = _wfopen(sub, L"wb");
        _snwprintf(sub, MAX_PATH + 8,
                   L"%lsperfil\\perfil_%04u%02u%02u_%02u%02u%02u_modulos.tsv",
                   dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                   st.wSecond);
        sub[MAX_PATH + 7] = L'\0';
        s_perf_mods = _wfopen(sub, L"wb");
        _snwprintf(sub, MAX_PATH + 8,
                   L"%lsperfil\\perfil_%04u%02u%02u_%02u%02u%02u_info.txt",
                   dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                   st.wSecond);
        sub[MAX_PATH + 7] = L'\0';
        s_perf_info = _wfopen(sub, L"wb");
        _snwprintf(sub, MAX_PATH + 8,
                   L"%lsperfil\\perfil_%04u%02u%02u_%02u%02u%02u_bloques.tsv",
                   dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                   st.wSecond);
        sub[MAX_PATH + 7] = L'\0';
        s_perf_blk = _wfopen(sub, L"wb");
        if (s_perf_blk) {
            fputs("segundo\trango\tpc\tentradas\tpct_entradas\ttotal_entradas"
                  "\tbloques_distintos\tentradas_perdidas\n", s_perf_blk);
            fflush(s_perf_blk);
        }
    }
    if (!s_perf_bin) {
        fprintf(stderr,
                "psxrecomp: no se pudo crear perfil\\perfil_*.bin (error %lu)\n",
                (unsigned long)GetLastError());
        return;
    }
    memset(&s_perf_hdr, 0, sizeof s_perf_hdr);
    memcpy(s_perf_hdr.magic, "PSXPRF2\0", 8);
    s_perf_hdr.version = 2;
    s_perf_hdr.header_size = PERF_HDR_SIZE;
    s_perf_hdr.image_base = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);
    s_perf_hdr.qpc_freq = s_perf_freq;
    s_perf_hdr.start_unix = (uint64_t)time(NULL);
    s_perf_hdr.guest_hz_milli = (uint32_t)(s_perf_guest_hz * 1000.0 + 0.5);
    s_perf_hdr.period_us = (uint32_t)(s_perf_period_ms * 1000);
    s_perf_hdr.sample_size = PERF_SAMPLE_SIZE;
    fwrite(&s_perf_hdr, 1, sizeof s_perf_hdr, s_perf_bin);
    fflush(s_perf_bin);
    if (s_perf_tsv) {
        snprintf(tsv, sizeof tsv,
                 "segundo\tfps\tjuego_pct\tcuadros\tcuadros_delta\t"
                 "emu_ms\tgpu_ms\tpresent_ms\tespera_ms\taudio_ms\totro_ms\t"
                 "render_thr_ms\tpresent_thr_ms\t"
                 "gl_draw\tgl_tex_calls\tgl_tex_kb\tgl_buf_calls\tgl_buf_kb\t"
                 "gl_read_ms\tgl_read_calls\tgl_read_kb\t"
                 "gl_finish_calls\tgl_flush_calls\tgl_wait_calls\tgl_wait_ms\t"
                 "gl_fbo_changes\tgl_prog_changes\tgl_swap_calls\tgl_swap_ms\t"
                 "gl_ms");
        fwrite(tsv, 1, strlen(tsv), s_perf_tsv);
#define PERF_COLUMN(name) "\t" #name
        fputs(PSX_DEVICE_COUNTERS(PERF_COLUMN) "\tdue_mean\twall_ms\n", s_perf_tsv);
#undef PERF_COLUMN
        fflush(s_perf_tsv);
    }
    if (s_perf_info) {
        snprintf(tsv, sizeof tsv,
                 "# perfil x86d: ficha del renderer y de los hilos\n");
        fwrite(tsv, 1, strlen(tsv), s_perf_info);
        fflush(s_perf_info);
    }
    perf_modules_refresh(0);
    s_perf_t0 = 0;
    atexit(perf_finish);
}
#endif /* PSX_PERF_FILE */

static HANDLE s_target;

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static DWORD WINAPI sampler_main(LPVOID arg) {
    (void)arg;
#ifdef PSX_PERF_FILE
    /* Win7 SP1: CreateWaitableTimerExW ignores the HIGH_RESOLUTION flag, so
     * the timer (and Sleep) only tick at the system resolution. Ask winmm for
     * a 1 ms (or PSX_PERF_PERIOD_MS) period on this thread; without it the
     * sampler would run at ~15.6 ms. */
    const uint32_t period_ms = (uint32_t)s_perf_period_ms;
    LARGE_INTEGER due, counter;
    HANDLE timer;
    /* PSX_PERF_SIN_RELOJ=1: do NOT raise the system timer resolution (on Win7
     * timeBeginPeriod is system-wide and would also speed up the game's own
     * frame pacer, hiding a coarse-timer problem). The sampler then ticks at
     * the system resolution (~15.6 ms on Win7): fewer samples, same game. */
    {
        const char *sin_reloj = getenv("PSX_PERF_SIN_RELOJ");
        if (!(sin_reloj && sin_reloj[0] == '1'))
            timeBeginPeriod((UINT)period_ms);
    }
    timer = CreateWaitableTimerExW(NULL, NULL,
                                   CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                   TIMER_ALL_ACCESS);
    if (!timer)
        timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    if (timer) {
        due.QuadPart = -(LONGLONG)period_ms * 10000LL;
        if (!SetWaitableTimer(timer, &due, (LONG)period_ms, NULL, NULL, FALSE)) {
            CloseHandle(timer);
            timer = NULL;
        }
    }
    s_perf_t0 = 0;
    for (;;) {
        uint64_t now;
        uint16_t sec;
        LONG n, k;
        if (timer) WaitForSingleObject(timer, INFINITE);
        else Sleep(period_ms);
        if (s_perf_done)
            break;
        if (!QueryPerformanceCounter(&counter))
            continue;
        now = (uint64_t)counter.QuadPart;
        if (!s_perf_t0)
            s_perf_t0 = now;
        sec = (uint16_t)((now - s_perf_t0) / s_perf_freq);
        n = s_pt_count;
        if (n > PERF_MAX_THREADS)
            n = PERF_MAX_THREADS;
        for (k = 0; k < n; k++) {
            CONTEXT ctx;
            HANDLE h = s_pt[k].handle;
            if (!h)
                continue;
            if (SuspendThread(h) == (DWORD)-1)
                continue;
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(h, &ctx)) {
                uintptr_t pc = 0;
#if defined(_M_X64) || defined(__x86_64__)
                pc = (uintptr_t)ctx.Rip;
#elif defined(_M_IX86) || defined(__i386__)
                pc = (uintptr_t)ctx.Eip;
#elif defined(_M_ARM64) || defined(__aarch64__)
                pc = (uintptr_t)ctx.Pc;
#endif
                if (pc && !(s_perf_buf_len >= sizeof s_perf_buf))
                    perf_emit(pc, s_pt[k].role,
                              g_psx_render_pass_active ? 1 : 0, sec);
            }
            ResumeThread(h);
        }
        /* File work only after every sampled thread is running again: a
         * suspended thread may hold the CRT lock that fwrite needs. */
        if (sec != s_perf_sec) {
            if (s_perf_sec != 0xFFFF) {
                perf_second_line(s_perf_sec, now);
                perf_block_request(s_perf_sec);
            }
            perf_modules_refresh(sec);
        }
        perf_block_write();
        if (sec != s_perf_sec || sizeof s_perf_buf - s_perf_buf_len <
            PERF_MAX_THREADS * PERF_SAMPLE_SIZE) {
            perf_flush();
            s_perf_sec = sec;
        }
    }
#else
    /* A 1 ms period needs a high-resolution timer; Sleep(1) would follow
     * whatever timer resolution the process last asked for. */
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -10000;   /* 1 ms, relative */
        if (!SetWaitableTimer(timer, &due, 1, NULL, NULL, FALSE)) {
            CloseHandle(timer);
            timer = NULL;
        }
    }
    for (;;) {
        if (timer) WaitForSingleObject(timer, INFINITE);
        else Sleep(1);
        if (SuspendThread(s_target) == (DWORD)-1) continue;
        CONTEXT ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(s_target, &ctx)) {
#if defined(_M_X64) || defined(__x86_64__)
            record((uintptr_t)ctx.Rip);
#elif defined(_M_ARM64) || defined(__aarch64__)
            record((uintptr_t)ctx.Pc);
#endif
        }
        ResumeThread(s_target);
    }
#endif
    return 0;
}

void host_sampler_start(void) {
    if (s_supported) return;
    s_image_base = (uintptr_t)GetModuleHandleW(NULL);
#ifdef PSX_PERF_FILE
    const char *perf_period = getenv("PSX_PERF_PERIOD_MS");
    if (perf_period) {
        char *tail = NULL;
        long v = strtol(perf_period, &tail, 10);
        if (tail != perf_period && *tail == '\0' && v >= 1 && v <= 10)
            s_perf_period_ms = (int)v;
    }
    perf_open_files();
    s_perf_emu_tid = GetCurrentThreadId();
    s_perf_emu_tid_set = 1;
    host_sampler_register_role(PSX_PERF_ROLE_EMU);
#endif
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &s_target,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                             THREAD_QUERY_INFORMATION,
                         FALSE, 0))
        return;
    HANDLE t = CreateThread(NULL, 0, sampler_main, NULL, 0, NULL);
    if (!t) return;
    SetThreadPriority(t, THREAD_PRIORITY_TIME_CRITICAL);
    CloseHandle(t);
    s_supported = 1;
}

#elif defined(__linux__) || defined(__APPLE__)
#include <signal.h>
#include <sys/time.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>   /* <ucontext.h> errors without _XOPEN_SOURCE */
#else
#include <ucontext.h>
#endif
#include <pthread.h>
#include <dlfcn.h>

static pthread_t s_thread;

static void on_prof(int sig, siginfo_t *si, void *uc_) {
    (void)sig; (void)si;
    if (!pthread_equal(pthread_self(), s_thread)) return;
    ucontext_t *uc = (ucontext_t *)uc_;
#if defined(__linux__) && defined(__x86_64__)
    record((uintptr_t)uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    record((uintptr_t)uc->uc_mcontext.pc);
#elif defined(__APPLE__) && defined(__x86_64__)
    record((uintptr_t)uc->uc_mcontext->__ss.__rip);
#elif defined(__APPLE__) && defined(__aarch64__)
    record((uintptr_t)uc->uc_mcontext->__ss.__pc);
#else
    (void)uc;
#endif
}

void host_sampler_start(void) {
    if (s_supported) return;
    Dl_info info;
    if (dladdr((void *)&host_sampler_start, &info) && info.dli_fbase)
        s_image_base = (uintptr_t)info.dli_fbase;
    s_thread = pthread_self();
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, NULL) != 0) return;
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 1000;
    it.it_value = it.it_interval;
    if (setitimer(ITIMER_PROF, &it, NULL) != 0) return;
    s_supported = 1;
}

#else
void host_sampler_start(void) {}
#endif

#if defined(PSX_PERF_FILE) && !defined(_WIN32)
/* The session file profiler is Windows-only (SuspendThread/GetThreadContext);
 * keep the API linkable so other hosts can still build with the option on. */
void host_sampler_register_role(int role) { (void)role; }
void psx_perf_configure(uint64_t qpc_freq, double guest_hz) {
    (void)qpc_freq; (void)guest_hz;
}
void psx_perf_add_ticks(int stage, uint64_t ticks) {
    (void)stage; (void)ticks;
}
uint64_t psx_perf_now(void) { return 0; }
void psx_perf_gl_draw(void) {}
void psx_perf_gl_tex(uint64_t bytes, uint64_t ticks) { (void)bytes; (void)ticks; }
void psx_perf_gl_buf(uint64_t bytes, uint64_t ticks) { (void)bytes; (void)ticks; }
void psx_perf_gl_read(uint64_t bytes, uint64_t ticks) { (void)bytes; (void)ticks; }
void psx_perf_gl_sync(int kind, uint64_t ticks) { (void)kind; (void)ticks; }
void psx_perf_gl_state(int kind) { (void)kind; }
void psx_perf_gl_swap(uint64_t ticks) { (void)ticks; }
void psx_perf_gl_snapshot(PsxGlCounters *out) { if (out) memset(out, 0, sizeof *out); }
void psx_perf_info(const char *key, const char *value) { (void)key; (void)value; }
#endif

int host_sampler_supported(void) { return s_supported; }

/* diag1: the boot-time default is OFF. PSX_HOST_SAMPLER=1 (or the
 * all-rings switch PSX_DEBUG_HEAVY=1) restores sampling from launch.
 * PSX_PERF_FILE builds always sample: that is their whole purpose. */
int host_sampler_autostart(void) {
#if defined(PSX_PERF_FILE)
    return 1;
#elif !defined(PSX_NO_DEBUG_TOOLS)
    static int on = -1;
    if (on < 0) {
        const char *a = getenv("PSX_HOST_SAMPLER");
        const char *b = getenv("PSX_DEBUG_HEAVY");
        on = ((a && a[0] && a[0] != '0') || (b && b[0] && b[0] != '0')) ? 1 : 0;
    }
    return on;
#else
    return 0;
#endif
}

uint64_t host_sampler_seq(void) { return s_seq; }

uint64_t host_sampler_image_base(void) { return (uint64_t)s_image_base; }

int host_sampler_get(uint64_t seq, HostSample *out) {
    const uint64_t now = s_seq;
    if (seq >= now || now - seq > HOST_SAMPLER_CAP) return 0;
    *out = s_ring[seq % HOST_SAMPLER_CAP];
    return 1;
}
