/* host_sampler.c - host CPU sampler for the emulation thread.
 *
 * Two modes:
 *  - debug-tools builds: a ring of the emulation thread's instruction
 *    pointers (TCP host_profile, tools/host_profile.py).
 *  - PSX_PERF_FILE builds (x86b): the same 1 kHz SuspendThread loop samples
 *    every registered thread (emulation, render, present, SDL audio) straight
 *    into perfil/perfil_FECHA.bin and writes perfil_FECHA.tsv once per second.
 *    Works with PSX_DEBUG_TOOLS=OFF.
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

/* ---- x86b whole-session profiler ----------------------------------------
 * Layout of perfil_FECHA.bin (all little-endian, no padding: 64-byte header
 * then 8-byte samples appended in time order):
 *   PerfHeader, then { u32 rva; u8 role; u8 flags; u16 second; } * N.
 * flags bit0: a render pass was active on that thread when sampled. */
#define PERF_MAX_THREADS 8
#define PERF_STAGE_COUNT 6
#define PERF_HDR_SIZE    64
#define PERF_BUF_SAMPLES 8192

typedef struct PerfHeader {
    char     magic[8];        /* "PSXPRF1\0" */
    uint32_t version;         /* 1 */
    uint32_t header_size;     /* PERF_HDR_SIZE */
    uint64_t image_base;      /* runtime base the RVAs are relative to */
    uint64_t qpc_freq;        /* ticks per second */
    uint64_t start_unix;      /* time(NULL) at start */
    uint64_t samples_count;   /* samples written (patched as we flush) */
    uint32_t guest_hz_milli;  /* guest refresh rate * 1000 (59600) */
    uint32_t period_us;       /* sampler period */
    uint32_t nthreads;        /* registered threads at last flush */
    uint32_t reserved;
} PerfHeader;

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
static uint8_t s_perf_buf[PERF_BUF_SAMPLES * 8];
static size_t s_perf_buf_len;
static uint16_t s_perf_sec = 0xFFFF;
static uint64_t s_perf_last_flush_sec = 0xFFFFFFFFull;
static uint64_t s_perf_last_frames;
static uint64_t s_perf_last_render_ns;
static uint64_t s_perf_last_pt_ns;
static uint64_t s_perf_last_wall;
static uint64_t s_perf_last_guest;
static uint64_t s_perf_last_pacer;
static uint64_t s_perf_last_audio;
static uint64_t s_perf_last_present;
static CRITICAL_SECTION s_perf_lock;
static volatile LONG s_perf_done;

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
    LeaveCriticalSection(&s_perf_lock);
    timeEndPeriod((UINT)s_perf_period_ms);
}

static void perf_emit(uint32_t rva, int role, int in_pass, uint16_t sec)
{
    uint8_t rec[8];
    if ((s_perf_buf_len + sizeof rec) > sizeof s_perf_buf)
        return;   /* flushed at the next second boundary, never mid-suspend */
    rec[0] = (uint8_t)(rva & 0xFF);
    rec[1] = (uint8_t)((rva >> 8) & 0xFF);
    rec[2] = (uint8_t)((rva >> 16) & 0xFF);
    rec[3] = (uint8_t)((rva >> 24) & 0xFF);
    rec[4] = (uint8_t)role;
    rec[5] = (uint8_t)(in_pass ? 1u : 0u);
    rec[6] = (uint8_t)(sec & 0xFF);
    rec[7] = (uint8_t)(sec >> 8);
    /* Only memcpy here: a fwrite would need the CRT lock that a suspended
     * thread may be holding. The sampler flushes after resuming them all. */
    memcpy(s_perf_buf + s_perf_buf_len, rec, sizeof rec);
    s_perf_buf_len += sizeof rec;
    s_perf_samples++;
}

/* One line per second: FPS, "juego %", frames, and the frame-stage split.
 * Stage times are milliseconds spent in that stage during the second. */
static void perf_second_line(uint16_t sec, uint64_t now)
{
    uint64_t guest = 0, pacer = 0;
    uint64_t frames = perf_frames_read();
    double fps = 0.0, pct = 0.0, wall_ms = 0.0;
    double emu_ms, wait_ms, audio_ms, present_ms, gpu_ms = 0.0, pthr_ms = 0.0;
    RtStats rs;
    PtStats ps;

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
        gpu_ms = (double)(rs.render_busy_ns - s_perf_last_render_ns) / 1.0e6;
    s_perf_last_render_ns = rs.render_busy_ns;
    memset(&ps, 0, sizeof ps);
    pt_get_stats(&ps);
    if (ps.present_ns >= s_perf_last_pt_ns)
        pthr_ms = (double)(ps.present_ns - s_perf_last_pt_ns) / 1.0e6;
    s_perf_last_pt_ns = ps.present_ns;

    double other_ms = wall_ms - (emu_ms + wait_ms + audio_ms + present_ms);
    if (other_ms < 0.0)
        other_ms = 0.0;
    if (s_perf_tsv && wall_ms > 0.0) {
        EnterCriticalSection(&s_perf_lock);
        fprintf(s_perf_tsv,
                "%u\t%.2f\t%.1f\t%llu\t%llu\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\n",
                (unsigned)sec, fps, pct,
                (unsigned long long)frames,
                (unsigned long long)(frames - s_perf_last_frames),
                emu_ms, gpu_ms, present_ms, wait_ms, audio_ms, other_ms,
                gpu_ms, pthr_ms);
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
    char tsv[PERF_HDR_SIZE + 64];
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
    }
    if (!s_perf_bin) {
        fprintf(stderr,
                "psxrecomp: no se pudo crear perfil\\perfil_*.bin (error %lu)\n",
                (unsigned long)GetLastError());
        return;
    }
    memset(&s_perf_hdr, 0, sizeof s_perf_hdr);
    memcpy(s_perf_hdr.magic, "PSXPRF1\0", 8);
    s_perf_hdr.version = 1;
    s_perf_hdr.header_size = PERF_HDR_SIZE;
    s_perf_hdr.image_base = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);
    s_perf_hdr.qpc_freq = s_perf_freq;
    s_perf_hdr.start_unix = (uint64_t)time(NULL);
    s_perf_hdr.guest_hz_milli = (uint32_t)(s_perf_guest_hz * 1000.0 + 0.5);
    s_perf_hdr.period_us = (uint32_t)(s_perf_period_ms * 1000);
    fwrite(&s_perf_hdr, 1, sizeof s_perf_hdr, s_perf_bin);
    fflush(s_perf_bin);
    if (s_perf_tsv) {
        snprintf(tsv, sizeof tsv,
                 "segundo\tfps\tjuego_pct\tcuadros\tcuadros_delta\t"
                 "emu_ms\tgpu_ms\tpresent_ms\tespera_ms\taudio_ms\totro_ms\t"
                 "render_thr_ms\tpresent_thr_ms\n");
        fwrite(tsv, 1, strlen(tsv), s_perf_tsv);
        fflush(s_perf_tsv);
    }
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
                if (pc >= s_image_base && !(s_perf_buf_len >= sizeof s_perf_buf))
                    perf_emit((uint32_t)(pc - s_image_base), s_pt[k].role,
                              g_psx_render_pass_active ? 1 : 0, sec);
            }
            ResumeThread(h);
        }
        /* File work only after every sampled thread is running again: a
         * suspended thread may hold the CRT lock that fwrite needs. */
        if (sec != s_perf_sec) {
            if (s_perf_sec != 0xFFFF)
                perf_second_line(s_perf_sec, now);
            s_perf_sec = sec;
        }
        if (sec >= 60 && sec % 60 == 0 && sec != s_perf_last_flush_sec) {
            s_perf_last_flush_sec = sec;
            perf_flush();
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
