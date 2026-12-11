/* lx_stress - hostile tests of the hosted Loopex engine (see loopex_hosted.h for the thread contract).
 *   lx_stress <scratch_dir> stress <seconds>   one thread renders without pause, another fires random valid set_param
 *                                              strings (COMMANDS.md + the engine's key list) and get_param reads.
 *                                              Build it with -fsanitize=thread / address,undefined to look for races.
 *   lx_stress <scratch_dir> cpu [seconds]      worst case, paced in real time: 16 loops playing with 4 playheads, pitch
 *                                              on 6 loops, 5 punch FX in series, both Palette sends, Drift. Per-block
 *                                              audio-thread time (mean, p99, max) and the workers' CPU.
 *   lx_stress <scratch_dir> denorm [seconds]   a loud phrase into feedback-heavy settings, then silence: CPU per second.
 *   lx_stress <scratch_dir> clock              transport edge cases: the engine's beat against the host's.
 * Exit 0 when every check passes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stdatomic.h>
#include "loopex_hosted.h"
#include "loopex_hosted_engine.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif   /* lx_hosted_debug_beat(): the engine's own beat, for the clock test */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
typedef HANDLE th_t;
static int th_start(th_t *t, DWORD (WINAPI *fn)(LPVOID), void *a) { *t = CreateThread(NULL, 0, fn, a, 0, NULL); return *t ? 0 : -1; }
static void th_join(th_t t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
#define TH_FN(name) static DWORD WINAPI name(LPVOID arg)
#define TH_RET return 0
static double now_s(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }
static double thread_cpu(void) { FILETIME c, e, k, u; GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
    return (double)(((unsigned long long)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((unsigned long long)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100e-9; }
static double proc_cpu(void) { FILETIME c, e, k, u; GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return (double)(((unsigned long long)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((unsigned long long)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100e-9; }
static unsigned long long cyc_now(void) { ULONG64 c = 0; QueryThreadCycleTime(GetCurrentThread(), &c); return c; }
static void msleep(int ms) { Sleep((DWORD)ms); }
static unsigned long long g_affinity = 0;   /* optional 4th argument of cpu / denorm: a logical-CPU mask (hybrid CPUs: P vs E cores) */
static void rt_begin(void) { timeBeginPeriod(1); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (g_affinity) SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)g_affinity); }
#pragma comment(lib, "winmm.lib")
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
typedef pthread_t th_t;
static int th_start(th_t *t, void *(*fn)(void *), void *a) { return pthread_create(t, NULL, fn, a); }
static void th_join(th_t t) { pthread_join(t, NULL); }
#define TH_FN(name) static void *name(void *arg)
#define TH_RET return NULL
static double ts_s(clockid_t id) { struct timespec t; clock_gettime(id, &t); return (double)t.tv_sec + t.tv_nsec * 1e-9; }
static double now_s(void) { return ts_s(CLOCK_MONOTONIC); }
static double thread_cpu(void) { return ts_s(CLOCK_THREAD_CPUTIME_ID); }
static double proc_cpu(void) { return ts_s(CLOCK_PROCESS_CPUTIME_ID); }
static unsigned long long cyc_now(void) { return (unsigned long long)(ts_s(CLOCK_THREAD_CPUTIME_ID) * 1e9); }   /* ns */
static void msleep(int ms) { usleep((unsigned)ms * 1000u); }
static void rt_begin(void) {}
#endif

#define SR 44100
#define B 128
static int fails = 0;
#define CHECK(c, ...) do { int ok_ = (c); printf("%s  ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

static uint32_t rng_state = 0x9e3779b9u;
static uint32_t rnd(void) { uint32_t x = rng_state; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return rng_state = x; }
static float frnd(void) { return (float)(rnd() >> 8) / 16777216.0f; }

/* fopen with a UTF-8 path (Windows' own fopen reads the ANSI code page) */
static FILE *fopen_u8(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t w[1024], m[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024) || !MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 8)) return NULL;
    return _wfopen(w, m);
#else
    return fopen(path, mode);
#endif
}
/* a 0.5 s 16-bit stereo WAV under data_dir, for webLoad */
static void make_wav(const char *path) {
    FILE *f = fopen_u8(path, "wb"); if (!f) return;
    int n = SR / 2; uint32_t data = (uint32_t)n * 4u, v32; uint16_t v16;
    fwrite("RIFF", 1, 4, f); v32 = 36u + data; fwrite(&v32, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    v32 = 16; fwrite(&v32, 4, 1, f); v16 = 1; fwrite(&v16, 2, 1, f); v16 = 2; fwrite(&v16, 2, 1, f);
    v32 = SR; fwrite(&v32, 4, 1, f); v32 = SR * 4; fwrite(&v32, 4, 1, f); v16 = 4; fwrite(&v16, 2, 1, f); v16 = 16; fwrite(&v16, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (int i = 0; i < n; i++) { int16_t s = (int16_t)(8000.0 * sin(i * 0.05)); fwrite(&s, 2, 1, f); fwrite(&s, 2, 1, f); }
    fclose(f);
}

/* ---------------------------------------------------------------- shared render state */
typedef struct {
    lx_hosted *h;
    atomic_int stop;
    atomic_long blocks;
    double seconds;
    int bad_samples;
    double max_block_s;
    char wav[600];
} ctx_t;

static void fill_input(float *l, float *r, long blk, int loud) {
    for (int i = 0; i < B; i++) {
        double t = (double)(blk * B + i) / SR;
        float v = loud ? (float)(0.4 * sin(2.0 * 3.14159265 * (110.0 + 55.0 * ((blk / 200) % 4)) * t) + 0.05 * ((float)((uint32_t)(blk * 2654435761u + (uint32_t)i * 40503u) >> 8) / 16777216.0f - 0.5f)) : 0.0f;   /* own noise: rnd() belongs to the control thread */
        l[i] = v; r[i] = v * 0.9f;
    }
}

TH_FN(render_thread) {
    ctx_t *c = (ctx_t *)arg;
    float inL[B], inR[B], oL[B], oR[B];
    double beat = 0.0; long blk = 0;
    while (!atomic_load(&c->stop)) {
        fill_input(inL, inR, blk, (blk / 700) % 3 != 2);
        const float *line[2] = { inL, inR };
        const float *stems[8][2] = { { inL, inR }, { inR, inL }, { NULL, NULL }, { inL, inR }, { NULL, NULL }, { inL, inR }, { inR, inL }, { NULL, NULL } };
        if (blk % 5000 == 2500) stems[2][0] = inL, stems[2][1] = NULL;          /* a stem that comes and goes, mono */
        if (blk % 4000 == 1000) stems[5][0] = NULL;                              /* an M stem that comes and goes */
        double bpm = 90.0 + 40.0 * ((blk / 3000) % 3);
        int running = (blk % 20000) < 18000;
        if (blk % 7000 == 6999) beat += 37.25;                                   /* a locate */
        double t0 = now_s();
        lx_hosted_render(c->h, line, stems, line, bpm, beat, running, oL, oR, (blk % 97 == 0) ? 64 : B);
        double dt = now_s() - t0; if (dt > c->max_block_s && blk > 100) c->max_block_s = dt;
        int n = (blk % 97 == 0) ? 64 : B;
        for (int i = 0; i < n; i++) if (!(oL[i] == oL[i]) || !(oR[i] == oR[i]) || fabsf(oL[i]) > 1.0001f || fabsf(oR[i]) > 1.0001f) c->bad_samples++;
        beat += (double)n / SR * bpm / 60.0;
        blk++; atomic_store(&c->blocks, blk);
    }
    TH_RET;
}

static const char *GET_KEYS[] = { "states", "mutes", "armed", "syncPend", "speeds", "v_state", "v_loopLen", "v_takeTime", "v_bars",
    "selTrack", "undoAvail", "undoMsg", "cpu", "inSrcLive", "state", "clkInfo", "sessNames", "sessStatus", "webRev", "v_volume",
    "v_pitch", "v_filter", "inSource", "syncMode", "sendAType", "sendBType", "wave", "headpos", "module_id", "chain_params",
    "ui_hierarchy", "nonexistent_key", "v_ph2mode", "pfx3", "fxstep2", "dynMode", "rootNote", "inputPeak" };
static const char *V_KEYS[] = { "v_volume", "v_pan", "v_filter", "v_pitch", "v_start", "v_end", "v_sendA", "v_sendB", "v_sat", "v_wowflut",
    "v_decay", "v_tilt", "v_eqBass", "v_eqPresFrq", "v_eqPresAmt", "v_eqTreble", "v_scatter", "v_glitch", "v_djReso", "v_atk", "v_rel",
    "v_comp", "v_clock", "v_wear", "v_ph1spd", "v_ph2spd", "v_hvol2", "v_hvol3", "v_hpan2", "v_hpan4" };
static const char *G_KEYS[] = { "armThresh", "driftAmt", "driftBlur", "driftDamp", "driftFb", "driftMix", "driftRate", "driftSize", "driftSupr",
    "dropAmt", "globalSat", "globalWowFlut", "inHigh", "inLow", "inMid", "inputGain", "inputMonitor", "mClock", "masterComp", "masterGlue",
    "masterVol", "mfCut", "mfReso", "perfTrem", "punchWidth", "sendAM1", "sendAM2", "sendBM1", "stMix", "stability", "tapeDrive",
    "tapeFlut", "tapeGen", "tapeHF", "tapeLimit", "tapeLoCut", "tapeNoise", "tapeWow" };
static const char *ENUMS[][2] = { { "inSource", "Line" }, { "inSource", "Master" }, { "inSource", "S1" }, { "inSource", "S2" }, { "inSource", "S3" },
    { "inSource", "S4" }, { "inSource", "M2" }, { "inSource", "Self" }, { "syncMode", "SYNC" }, { "syncMode", "ASYNC" }, { "v_reverse", "Reverse" },
    { "v_reverse", "Normal" }, { "v_ph2mode", "Fwd" }, { "v_ph3mode", "Ping" }, { "v_ph4mode", "Jump" }, { "v_ph2mode", "Off" },
    { "dynMode", "Off" }, { "dynMode", "Level" }, { "dynMode", "Clock" }, { "inChan", "Sum" }, { "inChan", "Stereo" }, { "overdubMode", "Replace" },
    { "overdubMode", "Multiply" }, { "mfMode", "3" }, { "masterEQ", "Neve" }, { "preamp", "4" }, { "webWatch", "1" }, { "rndSel", "1" },
    { "resetSel", "1" }, { "jump", "1" }, { "fxseqRun", "1" }, { "fxseqRun", "0" }, { "midiIn", "Keys" }, { "rootNote", "5" } };

static void random_op(ctx_t *c, char *big, int bigLen) {
    lx_hosted *h = c->h; char k[64], v[640]; uint32_t r = rnd() % 100; int n = (int)(rnd() % 16);
    static const char *CMDS[] = { "sel", "tap", "odub", "clear", "mute", "arm", "reset", "unclr" };
    if (r < 22) { snprintf(v, sizeof v, "%s:%d", CMDS[rnd() % 8], n); lx_hosted_set_param(h, "cmd", v); }
    else if (r < 24) lx_hosted_set_param(h, "cmd", "undo");
    else if (r < 25) { snprintf(v, sizeof v, "clone:%d:%d", n, (n + 1 + (int)(rnd() % 15)) % 16); lx_hosted_set_param(h, "cmd", v); }
    else if (r < 37) { snprintf(v, sizeof v, "%.4f", (double)frnd()); lx_hosted_set_param(h, V_KEYS[rnd() % (sizeof V_KEYS / sizeof *V_KEYS)], v); }
    else if (r < 45) { snprintf(v, sizeof v, "%.4f", (double)frnd()); lx_hosted_set_param(h, G_KEYS[rnd() % (sizeof G_KEYS / sizeof *G_KEYS)], v); }
    else if (r < 52) { int e = (int)(rnd() % (sizeof ENUMS / sizeof *ENUMS)); lx_hosted_set_param(h, ENUMS[e][0], ENUMS[e][1]); }
    else if (r < 56) { snprintf(v, sizeof v, "%s:%d", (rnd() & 1) ? "on" : "off", n); lx_hosted_set_param(h, "punch", v); }
    else if (r < 58) { snprintf(v, sizeof v, "%d:%d:%.3f", n, (int)(rnd() % 4), (double)frnd()); lx_hosted_set_param(h, "pfx", v); }
    else if (r < 59) { snprintf(v, sizeof v, "%d", (int)(rnd() % 33)); lx_hosted_set_param(h, (rnd() & 1) ? "sendAType" : "sendBType", v); }
    else if (r < 62) { snprintf(v, sizeof v, "%d:%s:%.3f", n + 1, V_KEYS[rnd() % (sizeof V_KEYS / sizeof *V_KEYS)], (double)frnd()); lx_hosted_set_param(h, "webSet", v); }
    else if (r < 63) { snprintf(v, sizeof v, "driftMix=%.3f", (double)frnd()); lx_hosted_set_param(h, "webG", v); }
    else if (r < 64) { snprintf(v, sizeof v, "%d:1:%s", n + 1, c->wav); lx_hosted_set_param(h, "webLoad", v); }
    else if (r < 65 && rnd() % 20 == 0) { snprintf(v, sizeof v, "%s:64", (rnd() % 3) ? "save" : "load"); lx_hosted_set_param(h, "session", v); }
    else if (r < 66 && rnd() % 10 == 0) {   /* the whole settings blob, round trip */
        if (lx_hosted_get_param(h, "state", big, bigLen) > 0) lx_hosted_set_param(h, "state", big); }
    else if (r < 67 && rnd() % 10 == 0) lx_hosted_set_param(h, (rnd() & 1) ? "rndAll" : "clearAll", "1");
    else {
        const char *key = GET_KEYS[rnd() % (sizeof GET_KEYS / sizeof *GET_KEYS)];
        int len = (rnd() % 8 == 0) ? 8 : 4096;   /* a short buffer now and then: must truncate, never overflow */
        memset(big, 0x5A, (size_t)len + 16);
        int got = lx_hosted_get_param(h, key, big, len);
        int nul = 0; for (int i = 0; i < len; i++) if (big[i] == 0) { nul = 1; break; }
        if (got < -1 || (got >= 0 && !nul) || big[len] != 0x5A) { printf("get_param(%s, len %d) -> %d, nul %d, overflow %d\n", key, len, got, nul, big[len] != 0x5A); fails++; }
        (void)k;
    }
}

static void record_all(lx_hosted *h);
/* race: the sio worker zeroes a playing loop's loopLen (clone destination) as often as it can while it renders */
static int do_race(const char *dir, double seconds) {
    char data[512], live[512]; snprintf(data, sizeof data, "%s/rc_data", dir); snprintf(live, sizeof live, "%s/rc_live", dir);
    lx_hosted_cfg cfg = { data, live }; ctx_t c; memset(&c, 0, sizeof c);
    c.h = lx_hosted_create(&cfg); if (!c.h) { printf("FAIL  create\n"); return 1; }
    record_all(c.h);   /* 16 loops playing */
    th_t rt; th_start(&rt, render_thread, &c);
    long ops = 0; double t0 = now_s(), beat_t = t0; char v[32];
    while (now_s() - t0 < seconds) {
        int a = (int)(rnd() % 16), b = (a + 1 + (int)(rnd() % 15)) % 16;
        snprintf(v, sizeof v, "clone:%d:%d", a, b); lx_hosted_set_param(c.h, "cmd", v); ops++;
        if (ops % 4 == 0) msleep(1);
        if (now_s() - beat_t > 5.0) { beat_t = now_s(); fprintf(stderr, "  t=%.0f s  clones %ld  blocks %ld\n", beat_t - t0, ops, atomic_load(&c.blocks)); }
    }
    atomic_store(&c.stop, 1); th_join(rt);
    printf("race: %.0f s, %ld clone requests, %ld blocks\n", seconds, ops, atomic_load(&c.blocks));
    CHECK(c.bad_samples == 0, "no NaN / out-of-range sample (%d bad)", c.bad_samples);
    lx_hosted_destroy(c.h);
    return 0;
}

static int do_stress(const char *dir, double seconds) {
    char data[512], live[512]; snprintf(data, sizeof data, "%s/st_data", dir); snprintf(live, sizeof live, "%s/st_live", dir);
    lx_hosted_cfg cfg = { data, live }; ctx_t c; memset(&c, 0, sizeof c);
    c.h = lx_hosted_create(&cfg); if (!c.h) { printf("FAIL  create\n"); return 1; }
    snprintf(c.wav, sizeof c.wav, "%s/library/test.wav", data);
    { char d[600]; snprintf(d, sizeof d, "%s/library", data);
#ifdef _WIN32
      CreateDirectoryA(d, NULL);
#else
      char cmd[700]; snprintf(cmd, sizeof cmd, "mkdir -p '%s'", d); if (system(cmd)) {}
#endif
    }
    make_wav(c.wav);
    c.seconds = seconds;
    th_t rt; th_start(&rt, render_thread, &c);
    char *big = (char *)malloc(70000); long ops = 0; double t0 = now_s();
    double beat_t = t0;
    while (now_s() - t0 < seconds) {
        random_op(&c, big, 32768); ops++; if (ops % 64 == 0) msleep(1);
        if (now_s() - beat_t > 5.0) { beat_t = now_s(); fprintf(stderr, "  t=%.0f s  ops %ld  blocks %ld\n", beat_t - t0, ops, atomic_load(&c.blocks)); }
    }
    fprintf(stderr, "  stopping the render thread\n");
    atomic_store(&c.stop, 1); th_join(rt);
    long blocks = atomic_load(&c.blocks);
    printf("stress: %.0f s, %ld param ops, %ld blocks (%.1f s of audio), longest block %.0f us\n", seconds, ops, blocks, blocks * (double)B / SR, c.max_block_s * 1e6);
    CHECK(c.bad_samples == 0, "no NaN / out-of-range sample (%d bad)", c.bad_samples);
    CHECK(blocks > 1000, "the render thread made progress");
    fflush(stdout); fprintf(stderr, "  destroy\n");
    lx_hosted_destroy(c.h); free(big);
    return 0;
}

/* ---------------------------------------------------------------- worst-case CPU */
static void set(lx_hosted *h, const char *k, const char *v) { lx_hosted_set_param(h, k, v); }
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

typedef struct { double mean, p50, p99, p999, max, wall_p99, wall_max, workers_pct, audio_pct; } cpu_res;
/* seconds per unit of cyc_now(): Windows thread cycles, calibrated once against the wall clock on a busy loop */
static double cyc_scale(void) {
    static double sc = 0; if (sc > 0) return sc;
#ifdef _WIN32
    double w0 = now_s(); unsigned long long k0 = cyc_now(); volatile double x = 0; while (now_s() - w0 < 0.3) x += 1.0;
    sc = (now_s() - w0) / (double)(cyc_now() - k0);
#else
    sc = 1e-9;
#endif
    return sc;
}
/* renders `seconds` of audio paced in real time. Per block: audio-thread CPU (thread cycles on Windows, thread CPU time
 * elsewhere) and wall time (what the deadline sees, preemption included). */
static cpu_res run_paced(lx_hosted *h, double seconds, int loud_from, int loud_to, int report_every) {
    int nb = (int)(seconds * SR / B); double *t = (double *)malloc(sizeof(double) * (size_t)nb), *w = (double *)malloc(sizeof(double) * (size_t)nb);
    float inL[B], inR[B], oL[B], oR[B]; double beat = 0, bpm = 120, sc = cyc_scale();
    double w0 = now_s(), p0 = proc_cpu(), c0 = thread_cpu();
    double sec_cpu = 0, sec_max = 0; int sec_n = 0;
    for (int b = 0; b < nb; b++) {
        double due = w0 + (double)b * B / SR;
        while (now_s() < due) msleep(1);
        int loud = b >= loud_from && b < loud_to;
        fill_input(inL, inR, b, loud);
        const float *line[2] = { inL, inR }; const float *stems[8][2] = { { inL, inR }, { inR, inL }, { inL, inL }, { inL, inR }, { inL, inR }, { inR, inL }, { inL, inL }, { inR, inR } };
        double wa = now_s(); unsigned long long a = cyc_now();
        lx_hosted_render(h, line, stems, line, bpm, beat, 1, oL, oR, B);
        t[b] = (double)(cyc_now() - a) * sc; w[b] = now_s() - wa;
        beat += (double)B / SR * bpm / 60.0;
        if (report_every) { sec_cpu += t[b]; if (t[b] > sec_max) sec_max = t[b];
            if (++sec_n == report_every) { printf("  t=%5.1f s  %s  audio thread mean %6.1f us  max %6.1f us\n", (b + 1) * (double)B / SR, loud ? "loud  " : "silent", sec_cpu / sec_n * 1e6, sec_max * 1e6); sec_cpu = 0; sec_max = 0; sec_n = 0; } }
    }
    double thr = thread_cpu() - c0, pc = proc_cpu() - p0, wall = now_s() - w0;
    cpu_res r; double s = 0; for (int b = 0; b < nb; b++) s += t[b];
    r.mean = s / nb; qsort(t, (size_t)nb, sizeof *t, cmp_d); qsort(w, (size_t)nb, sizeof *w, cmp_d);
    r.p50 = t[nb / 2]; r.p99 = t[(int)(nb * 0.99)]; r.p999 = t[(int)(nb * 0.999)]; r.max = t[nb - 1];
    r.wall_p99 = w[(int)(nb * 0.99)]; r.wall_max = w[nb - 1];
    r.audio_pct = 100.0 * thr / wall; r.workers_pct = 100.0 * (pc - thr) / wall;
    free(t); free(w); return r;
}

static void record_all(lx_hosted *h) {
    /* 16 loops, each 1-2 s of the input, recorded one after another */
    float inL[B], inR[B], oL[B], oR[B]; double beat = 0;
    set(h, "inSource", "Line"); set(h, "inputGain", "1.0");
    for (int v = 0; v < 16; v++) {
        char c[32]; snprintf(c, sizeof c, "tap:%d", v); set(h, "cmd", c);
        int len = 350 + 20 * v;
        for (int b = 0; b < len; b++) { fill_input(inL, inR, b + v * 400, 1); const float *line[2] = { inL, inR };
            lx_hosted_render(h, line, NULL, line, 120, beat, 1, oL, oR, B); beat += B / (double)SR * 2.0; }
        set(h, "cmd", c);
    }
}

static void worst_settings(lx_hosted *h, int sendA, int sendB) {
    char v[64];
    for (int i = 0; i < 16; i++) {
        snprintf(v, sizeof v, "sel:%d", i); set(h, "cmd", v);
        set(h, "v_ph2mode", "Fwd"); set(h, "v_ph3mode", "Ping"); set(h, "v_ph4mode", "Jump");
        set(h, "v_hvol2", "0.8"); set(h, "v_hvol3", "0.8"); set(h, "v_hvol4", "0.8");
        set(h, "v_sendA", "0.6"); set(h, "v_sendB", "0.6"); set(h, "v_sat", "0.5"); set(h, "v_wowflut", "0.5");
        set(h, "v_filter", i & 1 ? "0.3" : "0.7"); set(h, "v_djReso", "0.6"); set(h, "v_comp", "0.6"); set(h, "v_scatter", "0.4");
        set(h, "v_tilt", "0.7"); set(h, "v_eqBass", "0.7"); set(h, "v_eqPresAmt", "0.7"); set(h, "v_eqTreble", "0.3"); set(h, "v_wear", "0.5");
        set(h, "v_clock", (i < 6) ? (i & 1 ? "0.5833" : "-0.4167") : "0.0");   /* Pit (the shifter, octaves) on 6 loops: 3 per worker */
    }
    snprintf(v, sizeof v, "%d", sendA); set(h, "sendAType", v);
    snprintf(v, sizeof v, "%d", sendB); set(h, "sendBType", v);
    set(h, "driftMix", "0.7"); set(h, "driftFb", "0.9"); set(h, "driftAmt", "0.6");
    set(h, "masterComp", "0.6"); set(h, "masterGlue", "0.6"); set(h, "globalSat", "0.5"); set(h, "tapeLimit", "0.5"); set(h, "masterEQ", "Neve");
    set(h, "stMix", "0.6"); set(h, "globalWowFlut", "0.5"); set(h, "mClock", "0.6"); set(h, "mfCut", "0.4"); set(h, "mfReso", "0.6");
    static const int pads[5] = { 4, 6, 9, 11, 13 };   /* Haze, Smear, Oct+, Shimmer, Freeze: 5 in series */
    for (int i = 0; i < 5; i++) { snprintf(v, sizeof v, "on:%d", pads[i]); set(h, "punch", v); }
}

static int do_cpu(const char *dir, double seconds) {
    char data[512], live[512]; snprintf(data, sizeof data, "%s/cpu_data", dir); snprintf(live, sizeof live, "%s/cpu_live", dir);
    lx_hosted_cfg cfg = { data, live };
    lx_hosted *h = lx_hosted_create(&cfg); if (!h) { printf("FAIL  create\n"); return 1; }
    rt_begin(); msleep(100);
    record_all(h);
    char st[64]; lx_hosted_get_param(h, "states", st, sizeof st); printf("states: %s\n", st);
    CHECK(strcmp(st, "2222222222222222") == 0, "all 16 loops playing");
    /* find the heaviest pair of sends: sweep each bus alone over the 33 positions (0.4 s each) */
    worst_settings(h, 0, 0);
    int bestA = 0, bestB = 0; double best = 0;
    for (int bus = 0; bus < 2; bus++) {
        best = 0;
        for (int id = 1; id < 33; id++) {
            char v[16]; snprintf(v, sizeof v, "%d", id); set(h, bus ? "sendBType" : "sendAType", v);
            run_paced(h, 0.15, 0, 0, 0);   /* let the worker swap it in */
            cpu_res r = run_paced(h, 0.5, 0, 1 << 30, 0);
            if (r.p50 > best) { best = r.p50; if (bus) bestB = id; else bestA = id; }
            if (bus == 0) { char nm[64]; lx_hosted_get_param(h, "sendAType", nm, sizeof nm); printf("%s %.0f  ", nm, r.p50 * 1e6); }
        }
        if (bus == 0) printf("\n(send A alone: median us per block, all the rest as below)\n");
        set(h, bus ? "sendBType" : "sendAType", "0");
    }
    char na[64], nb[64]; worst_settings(h, bestA, bestB); run_paced(h, 0.3, 0, 0, 0);
    lx_hosted_get_param(h, "sendAType", na, sizeof na); lx_hosted_get_param(h, "sendBType", nb, sizeof nb);
    printf("heaviest sends: A = %s (%d), B = %s (%d)\n", na, bestA, nb, bestB);
    cpu_res r = run_paced(h, seconds, 0, 1 << 30, (int)(5.0 * SR / B));
    lx_hosted_get_param(h, "states", st, sizeof st); printf("states: %s\n", st);
    printf("CPU per 128-frame block (audio thread, %.0f s): mean %.0f us, p50 %.0f, p99 %.0f, p99.9 %.0f, max %.0f us (budget 2902 us)\n",
           seconds, r.mean * 1e6, r.p50 * 1e6, r.p99 * 1e6, r.p999 * 1e6, r.max * 1e6);
    printf("   = %.1f%% mean / %.1f%% p99 / %.1f%% max of the budget; wall time per block p99 %.0f us, max %.0f us\n",
           r.mean / 2902e-6 * 100, r.p99 / 2902e-6 * 100, r.max / 2902e-6 * 100, r.wall_p99 * 1e6, r.wall_max * 1e6);
    printf("over the run: audio thread %.1f%% of a core, engine workers (pitch, sio) %.1f%% of a core\n", r.audio_pct, r.workers_pct);
    char cpu[64]; lx_hosted_get_param(h, "cpu", cpu, sizeof cpu); printf("engine meter cpu = %s\n", cpu);
    CHECK(r.p99 < 2902e-6, "p99 under the block budget");
    /* breakdown: take the heavy parts away one at a time (5 s each) */
    static const char *const STEPS[][3] = { { "sendBType", "0", "send B off" }, { "sendAType", "0", "send A off" },
        { "punch", "*off", "punch FX off" }, { "driftMix", "0", "Drift off" }, { "v_clock", "*0", "Pit off on all loops" },
        { "v_ph2mode", "*Off", "heads 2-4 off" } };
    for (int k = 0; k < (int)(sizeof STEPS / sizeof *STEPS); k++) {
        char v[32];
        if (strcmp(STEPS[k][1], "*off") == 0) { static const int pads[5] = { 4, 6, 9, 11, 13 }; for (int i = 0; i < 5; i++) { snprintf(v, sizeof v, "off:%d", pads[i]); set(h, "punch", v); } }
        else if (STEPS[k][1][0] == '*') { for (int i = 0; i < 16; i++) { snprintf(v, sizeof v, "sel:%d", i); set(h, "cmd", v); set(h, STEPS[k][0], STEPS[k][1] + 1);
                if (strcmp(STEPS[k][0], "v_ph2mode") == 0) { set(h, "v_ph3mode", "Off"); set(h, "v_ph4mode", "Off"); } } }
        else set(h, STEPS[k][0], STEPS[k][1]);
        run_paced(h, 0.5, 0, 0, 0);
        cpu_res q = run_paced(h, 5.0, 0, 1 << 30, 0);
        printf("  then %-22s mean %5.0f us  p99 %5.0f us  max %5.0f us  workers %4.1f%%\n", STEPS[k][2], q.mean * 1e6, q.p99 * 1e6, q.max * 1e6, q.workers_pct);
    }
    /* what one whole-state get / set costs the block it lands in (they run on the audio thread, as on the Move) */
    { static char blob[32768]; double g = 0, s = 0; int n = 0;
      for (int i = 0; i < 20; i++) { double a = now_s(); n = lx_hosted_get_param(h, "state", blob, sizeof blob); double b = now_s(); lx_hosted_set_param(h, "state", blob); double c = now_s();
          if (b - a > g) g = b - a; if (c - b > s) s = c - b; }
      printf("state blob %d bytes: get_param max %.0f us, set_param max %.0f us\n", n, g * 1e6, s * 1e6); }
    lx_hosted_destroy(h);
    return 0;
}

static int do_denorm(const char *dir, double seconds) {
    char data[512], live[512]; snprintf(data, sizeof data, "%s/dn_data", dir); snprintf(live, sizeof live, "%s/dn_live", dir);
    lx_hosted_cfg cfg = { data, live };
    lx_hosted *h = lx_hosted_create(&cfg); if (!h) { printf("FAIL  create\n"); return 1; }
    rt_begin(); msleep(100);
    /* feedback-heavy: Drift at max feedback, both sends on reverbs (Plate/Veil ...), input monitor on, a loop that keeps
     * overdubbing the input with long decay, then the input goes silent and the loop is cleared: only tails remain */
    set(h, "inSource", "Line"); set(h, "inputMonitor", "1.0"); set(h, "inputGain", "1.0");
    set(h, "driftMix", "1.0"); set(h, "driftFb", "1.0"); set(h, "driftAmt", "1.0"); set(h, "driftSize", "1.0");
    set(h, "sendAType", "Plate"); set(h, "sendBType", "Veil"); set(h, "sendAM1", "1.0"); set(h, "sendBM1", "1.0");
    set(h, "cmd", "sel:0"); set(h, "v_sendA", "1.0"); set(h, "v_sendB", "1.0"); set(h, "cmd", "tap:0");
    set(h, "punch", "on:13");   /* Freeze */
    int loud = (int)(3.0 * SR / B), nbs = (int)(SR / B);
    printf("loud for 3 s, then silence (the loop is cleared at 3 s): audio-thread time per block, averaged per second\n");
    /* first 3 s loud while recording, then clear and silence */
    cpu_res a = run_paced(h, 3.0, 0, loud, nbs);
    set(h, "cmd", "clear:0");
    cpu_res b = run_paced(h, seconds, 0, 0, nbs);
    printf("loud: mean %.0f us; silent tail (%.0f s): mean %.0f us, p99 %.0f us, max %.0f us; workers %.1f%%\n", a.mean * 1e6, seconds, b.mean * 1e6, b.p99 * 1e6, b.max * 1e6, b.workers_pct);
    CHECK(b.mean < a.mean * 1.5, "no denormal slowdown in the silent tail (%.0f us vs %.0f us loud)", b.mean * 1e6, a.mean * 1e6);
    lx_hosted_destroy(h);
    return 0;
}

/* ---------------------------------------------------------------- transport */
static int do_clock(const char *dir) {
    char data[512], live[512]; snprintf(data, sizeof data, "%s/ck_data", dir); snprintf(live, sizeof live, "%s/ck_live", dir);
    lx_hosted_cfg cfg = { data, live };
    lx_hosted *h = lx_hosted_create(&cfg); if (!h) { printf("FAIL  create\n"); return 1; }
    float z[B], oL[B], oR[B]; memset(z, 0, sizeof z);
    const float *line[2] = { z, z };
    double beat = 0, bpm = 120; int running = 1;
#define STEP() do { lx_hosted_render(h, line, NULL, NULL, bpm, beat, running, oL, oR, B); if (running) beat += (double)B / SR * bpm / 60.0; } while (0)
#define ERR() (lx_hosted_debug_beat(h) - beat)   /* engine beat after the block vs host beat at the next block start */
    double e, emax;
#if defined(__x86_64__) || defined(_M_X64)
    { unsigned c0 = _mm_getcsr(); STEP(); unsigned c1 = _mm_getcsr();   /* the engine sets FTZ/DAZ inside; the caller's MXCSR comes back */
      CHECK(c0 == c1, "MXCSR given back as found (0x%04x -> 0x%04x)", c0, c1); }
#endif
    /* 1. steady 120 bpm for 60 s: settle, then the error */
    emax = 0; for (int i = 0; i < 60 * SR / B; i++) { STEP(); if (i > 2000) { e = fabs(ERR()); if (e > emax) emax = e; } }
    printf("steady 120 bpm: engine - host = %+.5f beats now, max |err| %.5f beats (%.2f ms)\n", ERR(), emax, emax * 60000.0 / bpm);
    CHECK(emax < 0.02, "steady tempo: the engine stays within 0.02 beat of the host");
    /* 2. tempo change 120 -> 173 -> 61 */
    bpm = 173; emax = 0; for (int i = 0; i < 10 * SR / B; i++) { STEP(); if (i > 1000) { e = fabs(ERR()); if (e > emax) emax = e; } }
    bpm = 61; for (int i = 0; i < 10 * SR / B; i++) { STEP(); if (i > 1000) { e = fabs(ERR()); if (e > emax) emax = e; } }
    CHECK(emax < 0.02, "after tempo changes (173, 61 bpm): max |err| %.5f beats", emax);
    /* 3. a jump back and forward */
    bpm = 120; beat = 3.5; STEP(); e = ERR(); for (int i = 0; i < 200; i++) STEP();
    CHECK(fabs(ERR()) < 0.02, "locate to beat 3.5: err %+.5f right after, %+.5f 200 blocks later", e, ERR());
    /* 4. stop, then start away from beat 0 */
    running = 0; for (int i = 0; i < 100; i++) STEP();
    running = 1; beat = 9.0; STEP(); e = ERR(); for (int i = 0; i < 200; i++) STEP();
    CHECK(fabs(ERR()) < 0.02, "start at beat 9: err %+.5f after the first block, %+.5f later", e, ERR());
    /* 5. very slow and very fast */
    bpm = 25; emax = 0; for (int i = 0; i < 20 * SR / B; i++) { STEP(); if (i > 3000) { e = fabs(ERR()); if (e > emax) emax = e; } }
    CHECK(emax < 0.02, "25 bpm: max |err| %.5f beats", emax);
    bpm = 390; emax = 0; for (int i = 0; i < 10 * SR / B; i++) { STEP(); if (i > 1000) { e = fabs(ERR()); if (e > emax) emax = e; } }
    CHECK(emax < 0.02, "390 bpm: max |err| %.5f beats", emax);
    /* outside the engine's own range (it takes get_bpm() outside 20..400 as 120): information only */
    { static const double SLOWFAST[2] = { 12.0, 480.0 };
      for (int k = 0; k < 2; k++) { bpm = SLOWFAST[k]; emax = 0; for (int i = 0; i < 20 * SR / B; i++) { STEP(); if (i > 3000) { e = fabs(ERR() - floor(ERR() + 0.5)); if (e > emax) emax = e; } }
          printf("INFO  %.0f bpm (outside 20..400): max beat-phase err %.3f beats\n", bpm, emax); } }
    bpm = 120;
    /* 6. a count-in: start at beat -2 (the host's pre-roll), the engine's bar 1 must be the host's beat 0 */
    bpm = 120; running = 0; STEP(); running = 1; beat = -2.0;
    for (int i = 0; i < (int)(3.0 * SR / B); i++) STEP();   /* to beat ~ +1 */
    CHECK(fabs(ERR()) < 0.02, "count-in from beat -2: err %+.5f beats at beat %.2f", ERR(), beat);
    /* 7. a locate past the Song Position range (16383 sixteenths = 4095.75 beats): beat 5000.5 */
    beat = 5000.5; STEP(); e = ERR(); emax = 0;
    for (int i = 0; i < 2000; i++) { STEP(); double x = fabs(ERR() - floor(ERR() + 0.5)); if (x > emax) emax = x; }
    { double ph = fmod(lx_hosted_debug_beat(h), 4.0), hp = fmod(beat, 4.0);
      CHECK(emax < 0.02 && (fabs(ph - hp) < 0.02 || fabs(fabs(ph - hp) - 4.0) < 0.02), "locate to beat 5000.5: engine bar phase %.4f vs host %.4f (beat-phase err max %.4f)", ph, hp, emax); }
    /* 8. an hour at 120 bpm with a running host beat: engine - host after 1 h */
    running = 1; beat = 0; running = 0; STEP(); running = 1;
    { long n = (long)(3600.0 * SR / B); emax = 0;
      for (long i = 0; i < n; i++) { STEP(); if (i > 2000 && i % 64 == 0) { e = fabs(ERR() - floor(ERR() + 0.5)); if (e > emax) emax = e; } }
      double ph = fmod(lx_hosted_debug_beat(h), 4.0), hp = fmod(beat, 4.0);
      printf("1 h at 120 bpm: host beat %.3f, engine beat %.3f, max beat-phase err %.5f beats\n", beat, lx_hosted_debug_beat(h), emax);
      CHECK(emax < 0.02 && (fabs(ph - hp) < 0.02 || fabs(fabs(ph - hp) - 4.0) < 0.02), "1 h run: bar phase %.4f vs host %.4f", ph, hp); }
    lx_hosted_destroy(h);
    return 0;
}

/* ---------------------------------------------------------------- paths */
static int file_exists_utf8(const char *p) {
#ifdef _WIN32
    wchar_t w[1024]; if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 1024)) return 0;
    return GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
#else
    FILE *f = fopen(p, "rb"); if (f) fclose(f); if (f) return 1;
    char cmd[1200]; snprintf(cmd, sizeof cmd, "test -e '%s'", p); return system(cmd) == 0;
#endif
}
static void render_for(lx_hosted *h, double secs, int ping) {   /* about real time, so the sio worker gets its turns */
    float z[B], oL[B], oR[B]; memset(z, 0, sizeof z); const float *line[2] = { z, z };
    int nb = (int)(secs * SR / B);
    for (int b = 0; b < nb; b++) { if (ping && b % 300 == 0) lx_hosted_set_param(h, "webWatch", "1");
        lx_hosted_render(h, line, NULL, NULL, 120, b * 0.0058, 1, oL, oR, B); if (b % 8 == 7) msleep(20); }
}
static int do_paths(const char *dir) {
    /* a data_dir with '\', a space and a non-ASCII name (UTF-8), as a French Windows account could give */
    char data[600], live[600], p[900], v[1000], st[64];
    snprintf(data, sizeof data, "%s\\Donn\xC3\xA9" "es lx\\data", dir); snprintf(live, sizeof live, "%s/Donn\xC3\xA9" "es lx/live", dir);
    for (char *q = data; *q; q++) if (*q == '/') *q = '\\';
    lx_hosted_cfg cfg = { data, live };
    lx_hosted *h = lx_hosted_create(&cfg); if (!h) { printf("FAIL  create with a non-ASCII data_dir\n"); return 1; }
    msleep(200);
    lx_hosted_set_param(h, "session", "save:1");
    render_for(h, 2.0, 1);
    char fwd[600]; snprintf(fwd, sizeof fwd, "%s", data); for (char *q = fwd; *q; q++) if (*q == '\\') *q = '/';
    snprintf(p, sizeof p, "%s/sessions/session01/state.txt", fwd);
    CHECK(file_exists_utf8(p), "session saved under the UTF-8 data_dir (%s)", p);
    snprintf(p, sizeof p, "%s/live.json", live);
    CHECK(file_exists_utf8(p), "live.json written under the UTF-8 live_dir");
    /* webLoad: a WAV beside data_dir whose path only starts with the same characters ("data" vs "dataX") is refused */
    snprintf(p, sizeof p, "%sX", fwd);
#ifdef _WIN32
    { wchar_t w[1024]; MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 1024); CreateDirectoryW(w, NULL); }
#else
    { char c2[1000]; snprintf(c2, sizeof c2, "mkdir -p '%s'", p); if (system(c2)) {} }
#endif
    snprintf(p, sizeof p, "%sX/outside.wav", fwd);
    make_wav(p);
    snprintf(v, sizeof v, "1:1:%s", p); lx_hosted_set_param(h, "webLoad", v);
    render_for(h, 1.0, 0);
    lx_hosted_get_param(h, "states", st, sizeof st);
    CHECK(st[0] == '0', "webLoad of %s (outside data_dir, same prefix) refused: states %s", p, st);
    /* and a WAV inside data_dir, given with '\' separators, is taken */
    snprintf(p, sizeof p, "%s/inside.wav", fwd); make_wav(p);
    snprintf(v, sizeof v, "2:1:%s\\inside.wav", data); lx_hosted_set_param(h, "webLoad", v);
    render_for(h, 1.5, 0);
    lx_hosted_get_param(h, "states", st, sizeof st);
    printf("states after the inside webLoad: %s\n", st);
    /* live.json while a reader holds it open (a web server serving it): does the feed keep updating? */
    snprintf(p, sizeof p, "%s/live.json", live);
    char before[64] = "", after[64] = "";
    FILE *f = fopen_u8(p, "rb");
    if (f) { if (!fgets(before, sizeof before, f)) before[0] = 0; }
    render_for(h, 1.5, 1);   /* ~15 live_dump attempts while the file is open */
    if (f) fclose(f);
    f = fopen_u8(p, "rb");
    if (f) { if (!fgets(after, sizeof after, f)) after[0] = 0; fclose(f); }
    printf("live.json held open by a reader for 1.5 s: %s (\"%.36s\" -> \"%.36s\")\n",
           strcmp(before, after) ? "kept updating" : "FROZE meanwhile (Windows: a reader without FILE_SHARE_DELETE blocks the rename)", before, after);
    render_for(h, 1.0, 1);
    f = fopen_u8(p, "rb"); char again[64] = ""; if (f) { if (!fgets(again, sizeof again, f)) again[0] = 0; fclose(f); }
    CHECK(strcmp(after, again) != 0, "live.json updates again once the reader lets go");
    lx_hosted_destroy(h);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { printf("usage: lx_stress <dir> stress <s> | cpu [s] | denorm [s] | clock\n"); return 2; }
    const char *dir = argv[1], *mode = argv[2]; double secs = argc > 3 ? atof(argv[3]) : 0;
#ifdef _WIN32
    if (argc > 4) g_affinity = strtoull(argv[4], NULL, 16);
#endif
    if (strcmp(mode, "stress") == 0) do_stress(dir, secs > 0 ? secs : 30);
    else if (strcmp(mode, "cpu") == 0) do_cpu(dir, secs > 0 ? secs : 20);
    else if (strcmp(mode, "denorm") == 0) do_denorm(dir, secs > 0 ? secs : 60);
    else if (strcmp(mode, "clock") == 0) do_clock(dir);
    else if (strcmp(mode, "paths") == 0) do_paths(dir);
    else if (strcmp(mode, "race") == 0) do_race(dir, secs > 0 ? secs : 60);
    else { printf("unknown mode %s\n", mode); return 2; }
    printf(fails ? "RESULT: FAILED (%d)\n" : "RESULT: PASS\n", fails);
    return fails ? 1 : 0;
}
