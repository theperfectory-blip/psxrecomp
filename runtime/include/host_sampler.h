#ifndef PSX_HOST_SAMPLER_H
#define PSX_HOST_SAMPLER_H
/* Always-on host CPU sampler for the emulation thread (debug-tools builds).
 * See host_sampler.c; TCP host_profile; tools/host_profile.py. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOST_SAMPLER_CAP 65536u   /* ~65 s at 1 kHz */

typedef struct HostSample {
    uint64_t rva;      /* instruction pointer minus the executable's base */
    uint32_t frame;    /* guest frame (s_frame_count) */
    uint32_t in_pass;  /* 1 while a render pass ran */
} HostSample;

/* Start sampling the calling thread (the emulation thread). Idempotent. */
void host_sampler_start(void);
/* diag1: 1 when the build should sample from boot (PSX_HOST_SAMPLER=1 or
 * PSX_DEBUG_HEAVY=1). Default 0: the sampler suspends the emulation thread
 * 1000x/s at time-critical priority, which alone costs frames and input
 * latency. `host_profile` starts it on demand. */
int  host_sampler_autostart(void);
int host_sampler_supported(void);
/* Total samples recorded; the ring holds the newest HOST_SAMPLER_CAP. */
uint64_t host_sampler_seq(void);
uint64_t host_sampler_image_base(void);
/* Sample `seq`, if it is still in the ring. */
int host_sampler_get(uint64_t seq, HostSample *out);

#ifdef PSX_PERF_FILE
/* ---- Whole-session profiler (-DPSX_PERF_FILE=ON, tarea x86b) -------------
 * Writes perfil/perfil_FECHA.bin (header + one 8-byte sample per registered
 * thread every 1-2 ms) and perfil_FECHA.tsv (one line per second with the
 * frame-stage split) next to the exe. Off in every other build: the
 * declarations below only exist when the option is compiled in. */
#define PSX_PERF_ROLE_EMU     0
#define PSX_PERF_ROLE_RENDER  1
#define PSX_PERF_ROLE_PRESENT 2
#define PSX_PERF_ROLE_AUDIO   3

#define PSX_PERF_STAGE_EMU     0
#define PSX_PERF_STAGE_GPU     1
#define PSX_PERF_STAGE_PRESENT 2
#define PSX_PERF_STAGE_WAIT    3
#define PSX_PERF_STAGE_AUDIO   4
#define PSX_PERF_STAGE_OTHER   5

/* Call from any thread that should be sampled. Idempotent per thread. */
void host_sampler_register_role(int role);
/* Frequency of the frame-stage tick source and the guest refresh rate. */
void psx_perf_configure(uint64_t qpc_freq, double guest_hz);
/* Add ticks spent in `stage` on the calling (emulation) thread. */
void psx_perf_add_ticks(int stage, uint64_t ticks);

/* ---- x86d: modulos por muestra, contadores GL y ficha del renderer --------
 * Everything here exists only with PSX_PERF_FILE. The renderer and main.cpp
 * call it behind #ifdef PSX_PERF_FILE (or through macros that are not
 * defined without the option, so those builds compile byte-identical). */

/* Counters read once per second into the .tsv. All are *ticks* on the QPC
 * clock except the call/byte counters. */
typedef struct PsxGlCounters {
    uint64_t draws;
    uint64_t tex_calls, tex_bytes, tex_ticks;   /* glTexSubImage2D          */
    uint64_t buf_calls, buf_bytes, buf_ticks;   /* glBufferData             */
    uint64_t read_calls, read_bytes, read_ticks;/* glReadPixels/GetTexImage */
    uint64_t finish_calls, finish_ticks;        /* glFinish                 */
    uint64_t flush_calls, flush_ticks;          /* glFlush                  */
    uint64_t wait_calls, wait_ticks;            /* glWaitSync (fences)      */
    uint64_t fbo_changes, program_changes;
    uint64_t swap_calls, swap_ticks;            /* SDL_GL_SwapWindow        */
    uint64_t emu_ticks;   /* GL work measured on the emulation thread      */
} PsxGlCounters;

/* QPC ticks now (same clock as SDL_GetPerformanceCounter); 0 without perf. */
uint64_t psx_perf_now(void);
void psx_perf_gl_draw(void);
void psx_perf_gl_tex(uint64_t bytes, uint64_t ticks);
void psx_perf_gl_buf(uint64_t bytes, uint64_t ticks);
void psx_perf_gl_read(uint64_t bytes, uint64_t ticks);
void psx_perf_gl_sync(int kind, uint64_t ticks);  /* 0 finish 1 flush 2 wait */
void psx_perf_gl_state(int kind);                 /* 0 fbo   1 program       */
void psx_perf_gl_swap(uint64_t ticks);
void psx_perf_gl_snapshot(PsxGlCounters *out);
/* One `clave=valor` line in perfil_FECHA_info.txt (renderer, GL strings,
 * fallback reason, threads). Ignored before the perf files exist. */
void psx_perf_info(const char *key, const char *value);
#endif

#ifdef __cplusplus
}
#endif
#endif
