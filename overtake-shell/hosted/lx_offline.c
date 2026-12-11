/* lx_offline - drives the hosted Loopex engine offline with the command strings the Move's ui.js sends.
 *   lx_offline <scratch_dir>      writes in.wav + out.wav there, exits 0 when every check passes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include "loopex_hosted.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static double cpu_now(void) { FILETIME c, e, k, u; GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
    return (double)(((unsigned long long)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((unsigned long long)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100e-9; }
/* GetThreadTimes ticks at ~15.6 ms: fine for a total, useless per block. QueryThreadCycleTime is exact; its cycles are
 * turned into seconds with the ratio cycles / GetThreadTimes over the whole run (see main). */
static unsigned long long cyc_now(void) { ULONG64 c = 0; QueryThreadCycleTime(GetCurrentThread(), &c); return c; }
static double proc_now(void) { FILETIME c, e, k, u; GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return (double)(((unsigned long long)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((unsigned long long)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100e-9; }
static void msleep(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
#include <unistd.h>
static double cpu_now(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (double)t.tv_sec + t.tv_nsec * 1e-9; }
static double proc_now(void) { struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return (double)t.tv_sec + t.tv_nsec * 1e-9; }
static unsigned long long cyc_now(void) { return 0; }
static void msleep(int ms) { usleep((unsigned)ms * 1000u); }
#endif

#define SR 44100
#define B 128
static int fails = 0;
#define CHECK(c, ...) do { int ok_ = (c); printf("%s  ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

static void wav_write(const char *path, const float *l, const float *r, int n) {
    FILE *f = fopen(path, "wb"); if (!f) { printf("cannot write %s\n", path); fails++; return; }
    uint32_t data = (uint32_t)n * 4u, v32; uint16_t v16;
    fwrite("RIFF", 1, 4, f); v32 = 36u + data; fwrite(&v32, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    v32 = 16; fwrite(&v32, 4, 1, f); v16 = 1; fwrite(&v16, 2, 1, f); v16 = 2; fwrite(&v16, 2, 1, f);
    v32 = SR; fwrite(&v32, 4, 1, f); v32 = SR * 4; fwrite(&v32, 4, 1, f); v16 = 4; fwrite(&v16, 2, 1, f); v16 = 16; fwrite(&v16, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (int i = 0; i < n; i++) {
        float a[2] = { l[i], r[i] }; int16_t s[2];
        for (int c = 0; c < 2; c++) { float x = a[c] * 32767.0f; if (x > 32767) x = 32767; if (x < -32768) x = -32768; s[c] = (int16_t)lrintf(x); }
        fwrite(s, 2, 2, f); }
    fclose(f);
}
static void gp(lx_hosted *h, const char *k, char *buf, int len) { buf[0] = 0; if (lx_hosted_get_param(h, k, buf, len) < 0) snprintf(buf, (size_t)len, "?"); }


/* ---- the 8 host stems: each InSrc must record exactly the stem it names ---------------------------------------------
 * Stem i carries its own sine (300 + 170*i Hz). With InSrc = <name> a loop records for 1 s, then the stems go silent and
 * the loop's playback is measured with a Goertzel filter on all 8 frequencies: the stem's own must dominate. */
static double goertzel(const float *x, int n, double f) {
    double w = 2.0 * 3.14159265358979 * f / SR, c = 2.0 * cos(w), s0, s1 = 0, s2 = 0;
    for (int i = 0; i < n; i++) { s0 = x[i] + c * s1 - s2; s2 = s1; s1 = s0; }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) * 2.0 / n; }
static void run_blocks(lx_hosted *h, int nblocks, int stem_on, long *pos, double *beat, float *cap, int *caplen) {
    float sig[8][B], z[B], oL[B], oR[B];
    for (int b = 0; b < nblocks; b++) {
        const float *st[8][2]; memset(z, 0, sizeof z);
        for (int i = 0; i < 8; i++) {
            for (int k = 0; k < B; k++) sig[i][k] = stem_on ? (float)(0.3 * sin(2.0 * 3.14159265358979 * (300.0 + 170.0 * i) * (double)(*pos + k) / SR)) : 0.0f;
            st[i][0] = sig[i]; st[i][1] = sig[i]; }
        lx_hosted_render(h, NULL, st, NULL, 120.0, *beat, 1, oL, oR, B);
        if (cap) for (int k = 0; k < B; k++) cap[(*caplen)++] = oL[k];
        *pos += B; *beat += 120.0 / 60.0 * B / SR; }
}
static void check_stems(lx_hosted *h, long *pos, double *beat) {
    static const char *names[8] = { "S1", "S2", "S3", "S4", "M1", "M2", "M3", "M4" };
    float *cap = (float *)calloc(2 * SR, sizeof(float)); char buf[64], cm[32];
    lx_hosted_set_param(h, "cmd", "clear:0"); run_blocks(h, 20, 0, pos, beat, NULL, NULL);
    for (int w = 0; w < 8; w++) {
        int loop = 8 + w;
        lx_hosted_set_param(h, "inSource", names[w]); lx_hosted_set_param(h, "inputGain", "1.0");
        snprintf(cm, sizeof cm, "sel:%d", loop); lx_hosted_set_param(h, "cmd", cm);
        snprintf(cm, sizeof cm, "tap:%d", loop); lx_hosted_set_param(h, "cmd", cm);
        run_blocks(h, 10, 1, pos, beat, NULL, NULL);
        run_blocks(h, 344, 1, pos, beat, NULL, NULL);                         /* ~1 s of the stems */
        lx_hosted_set_param(h, "cmd", cm); run_blocks(h, 10, 0, pos, beat, NULL, NULL);   /* Rec -> Play */
        int caplen = 0; run_blocks(h, 344, 0, pos, beat, cap, &caplen);       /* stems silent: only the loop can sound */
        double e[8], tot = 0; for (int i = 0; i < 8; i++) { e[i] = goertzel(cap + 2000, caplen - 2000, 300.0 + 170.0 * i); tot += e[i]; }
        double mine = e[w], others = 0; for (int i = 0; i < 8; i++) if (i != w && e[i] > others) others = e[i];
        gp(h, "inSrcLive", buf, sizeof buf);
        CHECK(mine > 0.02 && mine > 8.0 * others, "InSrc %s recorded its own stem (own %.4f, strongest other %.4f, inSrcLive %s)", names[w], mine, others, buf);
        snprintf(cm, sizeof cm, "clear:%d", loop); lx_hosted_set_param(h, "cmd", cm); run_blocks(h, 20, 0, pos, beat, NULL, NULL);
    }
    /* a missing M stem falls back to Line (here silent) and says so */
    lx_hosted_set_param(h, "inSource", "M3");
    { float z[B], oL[B], oR[B]; const float *st[8][2]; memset(z, 0, sizeof z);
      for (int i = 0; i < 8; i++) { st[i][0] = (i == 6) ? NULL : z; st[i][1] = (i == 6) ? NULL : z; }
      lx_hosted_render(h, NULL, st, NULL, 120.0, *beat, 1, oL, oR, B); lx_hosted_render(h, NULL, st, NULL, 120.0, *beat, 1, oL, oR, B); }
    gp(h, "inSrcLive", buf, sizeof buf);
    CHECK(strcmp(buf, "0") == 0, "InSrc M3 with no M3 stem falls back to Line (inSrcLive %s)", buf);
    free(cap);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char data[512], live[512], p[600];
    snprintf(data, sizeof data, "%s/lx_data", dir); snprintf(live, sizeof live, "%s/lx_live", dir);
    lx_hosted_cfg cfg = { data, live };
    lx_hosted *h = lx_hosted_create(&cfg);
    if (!h) { printf("FAIL  lx_hosted_create\n"); return 1; }
    msleep(100);

    const int total = 20 * SR, nblk = total / B + 1;
    float *inL = (float *)calloc((size_t)nblk * B, 4), *inR = (float *)calloc((size_t)nblk * B, 4);
    float *outL = (float *)calloc((size_t)nblk * B, 4), *outR = (float *)calloc((size_t)nblk * B, 4);
    /* 2 s melodic phrase (sine notes with a little noise) on S1 from 0.5 s; silence after */
    static const double notes[8] = { 220.0, 277.18, 329.63, 440.0, 329.63, 277.18, 246.94, 220.0 };
    unsigned rng = 12345u;
    for (int i = 0; i < 2 * SR; i++) {
        int k = i / (SR / 4); double t = (double)(i % (SR / 4)) / SR, env = exp(-t * 6.0);
        rng = rng * 1664525u + 1013904223u; double nz = ((double)(rng >> 8) / 8388608.0 - 1.0) * 0.02;
        float v = (float)(0.5 * env * sin(2.0 * 3.14159265358979 * notes[k] * (double)i / SR) + nz * env);
        inL[SR / 2 + i] = v; inR[SR / 2 + i] = v * 0.8f; }

    const char *cmd = "cmd";
    char st[64], b1[64];
    lx_hosted_set_param(h, "inSource", "S1");           /* Settings p2 InSrc = S1 (Res) */
    lx_hosted_set_param(h, "inputGain", "1.0");
    lx_hosted_set_param(h, cmd, "sel:0");
    /* schedule (in blocks): record at 0.3 s (tap:0), stop at 2.8 s (tap:0 again: Rec -> Play), then params */
    int rec_on = (int)(0.3 * SR / B), rec_off = (int)(2.8 * SR / B), par_at = (int)(6.0 * SR / B), par2_at = (int)(12.0 * SR / B);
    double cpu_max = 0, cpu_sum = 0; int cpu_n = 0; unsigned long long cyc_max = 0, cyc_sum = 0;
    double t_start = cpu_now(); unsigned long long cyc_start = cyc_now();
    double bpm = 120.0, beat = 0.0; const double dbeat = bpm / 60.0 * B / SR;
    int seen_rec = 0, seen_play = 0; char state[64] = "";
    double p0 = proc_now();
    for (int bi = 0; bi < nblk; bi++) {
        if (bi == rec_on) lx_hosted_set_param(h, cmd, "tap:0");
        if (bi == rec_on + 20) { gp(h, "states", st, sizeof st); seen_rec = (st[0] == '1'); }
        if (bi == rec_off) lx_hosted_set_param(h, cmd, "tap:0");
        if (bi == rec_off + 20) { gp(h, "states", st, sizeof st); seen_play = (st[0] == '2'); }
        if (bi == par_at) { lx_hosted_set_param(h, cmd, "sel:0"); lx_hosted_set_param(h, "v_volume", "0.6"); lx_hosted_set_param(h, "v_pan", "-0.5"); lx_hosted_set_param(h, "v_filter", "0.35"); }
        if (bi == par2_at) { lx_hosted_set_param(h, "v_filter", "0.5"); lx_hosted_set_param(h, "v_pitch", "0.0"); lx_hosted_set_param(h, "v_pan", "0.5"); }
        const float *s1[2] = { inL + (size_t)bi * B, inR + (size_t)bi * B };
        const float *stems[8][2] = { { s1[0], s1[1] }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { NULL, NULL } };
        double c0 = cpu_now(); unsigned long long k0 = cyc_now();
        lx_hosted_render(h, NULL, stems, NULL, bpm, beat, 1, outL + (size_t)bi * B, outR + (size_t)bi * B, B);
        double dt = cpu_now() - c0; unsigned long long dk = cyc_now() - k0;
        if (bi > 50) { cpu_sum += dt; cpu_n++; if (dt > cpu_max) cpu_max = dt; cyc_sum += dk; if (dk > cyc_max) cyc_max = dk; }
        beat += dbeat;
    }
    double pcpu = proc_now() - p0;
    gp(h, "states", st, sizeof st); snprintf(state, sizeof state, "%s", st);
    gp(h, "v_loopLen", b1, sizeof b1);

    int n = nblk * B; double peak = 0, rms_in = 0, rms_pre = 0, rms_loop = 0, rms_late = 0; int bad = 0;
    for (int i = 0; i < n; i++) {
        double a = fabs(outL[i]), c = fabs(outR[i]);
        if (!(a == a) || !(c == c) || isinf(a) || isinf(c)) bad++;
        if (a > peak) peak = a;
        if (c > peak) peak = c;
        double e = (double)outL[i] * outL[i] + (double)outR[i] * outR[i];
        if (i < (int)(0.28 * SR)) rms_pre += e;                                  /* before recording: nothing */
        if (i >= (int)(3.5 * SR) && i < (int)(5.5 * SR)) rms_loop += e;         /* input is silent here: only the loop can sound */
        if (i >= (int)(16 * SR)) rms_late += e; }
    for (int i = 0; i < n; i++) rms_in += (double)inL[i] * inL[i];
    rms_loop = sqrt(rms_loop / (2.0 * SR)); rms_late = sqrt(rms_late / (4.0 * SR));
    snprintf(p, sizeof p, "%s/in.wav", dir);  wav_write(p, inL, inR, n);
    snprintf(p, sizeof p, "%s/out.wav", dir); wav_write(p, outL, outR, n);

    printf("states after run: %s   loopLen %s s   peak %.3f   rms (loop, 3.5-5.5 s) %.4f   rms (16-20 s) %.4f\n", state, b1, peak, rms_loop, rms_late);
    CHECK(seen_rec, "loop 1 reported Rec (states[0]=='1') after tap:0");
    CHECK(seen_play, "loop 1 reported Play (states[0]=='2') after the second tap:0");
    CHECK(bad == 0, "no NaN/Inf in the output (%d bad samples)", bad);
    CHECK(peak > 0.01, "output not silent (peak %.3f)", peak);
    CHECK(sqrt(rms_pre / (0.28 * SR * 2.0)) < 1e-3, "silent before the recording starts");
    CHECK(rms_loop > 0.005, "the loop plays back while the input is silent (rms %.4f)", rms_loop);
    CHECK(rms_late > 0.003, "the loop is still playing at the end (rms %.4f)", rms_late);
    CHECK(atof(b1) > 2.0 && atof(b1) < 3.2, "recorded loop length %.2f s (expected about 2.5)", atof(b1));
    CHECK(rms_in > 0, "test input is not empty");
    { long pos = 0; double bt = beat; check_stems(h, &pos, &bt); }
    double avg = cpu_sum / cpu_n, mx = cpu_max;
    if (cyc_sum > 0) {   /* Windows: exact per-block cycles, scaled by cycles per CPU-second over the run */
        double total_s = cpu_now() - t_start, hz = (double)(cyc_now() - cyc_start) / total_s;
        avg = (double)cyc_sum / cpu_n / hz; mx = (double)cyc_max / hz; }
    printf("CPU per 128-frame block, audio thread (thread CPU time): avg %.1f us, max %.1f us   (budget %.0f us at 44100 Hz)\n",
           avg * 1e6, mx * 1e6, B * 1e6 / SR);
    printf("process CPU for the whole run (audio thread + engine workers): %.2f s for %.1f s of audio\n", pcpu, (double)n / SR);

    lx_hosted_destroy(h);
    free(inL); free(inR); free(outL); free(outR);
    printf(fails ? "RESULT: FAILED (%d)\n" : "RESULT: PASS\n", fails);
    return fails ? 1 : 0;
}
