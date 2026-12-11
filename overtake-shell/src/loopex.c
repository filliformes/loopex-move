/*
 * loopex.c — Loopex for Ableton Move (Schwung Overtake module)
 *
 * 16-track asynchronous STEREO tape looper.
 * Inspired by: 1010music BlackBox, Kinotone Ribbons, Puremagnetik LAPS,
 *   Chase Bliss Blooper, Mood MK2, Generation Loss MK2, Magneto, norns loopers.
 *
 * Per-voice DSP chain (4 playheads per loop, head 1 = the main play position):
 *   Variable-rate playheads (fwd/bwd/ping, per-head speed) -> Seed slice-reorder
 *   -> Scatter (crossfaded jumps) -> Amp envelope (Atk/Rel, quick mute) ->
 *   DJ filter (+reso) -> Saturation -> Wow/Flutter -> Tilt EQ -> Studer EQ ->
 *   per-track Clock (SR hold + hiss) -> per-track Compressor -> Pan/Vol -> Sends A/B
 *
 * Shared DSP:
 *   Input: 13 preamp/tape models (Tapeless, Clean, cassette, VHS, reel, ...) with
 *     drive / noise / HF loss / lo-cut / wow / flutter / generation loss + 3-band EQ
 *   Global saturation, Stability (tape degradation), Dropout
 *   Palette send buses A/B (26 effects, block-processed, 1-block latency)
 *   Punch-in FX: 16 pad effects over a 2 s capture ring, up to 4 in series
 *   Perform: Stumble / Jump / Scan; MIDI-keyboard poly layer (off by default)
 *   Master: Lo/Hi cut -> Compressor -> Soft limiter -> Output
 *   Sessions: 64 slots, all disk work on a SCHED_OTHER worker (cores 0-2)
 *
 * Overdub modes: Replace / Multiply / Disintegration
 *
 * Realtime rule: every entry point runs on the SPI audio callback. No file I/O,
 * allocation or logging outside create/destroy and the session worker.
 *
 * License: GPL-3.0
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <time.h>
#ifdef LOOPEX_HOSTED   /* hosted build (Spatif): POSIX or MSVC shims, one header */
#include "lx_compat.h"
#include "loopex_hosted_engine.h"
#include <stdatomic.h>
#else
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <sched.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#endif
#include "plugin_api_v1.h"
#include "palette_fx.h"   /* 24-effect Palette engine for the send buses */

/* ---- Stage profiler. ARM virtual counter: ~20 cycles to read, no syscall, so it can
 * sit inside the sample loop (5 probes x 128 = ~0.3% of a block). Per-stage cycles are
 * summed per block, converted to us, and the worker dumps avg/peak to a file once a
 * second while /data/UserData/schwung/loopex-prof.on exists. Off by default: costs
 * nothing but the probes. */
#if defined(__aarch64__)
static inline uint64_t lb_cyc(void){ uint64_t c; __asm__ volatile("mrs %0, cntvct_el0":"=r"(c)); return c; }
static inline uint64_t lb_cycfrq(void){ uint64_t f; __asm__ volatile("mrs %0, cntfrq_el0":"=r"(f)); return f; }
#else
static inline uint64_t lb_cyc(void){ return 0; }
static inline uint64_t lb_cycfrq(void){ return 1; }
#endif
/* Pitch-shifter worker queue: PS_NQ blocks per loop, results collected PS_D blocks after
 * submission (23 ms of deadline for a SCHED_OTHER thread on cores 0-2). At 4 blocks (11.6 ms)
 * 12 pitched loops profiled ~1 late block per loop per second - each one a short ride to dry.
 * The extra latency is invisible: the playheads are nudged forward by it on engage. */
#define PS_NQ 24
#define PS_D  8
#define DYN_PRE 4410   /* dynamic sampler pre-roll, 100 ms */
#define PROF_N 10
static const char *PROF_NAME[PROF_N]={"prep","input","record","voices","punch+drift","master","sendA","sendB","pitchsh","palpunch"};
#define PROF(k) do{ uint64_t _t=lb_cyc(); s->profAcc[k]+=_t-_pc; _pc=_t; }while(0)

/* ---- Link Audio input SHM (/schwung-link-in): the Schwung host's link-subscriber
 * writes Move's per-track audio here (slots 0-3 = tracks 1-4, 4 = Main), one SPSC
 * ring per channel. We read with our OWN cursor and never touch read_pos (that is
 * the shim's). Layout mirrors the host header; magic guards a version mismatch. */
#define LA_IN_SHM_NAME     "/schwung-link-in"
#define LA_IN_MAGIC        0x4C41494Eu   /* "LAIN" */
#define LA_IN_RING_SAMPLES 16384         /* 64 blocks * 128 frames * 2 ch */
#define LA_IN_RING_MASK    (LA_IN_RING_SAMPLES-1)
#define LA_IN_SLOTS        5
typedef struct {
    int16_t  ring[LA_IN_RING_SAMPLES];
    volatile uint32_t write_pos, read_pos;
    volatile int      active;
    char     name[32];
    volatile uint32_t starve_count, catchup_count, catchup_samples_dropped, max_avail_seen;
    volatile uint32_t produced_count, would_overrun_count, max_frames_seen;
    uint32_t _stats_pad[1];
} la_in_slot_t;
typedef struct { volatile uint32_t magic, version; la_in_slot_t slots[LA_IN_SLOTS]; } la_in_shm_t;
_Static_assert(sizeof(la_in_shm_t)==164228, "la_in_shm_t must match /schwung-link-in (host link_audio.h)");

/* ---- Schwung published stems SHM (/schwung-pub-audio): the host publishes its
 * OWN audio here (slots 0-3 = the four Schwung mixer slots, 4 = master) as stereo
 * stems, one SPSC ring per slot, when link_audio_publish is on. This is distinct
 * from /schwung-link-in (which carries the reconstructed OG Move tracks). Same read
 * discipline: private cursor, never touch read_pos. Geometry ("BPAL", 12-byte header,
 * 5 x 8204-byte slots, 4096-int16 stereo ring, write_pos in int16 samples) was
 * verified live against the running host. */
#define BPA_SHM_NAME     "/schwung-pub-audio"
#define BPA_MAGIC        0x4C415042u   /* "BPAL" */
#define BPA_RING_SAMPLES 4096          /* 2048 stereo frames */
#define BPA_RING_MASK    (BPA_RING_SAMPLES-1)
#define BPA_SLOTS        5
typedef struct {
    int16_t  ring[BPA_RING_SAMPLES];
    volatile uint32_t write_pos, read_pos, active;
} bpa_slot_t;
typedef struct { volatile uint32_t magic, version, reserved; bpa_slot_t slots[BPA_SLOTS]; } bpa_shm_t;
_Static_assert(sizeof(bpa_shm_t)==41032, "bpa_shm_t must match /schwung-pub-audio");
/* pitch_shift.cc — Signalsmith Stretch behind a C API (per-loop Pitch) */
void *ps_create(float sr, int blockMax, int staggerSamples); void ps_destroy(void *h); void ps_reset(void *h);
int ps_latency(void *h); void ps_set_semitones(void *h, float semitones); void ps_process(void *h, float *l, float *r, int n);

static const host_api_v1_t *g_host = NULL;
#ifdef LOOPEX_HOSTED   /* every path the engine touches, set once by loopex_hosted_set_dirs() before create_instance */
static char lx_dir_data[LX_DIR_MAX], lx_dir_sess[LX_DIR_MAX+16], lx_dir_sessold[LX_DIR_MAX+32],
            lx_dir_prof_on[LX_DIR_MAX+32], lx_dir_prof_txt[LX_DIR_MAX+32], lx_dir_live[LX_LIVE_MAX];
static size_t lx_dir_data_len;
int loopex_hosted_set_dirs(const char *data_dir, const char *live_dir){
    if(!data_dir||!live_dir) return 0;
    size_t dl=strlen(data_dir), ll=strlen(live_dir);
    if(dl==0||dl>=LX_DIR_MAX||ll==0||ll>=LX_LIVE_MAX) return 0;
    memcpy(lx_dir_data,data_dir,dl+1); memcpy(lx_dir_live,live_dir,ll+1);
    lx_dir_data_len=dl;
    snprintf(lx_dir_sess,sizeof lx_dir_sess,"%s/sessions",lx_dir_data);
    snprintf(lx_dir_sessold,sizeof lx_dir_sessold,"%s/sessions-old",lx_dir_data);
    snprintf(lx_dir_prof_on,sizeof lx_dir_prof_on,"%s/loopex-prof.on",lx_dir_data);
    snprintf(lx_dir_prof_txt,sizeof lx_dir_prof_txt,"%s/loopex-prof.txt",lx_dir_data);
    return 1;
}
#endif

#define SR              44100.0
#define TWOPI           (2.0 * M_PI)
#define NUM_VOICES      16
#define LOOP_SECONDS    45
#define LOOP_SAMPLES    ((int)(SR * LOOP_SECONDS))
#define FLUTTER_BUF     1024
#ifdef LOOPEX_HOSTED
/* WAVs may only come from under data_dir. A plain prefix test let data_dir "D:/lx" accept "D:/lxother/x.wav": the prefix
 * must end on a separator. '\' counts as '/', and on Windows the drive and names compare without case. */
static int lx_webload_bad(const char *p){
    for(size_t i=0;i<lx_dir_data_len;i++){ char a=p[i], b=lx_dir_data[i]; if(!a) return 1;
        if(a=='\\') a='/';
#ifdef _WIN32
        if(a>='A'&&a<='Z') a=(char)(a+32); if(b>='A'&&b<='Z') b=(char)(b+32);
#endif
        if(a!=b) return 1; }
    return !(p[lx_dir_data_len]=='/'||p[lx_dir_data_len]=='\\');
}
#define LX_WEBLOAD_BAD(path) lx_webload_bad(path)
#else
#define LX_WEBLOAD_BAD(path) (strncmp(path,"/data/UserData/",15)!=0)
#endif
/* ---- Utilities ---- */
static inline float lb_clampf(float x, float lo, float hi) { if(x!=x)return lo; return x < lo ? lo : (x > hi ? hi : x); }
static inline double lb_clampd(double x, double lo, double hi) { if(x!=x)return lo; return x < lo ? lo : (x > hi ? hi : x); }
/* sin(2*pi*p) for p in [0,1): parabola + one refinement term, max error ~1e-3. For LFOs only
 * (Drift ran four libm sin() per sample to wobble delay taps that are then read through
 * LINEAR interpolation - the approximation error is far below that read's own). */
static inline double lb_sin01(double p) {
    double u=2.0*p; if(u>1.0)u-=2.0;             /* angle pi*u == 2*pi*p (mod 2*pi) */
    double y=4.0*u*(1.0-fabs(u));
    return y+0.225*(y*fabs(y)-y);
}
static inline double lb_tanh(double x) {
    if (x > 3.0) return 1.0; if (x < -3.0) return -1.0;
    double x2 = x * x; return x * (27.0 + x2) / (27.0 + 9.0 * x2);
}
static inline double lb_rand(uint32_t *rng) {
    *rng = 214013u * (*rng) + 2531011u;
    return ((double)((*rng >> 16) & 0x7FFF) / 32768.0) * 2.0 - 1.0;
}

/* int16 quantizer for the loop buffers: round-to-nearest + TPDF dither.
 * The overdub mix path re-quantizes the WHOLE accumulated loop on every lap, so a
 * plain (int16_t) cast — which truncates toward zero — leaves a dead zone around 0
 * (both +0.9 and -0.9 LSB land on 0) and signal-correlated distortion that compounds
 * layer after layer. Rounding removes the dead zone and the bias; TPDF dither
 * decorrelates what is left, so the residue is noise instead of distortion.
 * Exact silence is passed through undithered: a looper re-quantizes the same samples
 * many times, so dithering true zeros would slowly grow a noise floor in the quiet
 * parts of a loop. (Deliberately NOT noise-shaped — see the note in
 * research/dafx-loopex-review.md: shaping assumes ONE final quantization, and this
 * buffer is re-quantized every lap, so shaped HF error would accumulate.) */
static inline int16_t lb_quant16(double x, uint32_t *rng) {
    if (x == 0.0) return 0;
    double s = x * 32767.0;
    double d = (lb_rand(rng) + lb_rand(rng)) * 0.5;   /* TPDF, +/-1 LSB */
    double q = floor(s + d + 0.5);
    if (q > 32767.0) q = 32767.0; else if (q < -32767.0) q = -32767.0;
    return (int16_t)q;
}

/* 4-point Catmull-Rom Hermite interpolation for fractional reads.
 * Linear interpolation is a fractional-delay-dependent low-pass: it dulls pitch-shifted
 * playback and adds broadband interpolation noise on every voice and head. Hermite costs
 * two extra taps and a handful of multiplies and is far flatter.
 * IMPORTANT: at f == 0 this returns x0 exactly, same as linear — so playback at unity rate
 * (Speed 0, no tape transport, head mult 1) keeps integer phase and is BIT-IDENTICAL to
 * the old code. Only genuinely fractional reads change. */
/* One-pole DC blocker for feedback paths. R = 1 - 2*pi*fc/SR; 0.99715 is ~20 Hz at 44.1k.
 * A recirculating loop integrates any offset it is fed - from an input with a DC component,
 * or from an asymmetric stage inside the loop - and the offset then biases the saturator it
 * passes through, eating headroom asymmetrically and dulling the tail long before it is
 * audible as "DC". Nothing in this module high-passed any feedback path before this. */
/* Sampler grit, 0..1, published by the selected master Character (MEQ_DEF column 10).
 * Written once per masterEQ change, read by the loop reader - same thread, no sync needed. */
static float g_interpGrit = 0.0f;
#define LB_DCR 0.99715
static inline double lb_dcblock(double x, float *x1, float *y1) {
    double y = x - (double)*x1 + LB_DCR * (double)*y1;
    *x1 = (float)x; *y1 = (float)y;
    return y;
}
static inline double lb_hermite(double xm1, double x0, double x1, double x2, double f) {
    double c=(x1-xm1)*0.5, vv=x0-x1, w=c+vv, a=w+vv+(x2-x0)*0.5, b=w+a;
    return ((((a*f)-b)*f+c)*f+x0);
}
/* Rate-aware anti-imaging, applied per playhead. Reading the buffer slower than unity
 * reconstructs the signal imperfectly: the residual images of the source spectrum land at
 * (SR - f)*rate, so they always sit inside [Nyquist*rate, SR*rate], while the wanted signal
 * can only ever occupy [0, Nyquist*rate]. The two never overlap, so a low-pass at rate*Nyquist
 * removes the images without touching a single Hz of real signal - this is not a darkening,
 * it is the reconstruction filter a 4-point kernel cannot provide on its own. Measured against
 * the kernel: at rate 0.70 with 14 kHz content the worst image goes from -16 dB to -42 dB.
 * Unity and above are bypassed, which also keeps unity playback bit-exact (lb_hermite returns
 * x0 at f=0). Faster than unity is ALIASING, not imaging - a different problem needing the
 * buffer pre-filtered, deliberately not addressed here. */
/* Hermite read of a stereo int16 loop buffer of length L, normalized to +/-1.
 * q must already be wrapped into [0, L). */
static inline void lb_loop_read(const int16_t *bl, const int16_t *br, int L, double q,
                                double *l, double *r) {
    int i0=(int)q; if(i0<0)i0=0; if(i0>=L)i0=L-1;
    double f=q-floor(q);
    /* Unity-rate fast path. A head at default speed advances by exactly 1.0 (every factor
     * of its rate is IEEE-exact), starts on an integer and wraps by integers, so f is
     * exactly 0 on every sample. There lb_hermite returns x0 bit-for-bit, and so do both
     * grit branches - so the answer is a plain load. Two 4-tap interpolations per head
     * per sample, skipped, with output identical to the last bit. */
    if(f==0.0){ *l=(double)bl[i0]/32768.0; *r=(double)br[i0]/32768.0; return; }
    int im1=i0-1; if(im1<0)im1+=L;
    int i1=i0+1; if(i1>=L)i1-=L;
    int i2=i1+1; if(i2>=L)i2-=L;
    double hl=lb_hermite((double)bl[im1],(double)bl[i0],(double)bl[i1],(double)bl[i2],f);
    double hr=lb_hermite((double)br[im1],(double)br[i0],(double)br[i1],(double)br[i2],f);
    if(g_interpGrit>0.001f){
        /* Hermite -> linear -> DROP-SAMPLE. The SP-12/SP-1200 read the wavetable with a
         * fractional increment and simply truncate it - no interpolation at all (measured,
         * Yeh/Nolting/Smith CCRMA 2007). Pitching down repeats samples outright, which is
         * cruder than linear and is exactly why those machines bite when slowed. */
        double g=(double)g_interpGrit;
        double ll=(double)bl[i0]+((double)bl[i1]-(double)bl[i0])*f;
        double lr=(double)br[i0]+((double)br[i1]-(double)br[i0])*f;
        if(g<=0.5){ double k=g*2.0; hl+=(ll-hl)*k; hr+=(lr-hr)*k; }
        else{ double k=(g-0.5)*2.0;
              hl=ll+((double)bl[i0]-ll)*k; hr=lr+((double)br[i0]-lr)*k; } }
    *l=hl/32768.0; *r=hr/32768.0;
}

/* ---- Biquad ---- */
typedef struct { double b0, b1, b2, a1, a2, z1L, z2L, z1R, z2R; } Biquad;
/* Reset = make the filter INERT, i.e. a unity pass-through. Zeroing the whole struct also
 * zeroes b0, and this is transposed direct form II, so an all-zero biquad does not bypass -
 * it outputs SILENCE. That was a live landmine: master_character ticks its three bands
 * unconditionally, so the first Character voicing with a genuinely flat band (the 962 desk,
 * midDb = 0) reset eqMidPk and muted the entire master bus. Every existing voicing happened
 * to have a non-zero mid, and Off returns early, which is why it had never fired. */
static void bq_reset(Biquad *f) { memset(f, 0, sizeof(Biquad)); f->b0 = 1.0; }
static void bq_set_lp(Biquad *f, double freq, double Q) {
    double w0=TWOPI*freq/SR,cosW=cos(w0),alpha=sin(w0)/(2.0*Q),a0=1.0+alpha;
    f->b0=(1.0-cosW)/2.0/a0;f->b1=(1.0-cosW)/a0;f->b2=f->b0;f->a1=(-2.0*cosW)/a0;f->a2=(1.0-alpha)/a0;
}
static void bq_set_hp(Biquad *f, double freq, double Q) {
    double w0=TWOPI*freq/SR,cosW=cos(w0),alpha=sin(w0)/(2.0*Q),a0=1.0+alpha;
    f->b0=(1.0+cosW)/2.0/a0;f->b1=-(1.0+cosW)/a0;f->b2=f->b0;f->a1=(-2.0*cosW)/a0;f->a2=(1.0-alpha)/a0;
}
static void bq_set_lowshelf(Biquad *f, double freq, double db, double S) {
    double A=pow(10.0,db/40.0),w0=TWOPI*freq/SR,cosW=cos(w0),sinW=sin(w0);
    double al=sinW/2.0*sqrt((A+1.0/A)*(1.0/S-1.0)+2.0),sqA=2.0*sqrt(A)*al;
    double a0=(A+1.0)+(A-1.0)*cosW+sqA;
    f->b0=(A*((A+1.0)-(A-1.0)*cosW+sqA))/a0;f->b1=(2.0*A*((A-1.0)-(A+1.0)*cosW))/a0;
    f->b2=(A*((A+1.0)-(A-1.0)*cosW-sqA))/a0;f->a1=(-2.0*((A-1.0)+(A+1.0)*cosW))/a0;
    f->a2=((A+1.0)+(A-1.0)*cosW-sqA)/a0;
}
static void bq_set_highshelf(Biquad *f, double freq, double db, double S) {
    double A=pow(10.0,db/40.0),w0=TWOPI*freq/SR,cosW=cos(w0),sinW=sin(w0);
    double al=sinW/2.0*sqrt((A+1.0/A)*(1.0/S-1.0)+2.0),sqA=2.0*sqrt(A)*al;
    double a0=(A+1.0)-(A-1.0)*cosW+sqA;
    f->b0=(A*((A+1.0)+(A-1.0)*cosW+sqA))/a0;f->b1=(-2.0*A*((A-1.0)+(A+1.0)*cosW))/a0;
    f->b2=(A*((A+1.0)+(A-1.0)*cosW-sqA))/a0;f->a1=(2.0*((A-1.0)-(A+1.0)*cosW))/a0;
    f->a2=((A+1.0)-(A-1.0)*cosW-sqA)/a0;
}
static void bq_set_peak(Biquad *f, double freq, double db, double Q) {
    double A=pow(10.0,db/40.0),w0=TWOPI*freq/SR,cosW=cos(w0),alpha=sin(w0)/(2.0*Q);
    double a0=1.0+alpha/A;
    f->b0=(1.0+alpha*A)/a0;f->b1=(-2.0*cosW)/a0;f->b2=(1.0-alpha*A)/a0;f->a1=f->b1;f->a2=(1.0-alpha/A)/a0;
}
static inline double bq_tick(Biquad *f, double x, double *z1, double *z2) {
    double out=f->b0*x+*z1;*z1=f->b1*x-f->a1*out+*z2;*z2=f->b2*x-f->a2*out;return out;
}
#define bq_L(f,x) bq_tick(f,x,&(f)->z1L,&(f)->z2L)
#define bq_R(f,x) bq_tick(f,x,&(f)->z1R,&(f)->z2R)
/* copy filter coefficients only (leaves the destination's own z-state intact) */
static inline void bq_copy_coeffs(Biquad *d, const Biquad *s){ d->b0=s->b0; d->b1=s->b1; d->b2=s->b2; d->a1=s->a1; d->a2=s->a2; }

/* ---- Tape saturation (IronOxide-inspired) ---- */
static inline double tape_sat(double x) {
    double ax=fabs(x);if(ax<0.0001)return x;double mojo=pow(ax,0.25);return sin(x*mojo*1.5707963)/mojo;
}

/* ---- Preamp models (13 types; 0 = Tapeless bypass) ----
 * `tapeNoise` scales the whole noise floor (Tape menu); base floor lowered for a
 * cleaner front end, and Clean's contribution cut hard. */
/* Per-model playhead-loss one-pole, derived in the comment on apply_preamp_sample below.
 * Indexed by preamp model. 1.0 = no loss (Tapeless / Clean / Warp). Shared with
 * input_generations, which applies the SAME filter once per dubbing pass. */
/* Speed-scaled LF head bump. Endino's measured A80/A827 curves show the ripple shifts one
 * OCTAVE per speed doubling, so the reel speeds differ in the bass as well as the top. That
 * matters because 18 kHz vs 12 kHz sits above most programme material - on speech the three
 * reels were nearly indistinguishable. Reels only: nobody has published a cassette bump and
 * guessing one would be inventing character. */
static const double TAPE_BUMP_HZ[13]={0,0,0,0,0,0, 60.0,30.0,15.0, 0,0,0,0};
static const double TAPE_BUMP_DB[13]={0,0,0,0,0,0,  2.4, 2.0, 1.6, 0,0,0,0};
static const double TAPE_LOSS_K[13] = {
    1.0,   /* 0 Tapeless */  1.0,   /* 1 Clean  */  0.296, /* 2 Cass1  */  0.225, /* 3 Cass2 */
    0.923, /* 4 VHS1 HiFi*/  0.575, /* 5 VHS2 lin*/  0.923, /* 6 Reel15 */  0.823, /* 7 Reel7 */
    0.580, /* 8 Reel3    */  0.247, /* 9 4trk   */  0.459, /*10 Porta  */  0.211, /*11 Dub   */
    1.0    /*12 Warp     */
};
/* Per-model HF loss, derived rather than dialled. Chowdhury's playhead loss filter
 * (DAFx-19 eq. 13) is the product of three terms, all scaled by TAPE SPEED:
 *     spacing  e^(-kd)   thickness (1-e^(-k*delta))/(k*delta)   gap  sinc(k*g/2),  k = 2*pi*f/v
 * The one-pole coefficients below are each the -3 dB point of that product at that
 * model's real transport speed - 15 / 7.5 / 3.75 ips for the reels, 1.875 for cassette,
 * 3.75 for the Portastudio's double speed, ~0.92 for VHS linear audio - with head geometry
 * distinguishing a good deck from a cheap one within a format.
 * This FIXED AN INVERTED ORDERING: Reel7 sat at 2019 Hz against Reel3 at 4865, so the
 * middle tape speed was darker than the slowest, and Reel7 was the darkest model in the
 * list - darker than a cassette. Reel15 had no rolloff at all. Now Reel15 > Reel7 > Reel3
 * > Porta > Cass1 > 4trk > Cass2 > Dub > VHS1 > VHS2, which is what transport speed says.
 * CALIBRATION NOTE: raw eq. 13 is far darker than any real machine because it omits the
 * record/playback pre-emphasis that compensates it - Chowdhury says the same, and pairs
 * his model with a separate circuit model. The effective recorded layer is set to the
 * short-wavelength value (self-demagnetisation), which is physically defensible and lands
 * the range musically. The SPEED SCALING is the physics; the absolute reference is ours. */
static inline void apply_preamp_sample(double *l, double *r, int model, double *casLpL, double *casLpR,
                                       double *cmpL, double *cmpR, uint32_t *rng, double nAmt) {
    if(model<=0) return;                       /* Tapeless: true bypass, no colour, no noise */
    double noise=lb_rand(rng)*0.005*nAmt;
    switch(model){
    case 1:*l+=noise*0.05;*r+=noise*0.05;break;   /* Clean */
    case 2:{*l=lb_tanh(*l*1.8)+noise;*r=lb_tanh(*r*1.8)+noise;double k=TAPE_LOSS_K[2];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 3:{*l=atan(*l*1.6)*0.6366+noise;*r=atan(*r*1.6)*0.6366+noise;double k=TAPE_LOSS_K[3];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    /* VHS1 = Hi-Fi (AFM). Recorded by the ROTATING head at 5.8 m/s - 174x the linear tape
     * speed - so it is genuinely 20 Hz-20 kHz and must NOT be rolled off. Its character is
     * the noise reduction: IEC 60774-2 s5.1 specifies peak detection, 2:1 logarithmic
     * compression, 3-10 ms attack, 70 ms recovery. That compander pumping is the sound. */
    case 4:{ /* record-side compression then playback expansion. A compander is UNITY in
             * steady state - its artefacts come from the two envelopes not tracking each
             * other. Applying only the compressor (as this first did) buried the signal by
             * 28 dB at full scale. Ref level 0.1 = -20 dBFS. */
        const double REF=0.1;
        double d=fmax(fabs(*l),fabs(*r));
        *cmpL += (d-*cmpL)*((d>*cmpL)?0.0032:0.00032);        /* 7 ms / 71 ms, per IEC */
        double ec=fmax(*cmpL,1e-6), gc=pow(ec/REF,-0.5);      /* 2:1 compress */
        if(gc>8.0)gc=8.0;
        double cl=*l*gc, cr=*r*gc;
        double dc=fmax(fabs(cl),fabs(cr));
        *cmpR += (dc-*cmpR)*((dc>*cmpR)?0.0026:0.00043);      /* deliberately mismatched */
        double ee=fmax(*cmpR,1e-6), ge=pow(ee/REF,1.0);       /* 1:2 expand back */
        if(ge>4.0)ge=4.0; else if(ge<0.25)ge=0.25;
        *l=cl*ge+noise*0.06; *r=cr*ge+noise*0.06;
        double k=TAPE_LOSS_K[4];
        *casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    /* VHS2 = the LINEAR (longitudinal) track: stationary head at 33.35 mm/s, documented
     * 70 Hz-10 kHz (JVC service manual), 0.2%% wow, ~45 dB dynamic range. Same 120/3180 us
     * EQ as a Type I cassette, so the EQ is not what makes it dark - speed and the
     * 0.35 mm stereo track are. Cassette at 47.6 mm/s is decisively brighter. */
    case 5:{*l=tape_sat(*l*1.1)+noise*0.9;*r=tape_sat(*r*1.1)+noise*0.9;double k=TAPE_LOSS_K[5];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 6:{*l=tape_sat(*l)+noise*0.15;*r=tape_sat(*r)+noise*0.15;double k=TAPE_LOSS_K[6];
        *casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 7:{*l=tape_sat(*l*1.15)+noise*0.3;*r=tape_sat(*r*1.15)+noise*0.3;double k=TAPE_LOSS_K[7];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 8:{*l=sin(lb_clampd(*l*1.5,-1.5,1.5))+noise*0.5;*r=sin(lb_clampd(*r*1.5,-1.5,1.5))+noise*0.5;double k=TAPE_LOSS_K[8];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 9:{*l=lb_tanh(*l*1.6)+noise*0.6;*r=lb_tanh(*r*1.6)+noise*0.6;double k=TAPE_LOSS_K[9];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 10:{*l=sin(lb_clampd(*l*1.8,-1.5,1.5))+noise*0.8;*r=sin(lb_clampd(*r*1.8,-1.5,1.5))+noise*0.8;double k=TAPE_LOSS_K[10];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 11:{*l=lb_tanh(*l*2.2)*0.85+noise*0.4;*r=lb_tanh(*r*2.2)*0.85+noise*0.4;double k=TAPE_LOSS_K[11];*casLpL+=k*(*l-*casLpL);*l=*casLpL;*casLpR+=k*(*r-*casLpR);*r=*casLpR;break;}
    case 12:{double al=fabs(*l),ar=fabs(*r);double spL=(al>0.001)?sin(*l*al)/al:*l;double spR=(ar>0.001)?sin(*r*ar)/ar:*r;
        *l=lb_tanh(spL*0.8+sin(*l)*0.5)+noise;*r=lb_tanh(spR*0.8+sin(*r)*0.5)+noise;break;}
    default:break;}
}

/* ---- Global effects ---- */
static inline double global_saturate(double x, double amt) {
    if(amt<0.005)return x;double x0=x,gain=1.0+amt*4.0;x*=gain;
    double br=fabs(x);if(br>1.5707963)br=1.5707963;br=sin(br);x=(x>0.0)?br:-br;
    double bump=sin(x*0.3)*amt*0.08;x=(x+bump)/(gain*0.45+0.55);
    double w=(amt<0.05)?amt/0.05:1.0; return x0+(x-x0)*w;   /* blend in: no curve step when the knob leaves 0 */
}
/* clock 0.5 = 1.0x (normal), 0 = 0.25x, 1 = 4.0x — so loops default to normal speed */
static inline double apply_stability(double x, double amt, uint32_t *rng) {
    if(amt<0.005)return x;double x0=x;x=lb_tanh(x*(1.0+amt*0.3));x+=lb_rand(rng)*amt*0.015;
    double w=(amt<0.05)?amt/0.05:1.0; return x0+(x-x0)*w;
}

/* One read head over a loop: 0=off 1=fwd 2=bwd 3=ping-pong. Head 0 shares the
 * voice's playPhase (so scatter/Seed/scrub/jump keep driving it). */
typedef struct { int mode; float spd, spdCache; double mult, phase, env; int dir; double xfPhase; int xf; int jumpCd; } Playhead;   /* xf: crossfade samples left; jumpCd: samples to next random jump (Jump mode) */
typedef enum { OD_REPLACE=0, OD_MULTIPLY=1, OD_DISINTEGRATION=2 } OverdubMode;
typedef enum { VS_EMPTY=0, VS_RECORDING, VS_PLAYING, VS_PAUSED, VS_OVERDUBBING } VoiceState;
#define UNDO_N 32   /* records; a gesture on all 16 pads is one group of 16, so two of those fit. Only address space until a loop records into a slot's buffer. */
#define XF_N 256        /* jump declick crossfade, samples (5.8 ms); was 64 (1.45 ms), which ticked on bass */
#define WEAR_CELL 256                          /* Tape Wear map: one cell per ~5.8 ms of tape, whatever the loop length */
#define WEAR_MAX  (44100*LOOP_SECONDS/WEAR_CELL+2)   /* integer constant (LOOP_SAMPLES goes through a double) */
enum { UR_NONE=0, UR_OVERDUB, UR_AUDIO, UR_SETTINGS, UR_PENDING };
typedef struct {   /* every user-settable value of a loop, for settings undo */
    float loopStart,loopEnd,reverse,pitch,filter,pan,volume,saturation,wowFlutter,send,sendB,scatter,glitch,tiltEQ,decay,
          eqBass,eqPresFreq,eqPresAmt,eqTreble,djReso,ampAtk,ampRel,comp,clock,spd[4],hVol[4],hPan[4];
    int mode[4], muted; float wear;
} VoiceSettings;
typedef struct {
    int type, track, group;
    int16_t *bufL,*bufR; uint16_t *gen, genCur, cur;   /* owned buffers: swapped audio, or the overdub diff */
    int len, count, playHead, hasSet, dyn;   /* dyn: made by the Dynamic sampler - only its latest capture stays undoable */ double playPhase; VoiceState state;   /* hasSet: an AUDIO record that also carries the settings (Clear) */
    VoiceSettings set;
    float wmap[2][WEAR_MAX]; int wmapOn;   /* the Tape Wear map at the time (only copied when the loop had damage) */
} UndoRec;

/* ---- Voice (stereo buffers) ---- */
typedef struct {
    int16_t *bufferL, *bufferR;
    int loopLen, playHead, recHead;
    VoiceState state;
    float loopStart, loopEnd, reverse;
    float saturation, wowFlutter, send, glitch, tiltEQ;   /* 'send' = Send A */
    float sendB, scatter; int scatterCnt;                 /* Send B + per-voice Scatter */
    float eqBass, eqPresFreq, eqPresAmt, eqTreble;
    float pitch, filter, pan, volume, decay;
    Biquad djLpA, djHpA;
    float lfStL[6], lfStR[6], lfG; int lfModeCache;   /* per-loop analog LP (mf_run voicing) */
    Biquad eqLow, eqMid, eqHigh, tiltLo, tiltHi;
    double flutBufL[FLUTTER_BUF], flutBufR[FLUTTER_BUF];
    int flutWr; double flutSweep, flutNextMax;
    int glN, glOrder[16], glRev[16], glLastSlice, glRegenPend; double glPrevAbs; float glKnobCache;  /* Seed slice-reorder */
    double playPhase, stabLpStateL, stabLpStateR;
    uint32_t rng;
    uint32_t ditRng;                      /* dither RNG for the int16 buffer writes — kept separate from
                                           * rng so Seed/Scatter/Jump sequences stay bit-identical */
    int djMode;   /* -1 = LP active, +1 = HP active, 0 = bypass (transparent at centre) */
    double playEnv; /* click-free start/stop envelope (ramps 0<->1 on play/pause) */
    double scatXfadePhase; int scatXfade; /* scatter jump crossfade (declick): old read head + countdown */
    int muted;                            /* quick mute: gate output, playhead keeps running */
    int armed;                            /* threshold-armed record: waiting for input to cross */
    Playhead ph[4];                       /* up to 4 simultaneous read heads */
    float hVol[4], hPan[4];               /* per-head Vol/Pan (heads 1-3; head 0 uses the loop's volume/pan) */
    int scrubTimer; double scrubRate, scrubTgt; float scrubMix;   /* jog scrub: audible tape rock.
                                           * scrubTgt = the rate the latest detent asked for, scrubRate
                                           * glides toward it, scrubMix blends scrub vs transport so the
                                           * gesture eases in and out instead of cutting. */
    float filterSm; double volSm, panSm;  /* 10ms smoothing on the steppy knobs */
    int savedLoopLen;                     /* clear-undo: last loop length before a clear */
    int dubSamples;                       /* cumulative overdub time, for the DUB readout */
    int retrigPend;                       /* un-pause: rewind head 0 AND heads 1-3 to Start, consumed in render */
    Biquad aiLp[4]; float aiCache[4];     /* per-head rate-aware anti-imaging low-pass */
    int disintGen;                        /* Disintegration passes applied: each one is darker than the last */
    float djReso;                         /* DJ filter resonance (Q) */
    float djWet, djWetTgt;                /* DJ filter dry->filtered blend + its target; the swap waits for djWet~0 */
    float comp, clock;                    /* per-track compressor amount; clock = independent PITCH shift in octaves (-2..2), not the playback rate */
    void *ps; float psInL[128], psInR[128], psOutL[128], psOutR[128];   /* Signalsmith Stretch (pitch_shift.cc), PS_D+1 blocks late */
    /* Shifter queue (see ps_worker). Slots indexed by block number; the callback submits and
     * collects, the worker runs ps_process. Only qSub/qDone cross threads. */
    float qInL[PS_NQ][128], qInR[PS_NQ][128], qOutL[PS_NQ][128], qOutR[PS_NQ][128];
    atomic_long qSub, qDone;          /* blocks submitted / finished, exclusive upper bounds */
    long psEngBlock;                  /* block the current engagement started on */
    _Atomic float psSemiReq; float psSemiApplied;   /* semitones: stored by the callback, applied by the worker (atomic: it crosses threads) */
    int psLate, psLateRun, psLateMax; long psLateCount; double psReady;   /* result missing -> ride to dry over ~3 ms; count for the profile */
    int dynDie;                       /* dynamic sampler Sustain: samples until this capture is paused (0 = none / infinite) */
    int dynSpent;                     /* a capture whose Sustain ran out: its pad is free again, no question asked */
    int syncPend;                     /* SYNC: 1 = record on the next beat, 2 = play from Start on the next bar */
    int recTarget;                    /* SYNC: keep recording until this length (the tap-close rounded up to a bar) */
    double recBpm, tempoSm;           /* tempo the loop was recorded at; the glided varispeed ratio that follows Move's tempo */
    double winS, winL; int winLEN;    /* glided loop window (start, length in samples); snaps when the recording changes */
    /* Tape Wear (0.9.5): the knob is a RATE of wear; the map is the damage, fixed to the tape. */
    float wear, wearCache; double wearRate; int wearAny;
    float wmap[2][WEAR_MAX];          /* oxide lost per cell, per track (L = the tape-edge track), 0..1 */
    int wLast[4]; double wLpL[4], wLpR[4], wGL[4], wGR[4], wTL[4], wTR[4];   /* per head: last cell, spacing-loss filter, flicker gain + target */
    double pitchPow; float pitchPowCache;          /* pow(2,pitch): recomputed only when Pitch moves */
    double panL_c, panR_c; float panTrigCache;     /* pan law cos/sin: only when smoothed pan moves */
    double disintFade; float disintCache;          /* pow(0.55,gen): only when a generation lands */
    int psActive, psWarm, psLat, psNudge; double psMix; float psCache;            /* engage state: warm-up count, latency, dry/wet ramp */
    double cEnvL, cEnvR;
    float ampAtk, ampRel;                 /* amp envelope attack/release times (0..1) */
    float ampAtkK, ampRelK, ampAtkCache, ampRelCache;  /* cached one-pole coeffs */
} Voice;
_Static_assert(WEAR_MAX*WEAR_CELL >= 44100*LOOP_SECONDS, "Tape Wear map must cover the longest loop");
static void wear_zero(Voice *v){   /* a fresh, undamaged tape */
    memset(v->wmap,0,sizeof v->wmap); v->wearAny=0;
    for(int k=0;k<4;k++){ v->wLast[k]=-1; v->wLpL[k]=v->wLpR[k]=0.0; v->wGL[k]=v->wGR[k]=v->wTL[k]=v->wTR[k]=1.0; }
}
static void wear_save(UndoRec *r, const Voice *v){ r->wmapOn=v->wearAny; if(v->wearAny) memcpy(r->wmap,v->wmap,sizeof r->wmap); }
static void wear_restore(const UndoRec *r, Voice *v){ if(r->wmapOn){ memcpy(v->wmap,r->wmap,sizeof v->wmap); v->wearAny=1; } else wear_zero(v); }

/* (Tape Delay, Plate Reverb and Chorus removed from the core — the two send buses
 * now run through the Palette engine; the Plate lives there as PFX "Plate".) */

/* ---- Polyphonic MIDI-keyboard voice: plays a loop's buffer pitched ---- */
#define POLY_VOICES 8
typedef struct {
    int active, releasing, note, loopIdx;
    double phase, rate, env; float vel;
    Biquad djA, eqLow, eqMid, eqHigh, tiltLo, tiltHi;  /* own state, coeffs copied from the loop */
    int djMode;
} PolyVoice;

/* ---- Punch-in FX (master insert): 16 pad effects reading a 2s capture ring ---- */
#define PUNCH_BUF 88200
#define NUM_PUNCH 16
enum { PM_REPEAT=0, PM_PITCH, PM_REVERSE, PM_HAZE, PM_SHIMMER, PM_STRETCH,
       PM_MOSAIC, PM_SMEAR, PM_STRUM, PM_GLIDE, PM_CHOP, PM_PALETTE, PM_NONE };
#define SHBUF 8192
#define NUM_PSLOTS 5   /* punch effects in series */
typedef struct { int mech; double param; } PunchDef;   /* param = division (REPEAT) or ratio/default */
static const PunchDef PUNCH_DEFS[NUM_PUNCH] = {   /* right 4x4, top->bottom, grouped by family */
    {PM_REPEAT,3},{PM_REPEAT,4},{PM_REPEAT,8},{PM_CHOP,0},            /* Loops:  Loop12 Loop16 LoopSh Chop */
    {PM_HAZE,0},{PM_MOSAIC,0},{PM_SMEAR,0},{PM_STRUM,0},              /* Grains: Haze Mosaic Smear Strum */
    {PM_PITCH,0.5},{PM_PITCH,2.0},{PM_GLIDE,0},{PM_SHIMMER,0},        /* Pitch:  Oct- Oct+ Glide Shimmer */
    {PM_STRETCH,0.5},{PM_STRETCH,1.0},{PM_REVERSE,1.0},{PM_PALETTE,0} /* Time:   Stretch Freeze Reverse Palette */
};
/* Chop patterns (from Signal): Patrn knob picks one; steps advance one per slice. */

#define NUM_CHOP_PAT 32
static const uint8_t CHOP_PAT[NUM_CHOP_PAT][16] = {
    {1,0,1,0,0,1,0,0,0,0,1,0,1,0,0,0},  /* V0P15 */
    {1,1,0,1,0,0,1,0,0,0,0,1,0,0,0,0},  /* V0P16 */
    {1,1,1,0,1,0,1,0,0,1,0,0,0,0,0,0},  /* V0P01 */
    {1,1,0,1,0,1,0,0,0,0,0,1,0,0,1,0},  /* V1P20 */
    {1,0,0,1,0,1,0,0,1,0,0,1,0,1,0,0},  /* V2P14 */
    {1,0,0,1,0,1,0,0,1,0,0,0,0,0,0,0},  /* V2P05 */
    {1,1,1,1,0,0,0,0,1,1,1,0,0,0,0,0},  /* V0P12 */
    {1,1,0,1,0,1,0,0,0,1,0,1,0,0,1,0},  /* V3P15 */
    {1,1,0,0,1,1,0,0,1,1,0,0,1,1,0,0},  /* V0P11 */
    {1,0,0,1,0,0,0,0,1,1,1,1,1,1,0,0},  /* V0P20 */
    {1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0},  /* V1P04 */
    {1,0,1,0,1,0,1,0,0,0,0,0,0,0,0,0},  /* V1P10 */
    {1,0,1,1,0,0,0,1,0,1,1,1,0,0,1,0},  /* V1P22 */
    {1,0,0,1,1,0,1,0,0,1,0,1,1,0,0,1},  /* V2P20 */
    {1,1,0,1,0,1,0,0,1,1,0,1,0,1,0,0},  /* V2P24 */
    {1,0,0,1,1,0,1,0,0,1,0,1,1,0,1,0},  /* V3P13 */
    {1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1},  /* V3P20 */
    {1,0,0,1,1,0,1,0,0,1,0,0,1,1,0,1},  /* V3P23 */
    {1,0,1,1,1,0,1,0,1,0,1,1,1,0,0,0},  /* V0P04 */
    {1,0,1,1,1,0,1,1,0,0,0,0,1,0,1,1},  /* V1P21 */
    {0,1,1,0,1,0,1,0,1,1,1,0,1,0,1,0},  /* V1P23 */
    {1,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1},  /* V1P24 */
    {1,1,1,0,1,0,1,0,1,0,1,1,1,0,0,0},  /* V2P03 */
    {1,1,0,1,1,0,0,1,1,1,0,0,1,0,0,1},  /* V3P22 */
    {1,0,1,1,0,1,1,1,1,1,1,0,0,0,0,1},  /* V0P21 */
    {1,0,0,1,1,1,1,0,0,0,1,1,0,1,1,1},  /* V0P22 */
    {1,1,0,1,1,1,0,0,1,0,1,1,1,1,0,0},  /* V0P24 */
    {1,1,0,1,1,0,1,0,0,0,0,0,0,0,0,0},  /* V2P12 */
    {1,0,1,1,0,1,0,1,1,0,1,1,0,1,0,1},  /* V3P21 */
    {1,0,1,0,0,1,1,0,1,1,1,0,0,1,1,1},  /* V3P24 */
    {1,1,1,0,1,1,1,0,1,1,1,0,1,1,1,0},  /* V2P21 */
    {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},  /* V2P10 */
};

/* ---- FX sequencer (Delete button): ONE shared 16-step pattern of punch pads ----
 * Modelled on Polyend MESS: a step holds up to 5 pads with their four knobs and
 * pressure locked at write time, a per-step play chance (Always / 10..90% /
 * Like Last / Play X Skip Y), extension steps that hold the previous step, a
 * length, a speed division, gate, swing and direction. Runs per block from the
 * Move tempo; pads it triggers go through the same punch_on/off as a finger. */
#define FXSEQ_STEPS 16
#define FXSEQ_MAXPADS 5
static const double FXSEQ_DIV[7]={0.125,0.25,1.0/3.0,0.5,1.0,2.0,4.0};   /* beats per step: 1/32 1/16 1/8T 1/8 1/4 1/2 1 */
static const char *fxspeed_opts[7]={"1/32","1/16","1/8T","1/8","1/4","1/2","1"};
static const char *fxdir_opts[4]={"Fwd","Bwd","Ping","Rand"};
typedef struct { uint8_t n, ext, chance; uint8_t pad[FXSEQ_MAXPADS]; float lock[FXSEQ_MAXPADS][4]; float press[FXSEQ_MAXPADS]; int cycles; } FxStep;
typedef struct {
    int run, speed, len, dir; float gate, swing;
    FxStep st[FXSEQ_STEPS];
    int pos, pingDir, counter, gateTimer, stepLen, lastTrig, odd, restart; uint32_t rng; long syncIdx;
    uint8_t seqHeld[NUM_PUNCH], userHeld[NUM_PUNCH];
} FxSeq;

/* One active punch slot: its own capture ring + running state (up to 5 in series). */
/* Shared grain pool per punch slot, used by Haze / Smear / Mosaic / Strum.
 * PM_STRETCH does NOT use it: it drives slots 0-3 with its own respawn and
 * weighted-average logic (the wander-wash), and must stay exactly 4 deep. */
#define PUNCH_GRAINS 16
#define PUNCH_ONS 8
typedef struct {
    int idx;                                   /* effect 0..15, or -1 = empty */
    double env; int releasing;                 /* click-free fade-in / fade-out on press/release */
    float ringL[PUNCH_BUF], ringR[PUNCH_BUF]; int w;
    double readPhase, sliceStart, sliceLen;
    double dPow, wPow, mkGain;                  /* loudness match: dry vs wet power, makeup in use */
    int restartPend; float pSm[4];              /* retrigger queued behind a quick fade; smoothed knob values */
    double lfoPh; float lfoTgt, lfoCur; uint32_t lfoRng; int lfoInit;   /* per-effect LFO (knobs 1-4) */
    double elCur, sliceStartT, pressSm;         /* slice length in use (changes only at a wrap), pending start, smoothed pad pressure */
    Biquad toneFilt;
    /* granular pool (Haze / Mosaic / Smear / Strum / Stretch share it) */
    double gPos[PUNCH_GRAINS],gAge[PUNCH_GRAINS],gDur[PUNCH_GRAINS],gRate[PUNCH_GRAINS];
    double gGl[PUNCH_GRAINS],gGr[PUNCH_GRAINS]; int gAct[PUNCH_GRAINS];
    unsigned char gShp[PUNCH_GRAINS];          /* 0 Hann · 1 pluck: 4 ms rise, half-cosine fall (a Strum stroke on an attack) */
    double gSched, stGrid; uint32_t gRng; int gIdx, gPrime;   /* gPrime: first grain fires now + a mid-window one */
    /* glide: per-repeat rate ramp; chop: onset slice + pattern */
    double glRate; int glCycle; int chopStep, chopIdx;
    /* SYNC: gridWait = samples of live audio left before a slice mech arms on the grid line (the ring keeps
     * recording meanwhile); liveMix = crossfade from that live audio into the effect; runT/fullT = output time
     * since arming and the full grid slice, so pressure only changes the subdivision on a full slice line;
     * pStep = pressure step (with hysteresis); gCell/gUnit = the grid cell a Mosaic / Strum grain last fired in. */
    int gridWait, pStep; double liveMix, inL, inR, runT, fullT; long gCell; double gUnit;
    /* Palette punch (block-processed, 1-block latency like the send buses) */
    float pinL[128],pinR[128],poutL[128],poutR[128];
    /* shimmer 2-head pitch-shift + LP feedback */
    float shL[SHBUF], shR[SHBUF]; int shW, shFill; double shR1, shFbL, shFbR;
    float shDcXL, shDcYL, shDcXR, shDcYR;   /* DC blocker in the Shimmer regen loop */
    float dblBuf[1024]; int dblW, dblHold; double dblPh; float dblGain;   /* shared stereo microshifter */
    /* Attack memory (after Terrarium's onset list): a fast / slow envelope pair on what enters the ring;
     * the last PUNCH_ONS attacks are kept as write counts (wc = samples written). Strum anchors its
     * strokes on them, so each stroke starts on a note instead of wherever the ring happens to be. */
    long wc, onAt[PUNCH_ONS], stAt; float onF, onS; int onRef, onN, onHead;
} PunchSlot;

typedef struct {
    float globalSat,masterComp,masterLoCut,masterHiCut,masterVol;
    float preamp,overdubMode,stability;int selTrack;
    float globalWowFlut,inputMonitor,inputGain;
    int inSource;                          /* 0 Line, 1 Master, 2-5 = Schwung S1-4 (pub), 6-9 = Move M1-4 (link-in), 10 = own master out */
    int inChan;                            /* 0 Stereo, 1 Left->both, 2 Right->both, 3 Sum: a mono synth on one jack records to both sides */
    float tdCache; double tdG, tdMk;       /* tape Drive gain + makeup, recomputed when the knob moves */
    float inLowFreq;                       /* input EQ low-shelf corner, 40-400 Hz log (0.9.5) */
    /* Dynamic sampler (Capture button, 0.9.5): input-triggered capture into the pads.
     * dynMode 0 Off · 1 Level · 2 Onset · 3 Phrase · 4 Pitch · 5 Novelty · 6 Clock */
    int dynMode; float dynSense; int dynSize; int dynSpread; float dynError; float dynSustain;
    int16_t dynPreL[DYN_PRE], dynPreR[DYN_PRE]; int dynPreW;   /* 100 ms pre-roll ring: a capture keeps the transient that triggered it */
    double dynEnvF, dynEnvS;      /* fast / slow peak envelopes of the input */
    int dynRecVoice;              /* -1 idle, else the voice being captured into */
    int dynRecLeft;               /* samples left in the capture, -1 = until the input goes quiet */
    int dynHold, dynQuiet, dynArmed, dynCursor, dynClockLeft, dynRounded, dynFree;
    double dynCapPeak; int dynCapArmed;   /* per capture: loudest level seen, and whether the input dipped since the triggering hit */
    long dynCount; int dynLastPad;
    int dynOverwrite, dynWait, dynFull, dynBase;   /* dynBase: the range's first pad, fixed when Dynamic is switched on */
    long clkTick; int clkAge, clkFire, clkSeenStart;
    /* SYNC (0.9.5): a beat grid that always runs, so switching modes never has to start anything.
     * beatPos advances by the tempo every sample and is pulled onto Move's MIDI clock (Start / Song
     * Position give it the bar). */
    int sync; double bpm, beatPos; long beatIdx, barIdx; int startEvt, gridLocked; int dynSizeS; long dynClkIdx;   /* Move's MIDI clock (24 per beat): ticks since Start, samples since the last tick, a boundary to act on */
    float dynSenseCache; double dynThrCache;          /* Sense -> threshold, recomputed only when Sense moves */   /* filled pads are only replaced once the player said yes; until then a full range parks the sampler and raises dynFull for the UI */
    int inSrcLive;                         /* 1 when the selected source delivered audio this block; 0 = stem unavailable, fell back to Line */
    la_in_shm_t *laShm; int laFd; uint32_t laRead; int laSlotCur;   /* Link Audio track source (OG Move tracks) */
    bpa_shm_t *bpaShm; int bpaFd; uint32_t bpaRead; int bpaSlotCur; /* Schwung published stems source */
    float selfPrevL[128], selfPrevR[128];  /* last block's own output, subtracted when recording the master (feedback guard) */
    double inputPeakL,inputPeakR, outPeakL,outPeakR;   /* outPeak: the final output, for Loopex Live's meter */
    Voice voice[NUM_VOICES];
    Biquad masterLo[3],masterHi[3];
    /* Global FX: two selectable send buses (0=Delay 1=Reverb 2=Chorus) + Macro1/Macro2/Drift */
    int sendAType,sendBType; float sendAM1,sendAM2,sendADrift,sendBM1,sendBM2,sendBDrift;
    /* Perform: Stumble (master stochastic glitch, Forgetful-style) + Dropout */
    float stRingL[PUNCH_BUF],stRingR[PUNCH_BUF]; int stW;
    float stMix,stStep,stOdds,stSize,stReach; int stKind;
    int stStepLeft,stStepLen,stStepPos,stActive,stEffect,stGatePos,stSliceStart,stSliceLen;
    double stReadPhase,stRate; uint32_t stRng;
    float dropAmt; int dropActive,dropLeft; uint32_t dropRng; double dropG;
    int scanTimer;   /* Perform: Scan gesture — playheads run fast while >0 */
    /* Palette send buses (block-processed, 1-block latency) + master limiter */
    pfx_slot *busA,*busB,*punchFx;
    atomic_int fxSel[3], fxBusy[3];     /* pending effect id per bus (A, B, punch) for the worker; busy = bus muted while it swaps */
    float sbufAL[128],sbufAR[128],sbufBL[128],sbufBR[128];
    float sretAL[128],sretAR[128],sretBL[128],sretBR[128];
    /* Perform 2: master filter + Mood clock + creative */
    float mfCut, mfReso; int mfMode; float mfStL[6], mfStR[6]; float mfCutSm, mfResoSm;
    float mClock; int mClockMode, mClockSpot; float mclkRatioSm, mclkWet;
    float mclkBufL[4096], mclkBufR[4096]; int mclkW; double mclkPh; double mclkHoldL,mclkHoldR; int mclkCnt;
    float perfTrem, perfTremRate; double tremPh;
    /* Settings 2: character EQ + glue + tape limiter */
    int masterEQ; float masterGlue, tapeLimit;
    int loopFilterMode;                    /* Settings p2: analog character for every loop's LP */
    /* Drift: global COSMOS-style shifting-delay memory station (Sample-button menu) */
    float driftAmt, driftRate, driftSize, driftFb, driftSupr, driftBlur, driftDamp, driftMix;
    float driftSm[8];                 /* smoothed controls, no stepping */
    float *drL[4], *drR[4]; int drLen[4]; int drW[4];
    double drPh[4]; float drDL[4], drDR[4]; double drInEnv;
    float drDcXL[4], drDcYL[4], drDcXR[4], drDcYR[4];   /* DC blockers in each Drift feedback line */
    float selfDcXL, selfDcYL, selfDcXR, selfDcYR;       /* ...and across the Self (own-output) loop */
    int drSilent; float drBleed;   /* abandoned-tail silence bleed */
    Biquad eqLoSh, eqMidPk, eqHiSh, eqBw[3]; double eqBwHz;
    int eqPoles; double loOneL, loOneR, hiOneL, hiOneR, loOneK, hiOneK;   /* Output filter cascade */
    double glueAtk, glueRel, glueKnee, glueDist, limCeil;   /* era-matched dynamics per voicing */
    double glueThrust, thrLpL, thrLpR, thrK;                /* API THRUST sidechain tilt */ int eqCrush, eqBits, eqClip, eqCompand; float eqSat, eqAsym, eqMakeup;
    double adaaUL, adaaUR, adaaFL, adaaFR;   /* ADAA history for the Character saturator */
    uint32_t outDitRng;                      /* TPDF dither for the final 16-bit output */ double eqCrushHoldL,eqCrushHoldR; int eqCrushCnt;
    double glueEnvL,glueEnvR, tapeLimEnv;
    double compEnvL,compEnvR,casLpL,casLpR;uint32_t rng;
    uint64_t profAcc[PROF_N]; double profAvg[PROF_N], profPk[PROF_N]; int profTick;   /* stage profiler */
    sem_t psSem[2]; pthread_t psTh[2]; int psThActive[2]; atomic_int psCancel; long blockNo;   /* pitch-shifter workers: even / odd voices (16 shifters at ~600 us a hop overran one core) */
    struct { void *s; int parity; } psArg[2];
    double mclkSemis, mclkRatio; float mclkKnobCache; int mclkModeCache;   /* master_clock: snap+pow cached on the knobs */
    double cpuPct;   /* smoothed render_block load, % of block budget (Overtake CPU meter) */
    double cpuPeak;  /* worst single block since last read - dropouts come from ONE overrun */
    PolyVoice poly[POLY_VOICES]; int rootNote;   /* MIDI-keyboard playback layer */
    /* Punch-in FX (master insert): up to 4 slots in series, per-effect params */
    float punchParams[NUM_PUNCH][4];   /* [effect][Rate,Pitch,Tone,Mix] */
    float punchPress[NUM_PUNCH];        /* per-effect pad pressure */
    float punchLfo[NUM_PUNCH][4];       /* [effect][dest,shape,speed,depth] — knobs 1-4 */
    float punchWidth;                   /* punch-FX stereo width (Settings 2) */
    PunchSlot pslot[NUM_PSLOTS];
    FxSeq fx; int punchFxId;           /* FX sequencer (Delete button) + the Palette punch slot's current effect */
    /* Overdub undo: copy-on-write of the samples an overdub overwrites (one shared buffer) */
    /* Undo history (0.9.5): 32 records, 16 gestures deep at worst (a gesture on all 16 pads is one
     * group). Each record owns a stereo loop buffer + a per-sample generation stamp - address
     * space only until a loop records into it (the Move has ~1 GB free with Loopex loaded). AUDIO records
     * (clear, arm, Dynamic overwrite, Clear all) take the pad's audio by SWAPPING buffer
     * pointers - O(1), callback-safe, nothing copied. OVERDUB records hold the overwritten
     * samples as before, restored on the worker. SETTINGS records snapshot the loop pages.
     * Records of one gesture share a group and undo together. */
    UndoRec hist[UNDO_N]; int histTop, histN, histGroup, odRec, dynGroup; atomic_int undoReq; char undoMsg[32];
    atomic_int disintReq;   /* voiceIndex+1: run voice_disintegrate_pass on the worker */
    /* Waveform display: the callback posts a request, the worker scans the loop and
     * publishes into the buffer the callback is NOT reading (double-buffered). */
    atomic_int waveReq;     /* voiceIndex+1 */
    atomic_int waveRdy;     /* index of the finished buffer, -1 = none yet */
    char waveOut[2][257]; int waveOutTrack[2];
    /* Loopex Live (the web page, 0.9.7). The page pings "webWatch" every couple of seconds; while it does,
     * the sio worker writes a small JSON snapshot + per-loop waveforms to LIVE_DIR ~10x a second (a tmpfs
     * behind a symlink, so no flash wear). "webLoad" asks the worker to read a WAV into a loop. */
    long webSeen; int liveTick, liveOk; long liveSeq; int webRev;   /* webRev: bumped by every page edit, so ui.js re-reads its knobs */
    char webLoadPath[256]; atomic_int webLoadVoice; int webLoadPlay, webLoadRes; long webLoadSeq;
    char webName[16][48]; int webNameLen[16];
    const int16_t *wvBuf[16]; int wvLen[16], wvState[16], wvAt[16], wvRev[16];
    /* Tape stop / speed-up (Left / Right arrows): log2 speed, smoothed per sample */
    int tapeHold; double tapeLs, tapeSpd, tapeGain;
    /* Input FX (record chain): full EQ + record tape speed */
    float inLow,inMid,inMidFreq,inHigh,inHighFreq;
    /* Tape menu (Capture button) — modelled on Magneto's Tape page */
    float tapeNoise,tapeDrive,tapeHF,tapeLoCut,tapeWow,tapeFlut,tapeGen;
    int midiIn;              /* 0 = ignore external MIDI (default), 1 = keyboard layer on */
    int midiOut, midiOutPrev;              /* mirror loop state to a LaunchControl XL's LEDs */
    uint8_t ledFocusCache[16], ledMuteCache[16];
    float armThresh;         /* threshold-armed record level (0..1) */
    Biquad inEqLo,inEqMid,inEqHi,inTapeLp,inTapeHp,inBump; float bumpCache;
    double iFlutBufL[FLUTTER_BUF],iFlutBufR[FLUTTER_BUF]; int iFlutWr; double iFlutPhW,iFlutPhF;
    double genLpL[4],genLpR[4]; Biquad genBump[4]; int genBumpOn;   /* Generations: per-pass loss and per-pass head bump */ double vhsCmpL,vhsCmpR;
    /* Session save/load — all disk work happens on a SCHED_OTHER worker (cores 0-2),
     * never on the audio callback. Handshake is atomics only. */
    struct {
        atomic_int request;      /* 0 idle, 1 save, 2 load */
        atomic_int slot, busy, cancel, applyState, status;   /* status: 0 idle 1 sav 2 load 3 ok 4 err */
        atomic_int cloneSrc, cloneDst;                        /* request 3 = clone a loop */
        pthread_t th; int active;
        char stateBuf[16384];
        char names[65][40];      /* slot names (1-based), filled by the worker; '' = empty */
    } sio;
    double gFlutBufL[FLUTTER_BUF],gFlutBufR[FLUTTER_BUF];int gFlutWr;double gFlutSweep,gFlutNextMax;
} loopex_t;

static void set_param(void *inst, const char *key, const char *val);
static void master_eq_update(loopex_t *s);   /* master character EQ (defined near render) */
static int  get_param(void *inst, const char *key, char *buf, int buf_len);

/* ---- Session store: settings blob + raw int16 loop buffers, 8 numbered slots ----
 * Layout: /data/UserData/UserLibrary/Loopex/sessionNN/{state.txt,meta.txt,name.txt,sNN_loopNN.wav}
 * (UserLibrary is what the Schwung Manager's file browser shows, next to Magneto Recs; before
 * 0.9.5 it was /data/UserData/schwung/loopex-sessions with tNN.raw - migrated on first scan)
 * (outside the module dir so reinstalls keep sessions — per the Overtake SDK). */
#ifdef LOOPEX_HOSTED   /* paths come from loopex_hosted_set_dirs() (see loopex_hosted_engine.h) */
#define SESS_DIR_BASE lx_dir_sess
#define SESS_DIR_OLD  lx_dir_sessold
#define SESS_DIR_PARENT lx_dir_data
#define PROF_ON_PATH  lx_dir_prof_on
#define PROF_TXT_PATH lx_dir_prof_txt
#else
#define SESS_DIR_BASE "/data/UserData/UserLibrary/Loopex"
#define SESS_DIR_OLD  "/data/UserData/schwung/loopex-sessions"   /* pre-0.9.5 location */
#define SESS_DIR_PARENT "/data/UserData/UserLibrary"
#define PROF_ON_PATH  "/data/UserData/schwung/loopex-prof.on"
#define PROF_TXT_PATH "/data/UserData/schwung/loopex-prof.txt"
#endif
#define NUM_SLOTS 64
/* Worker-only: refresh the slot-name cache from disk. */
/* One-time move of pre-0.9.5 sessions into UserLibrary. rename() within /data is an atomic
 * directory move - nothing is copied, nothing can be half-moved. A slot that already exists
 * at the new place is left alone. WORKER ONLY. */
static int wav_write(const char *path,const int16_t *L,const int16_t *R,int len);   /* defined below, with wav_read */
static int raw_to_wav(const char *raw,const char *wav){   /* WORKER ONLY: a 45 s loop is 7.9 MB, so malloc, not stack */
    FILE *g=fopen(raw,"rb"); if(!g) return 0;
    fseek(g,0,SEEK_END); long sz=ftell(g); fseek(g,0,SEEK_SET);
    int len=(int)(sz/4); if(len<=0||len>LOOP_SAMPLES){ fclose(g); return 0; }
    int16_t *L=(int16_t*)malloc((size_t)len*2u*sizeof(int16_t)); if(!L){ fclose(g); return 0; }
    int16_t *R=L+len;
    size_t gl=fread(L,sizeof(int16_t),(size_t)len,g), gr=fread(R,sizeof(int16_t),(size_t)len,g); fclose(g);
    int ok=(gl==(size_t)len&&gr==(size_t)len)?wav_write(wav,L,R,len):0;
    free(L); return ok;
}
/* Bring every older session up to the current layout. Idempotent, runs on every scan
 * (create + after each session op), WORKER ONLY. Three generations to absorb:
 *   <= 0.9.1      schwung/loopex-sessions/slotN/tNN.raw        (raw: L block then R block)
 *   0.9.5 (first) UserLibrary/Loopex/slotN/loopNN.wav
 *   0.9.5 (2nd)   UserLibrary/Loopex/sessionNN/sessionNN_loopNN.wav
 *   0.9.5         UserLibrary/Loopex/sessionNN/sNN_loopNN.wav
 * Folders and files move by rename() (atomic within /data); a .raw is converted and only
 * then removed. sessionNN sorts correctly in the Manager's file browser; slot1/slot10/slot11
 * did not. */
static void session_migrate(void){
    struct stat st; char a[352],b[352],p[352];
    mkdir(SESS_DIR_PARENT,0777); mkdir(SESS_DIR_BASE,0777);
    for(int n=1;n<=NUM_SLOTS;n++){
        snprintf(b,sizeof b,"%s/session%02d",SESS_DIR_BASE,n);
        snprintf(a,sizeof a,"%s/slot%d",SESS_DIR_OLD,n);  if(stat(a,&st)==0 && stat(b,&st)!=0) rename(a,b);
        snprintf(a,sizeof a,"%s/slot%d",SESS_DIR_BASE,n); if(stat(a,&st)==0 && stat(b,&st)!=0) rename(a,b);
        if(stat(b,&st)!=0) continue;
        for(int i=0;i<NUM_VOICES;i++){
            snprintf(p,sizeof p,"%s/s%02d_loop%02d.wav",b,n,i+1);
            snprintf(a,sizeof a,"%s/loop%02d.wav",b,i+1);                if(stat(a,&st)==0 && stat(p,&st)!=0) rename(a,p);
            snprintf(a,sizeof a,"%s/session%02d_loop%02d.wav",b,n,i+1); if(stat(a,&st)==0 && stat(p,&st)!=0) rename(a,p);
            snprintf(a,sizeof a,"%s/t%02d.raw",b,i);
            if(stat(a,&st)==0){ int have=(stat(p,&st)==0); if(have || raw_to_wav(a,p)) remove(a); }
        }
    }
    rmdir(SESS_DIR_OLD);   /* only succeeds once it is empty */
}
static void session_scan_names(loopex_t *s){
    char path[352];
    session_migrate();
    for(int n=1;n<=NUM_SLOTS;n++){ s->sio.names[n][0]=0;
        snprintf(path,sizeof path,"%s/session%02d/name.txt",SESS_DIR_BASE,n);
        FILE *f=fopen(path,"r");
        if(!f){ snprintf(path,sizeof path,"%s/session%02d/state.txt",SESS_DIR_BASE,n);   /* saved before names existed: still a session */
                FILE *g=fopen(path,"r"); if(g){ fclose(g); snprintf(s->sio.names[n],sizeof(s->sio.names[n]),"%02d_saved",n); } continue; }
        if(fgets(s->sio.names[n],(int)sizeof(s->sio.names[n]),f)){ size_t L=strlen(s->sio.names[n]);
            while(L&&(s->sio.names[n][L-1]=='\n'||s->sio.names[n][L-1]=='\r')) s->sio.names[n][--L]=0; }
        fclose(f); }
}
static void voice_disintegrate_pass(Voice *v);   /* fwd: worker runs it off-callback */
/* ---- Session audio as WAV (WORKER ONLY - fopen/fwrite) ----------------------------------
 * Sessions stored tNN.raw: 16-bit L block then R block, unusable anywhere else (user
 * request). Now tNN.wav: canonical 44-byte RIFF, 16-bit PCM stereo 44100, interleaved in
 * 4096-frame chunks off a stack buffer (no alloc). Load reads .wav and falls back to the
 * old .raw, so every existing session keeps working. */
static void wav_put32(uint8_t *p,uint32_t v){ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void wav_put16(uint8_t *p,uint16_t v){ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static uint32_t wav_get32(const uint8_t *p){ return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static uint16_t wav_get16(const uint8_t *p){ return (uint16_t)(p[0]|(p[1]<<8)); }
/* Atomic: written to <path>.tmp, synced, then renamed over <path>. A .wav that exists is therefore always
 * complete - the migration deletes a session's old .raw once its .wav exists, and a save replaces the
 * previous good .wav, so a half-written file (full disk, power cut) must never carry the final name. */
static int wav_write(const char *path,const int16_t *L,const int16_t *R,int len){
    char tmp[400]; if(snprintf(tmp,sizeof tmp,"%s.tmp",path)>=(int)sizeof tmp) return 0;
    FILE *g=fopen(tmp,"wb"); if(!g) return 0;
    uint8_t h[44]; uint32_t data=(uint32_t)len*4u;
    memcpy(h,"RIFF",4); wav_put32(h+4,36u+data); memcpy(h+8,"WAVE",4);
    memcpy(h+12,"fmt ",4); wav_put32(h+16,16); wav_put16(h+20,1); wav_put16(h+22,2);
    wav_put32(h+24,44100); wav_put32(h+28,44100u*4u); wav_put16(h+32,4); wav_put16(h+34,16);
    memcpy(h+36,"data",4); wav_put32(h+40,data);
    int16_t buf[4096*2]; int ok=(fwrite(h,1,44,g)==44);
    for(int i=0;i<len&&ok;i+=4096){ int n=len-i; if(n>4096)n=4096;
        for(int j=0;j<n;j++){ buf[j*2]=L[i+j]; buf[j*2+1]=R[i+j]; }
        ok=(fwrite(buf,sizeof(int16_t),(size_t)n*2,g)==(size_t)n*2); }
    if(ok) ok=(fflush(g)==0 && fsync(fileno(g))==0);
    if(fclose(g)!=0) ok=0;
    if(ok) ok=(rename(tmp,path)==0);
    if(!ok) remove(tmp);
    return ok;
}
/* 16-bit PCM, 1 or 2 channels, chunks in any order. Returns frames read; 0 = not usable. */
static int wav_read(const char *path,int16_t *L,int16_t *R,int maxlen){
    FILE *g=fopen(path,"rb"); if(!g) return 0;
    uint8_t h[12]; if(fread(h,1,12,g)!=12||memcmp(h,"RIFF",4)||memcmp(h+8,"WAVE",4)){ fclose(g); return 0; }
    int ch=0,bits=0,haveFmt=0; uint32_t dataLen=0;
    for(;;){ uint8_t c[8]; if(fread(c,1,8,g)!=8) break; uint32_t sz=wav_get32(c+4);
        if(!memcmp(c,"fmt ",4)){ uint8_t f[16]; if(sz<16||fread(f,1,16,g)!=16) break;
            if(wav_get16(f)!=1) break; ch=wav_get16(f+2); bits=wav_get16(f+14); haveFmt=1;
            if(sz>16) fseek(g,(long)(sz-16+(sz&1)),SEEK_CUR); }
        else if(!memcmp(c,"data",4)){ dataLen=sz; break; }
        else fseek(g,(long)(sz+(sz&1)),SEEK_CUR); }
    if(!haveFmt||bits!=16||(ch!=1&&ch!=2)||dataLen==0){ fclose(g); return 0; }
    int frames=(int)(dataLen/(uint32_t)(2*ch)); if(frames>maxlen)frames=maxlen;
    int16_t buf[4096*2]; int got=0;
    while(got<frames){ int n=frames-got; if(n>4096)n=4096;
        size_t r=fread(buf,sizeof(int16_t),(size_t)n*(size_t)ch,g); int nr=(int)(r/(size_t)ch); if(nr<=0) break;
        for(int j=0;j<nr;j++){ if(ch==2){ L[got+j]=buf[j*2]; R[got+j]=buf[j*2+1]; } else { L[got+j]=buf[j]; R[got+j]=buf[j]; } }
        got+=nr; if(nr<n) break; }
    fclose(g); return got;
}


/* Loop waveform for the display: 128 columns x (max,lo), scaled to the loop's own peak.
 * WORKER ONLY. For a 45 s loop this is ~15,000 scattered reads across a buffer far larger
 * than L2 - it used to run inside get_param, on the callback, every 12th UI tick, and
 * being outside render_block it never even showed on the CPU meter. Single pass: the
 * column extremes give the peak, so the old separate peak scan is gone. Torn int16 reads
 * while a loop is recording only perturb a pixel. */
static int wave_compute(Voice *v, char *buf){
    int LEN=__atomic_load_n(&v->loopLen,__ATOMIC_ACQUIRE);
    if(LEN<=0||!v->bufferL||!v->bufferR){ buf[0]=0; return 0; }
    int per=LEN/128; if(per<1)per=1;
    int step=per/96; if(step<1)step=1;
    int mxs[128],mns[128],peak=1;
    for(int b=0;b<128;b++){
        int base=b*per, mx=-32768, mn=32767;
        for(int j=0;j<per;j+=step){ int idx=base+j; if(idx>=LEN)break;
            int a=v->bufferL[idx]; if(a>mx)mx=a; if(a<mn)mn=a;
            int r=v->bufferR[idx]; if(r>mx)mx=r; if(r<mn)mn=r; }
        if(mx<mn){ mx=0; mn=0; }
        mxs[b]=mx; mns[b]=mn;
        if(mx>peak)peak=mx; if(-mn>peak)peak=-mn; }
    if(peak<200)peak=200;                        /* near-silence floor: do not amplify noise */
    for(int b=0;b<128;b++){
        int hi=(mxs[b]*31)/peak; if(hi>31)hi=31; if(hi<-31)hi=-31;
        int lo=(mns[b]*31)/peak; if(lo>31)lo=31; if(lo<-31)lo=-31;
        buf[b*2]  =(char)(48+hi+31);
        buf[b*2+1]=(char)(48+lo+31); }
    buf[256]=0; return 256;
}
/* Pitch-shifter worker. Signalsmith at 2048/512 profiles at ~600 us per hop on the Move -
 * a quarter of the callback's slack for ONE pitched loop - so ps_process runs here, on a
 * SCHED_OTHER thread pinned to cores 0-2 (never above Move's own realtime threads). The
 * callback submits a block per pitched loop and collects results PS_D blocks later; if a
 * result is missing it keeps the previous one and rides to dry (voice_render). A worker
 * more than PS_NQ-4 blocks behind drops the backlog: the callback has been riding dry
 * for 35 ms by then, and stale audio through the shifter helps nobody. */
static inline void lb_enable_ftz(void);   /* FPCR.FZ is PER THREAD: every worker that does float math needs it */
static void *ps_worker(void *arg){
    int parity=((struct { void *s; int parity; }*)arg)->parity; loopex_t *s=(loopex_t*)((struct { void *s; int parity; }*)arg)->s;
    lb_enable_ftz();   /* the phase vocoder's bins decay to denormals on silent loops: without this the worker crawls and misses deadlines */
#ifndef LOOPEX_HOSTED
    setpriority(PRIO_PROCESS,(id_t)syscall(SYS_gettid),-10);   /* still SCHED_OTHER (never above Move's realtime threads), but first in line
                                                              * among the ordinary ones: at nice 0 both workers stalled >23 ms about
                                                              * every two seconds with 12 pitched loops */
#endif
    while(1){
        sem_wait(&s->psSem[parity]);
        if(atomic_load(&s->psCancel)) break;
        for(int vi=parity;vi<NUM_VOICES;vi+=2){ Voice *v=&s->voice[vi]; if(!v->ps) continue;
            long sub=atomic_load_explicit(&v->qSub,memory_order_acquire);
            long done=atomic_load_explicit(&v->qDone,memory_order_relaxed);
            if(sub-done>PS_NQ-4) done=sub-1;
            while(done<sub){ int sl=(int)(done%PS_NQ);
                float semi=atomic_load_explicit(&v->psSemiReq,memory_order_relaxed); if(semi!=v->psSemiApplied){ ps_set_semitones(v->ps,semi); v->psSemiApplied=semi; }
                memcpy(v->qOutL[sl],v->qInL[sl],sizeof v->qOutL[sl]); memcpy(v->qOutR[sl],v->qInR[sl],sizeof v->qOutR[sl]);
                ps_process(v->ps,v->qOutL[sl],v->qOutR[sl],128);
                done++; atomic_store_explicit(&v->qDone,done,memory_order_release); }
        }
    }
    return NULL;
}
static void prof_dump(loopex_t *s){
    struct stat st; if(stat(PROF_ON_PATH,&st)!=0) return;
    FILE *f=fopen(PROF_TXT_PATH,"w"); if(!f) return;
    double ta=0,tp=0;
    fprintf(f,"%-12s %8s %8s   (us per 128-frame block; budget 2902, slack ~2370)\n","stage","avg","peak");
    for(int i=0;i<PROF_N;i++){ fprintf(f,"%-12s %8.1f %8.1f\n",PROF_NAME[i],s->profAvg[i],s->profPk[i]); ta+=s->profAvg[i]; tp+=s->profPk[i]; s->profPk[i]=0.0; }
    fprintf(f,"%-12s %8.1f %8.1f\n","TOTAL",ta,tp);
    fprintf(f,"meter %.0f%% avg / %.0f%% peak\n",s->cpuPct,s->cpuPeak);
    fprintf(f,"state: driftMix=%.3f driftAmt=%.3f mClock=%.3f mClockSpot=%d mfCut=%.3f mfReso=%.3f stMix=%.3f dropAmt=%.3f globalWowFlut=%.3f masterComp=%.3f perfTrem=%.3f masterLoCut=%.0f masterHiCut=%.0f masterEQ=%d masterGlue=%.3f tapeLimit=%.3f globalSat=%.3f tapeGen=%.3f punchWidth=%.3f\n",(double)s->driftMix,(double)s->driftAmt,(double)s->mClock,(int)s->mClockSpot,(double)s->mfCut,(double)s->mfReso,(double)s->stMix,(double)s->dropAmt,(double)s->globalWowFlut,(double)s->masterComp,(double)s->perfTrem,(double)s->masterLoCut,(double)s->masterHiCut,(int)s->masterEQ,(double)s->masterGlue,(double)s->tapeLimit,(double)s->globalSat,(double)s->tapeGen,(double)s->punchWidth);
    for(int i=0;i<NUM_VOICES;i++){ Voice *v=&s->voice[i]; if(v->psActive)
        fprintf(f,"shifter ACTIVE on loop %d: Pit=%.4f (%.2f st) mix=%.3f warm=%d/%d late=%ld longest=%d blocks\n",i+1,v->clock,v->clock*12.0f,v->psMix,v->psWarm,v->psLat,v->psLateCount,v->psLateMax); }
    fclose(f);
}
#ifdef LOOPEX_HOSTED
#define LIVE_LINK lx_dir_live
#define LX_LIVE_PB 400
#define LX_LIVE_PB_T 408
#else
#define LIVE_LINK "/data/UserData/schwung/loopex-live"   /* what the manager serves (/files/download) */
#define LIVE_SHM  "/dev/shm/loopex-live"                  /* where the bytes actually go: RAM */
#define LX_LIVE_PB 160
#define LX_LIVE_PB_T 168
#endif
#define LIVE_COLS 512
static void live_setup(loopex_t *s){   /* WORKER: once. A symlink inside UserData into tmpfs; else a plain folder */
    struct stat st;
#ifdef LOOPEX_HOSTED
    mkdir(LIVE_LINK,0775);   /* a plain folder: the host picks it (a RAM disk if it likes) */
#else
    if(stat("/dev/shm",&st)==0 && S_ISDIR(st.st_mode)){
        mkdir(LIVE_SHM,0775);
        if(lstat(LIVE_LINK,&st)!=0) { if(symlink(LIVE_SHM,LIVE_LINK)!=0) mkdir(LIVE_LINK,0775); }
    } else mkdir(LIVE_LINK,0775);
#endif
    s->liveOk=(stat(LIVE_LINK,&st)==0 && S_ISDIR(st.st_mode));
    for(int i=0;i<NUM_VOICES;i++){ s->wvBuf[i]=NULL; s->wvLen[i]=-1; s->wvState[i]=-1; s->wvAt[i]=0; s->wvRev[i]=0; }
}
static int live_write(const char *name, const void *data, size_t len){   /* tmp + rename: the page never reads half a file */
    char p[LX_LIVE_PB], t[LX_LIVE_PB_T]; snprintf(p,sizeof p,"%s/%s",LIVE_LINK,name); snprintf(t,sizeof t,"%s.tmp",p);
    FILE *f=fopen(t,"wb"); if(!f) return 0;
    int ok=(fwrite(data,1,len,f)==len); if(fclose(f)!=0) ok=0;
    if(ok) ok=(rename(t,p)==0); if(!ok) remove(t);
    return ok;
}
/* LIVE_COLS columns x (max, min), each 0..255 (128 = silence), over the loop - or the take so far. */
static void live_wave(loopex_t *s, int i){
    Voice *v=&s->voice[i]; const int16_t *L=v->bufferL, *R=v->bufferR;
    int len=v->loopLen>0 ? v->loopLen : (v->state==VS_RECORDING ? v->recHead : 0);
    if(len>LOOP_SAMPLES) len=LOOP_SAMPLES;
    uint8_t out[LIVE_COLS*2];
    for(int c=0;c<LIVE_COLS;c++){
        int a=(int)((int64_t)len*c/LIVE_COLS), b=(int)((int64_t)len*(c+1)/LIVE_COLS); if(b<=a) b=a+1; if(b>len) b=len;
        int mx=-32768, mn=32767;
        if(L && R) for(int k=a;k<b;k++){ int x=(L[k]+R[k])>>1; if(x>mx)mx=x; if(x<mn)mn=x; }
        if(mx<mn){ mx=0; mn=0; }
        out[c*2]=(uint8_t)((mx+32768)>>8); out[c*2+1]=(uint8_t)((mn+32768)>>8); }
    char nm[16]; snprintf(nm,sizeof nm,"w%02d.bin",i+1);
    if(len>0 && live_write(nm,out,sizeof out)) s->wvRev[i]++;
    else if(len<=0) s->wvRev[i]++;   /* empty: the page clears it */
}
/* The global menus Loopex Live shows (read-only): every key the Move's menus edit, read back with get_param
 * (pure reads; the worker reads them racily, which is fine for a display). Trigger keys are left out. */
static const char *const LIVE_GKEYS[]={
    "inputMonitor","preamp","inputGain","tapeDrive","tapeWow","tapeFlut","tapeNoise","tapeGen",
    "tapeLoCut","tapeHF","inLowFreq","inLow","inMid","inMidFreq","inHigh","inHighFreq",
    "sendAType","sendAM1","sendAM2","sendADrift","sendBType","sendBM1","sendBM2","sendBDrift",
    "stMix","stStep","stOdds","stSize","stKind","stReach",
    "mfCut","mfReso","mfMode","mClock","mClockMode","mClockSpot","perfTrem","perfTremRate",
    "armThresh","overdubMode","loopFiltMode","rootNote","inChan","inSource","midiIn","midiOut",
    "masterVol","masterLoCut","masterHiCut","punchWidth","masterEQ","globalSat","masterGlue","tapeLimit",
    "dynMode","dynSense","dynSize","dynSpread","dynError","dynSustain",
    "syncMode","sessSlot","fxseqRun","fxseqSpeed","fxseqLen","fxseqGate","fxseqSwing","fxseqDir",
    "driftAmt","driftRate","driftSize","driftFb","driftSupr","driftBlur","driftDamp","driftMix" };
static void live_dump(loopex_t *s){   /* WORKER, ~10 Hz, only while a page watches */
    if(!s->liveOk) return;
    long blk=s->blockNo;
    if(blk-s->webSeen > (long)(SR*6.0/128.0)) return;   /* no ping for 6 s: nobody is looking */
    s->liveSeq++;
    for(int i=0;i<NUM_VOICES;i++){ Voice *v=&s->voice[i];
        int st=(int)v->state, live=(st==VS_RECORDING||st==VS_OVERDUBBING);
        int changed=(v->bufferL!=s->wvBuf[i]||v->loopLen!=s->wvLen[i]||st!=s->wvState[i]);
        if((live && (changed || s->liveSeq-s->wvAt[i]>=5)) || (!live && changed)){
            s->wvBuf[i]=v->bufferL; s->wvLen[i]=v->loopLen; s->wvState[i]=st; s->wvAt[i]=(int)s->liveSeq;
            live_wave(s,i); } }
    static char js[32768]; int p=0; struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
    #define LJ(...) do{ if(p<(int)sizeof js) p+=snprintf(js+p,sizeof js-(size_t)p,__VA_ARGS__); }while(0)
    LJ("{\"rev\":%d,\"t\":%lld,\"seq\":%ld,\"bpm\":%.2f,\"sync\":%d,\"beat\":%.4f,\"sel\":%d,\"dyn\":%d,\"io\":%d,\"ld\":[%ld,%d],\"v\":[",
       s->webRev, (long long)ts.tv_sec*1000+ts.tv_nsec/1000000, s->liveSeq, s->bpm, s->sync, s->beatPos, s->selTrack, s->dynMode,
       atomic_load(&s->sio.status), s->webLoadSeq, s->webLoadRes);
    for(int i=0;i<NUM_VOICES;i++){ Voice *v=&s->voice[i];
        int len=v->loopLen; double Ld=len>0?(double)len:1.0;
        double spd=pow(2.0,(double)v->pitch)*s->tapeSpd*v->tempoSm; if(v->reverse>0.5f) spd=-spd;
        LJ("%s{\"s\":%d,\"len\":%d,\"rec\":%d,\"ws\":%.0f,\"wl\":%.0f,\"spd\":%.4f,\"pit\":%.2f,\"vol\":%.3f,\"mu\":%d,\"arm\":%d,\"sp\":%d,\"w\":%.3f,\"wa\":%d,\"bpm\":%.2f,\"wr\":%d,\"h\":[",
           i?",":"", (int)v->state, len, v->recHead, v->winS, v->winL, spd, (double)v->clock*12.0, (double)v->volume,
           v->muted, v->armed, v->syncPend, (double)v->wear, v->wearAny, v->recBpm, s->wvRev[i]);
        for(int k=0;k<4;k++){ double ph=(k==0)?v->playPhase:v->ph[k].phase;
            while(ph<0)ph+=Ld; while(ph>=Ld)ph-=Ld;
            LJ("%s[%d,%.5f]", k?",":"", v->ph[k].mode, ph/Ld); }
        /* every knob of the loop pages, in the page's KNOBS order */
        LJ("],\"k\":[%.7f,%.7f,%.4f,%.4f,%.3f,%.3f,%.4f,%.3f,%.0f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f",
           (double)v->loopStart,(double)v->loopEnd,(double)v->pitch,(double)v->clock,(double)v->volume,(double)v->pan,(double)v->filter,(double)v->djReso,
           (double)v->reverse,(double)v->send,(double)v->sendB,(double)v->saturation,(double)v->comp,(double)v->wowFlutter,(double)v->scatter,(double)v->glitch,
           (double)v->eqBass,(double)v->eqPresFreq,(double)v->eqPresAmt,(double)v->eqTreble,(double)v->tiltEQ,(double)v->ampAtk,(double)v->ampRel,(double)v->wear);
        for(int k=0;k<4;k++) LJ(",%.4f",(double)v->ph[k].spd);
        for(int k=1;k<4;k++) LJ(",%.3f,%.3f",(double)v->hVol[k],(double)v->hPan[k]);
        const char *nm=(s->webNameLen[i]>0 && s->webNameLen[i]==len) ? s->webName[i] : "";
        LJ("],\"nm\":\"");
        for(const char *c=nm;*c;c++) if(*c!='"'&&*c!='\\'&&(unsigned char)*c>=32) LJ("%c",*c);
        LJ("\"}"); }
    /* the 16 punch-in effects: how far each is engaged (its fade envelope), pressure, knobs 5-8, and who holds it */
    LJ("],\"p\":[");
    for(int e=0;e<NUM_PUNCH;e++){ double env=0.0, pr=(double)s->punchPress[e]; int rel=0;
        for(int k=0;k<NUM_PSLOTS;k++){ const PunchSlot *ps=&s->pslot[k]; if(ps->idx==e){ if(ps->env>env){ env=ps->env; pr=ps->pressSm; rel=ps->releasing; } } }
        const float *P=s->punchParams[e];
        const float *Q=s->punchLfo[e];
        LJ("%s{\"a\":%.3f,\"r\":%d,\"pr\":%.3f,\"k\":[%.3f,%.3f,%.3f,%.3f],\"l\":[%.3f,%.3f,%.3f,%.3f],\"u\":%d,\"q\":%d}", e?",":"", env, rel, pr,
           (double)P[0],(double)P[1],(double)P[2],(double)P[3], (double)Q[0],(double)Q[1],(double)Q[2],(double)Q[3],
           (int)s->fx.userHeld[e], (int)s->fx.seqHeld[e]); }
    LJ("],\"pfx\":\"%s\",\"fx\":[%d,%d,%d]", pfx_name(s->punchFxId), s->fx.run, s->fx.pos, s->fx.len);
    /* the global menus, the FX sequencer pattern (ui.js's fxstepN format) and the in/out peak meters */
    { char vb[320]; LJ(",\"g\":{"); int first=1;
      for(int i=0;i<(int)(sizeof LIVE_GKEYS/sizeof LIVE_GKEYS[0]);i++){
          int r=get_param(s,LIVE_GKEYS[i],vb,(int)sizeof vb); if(r<=0||r>=(int)sizeof vb) continue;
          int ok=1; for(int c=0;c<r;c++) if(vb[c]=='"'||vb[c]=='\\'||(unsigned char)vb[c]<32){ ok=0; break; } if(!ok) continue;
          LJ("%s\"%s\":\"%s\"", first?"":",", LIVE_GKEYS[i], vb); first=0; }
      LJ("},\"sq\":[");
      for(int i=0;i<FXSEQ_STEPS;i++){ char k[12]; snprintf(k,sizeof k,"fxstep%d",i);
          int r=get_param(s,k,vb,(int)sizeof vb); if(r<0||r>=(int)sizeof vb){ vb[0]=0; }
          LJ("%s\"%s\"", i?",":"", vb); }
      LJ("],\"lv\":[%.4f,%.4f,%.4f,%.4f]}", s->inputPeakL, s->inputPeakR, s->outPeakL, s->outPeakR); }
    #undef LJ
    if(p<(int)sizeof js) live_write("live.json",js,(size_t)p);
}
static void *session_worker(void *arg){
    loopex_t *s=(loopex_t*)arg;
    lb_enable_ftz();   /* per-thread; the Disintegration pass runs double-precision filters here */
    char dir[256],path[352];
    live_setup(s);
    while(1){
        while(!atomic_load(&s->sio.request)&&!atomic_load(&s->sio.cancel)&&!atomic_load(&s->undoReq)&&!atomic_load(&s->disintReq)&&!atomic_load(&s->waveReq)

              &&atomic_load(&s->fxSel[0])<0&&atomic_load(&s->fxSel[1])<0&&atomic_load(&s->fxSel[2])<0){ usleep(20000); if(++s->profTick>=50){ s->profTick=0; prof_dump(s); } if(++s->liveTick>=5){ s->liveTick=0; live_dump(s); } }

        if(atomic_load(&s->sio.cancel)) break;

        /* Effect switches: pfx_select may allocate, so it runs here; the bus is muted meanwhile. */

        for(int b=0;b<3;b++){ int id=atomic_exchange(&s->fxSel[b],-1); if(id<0)continue;

            pfx_slot *sl=(b==0)?s->busA:(b==1)?s->busB:s->punchFx; if(!sl)continue;

            atomic_store(&s->fxBusy[b],1); usleep(4000); pfx_select(sl,id); atomic_store(&s->fxBusy[b],0); }

        /* Overdub undo: put the overwritten samples back (memcpy-sized, off the callback). */

        { int dr=atomic_exchange(&s->disintReq,0); if(dr>0){ int t=dr-1; if(t>=0&&t<NUM_VOICES)voice_disintegrate_pass(&s->voice[t]); } }
        { int wr=atomic_exchange(&s->waveReq,0); if(wr>0){ int t=wr-1; if(t>=0&&t<NUM_VOICES){
            int cur=atomic_load(&s->waveRdy), nxt=(cur==0)?1:0;   /* write the one the callback isn't reading */
            wave_compute(&s->voice[t],s->waveOut[nxt]); s->waveOutTrack[nxt]=t;
            atomic_store(&s->waveRdy,nxt); } } }
        { int q=atomic_load(&s->undoReq); if(q>0){ UndoRec *r=&s->hist[q-1]; Voice *v=&s->voice[r->track];
            if(r->type==UR_PENDING && v->loopLen==r->len){ for(int i=0;i<r->len;i++) if(r->gen[i]==r->cur){ v->bufferL[i]=r->bufL[i]; v->bufferR[i]=r->bufR[i]; } }
            r->type=UR_NONE; atomic_store(&s->undoReq,0); } }
        if(0){ int t=-1;

            if(t>=0){ Voice *v=&s->voice[t]; (void)v;

                }

            }

        int req=atomic_exchange(&s->sio.request,0); if(!req) continue;
        int slot=atomic_load(&s->sio.slot);
        atomic_store(&s->sio.busy,1);
        snprintf(dir,sizeof dir,"%s/session%02d",SESS_DIR_BASE,slot);
        if(req==1){                                   /* ---- SAVE ---- */
            atomic_store(&s->sio.status,1);
            mkdir(SESS_DIR_PARENT,0777); mkdir(SESS_DIR_BASE,0777); mkdir(dir,0777);
            snprintf(path,sizeof path,"%s/state.txt",dir);
            FILE *f=fopen(path,"w"); if(f){ fputs(s->sio.stateBuf,f); fclose(f); }
            for(int i=0;i<NUM_VOICES;i++){
                Voice *v=&s->voice[i]; int len=v->loopLen;
                char rawp[352]; snprintf(rawp,sizeof rawp,"%s/t%02d.raw",dir,i);   /* pre-0.9.5 format */
                snprintf(path,sizeof path,"%s/s%02d_loop%02d.wav",dir,slot,i+1);   /* s01_loop01..loop16: the folder already says session */
                if(len<=0){ remove(path); remove(rawp); continue; }
                if(wav_write(path,v->bufferL,v->bufferR,len)) remove(rawp);   /* the .raw goes only once the .wav is safely written */
                snprintf(path,sizeof path,"%s/s%02d_wear%02d.bin",dir,slot,i+1);   /* Tape Wear map: a half-dead loop reopens half-dead */
                if(v->wearAny){ FILE *wf=fopen(path,"wb"); if(wf){ int nc=(len+WEAR_CELL-1)/WEAR_CELL; if(nc>WEAR_MAX)nc=WEAR_MAX; fwrite(&nc,sizeof nc,1,wf); fwrite(v->wmap[0],sizeof(float),(size_t)nc,wf); fwrite(v->wmap[1],sizeof(float),(size_t)nc,wf); fclose(wf); } }
                else remove(path);
            }
            snprintf(path,sizeof path,"%s/meta.txt",dir);
            FILE *m=fopen(path,"w");
            if(m){ for(int i=0;i<NUM_VOICES;i++) fprintf(m,"%d %d\n",s->voice[i].loopLen,(int)s->voice[i].state); fclose(m); }
            { time_t t=time(NULL); struct tm tmv; localtime_r(&t,&tmv); char nm[40];
              snprintf(nm,sizeof nm,"%02d_%04d%02d%02d_%02d%02d",slot,tmv.tm_year+1900,tmv.tm_mon+1,tmv.tm_mday,tmv.tm_hour,tmv.tm_min);
              snprintf(path,sizeof path,"%s/name.txt",dir); FILE *nf=fopen(path,"w"); if(nf){ fputs(nm,nf); fclose(nf); } }
            session_scan_names(s);
            atomic_store(&s->sio.status,3);
        } else if(req==2){                            /* ---- LOAD ---- */
            atomic_store(&s->sio.status,2);
            int lens[NUM_VOICES],sts[NUM_VOICES];
            snprintf(path,sizeof path,"%s/meta.txt",dir);
            FILE *m=fopen(path,"r");
            if(!m){ atomic_store(&s->sio.status,4); atomic_store(&s->sio.busy,0); continue; }
            for(int i=0;i<NUM_VOICES;i++) if(fscanf(m,"%d %d",&lens[i],&sts[i])!=2){ lens[i]=0; sts[i]=0; }
            fclose(m);
            for(int i=0;i<NUM_VOICES;i++){
                Voice *v=&s->voice[i];
                v->state=VS_EMPTY; v->loopLen=0;      /* render now skips this voice — safe to fill */
                v->playPhase=0.0; v->playHead=0; v->playEnv=0.0; v->muted=0; v->glLastSlice=-1; wear_zero(v);
                v->wear=0.0f; v->wearCache=-1.0f; v->recBpm=0.0; v->tempoSm=1.0;
                v->armed=0; v->syncPend=0; v->recTarget=0; v->dynDie=0; v->dynSpent=0;   /* nothing from the old pad (an arm, a Sustain timer, a bar start) acts on the loaded loop */   /* state.txt only lists non-zero Wear / a known tempo: never inherit the pad's old ones */
                int len=lens[i]; if(len>LOOP_SAMPLES)len=LOOP_SAMPLES; if(len<=0) continue;
                snprintf(path,sizeof path,"%s/s%02d_loop%02d.wav",dir,slot,i+1);
                int n=wav_read(path,v->bufferL,v->bufferR,len);
                if(n<=0){   /* pre-0.9.5 session: raw 16-bit, L block then R block */
                    snprintf(path,sizeof path,"%s/t%02d.raw",dir,i);
                    FILE *g=fopen(path,"rb"); if(!g) continue;
                    size_t gl=fread(v->bufferL,sizeof(int16_t),(size_t)len,g);
                    size_t gr=fread(v->bufferR,sizeof(int16_t),(size_t)len,g);
                    fclose(g); n=(int)(gl<gr?gl:gr); }
                if(n<=0) continue;
                v->savedLoopLen=n;
                snprintf(path,sizeof path,"%s/s%02d_wear%02d.bin",dir,slot,i+1);
                { FILE *wf=fopen(path,"rb"); if(wf){ int nc=0; if(fread(&nc,sizeof nc,1,wf)==1&&nc>0&&nc<=WEAR_MAX&&fread(v->wmap[0],sizeof(float),(size_t)nc,wf)==(size_t)nc&&fread(v->wmap[1],sizeof(float),(size_t)nc,wf)==(size_t)nc){ v->wearAny=1;
                      for(int t=0;t<2;t++) for(int c=0;c<nc;c++){ float x=v->wmap[t][c]; if(!(x>=0.0f))x=0.0f; if(x>1.0f)x=1.0f; v->wmap[t][c]=x; } }   /* a corrupt file must not put NaN in the mix */
                  else memset(v->wmap,0,sizeof v->wmap); fclose(wf); } }
                __atomic_store_n(&v->loopLen,n,__ATOMIC_RELEASE);   /* publish length LAST, buffers first */
                v->state=(sts[i]==VS_PLAYING||sts[i]==VS_OVERDUBBING)?VS_PLAYING:VS_PAUSED;
            }
            snprintf(path,sizeof path,"%s/state.txt",dir);
            FILE *f=fopen(path,"r");
            if(f){ size_t n=fread(s->sio.stateBuf,1,sizeof(s->sio.stateBuf)-1,f);
                   s->sio.stateBuf[n]='\0'; fclose(f); atomic_store(&s->sio.applyState,1); }
            session_scan_names(s);
            atomic_store(&s->sio.status,3);
        } else if(req==4){ session_scan_names(s); atomic_store(&s->sio.status,0); }   /* scan only */
        else if(req==5){                              /* ---- Loopex Live: a WAV into one loop ---- */
            int vi=atomic_load(&s->webLoadVoice); int ok=0;
            if(vi>=0&&vi<NUM_VOICES){ Voice *v=&s->voice[vi];   /* the callback already emptied it (and kept the old take for Undo) */
                int nfr=wav_read(s->webLoadPath,v->bufferL,v->bufferR,LOOP_SAMPLES);
                if(nfr>0){
                    v->savedLoopLen=nfr; v->playPhase=0.0; v->playHead=0; v->playEnv=0.0; v->glLastSlice=-1;
                    s->webNameLen[vi]=nfr;
                    __atomic_store_n(&v->loopLen,nfr,__ATOMIC_RELEASE);   /* publish length LAST */
                    if(s->webLoadPlay){ v->retrigPend=1; v->state=VS_PLAYING; } else v->state=VS_PAUSED;
                    ok=1; } }
            s->webLoadRes=ok?1:-1; s->webLoadSeq++;
            atomic_store(&s->sio.status,0);
        }
        else if(req==3){                              /* ---- CLONE a loop (off-callback memcpy) ---- */
            int a=atomic_load(&s->sio.cloneSrc), b=atomic_load(&s->sio.cloneDst);
            if(a>=0&&a<NUM_VOICES&&b>=0&&b<NUM_VOICES&&a!=b){
                Voice *src=&s->voice[a],*dst=&s->voice[b];
                int len=src->loopLen; if(len>LOOP_SAMPLES)len=LOOP_SAMPLES;
                dst->state=VS_EMPTY; dst->loopLen=0;   /* render skips it while we copy */
                dst->playPhase=0.0; dst->playHead=0; dst->playEnv=0.0; dst->glLastSlice=-1; dst->muted=0;
                dst->armed=0; dst->syncPend=0; dst->recTarget=0; dst->dynDie=0; dst->dynSpent=0;
                if(len>0){
                    memcpy(dst->bufferL,src->bufferL,(size_t)len*sizeof(int16_t));
                    memcpy(dst->bufferR,src->bufferR,(size_t)len*sizeof(int16_t));
                    memcpy(dst->wmap,src->wmap,sizeof dst->wmap); dst->wearAny=src->wearAny; dst->wear=src->wear; dst->recBpm=src->recBpm;   /* the clone is the same worn tape */
                    dst->loopStart=src->loopStart; dst->loopEnd=src->loopEnd; dst->reverse=src->reverse;
                    dst->pitch=src->pitch; dst->filter=src->filter; dst->pan=src->pan; dst->volume=src->volume;
                    for(int hk=0;hk<4;hk++){ dst->hVol[hk]=src->hVol[hk]; dst->hPan[hk]=src->hPan[hk]; }
                    dst->saturation=src->saturation; dst->wowFlutter=src->wowFlutter;
                    dst->send=src->send; dst->sendB=src->sendB; dst->glitch=src->glitch; dst->scatter=src->scatter;
                    dst->savedLoopLen=len;
                    __atomic_store_n(&dst->loopLen,len,__ATOMIC_RELEASE);   /* publish length LAST */
                    dst->state=VS_PLAYING;
                }
            }
            atomic_store(&s->sio.status,3);
        }
        else if(req==5){                              /* ---- DELETE a slot (worker: unlink the files) ---- */
            snprintf(path,sizeof path,"%s/state.txt",dir); remove(path);
            snprintf(path,sizeof path,"%s/meta.txt",dir);  remove(path);
            snprintf(path,sizeof path,"%s/name.txt",dir);  remove(path);
            for(int i=0;i<NUM_VOICES;i++){ snprintf(path,sizeof path,"%s/s%02d_loop%02d.wav",dir,slot,i+1); remove(path);
                                            snprintf(path,sizeof path,"%s/session%02d_loop%02d.wav",dir,slot,i+1); remove(path);
                                            snprintf(path,sizeof path,"%s/loop%02d.wav",dir,i+1); remove(path);
                                            snprintf(path,sizeof path,"%s/t%02d.raw",dir,i); remove(path);
                                            snprintf(path,sizeof path,"%s/s%02d_wear%02d.bin",dir,slot,i+1); remove(path); }
            rmdir(dir);
            session_scan_names(s);
            atomic_store(&s->sio.status,3);
        }
        atomic_store(&s->sio.busy,0);
    }
    return NULL;
}

/* ---- DJ Filter (single-pole-smooth, Essaim-style: continuous sweep, low Q,
 * transparent at centre, one 12dB/oct biquad per side, state reset on LP<->HP) ---- */
#define MF_NVOICE 12   /* master/loop filter voicings (fwd for the per-loop analog LP) */
static inline float mf_run(float *st, float x, float g, float reso, int voicing);
static void dj_filter_update(Voice *v) {
    double f=(double)v->filterSm;
    /* LP left of centre, HP right; the filter blends to fully dry at noon. The engine swap
     * is DEFERRED until the wet blend (djWet, smoothed per-sample) has faded to ~0, so a fast
     * sweep can never reset an audibly-wet filter -> no pop at any speed. Centre band +/-0.08. */
    int want = (f <= 0.5) ? -1 : 1;
    if(want != v->djMode){
        v->djWetTgt = 0.0f;                        /* fade the current engine out to dry first */
        if(v->djWet < 0.02f){                       /* faded out -> now the swap+reset is inaudible */
            if(want<0){ bq_reset(&v->djLpA); v->lfModeCache=-99; for(int i=0;i<6;i++){ v->lfStL[i]=0.0f; v->lfStR[i]=0.0f; } }
            else bq_reset(&v->djHpA);
            v->djMode=want;
        }
    } else {
        double d=fabs(f-0.5); v->djWetTgt=(float)(d>=0.08?1.0:d/0.08);   /* dry at centre -> filtered by +/-0.08 */
    }
    double Q=0.70710678+(double)v->djReso*5.3;   /* resonance: Butterworth -> ~6 */
    if(v->djMode<0){ double lpF=200.0*pow(18000.0/200.0, f/0.5); if(lpF>18000.0)lpF=18000.0; if(lpF<20.0)lpF=20.0; bq_set_lp(&v->djLpA,lpF,Q); v->lfG=tanf((float)(M_PI*lpF/SR)); }
    else { double t=(f-0.5)/0.5; if(t<0.0)t=0.0; double hpF=20.0*pow(2000.0/20.0, t); if(hpF>2000.0)hpF=2000.0; bq_set_hp(&v->djHpA,hpF,Q); }
}
static inline void dj_filter_stereo(Voice *v, int voicing, double *l, double *r) {
    v->djWet += (v->djWetTgt - v->djWet)*0.006f;   /* ~4 ms per-sample fade: smooth + always reaches ~0 for the swap */
    /* Fully bypassed: the blend at the bottom multiplies the filtered signal by ~0 and
     * throws it away, but it was still being computed for every voice every sample - and
     * on the low-pass side that is mf_run, a 6-pole ladder. Leaving the filter state stale
     * is safe: it is stable, so it decays on its own, and re-engage ramps djWet up from 0
     * over ~4 ms, which covers the restart. djWet itself is still updated above, so the
     * deferred mode swap still sees it reach 0. */
    if(v->djWet<1e-4f && v->djWetTgt<1e-4f) return;
    double dl=*l, dr=*r, fl, fr;
    if(v->djMode<0){                       /* low-pass side runs the chosen analog voicing */
        if(voicing<0)voicing=0; if(voicing>=MF_NVOICE)voicing=MF_NVOICE-1;
        if(voicing!=v->lfModeCache){ for(int i=0;i<6;i++){ v->lfStL[i]=0.0f; v->lfStR[i]=0.0f; } v->lfModeCache=voicing; }
        fl=(double)mf_run(v->lfStL,(float)dl,v->lfG,v->djReso,voicing);
        fr=(double)mf_run(v->lfStR,(float)dr,v->lfG,v->djReso,voicing);
    }
    else { fl=bq_L(&v->djHpA,dl); fr=bq_R(&v->djHpA,dr); }
    double w=(double)v->djWet;              /* blend dry->filtered; the deferred swap keeps it seamless at any speed */
    *l=dl+(fl-dl)*w; *r=dr+(fr-dr)*w;
}

/* ---- Studer 962 EQ ---- */
static void voice_antiimage(Voice *v, int k, double rate, double *outL, double *outR) {
    double r=fabs(rate);
    /* Bypass above 0.75x. The images this removes land in [Nyquist*rate, SR*rate], so the
     * lowest one only enters audible range when 22050*rate < 16000, i.e. rate < 0.73. Above
     * ~0.75 the filter runs and removes nothing anyone can hear - and at 4 playheads per
     * voice it was 48 stereo biquads per sample at 12 loops. Unity+ still bypasses exactly,
     * so normal playback stays bit-identical. */
    if(r>=0.75){ v->aiCache[k]=-1.0f; return; }
    float q=(float)r;
    if(fabsf(q-v->aiCache[k])>0.002f){                  /* recompute coeffs only on a real rate change */
        double cut=r*(SR*0.5)*0.92; if(cut<200.0)cut=200.0;   /* 0.92 = guard band under rate*Nyquist */
        bq_set_lp(&v->aiLp[k],cut,0.707); v->aiCache[k]=q; }
    double fL=bq_L(&v->aiLp[k],*outL), fR=bq_R(&v->aiLp[k],*outR);
    double g=(double)g_interpGrit;              /* grit 1.0 -> filter fully out, images intact */
    *outL+=(fL-*outL)*(1.0-g); *outR+=(fR-*outR)*(1.0-g);
}

/* ---- First-order ADAA for the Character saturator ----------------------------------
 * A memoryless shaper at 44.1 k folds its own harmonics back as INHARMONIC grit, and that
 * grit sounds much the same whichever shaper made it - which is precisely what blurs one
 * Character into another. Integrating the shaper across each sample interval,
 *     y = (F(u1) - F(u0)) / (u1 - u0),
 * removes most of it, leaving the voicing's own signature: 2nd vs 3rd order, knee vs rail.
 * Only the MASTER stage is treated here: one stereo instance, so the transcendentals are
 * affordable. The per-voice shaper family would need the LUT variant to be worth it.
 * Deliberately NOT applied to master_clock's SR-crush, stumble or dropout - those alias on
 * purpose and it is the entire point of them. */
/* mu-law companding quantiser: compress, quantise linearly in the compressed domain, expand.
 * Noise then tracks the signal instead of sitting at a fixed floor - audibly unlike linear
 * 12-bit, and the reason Akai could claim lower noise than a 12-bit linear machine. */
static inline double lb_mulaw_quant(double x, double q){
    const double MU=255.0, K=5.5451774444795625;   /* K = log(1+MU) */
    double sg=(x<0.0)?-1.0:1.0, a=fabs(x); if(a>1.0)a=1.0;
    double c=log1p(MU*a)/K;
    c=floor(c*q+0.5)/q;
    return sg*(expm1(K*c)/MU);
}
#define ADAA_EPS 1e-5
static inline double adaa_F_clip(double u){ double a=fabs(u); return (a<=1.0)? 0.5*u*u : a-0.5; }
static inline double adaa_F_tanh(double u){ double a=fabs(u); return a+log1p(exp(-2.0*a))-0.69314718055994531; }
static inline double adaa_run(double u1, double *u0, double *F0, int hard){
    double F1 = hard? adaa_F_clip(u1) : adaa_F_tanh(u1);
    double d = u1-*u0, y;
    if(fabs(d)<ADAA_EPS){        /* 0/0: the quotient has lost every significant digit here.
                                  * Without this fallback the division noise on quiet passages
                                  * is louder than the aliasing it set out to remove. */
        double m=0.5*(u1+*u0);
        y = hard? lb_clampd(m,-1.0,1.0) : tanh(m);
    } else y=(F1-*F0)/d;
    *u0=u1; *F0=F1; return y;
}

/* Studer 961/962 "Faecherentzerrer" (fan equaliser) of the 1.960.221 mono input unit.
 * Service manual 1.7.2 Frequenzgaenge / D 3/3:
 *     Tiefenfilter  BASS    20 Hz  +/-15 dB
 *     Hoehenfilter  TREBLE  20 kHz +/-15 dB
 *     Praesenzfilter Q = 1, 150 Hz...7 kHz, +/-11 dB
 * The 20 Hz / 20 kHz figures are MEASUREMENT frequencies - the gain the control reaches at
 * the edge of the band - NOT shelf corners. Reading them as corners (which this code did)
 * leaves Bass flat again by ~50 Hz and puts Treble past Nyquist, so both knobs do nothing.
 * The printed curve family is a fan: every setting crosses 0 dB at a ~1 kHz pivot and then
 * slopes continuously outward with no plateau in band. Corners and slopes below are a
 * least-squares fit to those curves, digitised off the manual plot:
 *     bass   low  shelf  100 Hz, S=0.64  -> 0.43 dB RMS over 20 Hz..1 kHz
 *     treble high shelf 4750 Hz, S=0.50  -> 0.32 dB RMS over 1 kHz..20 kHz
 * The bass shelf plateau sits ~6% above its own 20 Hz value, so scale the knob by that to
 * stay calibrated the way the console specifies it. Same three biquads as before: no
 * extra state, no extra RAM. */
static void studer_eq_update(Voice *v) {
    double bDb=v->eqBass*15.0*1.06,tDb=v->eqTreble*15.0,pDb=v->eqPresAmt*11.0;
    double pF=150.0*pow(7000.0/150.0,(double)v->eqPresFreq);
    if(fabs(bDb)>0.1)bq_set_lowshelf(&v->eqLow,100.0,bDb,0.64);else bq_reset(&v->eqLow);
    if(fabs(pDb)>0.1)bq_set_peak(&v->eqMid,pF,pDb,1.0);else bq_reset(&v->eqMid);
    if(fabs(tDb)>0.1)bq_set_highshelf(&v->eqHigh,4750.0,tDb,0.5);else bq_reset(&v->eqHigh);
}
static inline void studer_eq_stereo(Voice *v, double *l, double *r) {
    if(fabs(v->eqBass)>0.007){*l=bq_L(&v->eqLow,*l);*r=bq_R(&v->eqLow,*r);}
    if(fabs(v->eqPresAmt)>0.007){*l=bq_L(&v->eqMid,*l);*r=bq_R(&v->eqMid,*r);}
    if(fabs(v->eqTreble)>0.007){*l=bq_L(&v->eqHigh,*l);*r=bq_R(&v->eqHigh,*r);}
}

/* ---- Tilt EQ (Tonelux 800Hz pivot) ---- */
static void tilt_eq_update(Voice *v) {
    double t=(double)v->tiltEQ;
    if(fabs(t)<0.01){bq_reset(&v->tiltLo);bq_reset(&v->tiltHi);return;}
    double db=t*6.0;bq_set_lowshelf(&v->tiltLo,800.0,-db,0.7);bq_set_highshelf(&v->tiltHi,800.0,db,0.7);
}
static inline void tilt_eq_stereo(Voice *v, double *l, double *r) {
    if(fabs(v->tiltEQ)<0.01)return;
    *l=bq_L(&v->tiltLo,*l);*l=bq_L(&v->tiltHi,*l);*r=bq_R(&v->tiltLo,*r);*r=bq_R(&v->tiltHi,*r);
}

static inline double voice_saturate(double x, double amt) {
    if(amt<0.005)return x;double drive=1.0+amt*3.0;double wet=tape_sat(x*drive);return x*(1.0-amt*0.5)+wet*(amt*0.5);
}

/* ---- Wow/Flutter (Flutter2 stereo) ---- */
static inline void voice_wowflutter_stereo(Voice *v, double *l, double *r, double amt) {
    if(amt<0.005)return;int wr=v->flutWr;v->flutBufL[wr]=*l;v->flutBufR[wr]=*r;
    double depth=amt*amt*40.0,freq=0.02*amt*amt*amt;
    double offset=depth+depth*lb_sin01(v->flutSweep/TWOPI);v->flutSweep+=v->flutNextMax*freq;   /* was libm sin() per sample per voice */
    if(v->flutSweep>TWOPI){v->flutSweep-=TWOPI;v->flutNextMax=0.24+(lb_rand(&v->rng)*0.5+0.5)*0.74;}
    int count=wr+(int)floor(offset);double frac=offset-floor(offset);
    /* Hermite, not linear. Linear interpolation is a fractional-delay-dependent low-pass -
     * the exact artefact lb_loop_read was upgraded away from - and this path is fractional
     * BY DEFINITION: the read offset is a continuously swept sine, so the delay never sits
     * on an integer. It was the one modulated reader still on linear. */
    int i0=count&(FLUTTER_BUF-1),i1=(count+1)&(FLUTTER_BUF-1);
    int im1=(count-1)&(FLUTTER_BUF-1),i2=(count+2)&(FLUTTER_BUF-1);
    double oL=lb_hermite(v->flutBufL[im1],v->flutBufL[i0],v->flutBufL[i1],v->flutBufL[i2],frac);
    double oR=lb_hermite(v->flutBufR[im1],v->flutBufR[i0],v->flutBufR[i1],v->flutBufR[i2],frac);
    v->flutWr=(wr-1+FLUTTER_BUF)&(FLUTTER_BUF-1);
    *l=*l*(1.0-amt*0.7)+oL*(amt*0.7);*r=*r*(1.0-amt*0.7)+oR*(amt*0.7);
}

/* ---- Master Wow/Flutter (global tape wobble) ---- */
static inline void master_wowflutter_stereo(loopex_t *s, double *l, double *r, double amt) {
    if(amt<0.005)return;int wr=s->gFlutWr;s->gFlutBufL[wr]=*l;s->gFlutBufR[wr]=*r;
    double depth=amt*amt*40.0,freq=0.02*amt*amt*amt;
    double offset=depth+depth*sin(s->gFlutSweep);s->gFlutSweep+=s->gFlutNextMax*freq;
    if(s->gFlutSweep>TWOPI){s->gFlutSweep-=TWOPI;s->gFlutNextMax=0.24+(lb_rand(&s->rng)*0.5+0.5)*0.74;}
    int count=wr+(int)floor(offset);double frac=offset-floor(offset);
    /* Hermite, not linear. Linear interpolation is a fractional-delay-dependent low-pass -
     * the exact artefact lb_loop_read was upgraded away from - and this path is fractional
     * BY DEFINITION: the read offset is a continuously swept sine, so the delay never sits
     * on an integer. It was the one modulated reader still on linear. */
    int i0=count&(FLUTTER_BUF-1),i1=(count+1)&(FLUTTER_BUF-1);
    int im1=(count-1)&(FLUTTER_BUF-1),i2=(count+2)&(FLUTTER_BUF-1);
    double oL=lb_hermite(s->gFlutBufL[im1],s->gFlutBufL[i0],s->gFlutBufL[i1],s->gFlutBufL[i2],frac);
    double oR=lb_hermite(s->gFlutBufR[im1],s->gFlutBufR[i0],s->gFlutBufR[i1],s->gFlutBufR[i2],frac);
    s->gFlutWr=(wr-1+FLUTTER_BUF)&(FLUTTER_BUF-1);
    *l=*l*(1.0-amt*0.7)+oL*(amt*0.7);*r=*r*(1.0-amt*0.7)+oR*(amt*0.7);
}

/* ---- Voice Clear ---- */
/* Every user-settable value of a loop, at its factory default. Used by create_instance and by
 * Sessions > Reset (resetSel), so the two can never disagree. Settings only: buffers, RNG
 * seeds and the pitch shifter are instance state and stay. Callback-safe. */
static void voice_defaults(Voice *v) {
    v->state=VS_EMPTY;v->loopStart=0.0f;v->loopEnd=1.0f;v->reverse=0.0f;v->retrigPend=0;v->muted=0;
    for(int k=0;k<4;k++){ bq_reset(&v->aiLp[k]); v->aiCache[k]=-1.0f; }
    v->pitch=0.0f;v->filter=0.5f;v->pan=0.0f;v->volume=0.8f;
    v->saturation=0.0f;v->wowFlutter=0.0f;v->send=0.0f;v->sendB=0.0f;v->scatter=0.0f;v->glitch=0.0f;
    v->tiltEQ=0.0f;v->decay=1.0f;v->eqBass=0.0f;v->eqPresFreq=0.5f;v->eqPresAmt=0.0f;v->eqTreble=0.0f;v->glLastSlice=-1;
    v->djReso=0.0f;v->djWet=0.0f;v->djWetTgt=0.0f;v->ampAtk=0.0f;v->ampRel=0.0f;v->ampAtkCache=-1.0f;v->ampRelCache=-1.0f;v->lfModeCache=-99;v->lfG=0.5f;
    v->comp=0.0f;v->clock=0.0f;   /* clock=0 lets an engaged shifter disengage through its own crossfade */
    v->wear=0.0f; v->wearCache=-1.0f; wear_zero(v);   /* Reset heals the tape */
    v->filterSm=0.5f;v->volSm=(double)v->volume;v->panSm=0.0;
    /* heads: 1 on @1x, 2 off @0.5x, 3 off @2x, 4 off @1x  (spd: 0.5=1x, 0.25=0.5x, 0.75=2x) */
    for(int k=0;k<4;k++){ v->ph[k].mode=0; v->ph[k].dir=1; v->ph[k].env=0.0; v->ph[k].phase=0.0; v->ph[k].spdCache=-1.0f; v->ph[k].jumpCd=0; }
    v->ph[0].mode=1; v->ph[0].spd=0.5f; v->ph[0].env=1.0;
    v->ph[1].spd=0.25f; v->ph[2].spd=0.75f; v->ph[3].spd=0.5f;
    for(int k=0;k<4;k++){ v->hVol[k]=1.0f; v->hPan[k]=0.0f; }   /* per-head Vol unity, Pan center */
    bq_reset(&v->djLpA);bq_reset(&v->djHpA);
    bq_reset(&v->eqLow);bq_reset(&v->eqMid);bq_reset(&v->eqHigh);
    bq_reset(&v->tiltLo);bq_reset(&v->tiltHi);
    dj_filter_update(v);studer_eq_update(v);tilt_eq_update(v);
}
/* Randomise every user-settable value of a loop. amt=1 replaces each value with one drawn
 * inside the knob's own range; amt<1 moves it that fraction of the way there (the Dynamic
 * sampler's Error knob). Two musical guards: Volume 0.4-1 (a pad at 0 reads as broken) and
 * a Start/End window of at least 5% (the boundary fade needs room). Head 1 stays on. The DJ
 * filter re-tunes itself per block; the EQs are re-tuned here so non-selected loops follow
 * too. Callback-safe: field writes and a few coefficient updates. */
static void voice_randomize(Voice *v, double amt) {
    #define RU01() (lb_rand(&v->rng)*0.5+0.5)
    #define RF(field,lo,hi) do{ double r=(lo)+RU01()*((hi)-(lo)); v->field=(float)((double)v->field+(r-(double)v->field)*amt); }while(0)
    #define RI(field,n)     do{ if(RU01()<amt){ int _m=(int)(RU01()*(n)); if(_m>=(n))_m=(n)-1; v->field=_m; } }while(0)
    /* Speed and Pitch move in MUSICAL intervals, complementary: the total transposition
     * (speed + shift = what you hear) is drawn from consonant intervals, speed from musical
     * ones, and Pitch is whatever makes the sum land - so half tempo at the same key, or a
     * fifth up in both, never 3.7 semitones of detune. 30% of the time the pair stays at
     * unison. Applied with probability amt (an interval half-applied is not an interval). */
    if(RU01()<amt && RU01()>=0.3){
        /* Guardrail by enumeration, not by luck. Allowed intervals: octaves, fifths and major /
         * minor thirds, plus their compounds inside two octaves. The heard transposition T = S+P
         * and the tempo interval S are both drawn from that set; P = T-S closes the sum and must
         * stay within ONE octave (a shifter pushed further than that stops sounding like the
         * loop). Every valid (T,S) pair is counted and one is picked uniformly, so |T| <= 24,
         * |P| <= 12 and a stray tritone cannot happen. */
        static const int OK[17]={-24,-19,-16,-15,-12,-7,-4,-3,0,3,4,7,12,15,16,19,24};
        int T=0,S=0,P=0;
        if(RU01()<0.75){ /* speed only, the tape way: no shifter engaged. A shifter costs ~600 us a hop on a
                          * helper core; a full randomise that pitched eleven loops overran it. */
            do{ S=OK[(int)(RU01()*16.999)]; }while(S==0); T=S; P=0; }
        else{
            int nv=0; for(int a=0;a<17;a++) for(int b=0;b<17;b++){ int P_=OK[a]-OK[b]; if(P_>=-12&&P_<=12&&P_!=0&&!(OK[a]==0&&OK[b]==0)) nv++; }
            int pick=(int)(RU01()*nv); if(pick>=nv)pick=nv-1;
            for(int a=0;a<17&&pick>=0;a++) for(int b=0;b<17&&pick>=0;b++){ int P_=OK[a]-OK[b]; if(P_>=-12&&P_<=12&&P_!=0&&!(OK[a]==0&&OK[b]==0)){ if(pick==0){ T=OK[a]; S=OK[b]; P=P_; } pick--; } }
        }
        v->pitch=(float)S/12.0f; v->clock=(float)P/12.0f;   /* both knobs are in octaves; Pit shows semitones */
    }
    /* DJ filter: 60% of the time left at centre (off) - its low-pass half is a 6-pole ladder, the
     * costliest per-voice stage - and resonance capped when it does move. Volume never touched. */
    if(RU01()<0.4) RF(filter,0.0,1.0); else v->filter=(float)((double)v->filter+(0.5-(double)v->filter)*amt);
    RF(pan,-1.0,1.0);
    /* Start / End: half the time the full loop; otherwise Start in the first half and End drawn so
     * the window is never under HALF the loop (End is a fraction of what is left after Start).
     * Slivers on four heads were mush. */
    if(RU01()<0.5){ RF(loopStart,0.0,0.5); RF(loopEnd,0.5,1.0);   /* Start <= 0.5 and End >= 0.5 of the loop: the window is never under half */ }
    else { v->loopStart=(float)((double)v->loopStart*(1.0-amt)); v->loopEnd=(float)((double)v->loopEnd+(1.0-(double)v->loopEnd)*amt); }
    if(RU01()<amt) v->reverse=(RU01()<0.5)?0.0f:1.0f;
    RF(send,0.0,0.6); RF(sendB,0.0,0.6); RF(djReso,0.0,0.6);            /* sends, reso, comp and sat: never past 60% */
    /* FX stages: each engaged with a 50% chance, else taken to 0. Everything on at once on
     * sixteen loops is neither musical nor affordable (that is what pushed Rnd All to 90%). */
    #define RFS(field,lo,hi) do{ if(RU01()<0.5) RF(field,lo,hi); else v->field=(float)((double)v->field*(1.0-amt)); }while(0)
    RFS(saturation,0.0,0.6); RFS(comp,0.0,0.6); RFS(wowFlutter,0.0,1.0); RFS(scatter,0.0,1.0); RFS(glitch,0.0,1.0);
    RFS(tiltEQ,-1.0,1.0); RFS(eqBass,-1.0,1.0); RF(eqPresFreq,0.0,1.0); RFS(eqPresAmt,-1.0,1.0); RFS(eqTreble,-1.0,1.0);
    #undef RFS
    RF(ampAtk,0.0,1.0); RF(ampRel,0.0,1.0);
    /* Playheads: speed is pitch and harmony, so it is never randomised. Heads 2-4 are switched
     * on (a mode) or off; only the pan of a head that ended up active is randomised. Head 1
     * keeps its mode; head volumes are left alone. */
    /* Each extra head costs ~0.35% CPU and a slice of clarity: on with a 35% chance, not the 80%
     * a uniform draw over five modes gave (Rnd All was waking ~40 heads: 70% CPU). */
    for(int k=1;k<4;k++){ if(RU01()<amt){ v->ph[k].mode=(RU01()<0.35)?1+(int)(RU01()*3.999):0; } if(v->ph[k].mode>0) RF(hPan[k],-1.0,1.0); }
    studer_eq_update(v); tilt_eq_update(v);
    #undef RF
    #undef RI
    #undef RU01
}
static void settings_get(const Voice *v, VoiceSettings *o){
    o->loopStart=v->loopStart;o->loopEnd=v->loopEnd;o->reverse=v->reverse;o->pitch=v->pitch;o->filter=v->filter;o->pan=v->pan;o->volume=v->volume;
    o->saturation=v->saturation;o->wowFlutter=v->wowFlutter;o->send=v->send;o->sendB=v->sendB;o->scatter=v->scatter;o->glitch=v->glitch;o->tiltEQ=v->tiltEQ;
    o->decay=v->decay;o->eqBass=v->eqBass;o->eqPresFreq=v->eqPresFreq;o->eqPresAmt=v->eqPresAmt;o->eqTreble=v->eqTreble;o->djReso=v->djReso;
    o->ampAtk=v->ampAtk;o->ampRel=v->ampRel;o->comp=v->comp;o->clock=v->clock;o->muted=v->muted;o->wear=v->wear;
    for(int k=0;k<4;k++){ o->mode[k]=v->ph[k].mode; o->spd[k]=v->ph[k].spd; o->hVol[k]=v->hVol[k]; o->hPan[k]=v->hPan[k]; }
}
static void settings_put(Voice *v, const VoiceSettings *o){
    v->loopStart=o->loopStart;v->loopEnd=o->loopEnd;v->reverse=o->reverse;v->pitch=o->pitch;v->filter=o->filter;v->pan=o->pan;v->volume=o->volume;
    v->saturation=o->saturation;v->wowFlutter=o->wowFlutter;v->send=o->send;v->sendB=o->sendB;v->scatter=o->scatter;v->glitch=o->glitch;v->tiltEQ=o->tiltEQ;
    v->decay=o->decay;v->eqBass=o->eqBass;v->eqPresFreq=o->eqPresFreq;v->eqPresAmt=o->eqPresAmt;v->eqTreble=o->eqTreble;v->djReso=o->djReso;
    v->ampAtk=o->ampAtk;v->ampRel=o->ampRel;v->comp=o->comp;v->clock=o->clock;v->muted=o->muted;v->wear=o->wear;
    for(int k=0;k<4;k++){ v->ph[k].mode=o->mode[k]; v->ph[k].spd=o->spd[k]; v->hVol[k]=o->hVol[k]; v->hPan[k]=o->hPan[k]; }
    studer_eq_update(v); tilt_eq_update(v);
}
/* Push a record onto the history ring. The slot being reused may still be the live overdub
 * record (stop tracking it) or one the worker is restoring (skip it). */
static UndoRec *undo_push(loopex_t *s, int type, int track){
    for(int guard=0;guard<UNDO_N && s->hist[s->histTop].type==UR_PENDING;guard++) s->histTop=(s->histTop+1)%UNDO_N;
    int i=s->histTop; UndoRec *r=&s->hist[i];
    if(s->odRec==i) s->odRec=-1;
    if(s->histN>=UNDO_N && r->type!=UR_NONE){   /* full: this overwrites the oldest gesture - retire the rest of it too, so
                                                 * an Undo can never bring back half a Clear / Rnd All (15 pads of 16) */
        int og=r->group;
        for(int k=1;k<UNDO_N;k++){ int j=(i+k)%UNDO_N; UndoRec *q=&s->hist[j];
            if(q->group!=og||q->type==UR_NONE||q->type==UR_PENDING) break;
            q->type=UR_NONE; if(s->odRec==j)s->odRec=-1; s->histN--; } }
    r->type=type; r->track=track; r->group=s->histGroup; r->count=0; r->hasSet=0; r->dyn=0;
    s->histTop=(i+1)%UNDO_N; if(s->histN<UNDO_N) s->histN++;
    return r;
}
/* The pad is about to lose its audio: keep it by swapping buffers with a record. */
static void undo_audio(loopex_t *s, Voice *v){
    if(v->loopLen<=0) return;
    UndoRec *r=undo_push(s,UR_AUDIO,(int)(v-s->voice));
    r->len=v->loopLen; r->state=v->state; r->playPhase=v->playPhase; r->playHead=v->playHead;
    int16_t *tL=v->bufferL,*tR=v->bufferR; v->bufferL=r->bufL; v->bufferR=r->bufR; r->bufL=tL; r->bufR=tR;
    wear_save(r,v);
}
static void undo_settings(loopex_t *s, Voice *v){ UndoRec *r=undo_push(s,UR_SETTINGS,(int)(v-s->voice)); settings_get(v,&r->set); wear_save(r,v); }
/* Audio AND settings in one record (Clear all): 16 records per gesture, not 32. */
static void undo_audio_set(loopex_t *s, Voice *v){
    if(v->loopLen<=0){ undo_settings(s,v); return; }
    undo_audio(s,v); UndoRec *r=&s->hist[(s->histTop-1+UNDO_N)%UNDO_N]; settings_get(v,&r->set); r->hasSet=1;
}
static inline void voice_clear(Voice *v) {
    v->syncPend=0; v->recTarget=0;
    if(v->loopLen>0)v->savedLoopLen=v->loopLen;   /* remember for undo (buffer samples are kept) */
    v->state=VS_EMPTY;v->loopLen=0;v->recHead=0;v->playHead=0;v->playPhase=0.0;v->dubSamples=0;v->disintGen=0;
    v->glLastSlice=-1;v->stabLpStateL=0.0;v->stabLpStateR=0.0;v->muted=0;
}
/* ---- Dynamic sampler (Capture button) ------------------------------------------------
 * The input plays the sampler: a capture is an ordinary recording into one of the pads
 * (undoable clear, VS_RECORDING, closed to VS_PLAYING), so it gets the tape stage, the
 * loop pages, the LEDs - everything a finger-recorded loop gets. What was on the pad is
 * REPLACED, never stacked (Onward). Spread is how many pads the sampler rotates through
 * from the selected one (1 = Onward, N = Continua's Dimension); muted, armed and
 * user-recording pads are skipped, which is the 'lock'. Error mutates a fresh capture
 * by that fraction; Sustain pauses it after a while (its own Decay fades it), so the
 * pad is free for the next round. All of it is callback-safe field work. */
static inline double punch_beat(void);   /* defined with the punch engine, below */
static int sync_round_len(const loopex_t *s, int L);   /* SYNC, defined below */
static void loop_clear(loopex_t *s, Voice *v);   /* defined with the undo history, below */
static inline double dyn_thr(loopex_t *s){   /* Sense: -60 .. -6 dBFS; pow() only when Sense moves */
    if(s->dynSense!=s->dynSenseCache){ s->dynThrCache=pow(10.0,(-60.0+54.0*(double)s->dynSense)/20.0); s->dynSenseCache=s->dynSense; }
    return s->dynThrCache; }
static const double DYN_BEATS[8]={0.25,0.5,1.0,2.0,4.0,8.0,16.0,32.0};   /* 1/16 .. 8 bars (4/4) */
static inline int dyn_size_raw(const loopex_t *s){ return s->sync?s->dynSizeS:s->dynSize; }   /* each mode keeps its own Size (SYNC default 1 bar) */
static inline int dyn_size_idx(const loopex_t *s){ int i=dyn_size_raw(s); if(i<0)i=0; if(i>=8)i=4; return i; }   /* Free has no length: where one is needed (Clock), it means 1 bar */
static int dyn_size_samples(const loopex_t *s){
    const double *beats=DYN_BEATS;
    int i=dyn_size_idx(s);
    double n=punch_beat()*beats[i]; if(n>(double)LOOP_SAMPLES)n=(double)LOOP_SAMPLES; return (int)n;
}
static int dyn_sustain_samples(const loopex_t *s){
    double k=(double)s->dynSustain; if(k>=0.99) return 0;                 /* top of the knob = hold forever */
    if(s->sync){ double bars=floor(pow(64.0,k)+0.5); if(bars<1.0)bars=1.0; return (int)(bars*4.0*60.0*SR/(s->bpm>20.0?s->bpm:120.0)); }   /* SYNC: 1 .. 64 bars */
    return (int)(SR*pow(60.0,k));                                          /* 1 s .. 60 s, log */
}
static inline int undo_holds(loopex_t *s, int vi){ int q=atomic_load(&s->undoReq); return q>0 && (vi<0 || s->hist[q-1].track==vi); }
static void dyn_start(loopex_t *s, int preroll){
    /* Never while the session worker owns the pads: a load empties them and fills their buffers, a clone
     * copies into one, a save reads them - a capture would write the same buffer from this thread. */
    if(atomic_load(&s->sio.request)||atomic_load(&s->sio.busy)||atomic_load(&s->sio.applyState)) return;
    int sel=s->dynBase; if(sel<0||sel>=NUM_VOICES)sel=0;   /* anchored: selecting or tapping pads doesn't move the range */
    int spread=s->dynSpread; if(spread<1)spread=1; if(spread>NUM_VOICES)spread=NUM_VOICES;
    int t=-1, filled=0;
    for(int k=0;k<spread;k++){ int slot=(s->dynCursor+k)%spread; int ci=(sel+slot)%NUM_VOICES; Voice *v=&s->voice[ci];
        if(v->muted||v->armed||v->state==VS_RECORDING||v->state==VS_OVERDUBBING||undo_holds(s,ci)) continue;
        if(v->loopLen>0 && !s->dynOverwrite && !v->dynSpent){ filled=1; continue; }   /* holds a loop: not without permission (a capture whose Sustain ran out is fair game) */
        t=ci; s->dynCursor=slot; break; }
    if(t<0){ if(filled){ s->dynWait=1; s->dynFull=1; } return; }         /* full: park, and let the UI ask */
    Voice *v=&s->voice[t];
    /* Only the LATEST capture stays undoable: a running sampler would otherwise flush the player's own
     * undo steps. If the top of the history is still the previous capture, drop it. */
    while(s->histN>0){ int ti=(s->histTop-1+UNDO_N)%UNDO_N; UndoRec *tr=&s->hist[ti]; if(!tr->dyn||tr->type==UR_PENDING) break;
        tr->type=UR_NONE; s->histTop=ti; s->histN--; }
    s->histGroup++; s->dynGroup=s->histGroup;
    { int before=s->histTop; loop_clear(s,v); if(s->histTop!=before) s->hist[(s->histTop-1+UNDO_N)%UNDO_N].dyn=1; }   /* histTop, not histN: histN stops counting once the ring is full */   /* what was there is replaced - and Undo has it */
    v->state=VS_RECORDING; v->loopLen=0; v->recHead=0; v->disintGen=0; v->dynDie=0; v->dynSpent=0; wear_zero(v);
    if(preroll){ int r=s->dynPreW;                                          /* oldest sample first */
        for(int i=0;i<DYN_PRE;i++){ v->bufferL[i]=s->dynPreL[r]; v->bufferR[i]=s->dynPreR[r]; r++; if(r>=DYN_PRE)r=0; }
        v->recHead=DYN_PRE; }
    int free_=(s->dynMode==3||(dyn_size_raw(s)>=8&&s->dynMode!=6));             /* Phrase, or Size = Free (not Clock: it needs a length): run until quiet */
    s->dynFree=free_; s->dynRecLeft = free_ ? -1 : dyn_size_samples(s)-v->recHead; if(!free_ && s->dynRecLeft<64) s->dynRecLeft=64;
    s->dynRecVoice=t; s->dynQuiet=0; s->dynRounded=0; v->recBpm=s->bpm; v->tempoSm=1.0; v->syncPend=0; s->dynCount++; s->dynLastPad=t; s->dynCapPeak=0.0; s->dynCapArmed=0;
}
static void dyn_finish(loopex_t *s){
    Voice *v=&s->voice[s->dynRecVoice];
    /* SYNC (not Clock, whose captures already are grid lengths): round the capture to whole bars -
     * keep capturing to the bar line, or trim - and bring it in on the next bar. */
    if(s->sync && s->dynMode!=6 && s->dynFree && v->state==VS_RECORDING && !s->dynRounded){   /* only Free captures: a set Size is on the grid already */ int t=sync_round_len(s,v->recHead);
        if(t>v->recHead){ s->dynRounded=1; s->dynRecLeft=t-v->recHead; return; } v->recHead=t; }
    s->dynRounded=0;
    if(v->state==VS_RECORDING){ v->loopLen=v->recHead; v->playHead=0; v->playPhase=0.0; v->state=VS_PLAYING;
        if(s->sync && s->dynMode!=6 && s->dynFree){ v->state=VS_PAUSED; v->syncPend=2; }
        if(s->dynError>0.001f){ int g=s->histGroup; s->histGroup=s->dynGroup; undo_settings(s,v); s->hist[(s->histTop-1+UNDO_N)%UNDO_N].dyn=1; s->histGroup=g; voice_randomize(v,(double)s->dynError); }
        v->dynDie=dyn_sustain_samples(s); }
    s->dynRecVoice=-1; s->dynHold=(int)(SR*0.05); s->dynArmed=0;
    int spread=s->dynSpread; if(spread<1)spread=1; s->dynCursor=(s->dynCursor+1)%spread;
}
/* Per sample, on the finished input, before the record loop. */
static inline void dyn_sample(loopex_t *s, int16_t inSL, int16_t inSR){
    double a=(double)(abs(inSL)>abs(inSR)?abs(inSL):abs(inSR))/32768.0;
    s->dynEnvF+=(a>s->dynEnvF)?(a-s->dynEnvF)*0.2:(a-s->dynEnvF)*0.0005;   /* ~0.1 ms up, ~45 ms down */
    s->dynEnvS+=(a-s->dynEnvS)*0.00008;                                       /* ~280 ms running level */
    if(s->dynHold>0)s->dynHold--;
    double thr=dyn_thr(s);
    /* Clock: boundaries come from Move's MIDI clock when it runs (on the beat; on the bar if Loopex
     * saw Start), else from a free-running counter. Either way it keeps counting WHILE a capture
     * records - it used to freeze, so 'every bar' was really every other bar. A boundary closes the
     * running capture and opens the next. */
    if(s->dynMode==6){ int boundary=0;
        if(s->sync){ double per=DYN_BEATS[dyn_size_idx(s)]; long ci=(long)floor(s->beatPos/per); if(ci!=s->dynClkIdx){ if(s->dynClkIdx!=-1) boundary=1; s->dynClkIdx=ci; } }   /* SYNC: the shared grid */
        else if(s->clkAge<(int)(SR*0.5)){ if(s->clkFire){ s->clkFire=0; boundary=1; } }
        else if(--s->dynClockLeft<=0){ s->dynClockLeft=dyn_size_samples(s); if(s->dynClockLeft<64)s->dynClockLeft=64; boundary=1; }
        if(boundary){ if(s->dynRecVoice>=0) dyn_finish(s);
            if(!s->dynWait && s->inSource!=10 && s->dynEnvS>thr*0.1) dyn_start(s,0);
            return; } }
    if(s->dynRecVoice>=0){
        Voice *v=&s->voice[s->dynRecVoice]; int stop=0;
        if(v->state!=VS_RECORDING) stop=1;                                     /* the player took the pad back */
        else if(s->dynRecLeft>0){ if(--s->dynRecLeft<=0 && (s->dynMode!=6||s->dynRounded)) stop=1; }   /* Clock captures end at the next boundary */
        else { if(a>s->dynCapPeak) s->dynCapPeak=a;
               /* Free / Phrase: 200 ms of quiet ends it, after at least 100 ms. In Onset mode Sense is a
                * contrast, not a level, so 'quiet' is 20 dB under the capture's own peak instead. */
               double q=(s->dynMode==2)?s->dynCapPeak*0.1:thr*0.3;
               if(a<q) s->dynQuiet++; else s->dynQuiet=0;
               if(s->dynMode==2){   /* the next hit ends this capture and starts the next one, pre-roll and all */
                   if(!s->dynCapArmed){ if(s->dynEnvF<s->dynEnvS*1.2+1e-4) s->dynCapArmed=1; }
                   else if(s->dynEnvF-s->dynEnvS*2.0>thr && v->recHead>=(int)(SR*0.1)){ dyn_finish(s); if(s->dynRecVoice<0) dyn_start(s,1); return; } }   /* not while SYNC is rounding it */
               /* Phrase is a SENTENCE: gaps under 400 ms don't end it and it lasts at least 1 s. */
               int gap=(s->dynMode==3)?(int)(SR*0.4):(int)(SR*0.2), minLen=(s->dynMode==3)?(int)SR:(int)(SR*0.1);
               if(s->dynQuiet>=gap && v->recHead>=minLen) stop=1; }
        if(v->recHead>=LOOP_SAMPLES-1) stop=1;
        if(stop) dyn_finish(s);
        return;
    }
    if(s->dynHold>0||s->dynWait) return;
    if(s->inSource==10) return;   /* InSrc = Self: the sampler would capture its own playback, forever */
    int trig=0;
    switch(s->dynMode){
        case 1: case 3:   /* Level / Phrase: cross the threshold, re-arm once it fell to half */
            if(!s->dynArmed){ if(s->dynEnvF<thr*0.5) s->dynArmed=1; } else if(s->dynEnvF>thr) trig=1; break;
        case 2:           /* Onset: the fast envelope jumps well above the running level */
            if(!s->dynArmed){ if(s->dynEnvF<s->dynEnvS*1.2+1e-4) s->dynArmed=1; } else if(s->dynEnvF-s->dynEnvS*2.0>thr) trig=1; break;
        case 6: break;    /* Clock: handled above, on the boundaries */
        default: break;   /* Pitch / Novelty: analysis on the worker, next release */
    }
    if(trig) dyn_start(s, trig==1);                                            /* Clock captures start on the beat, no pre-roll */
}
/* ---- SYNC helpers ----------------------------------------------------------------------------- */
static inline double sync_beatS(const loopex_t *s){ double b=s->bpm; if(b<20.0)b=120.0; return 60.0*SR/b; }   /* samples per beat, now */
static inline double loop_beatS(const loopex_t *s, const Voice *v){ double b=(v->recBpm>1.0)?v->recBpm:s->bpm; if(b<20.0)b=120.0; return 60.0*SR/b; }   /* in the loop's own buffer */
/* A tap-close in SYNC: round the take to whole bars (a take under 3/4 bar: to whole beats, at least 1).
 * Rounded up -> keep recording to the bar line; rounded down -> trim. */
static int sync_round_len(const loopex_t *s, int L){
    double bs=sync_beatS(s), bar=4.0*bs; double t;
    if((double)L>=bar*0.75) t=floor((double)L/bar+0.5)*bar; else { t=floor((double)L/bs+0.5); if(t<1.0)t=1.0; t*=bs; }
    if(t>(double)LOOP_SAMPLES) t=floor((double)LOOP_SAMPLES/bar)*bar; if(t<bs)t=bs;
    return (int)(t+0.5);
}
/* Start a take now, with the last `late` samples of input as its head (a tap that came just AFTER the beat). */
static void sync_rec_begin(loopex_t *s, Voice *v, int late){
    v->state=VS_RECORDING; v->recHead=0; v->loopLen=0; v->disintGen=0; v->recTarget=0; v->syncPend=0; v->recBpm=s->bpm; v->tempoSm=1.0; wear_zero(v);
    if(late>0){ if(late>DYN_PRE-1)late=DYN_PRE-1; int r=(s->dynPreW-late+DYN_PRE)%DYN_PRE;
        for(int i=0;i<late;i++){ v->bufferL[i]=s->dynPreL[r]; v->bufferR[i]=s->dynPreR[r]; r++; if(r>=DYN_PRE)r=0; } v->recHead=late; }
}
/* Beat / bar events of the grid; also flushes anything pending when SYNC is switched off. */
static void sync_events(loopex_t *s, int beat, int bar){
    for(int i=0;i<NUM_VOICES;i++){ Voice *v=&s->voice[i]; if(!v->syncPend) continue;
        if(v->syncPend==1 && (beat||!s->sync)){ if(v->state==VS_EMPTY) sync_rec_begin(s,v,0); else v->syncPend=0; }
        else if(v->syncPend==2 && (bar||!s->sync)){ v->syncPend=0; if(v->state==VS_PAUSED&&v->loopLen>0){ v->state=VS_PLAYING; v->retrigPend=1; } } }
    if(s->startEvt){ s->startEvt=0;   /* Move pressed Play: every playing loop from Start, on bar 1 (crossfaded) */
        if(s->sync) for(int i=0;i<NUM_VOICES;i++){ Voice *v=&s->voice[i]; if(v->state==VS_PLAYING&&v->loopLen>0) v->retrigPend=1; } }
}
/* Undo a clear: the buffer was never wiped, so restore length + playback. */
static inline void voice_unclear(Voice *v) {
    if(v->state==VS_EMPTY && v->savedLoopLen>0){ v->loopLen=v->savedLoopLen; v->playHead=0; v->playPhase=0.0; v->state=VS_PLAYING; }
}

static void loop_clear(loopex_t *s, Voice *v){ undo_audio(s,v); voice_clear(v); }
static void loop_reset(loopex_t *s, Voice *v){   /* settings back to factory; audio and transport stay */
    undo_settings(s,v);
    VoiceState st=v->state; int len=v->loopLen, hd=v->playHead; double ph=v->playPhase; int mu=v->muted;
    voice_defaults(v); v->state=st; v->loopLen=len; v->playHead=hd; v->playPhase=ph; v->muted=mu;
}
/* Undo: pop the newest gesture (every record of its group). Audio and settings restore on
 * the callback (a pointer swap / a field copy); an overdub restore is a big copy, so the
 * worker does it and the record is marked PENDING until then. */
/* An overdub undo is written back by the sio worker, which may be busy (a save, a load) for seconds. Until it
 * has, nothing may touch that pad's audio: a new overdub, a clear or another Undo would be overwritten by the
 * old samples when the worker finally runs. */
static void undo_pop(loopex_t *s){
    if(undo_holds(s,-1)){ snprintf(s->undoMsg,sizeof s->undoMsg,"undo busy - try again"); return; }
    while(s->histN>0 && s->hist[(s->histTop-1+UNDO_N)%UNDO_N].type==UR_NONE){ s->histTop=(s->histTop-1+UNDO_N)%UNDO_N; s->histN--; }
    if(s->histN<=0){ snprintf(s->undoMsg,sizeof s->undoMsg,"nothing to undo"); return; }
    int g=s->hist[(s->histTop-1+UNDO_N)%UNDO_N].group, done=0; s->undoMsg[0]=0;
    while(s->histN>0){
        int i=(s->histTop-1+UNDO_N)%UNDO_N; UndoRec *r=&s->hist[i];
        if(r->type==UR_NONE){ s->histTop=i; s->histN--; if(!done&&s->histN>0) g=s->hist[(s->histTop-1+UNDO_N)%UNDO_N].group; continue; }   /* a retired / restored slot is not a gesture */
        if(r->group!=g) break;
        Voice *v=&s->voice[r->track]; const char *what="";
        switch(r->type){
        case UR_AUDIO:{ int16_t *tL=v->bufferL,*tR=v->bufferR; v->bufferL=r->bufL; v->bufferR=r->bufR; r->bufL=tL; r->bufR=tR;
            v->state=(r->state==VS_RECORDING||r->state==VS_OVERDUBBING)?VS_PLAYING:r->state; v->playPhase=r->playPhase; v->playHead=r->playHead;
            v->armed=0; v->recHead=0; v->dynDie=0; v->dynSpent=0; v->syncPend=0; v->recTarget=0; __atomic_store_n(&v->loopLen,r->len,__ATOMIC_RELEASE); if(r->hasSet) settings_put(v,&r->set); wear_restore(r,v); what="audio"; r->type=UR_NONE; break; }
        case UR_SETTINGS: settings_put(v,&r->set); wear_restore(r,v); what="settings"; r->type=UR_NONE; break;
        case UR_OVERDUB:
            if(v->loopLen==r->len && r->count>0 && !atomic_load(&s->undoReq)){ if(v->state==VS_OVERDUBBING)v->state=VS_PLAYING; if(s->odRec==i)s->odRec=-1;
                r->type=UR_PENDING; atomic_store(&s->undoReq,i+1); what="overdub"; }
            else { what="overdub (gone)"; r->type=UR_NONE; }
            break;
        default: r->type=UR_NONE; break;
        }
        s->histTop=i; s->histN--; done++;
        if(done==1) snprintf(s->undoMsg,sizeof s->undoMsg,"T%d %s",r->track+1,what);
    }
    if(done>1) snprintf(s->undoMsg,sizeof s->undoMsg,"%d pads",done);
}
/* ---- Seed glitch (Smack-style): a seeded permutation of the loop's slices +
 * per-slice reverse. The knob IS the seed — turning it re-rolls the pattern; the
 * value also sets slice count (2/4/8/16). Applied as a read-position remap in
 * voice_render (loop timing preserved), declicked by the scatter crossfade. */
static void glitch_regen(Voice *v){
    float g=v->glitch; int n = (g<0.25f)?2 : (g<0.5f)?4 : (g<0.75f)?8 : 16;
    v->glN=n; v->glLastSlice=-1;
    for(int i=0;i<n;i++){ v->glOrder[i]=i; v->glRev[i]=0; }
    uint32_t r=(uint32_t)(g*997.0f)*2654435761u+12345u;   /* seed from knob value */
    for(int i=n-1;i>0;i--){ r=1664525u*r+1013904223u; int j=(int)((r>>16)%(uint32_t)(i+1));
        int t=v->glOrder[i]; v->glOrder[i]=v->glOrder[j]; v->glOrder[j]=t; }
    for(int i=0;i<n;i++){ r=1664525u*r+1013904223u; v->glRev[i]=((r>>20)&1u)?1:0; }
    v->glKnobCache=g;
}

/* ---- Master Compressor (Logical4-inspired) ---- */
static inline void master_comp(double *l, double *r, double amt, double *envL, double *envR) {
    if(amt<0.005)return;double det=fmax(fabs(*l),fabs(*r));
    static double atkC=0.0,relC=0.0; if(atkC==0.0){atkC=exp(-1.0/(SR*0.003));relC=exp(-1.0/(SR*0.15));}  /* SR-constant: compute once */
    double env=fmax(*envL,*envR);env=(det>env)?atkC*env+(1.0-atkC)*det:relC*env+(1.0-relC)*det;
    *envL=*envR=env;double thDb=-6.0-amt*18.0,db=20.0*log10(env+1e-12);
    double ratio=2.0+amt*6.0;
    if(db>thDb){double gr=(db-thDb)*(1.0-1.0/ratio);
        double gain=pow(10.0,-gr/20.0); double w=(amt<0.05)?amt/0.05:1.0; gain=1.0+(gain-1.0)*w; *l*=gain;*r*=gain;}
    /* Makeup gain: compensate for gain reduction */
    double mk=(amt<0.05)?amt/0.05:1.0;   /* fade the makeup in: no level step when the knob leaves 0 */
    double makeupDb=(0.0-thDb)*(1.0-1.0/ratio)*0.5*mk;
    /* makeup depends on amt only: table it (pow() per sample on up to 16 voices was one of the
     * two costs that put Rnd All at 90% CPU). Filled once, on the callback, 65 pow calls. */
    static double mkTab[65]; static int mkInit=0;
    if(!mkInit){ for(int i=0;i<=64;i++){ double a_=i/64.0, th_=-6.0-a_*18.0, ra_=2.0+a_*6.0, w_=(a_<0.05)?a_/0.05:1.0; mkTab[i]=pow(10.0,((0.0-th_)*(1.0-1.0/ra_)*0.5*w_)/20.0); } mkInit=1; }
    (void)makeupDb; int mi=(int)(amt*64.0+0.5); if(mi<0)mi=0; if(mi>64)mi=64; double makeup=mkTab[mi];*l*=makeup;*r*=makeup;
}

/* ---- Punch-in FX engine (master insert) ---- */
static inline float ring_read(const float *ring, double pos){   /* Hermite: grains and the slice/pitch mechs read this at fractional rates */
    while(pos<0)pos+=PUNCH_BUF; while(pos>=PUNCH_BUF)pos-=PUNCH_BUF;
    int i0=(int)pos; double f=pos-(double)i0;
    int im1=i0-1; if(im1<0)im1+=PUNCH_BUF;
    int i1=i0+1; if(i1>=PUNCH_BUF)i1-=PUNCH_BUF;
    int i2=i1+1; if(i2>=PUNCH_BUF)i2-=PUNCH_BUF;
    return (float)lb_hermite((double)ring[im1],(double)ring[i0],(double)ring[i1],(double)ring[i2],f);
}
static inline float buf_read(const float *b, double pos, int n){   /* Hermite: the Shimmer/Oct delay-line shifter reads this */
    while(pos<0)pos+=n; while(pos>=n)pos-=n;
    int i0=(int)pos; double f=pos-(double)i0;
    int im1=i0-1; if(im1<0)im1+=n;
    int i1=i0+1; if(i1>=n)i1-=n;
    int i2=i1+1; if(i2>=n)i2-=n;
    return (float)lb_hermite((double)b[im1],(double)b[i0],(double)b[i1],(double)b[i2],f);
}
#define PRND(r) ((lb_rand(&(r))*0.5)+0.5)   /* 0..1 */
/* Synced autopan: `ph` is the effect's own cycle phase (0..1), so the image
 * swings in time with the repeat/grain rate. Equal-power, with a little makeup. */
static inline void punch_autopan(double ph, double depth, double *l, double *r){
    double a=0.5+0.5*sin(TWOPI*ph)*depth;               /* 0..1 position */
    double gl=cos(a*0.5*M_PI)*1.2, gr=sin(a*0.5*M_PI)*1.2;
    *l*=gl; *r*=gr;
}
static inline double punch_beat(void){
    double bpm=(g_host&&g_host->get_bpm)?(double)g_host->get_bpm():120.0; if(bpm<20.0)bpm=120.0;
    return SR*60.0/bpm;
}
/* The order the Palette effects are SHOWN and TURNED in (0.9.6): tone and dynamics, drive, modulation, pitch
 * and frequency, lo-fi, delays, textures, reverbs. The engine keeps its own ids (palette_fx.c PFX_*); the
 * sends are saved by name, and the PalFX punch knob is a position in THIS list (pfx_pos_id). */
static const char *const PFX_ORDER[PFX_NUM]={"Off","Filter","Squash","Swell","Sweeten","Drive","Fuzz","Fold","Howl",
    "Tremolo","Vibrato","Doubler","Phaser","Pitch","Shift","Ring","Cassette","Interference","Broken",
    "Cascade","Reels","Afterimage","Reverse","Collage","Tunnel","Space","Bloom","Halo","Resonate","Plate","Quartz","Prism","Veil"};
/* Older lists: a stored PalFX position is re-placed by name on load. 0.9.6 (30 entries, state marker pfxo=1),
 * and a 0.9.7 dev build before Tunnel (32 entries, pfxo=2). */
static const char *const PFX_ORDER_096[30]={"Off","Filter","Squash","Swell","Sweeten","Drive","Fuzz","Fold","Howl",
    "Tremolo","Vibrato","Doubler","Phaser","Pitch","Shift","Ring","Cassette","Interference","Broken",
    "Cascade","Reels","Reverse","Collage","Space","Bloom","Halo","Plate","Quartz","Prism","Veil"};
static const char *const PFX_ORDER_097A[32]={"Off","Filter","Squash","Swell","Sweeten","Drive","Fuzz","Fold","Howl",
    "Tremolo","Vibrato","Doubler","Phaser","Pitch","Shift","Ring","Cassette","Interference","Broken",
    "Cascade","Reels","Afterimage","Reverse","Collage","Space","Bloom","Halo","Resonate","Plate","Quartz","Prism","Veil"};
static float pfx_pos_from(float v, const char *const *list, int cnt){ int p=(int)(v*(float)(cnt-1)+0.5f); if(p<0)p=0; if(p>cnt-1)p=cnt-1;
    for(int q=0;q<PFX_NUM;q++) if(strcmp(PFX_ORDER[q],list[p])==0) return (float)q/(float)(PFX_NUM-1);
    return 0.0f; }
static int pfxOrdId[PFX_NUM], pfxIdPos[PFX_NUM], pfxOrdReady, pfxRingId=-1;
static void pfx_order_init(void){
    if(pfxOrdReady) return;
    for(int p=0;p<PFX_NUM;p++){ int id=0; for(int i=0;i<PFX_NUM;i++) if(strcmp(pfx_name(i),PFX_ORDER[p])==0){ id=i; break; }
        pfxOrdId[p]=id; pfxIdPos[id]=p; if(strcmp(PFX_ORDER[p],"Ring")==0) pfxRingId=id; }
    pfxOrdReady=1;
}
static inline int pfx_pos_id(float v){ int p=(int)(v*(float)(PFX_NUM-1)+0.5f); if(p<0)p=0; if(p>=PFX_NUM)p=PFX_NUM-1; return pfxOrdId[p]; }

/* SYNC note values, in beats: 1/32 .. 2 bars, triplets included. */
static const double NV_B[11]={0.125,1.0/6.0,0.25,1.0/3.0,0.5,2.0/3.0,1.0,4.0/3.0,2.0,4.0,8.0};
/* The note value nearest b (in log - so 1/8T sits between 1/16 and 1/8), no longer than maxB. */
static double nv_snap(double b, double maxB){
    double best=NV_B[0], bd=1e9;
    for(int i=0;i<11;i++){ if(NV_B[i]>maxB*1.0001 && i>0) break; double e=fabs(log2(NV_B[i]/b)); if(e<bd){ bd=e; best=NV_B[i]; } }
    return best;
}
/* Reverse's constant-power loop overlaps XF = min(el/4, 1024) samples, so it repeats every hop = el-XF.
 * rev_el gives the slice whose hop is exactly `per` samples - so in SYNC the reversals land on the grid. */
static inline double rev_el(double per){ return (per/3.0<=1024.0)?per*4.0/3.0:per+1024.0; }
static inline double rev_hop(double el){ double XF=el*0.25; if(XF>1024.0)XF=1024.0; return el-XF; }
/* Pressure as n steps, with hysteresis so a pad resting on a boundary can't flutter between two. */
static inline int press_step(int *st, double press, int n){
    double x=press*(double)n; int k=*st;
    if(x>(double)k+1.15||x<(double)k-0.15) k=(int)x;
    if(k<0)k=0; if(k>n-1)k=n-1; *st=k; return k;
}
/* Slice geometry for the slice-based mechs (REPEAT / REVERSE / GLIDE / CHOP). *full = the grid unit the slice
 * repeats on (Reverse: its hop). In SYNC the Rate / Len knob lands on note values, triplets included. */
static double punch_slice_len(const loopex_t *s, const PunchDef *d, const float *P, double beat, double *full){
    double sl;
    if(d->mech==PM_REVERSE)      sl=beat*(0.25+(double)P[0]*1.75);
    else if(d->mech==PM_CHOP)    sl=beat/(double)(1<<(int)((double)P[0]*3.99));
    else if(d->mech==PM_GLIDE)   sl=beat/4.0*pow(4.0,((double)P[0]-0.5)*2.0);
    else                         sl=beat/d->param*pow(4.0,((double)P[0]-0.5)*2.0);   /* REPEAT */
    double capB=(double)(PUNCH_BUF/2)/beat, fu;
    if(s->sync && d->mech==PM_REVERSE){ double per=nv_snap(sl/beat,capB)*beat; while(rev_el(per)>(double)(PUNCH_BUF/2) && per>beat*0.125) per*=0.5;
        sl=rev_el(per); fu=per; }
    else if(s->sync && d->mech!=PM_CHOP){ sl=nv_snap(sl/beat,capB)*beat; fu=sl; }   /* Chop is on the grid already (1/4 .. 1/32) */
    else fu=(d->mech==PM_REVERSE)?rev_hop(sl):sl;
    if(sl<256.0)sl=256.0; if(sl>PUNCH_BUF/2)sl=PUNCH_BUF/2;
    if(full)*full=fu;
    return sl;
}
/* Cut the slice to repeat: the last sliceLen samples of the ring (`written`: this sample is in it already). */
static void punch_slice_arm(loopex_t *s, PunchSlot *ps, const PunchDef *d, const float *P, double beat, int written){
    double sl=ps->sliceLen; int end=ps->w+(written?1:0);
    int st=((end-(int)sl)%PUNCH_BUF+PUNCH_BUF)%PUNCH_BUF; ps->sliceStart=(double)st;
    ps->readPhase=(d->mech==PM_REVERSE)?((s->sync?rev_hop(sl):sl)-1.0):0.0;   /* SYNC: the first reversal is one hop, like the rest */
    ps->elCur=0.0; ps->runT=0.0;
    if(d->mech==PM_CHOP){
        /* Onset: the loudest moment in the last beat becomes the hit we chop. */
        int span=(int)beat; if(span>PUNCH_BUF-64)span=PUNCH_BUF-64; int best=0; float pk=0.0f;
        for(int j=0;j<span;j+=32){ int ix=(end-1-j+PUNCH_BUF)%PUNCH_BUF; float a=ps->ringL[ix]; if(a<0)a=-a; if(a>pk){pk=a;best=j;} }
        int st2=(end-1-best-160+PUNCH_BUF)%PUNCH_BUF; ps->sliceStart=(double)st2;   /* 160-sample pre-roll */
        ps->chopIdx=(int)((double)P[1]*(NUM_CHOP_PAT-0.01)); if(ps->chopIdx<0)ps->chopIdx=0; if(ps->chopIdx>=NUM_CHOP_PAT)ps->chopIdx=NUM_CHOP_PAT-1;
    }
}
/* Start a slot on effect idx, using that effect's stored params (s->punchParams[idx]). */
static void punch_slot_start(loopex_t *s, PunchSlot *ps, int idx){
    ps->idx=idx; ps->env=0.0; ps->releasing=0; ps->restartPend=0; const PunchDef *d=&PUNCH_DEFS[idx]; float *P=s->punchParams[idx];
    memcpy(ps->pSm,P,sizeof ps->pSm);   /* no glide on engage: start at the pad's values */
    ps->elCur=0.0; ps->sliceStartT=-1.0; ps->pressSm=0.0; ps->dPow=ps->wPow=0.0; ps->mkGain=1.0;
    ps->dblW=0; ps->dblHold=(int)(SR*0.02); ps->dblPh=0.0; ps->dblGain=0.0f; memset(ps->dblBuf,0,sizeof ps->dblBuf);
    double beat=punch_beat();
    if(ps->gRng==0)ps->gRng=0x1234567u+(uint32_t)idx*2654435761u;
    ps->gridWait=0; ps->pStep=0; ps->liveMix=0.0; ps->inL=ps->inR=0.0; ps->runT=0.0; ps->gCell=0; ps->gUnit=0.0;
    if(s->sync&&(d->mech==PM_MOSAIC||d->mech==PM_STRUM)) ps->gridWait=1;   /* SYNC: live until the first grid line */
    if(d->mech==PM_REPEAT||d->mech==PM_REVERSE||d->mech==PM_GLIDE||d->mech==PM_CHOP){
        double full, sl=punch_slice_len(s,d,P,beat,&full);
        ps->sliceLen=sl; ps->fullT=full;
        ps->glRate=1.0; ps->glCycle=0; ps->chopStep=0;
        if(s->sync){   /* SYNC: live audio until the next grid line, then the slice that just played repeats ON the grid.
                        * (The ring keeps recording while it waits - punch_holds_ring.) */
            double off=fmod(s->beatPos*beat,full); if(off<0.0)off+=full;
            ps->gridWait=(int)(full-off); if(ps->gridWait<1)ps->gridWait=1; ps->liveMix=1.0; ps->readPhase=0.0; ps->elCur=0.0; }
        else punch_slice_arm(s,ps,d,P,beat,0);
    }
    else if(d->mech==PM_PALETTE){ memset(ps->poutL,0,sizeof ps->poutL); memset(ps->poutR,0,sizeof ps->poutR); }
    else if(d->mech==PM_PITCH){ ps->readPhase=2048.0; }   /* mid-window delay (2-head shifter) */
    else if(d->mech==PM_HAZE||d->mech==PM_STRETCH||d->mech==PM_MOSAIC||d->mech==PM_SMEAR||d->mech==PM_STRUM){
        for(int i=0;i<PUNCH_GRAINS;i++)ps->gAct[i]=0; ps->gSched=1e12; ps->gIdx=0; ps->gPrime=1; ps->stGrid=(double)ps->w-4000.0;
        memset(ps->shL,0,sizeof ps->shL); memset(ps->shR,0,sizeof ps->shR); ps->shW=0; ps->shR1=0.0; }   /* clear the Stretch doubler ring */   /* gSched primed: no wait before the first grain */
    else if(d->mech==PM_SHIMMER){ ps->shR1=2048.0; ps->shFbL=ps->shFbR=0.0; ps->shW=0; ps->shFill=0;
        ps->shDcXL=ps->shDcYL=ps->shDcXR=ps->shDcYR=0.0f;
        memset(ps->shL,0,sizeof ps->shL); memset(ps->shR,0,sizeof ps->shR); }   /* stale buffer = burst/click on engage */
}
/* Re-tune slice geometry WITHOUT restarting the slot (keeps env + relative phase),
 * so turning Rate on a held effect no longer re-triggers it and clicks. */
static void punch_slot_retune(loopex_t *s, PunchSlot *ps, int idx){
    const PunchDef *d=&PUNCH_DEFS[idx]; float *P=s->punchParams[idx];
    if(d->mech!=PM_REPEAT&&d->mech!=PM_REVERSE&&d->mech!=PM_GLIDE&&d->mech!=PM_CHOP) return;
    double full, sl=punch_slice_len(s,d,P,punch_beat(),&full);
    ps->sliceLen=sl; ps->fullT=full;   /* elCur picks this up at the next wrap (the slice edge is faded there) */
    if(ps->gridWait>0) return;   /* not armed yet: it cuts the new length on the grid line */
    /* the ring is frozen while a slice mech holds, so w is still the capture end: end-anchored re-cut */
    if(d->mech!=PM_CHOP){ int st=(((int)ps->w-(int)sl)%PUNCH_BUF+PUNCH_BUF)%PUNCH_BUF; ps->sliceStartT=(double)st; }
}
/* One sample into a slot's ring: track attacks. Fast follower 1 ms up / 50 ms down, slow 150 / 600 ms;
 * an attack = fast well above slow (and above a floor), then 90 ms deaf and re-armed only once the fast
 * one has fallen back near the slow one (no double hit on a long attack). Stored 8 ms early: the follower
 * reports a soft note 3-6 ms late, and a pluck-shaped stroke spends its first 4 ms rising. */
static inline void punch_onset(PunchSlot *ps, double xl, double xr){
    float x=(float)fabs(xl), y=(float)fabs(xr); if(y>x)x=y;
    ps->onF+=(x>ps->onF?0.0224f:4.5e-4f)*(x-ps->onF);
    ps->onS+=(x>ps->onS?1.5e-4f:3.8e-5f)*(x-ps->onS);
    if(ps->onF<1e-12f)ps->onF=0.0f; if(ps->onS<1e-12f)ps->onS=0.0f;   /* no denormal tails */
    ps->wc++;
    if(ps->onRef>0){ if(--ps->onRef==0)ps->onRef=-1; return; }
    if(ps->onRef<0){ if(ps->onF<1.25f*ps->onS)ps->onRef=0; else return; }   /* re-arm once the hit has fallen back */
    if(ps->onF>0.010f && ps->onF>1.6f*ps->onS+0.002f){
        ps->onHead=(ps->onHead+PUNCH_ONS-1)%PUNCH_ONS; ps->onAt[ps->onHead]=ps->wc-353;
        if(ps->onN<PUNCH_ONS)ps->onN++; ps->onRef=(int)(0.09*SR); }
}
/* Slice mechs and a frozen Stretch read a snapshot: the ring stops writing while they
 * hold, so a loop held longer than the 2 s ring is never overwritten under the head. */
static inline int punch_holds_ring(const loopex_t *s, const PunchSlot *ps){
    if(ps->idx<0||ps->releasing||ps->gridWait>0) return 0;   /* SYNC wait: still recording the slice it will repeat */
    int m=PUNCH_DEFS[ps->idx].mech;
    if(m==PM_REPEAT||m==PM_REVERSE||m==PM_GLIDE||m==PM_CHOP) return 1;
    if(m==PM_STRETCH){ const float *P=s->punchParams[ps->idx]; return ((1.0-(double)P[0])*(1.0-ps->pressSm))<0.02; }
    return 0;
}
static void punch_on(loopex_t *s, int idx){
    if(idx<0||idx>=NUM_PUNCH)return;
    for(int i=0;i<NUM_PSLOTS;i++) if(s->pslot[i].idx==idx){ PunchSlot *ps=&s->pslot[i];   /* retrigger (also un-releases) */
        if(ps->releasing||ps->env<0.05){ punch_slot_start(s,ps,idx); } else ps->restartPend=1;   /* running: fade down first, restart in render */
        return; }
    for(int i=0;i<NUM_PSLOTS;i++) if(s->pslot[i].idx<0){ punch_slot_start(s,&s->pslot[i],idx); return; }      /* first free */
}
static void punch_off(loopex_t *s, int idx){
    for(int i=0;i<NUM_PSLOTS;i++) if(s->pslot[i].idx==idx){ s->pslot[i].releasing=1; return; }  /* fade out, freed in render */
}
/* per-block: set each active slot's tone LP coeffs from its effect's Tone param */
static void punch_prep(loopex_t *s){
    for(int i=0;i<NUM_PSLOTS;i++){ PunchSlot *ps=&s->pslot[i]; if(ps->idx<0)continue; float t=ps->pSm[2];
        if(t<0.98f){ double cut=500.0*pow(18000.0/500.0,(double)t); bq_set_lp(&ps->toneFilt,cut,0.707); } }
}

static void fxseq_init(FxSeq *f){ memset(f,0,sizeof *f); f->speed=1; f->len=16; f->gate=1.0f; f->swing=0.5f; f->pos=-1; f->pingDir=1; f->gateTimer=-1; f->rng=0x5eedf00du; f->lastTrig=1; }
static void fxseq_off_all(loopex_t *s){
    for(int p=0;p<NUM_PUNCH;p++) if(s->fx.seqHeld[p]){ s->fx.seqHeld[p]=0; if(!s->fx.userHeld[p]) punch_off(s,p); }
}
static int fxseq_peek(const FxSeq *f, int pos){   /* the step after `pos` in the current direction */
    int len=f->len<1?1:f->len;
    if(f->dir==1) return (pos-1+len)%len;
    if(f->dir==2){ int n=pos+f->pingDir; if(n>=len)n=len>1?len-2:0; if(n<0)n=len>1?1:0; return n; }
    return (pos+1)%len;
}
static void fxseq_next(FxSeq *f){
    int len=f->len<1?1:f->len;
    if(f->dir==3){ f->pos=(int)(PRND(f->rng)*len); if(f->pos>=len)f->pos=len-1; return; }
    if(f->dir==2){ int n=f->pos+f->pingDir; if(n>=len){ f->pingDir=-1; n=len>1?len-2:0; } if(n<0){ f->pingDir=1; n=len>1?1:0; } f->pos=n; return; }
    f->pos=fxseq_peek(f,f->pos<0?(f->dir==1?0:len-1):f->pos);
    if(f->pos>=len)f->pos=0;
}
static int fxseq_chance(FxSeq *f, FxStep *st){
    int c=st->chance, trig=1; st->cycles++;
    if(c>=1&&c<=9)      trig=(PRND(f->rng)<(double)c*0.1);
    else if(c==10)      trig=f->lastTrig;
    else if(c==11)      trig=((st->cycles-1)%2)==0;    /* Play 1 Skip 1 */
    else if(c==12)      trig=((st->cycles-1)%3)<2;     /* Play 2 Skip 1 */
    else if(c==13)      trig=((st->cycles-1)%2)==1;    /* Skip 1 Play 1 */
    f->lastTrig=trig; return trig;
}
static void fxseq_apply(loopex_t *s, int idx){
    FxSeq *f=&s->fx; FxStep *st=&f->st[idx];
    if(st->ext){ f->gateTimer=-1; return; }                     /* extension: the previous step keeps holding */
    int trig=(st->n>0)?fxseq_chance(f,st):0;
    uint8_t keep[NUM_PUNCH]; memset(keep,0,sizeof keep);
    if(trig) for(int k=0;k<st->n&&k<FXSEQ_MAXPADS;k++) keep[st->pad[k]&15]=1;
    for(int p=0;p<NUM_PUNCH;p++) if(f->seqHeld[p]&&!keep[p]){ f->seqHeld[p]=0; if(!f->userHeld[p]) punch_off(s,p); }
    if(trig) for(int k=0;k<st->n&&k<FXSEQ_MAXPADS;k++){ int p=st->pad[k]&15;
        memcpy(s->punchParams[p],st->lock[k],sizeof st->lock[k]); s->punchPress[p]=st->press[k];
        if(PUNCH_DEFS[p].mech==PM_PALETTE){ int id=pfx_pos_id(st->lock[k][0]);
            if(id!=s->punchFxId){ s->punchFxId=id; atomic_store(&s->fxSel[2],id); } }
        if(!f->userHeld[p]) punch_on(s,p);                        /* retriggers a running one, as a finger would */
        f->seqHeld[p]=1; }
    int nextExt=f->st[fxseq_peek(f,idx)].ext;
    f->gateTimer=(trig&&f->gate<0.99f&&!nextExt)?(int)((double)f->stepLen*(double)f->gate):-1;
}
static void fxseq_tick(loopex_t *s, int frames){
    FxSeq *f=&s->fx;
    if(f->restart){ f->restart=0; f->pos=-1; f->pingDir=1; f->counter=0; f->odd=0; f->gateTimer=-1; f->lastTrig=1;
        for(int i=0;i<FXSEQ_STEPS;i++) f->st[i].cycles=0; fxseq_off_all(s); }
    if(!f->run){ fxseq_off_all(s); return; }
    if(f->gateTimer>0){ f->gateTimer-=frames; if(f->gateTimer<=0){ f->gateTimer=-1; fxseq_off_all(s); } }
    if(s->sync){   /* SYNC: steps come from the bar grid (swing included); the free counter waits for ASYNC */
        double div=FXSEQ_DIV[f->speed], sw=((double)f->swing-0.5)*2.0, p=s->beatPos/(2.0*div); long m=(long)floor(p); double fr=p-(double)m;
        long idx=2*m+((fr>=(1.0+sw)*0.5)?1:0);
        if(f->syncIdx==-999999) f->syncIdx=idx;   /* entering SYNC: join the grid, no extra step */
        if(idx!=f->syncIdx){ f->syncIdx=idx; f->stepLen=(int)(punch_beat()*div); fxseq_next(f); fxseq_apply(s,f->pos); }
        f->counter=f->stepLen>0?f->stepLen:64; return; }
    f->syncIdx=-999999;
    f->counter-=frames;
    while(f->counter<=0){
        double sl=punch_beat()*FXSEQ_DIV[f->speed]; f->stepLen=(int)sl;
        fxseq_next(f); fxseq_apply(s,f->pos);
        double sw=((double)f->swing-0.5)*2.0; int even=(f->odd==0); f->odd^=1;   /* swing: even steps long, odd short */
        int d=(int)(sl*(even?(1.0+sw):(1.0-sw))); if(d<64)d=64; f->counter+=d;
    }
}

/* Spawn a grain in the shared pool. rate<0 reads backwards. Always returns a slot.
 * The pool used to be 4 deep and DROPPED the grain when full, which made Density and pad
 * pressure inert over most of their travel: Haze asks for dens*dur concurrent grains, up to
 * 168/s * 0.43 s = 72, so past ~18-38%% of the knob (depending on Size) nothing further
 * reached the ear. With a deeper pool the request is nearly always met; when it is not, steal
 * the grain nearest the end of its Hann window - it is already fading out, so replacing it is
 * the least audible choice, and density degrades smoothly instead of hitting a wall. */
static inline int punch_grain(PunchSlot *ps, double pos, double dur, double rate, double pan){
    int k=-1;
    for(int i=0;i<PUNCH_GRAINS;i++) if(!ps->gAct[i]){ k=i; break; }
    if(k<0){ double worst=-1.0;
        for(int i=0;i<PUNCH_GRAINS;i++){ double d=ps->gDur[i]; double w=(d>0.0)?ps->gAge[i]/d:1e9;
            if(w>worst){ worst=w; k=i; } } }
    if(k<0)k=0;
    ps->gAct[k]=1; ps->gAge[k]=0.0; ps->gDur[k]=dur; ps->gRate[k]=rate; ps->gPos[k]=pos;
    ps->gGl[k]=0.5*(1.0-pan); ps->gGr[k]=0.5*(1.0+pan); ps->gShp[k]=0; return k;
}
/* Sum the active grains (Hann windows). */
static inline void punch_grains_out(PunchSlot *ps, double *sl, double *sr){
    double l=0.0,r=0.0, wsq=0.0;
    for(int i=0;i<PUNCH_GRAINS;i++){ if(!ps->gAct[i])continue; double wph=ps->gAge[i]/ps->gDur[i]; if(wph>=1.0){ps->gAct[i]=0;continue;}
        double win, rp=ps->gPos[i]+ps->gAge[i]*ps->gRate[i];
        if(ps->gShp[i]){ double a=ps->gAge[i]*(1.0/176.0); win=(a<1.0?a:1.0)*(0.5+0.5*cos(M_PI*wph)); }
        else win=0.5-0.5*cos(TWOPI*wph);
        l+=(double)ring_read(ps->ringL,rp)*win*ps->gGl[i];
        r+=(double)ring_read(ps->ringR,rp)*win*ps->gGr[i];
        wsq+=win*win; ps->gAge[i]+=1.0; }
    /* Grains are mutually incoherent, so they sum in POWER: normalise by sqrt(n) or Density
     * would read as a loudness control. Deeper pool = denser cloud at the same level. */
    /* Normalise by the summed window POWER, not the grain COUNT. A count steps by one
     * every time a grain is born or dies, which stepped the gain of the whole sum
     * discontinuously - at the densities the deeper pool now reaches that is a constant
     * stream of clicks. sum(win^2) is continuous because the Hann windows fade in and
     * out. Floored at 1.0 so this only ever attenuates a stack, never boosts a lone
     * grain or blows up when every window happens to sit near its edges. */
    if(wsq>1.0){ double g=1.0/sqrt(wsq); l*=g; r*=g; }
    *sl=l; *sr=r;
}
/* per-sample: one slot reads its own ring and produces wet (ring already written by caller).
 * Pressure (s->punchPress) drives each effect's most musical parameter — see the UI map. */
/* Stereo microshifter: two slowly-detuned taps off a mono ring, widening a mono
 * effect into stereo. A hold + fade-in on engage means the ring is primed before
 * the taps read it, so there is no zero-to-signal step (the old engage click). */
#define DBL_BUF 1024
static inline void punch_doubler(PunchSlot *ps, double *sl, double *sr){
    float mono=(float)(0.5*(*sl+*sr)); int wr=ps->dblW; ps->dblBuf[wr]=mono;
    ps->dblW++; if(ps->dblW>=DBL_BUF)ps->dblW=0;
    if(ps->dblHold>0){ ps->dblHold--; return; }             /* fill the ring past the max tap first */
    ps->dblGain += (1.0f-ps->dblGain)*0.0008f;              /* ~14 ms fade-in */
    ps->dblPh+=0.13/SR; if(ps->dblPh>=1.0)ps->dblPh-=1.0;
    double m1=sin(TWOPI*ps->dblPh), m2=sin(TWOPI*(ps->dblPh*1.46+0.25));
    double dl=(double)(SR*0.009)+m1*(SR*0.0016), dr=(double)(SR*0.013)+m2*(SR*0.0016);
    double rpl=(double)wr-dl; while(rpl<0)rpl+=DBL_BUF; double rpr=(double)wr-dr; while(rpr<0)rpr+=DBL_BUF;
    int il0=(int)rpl, il1=(il0+1)%DBL_BUF; double lf=rpl-(double)il0; il0%=DBL_BUF;   /* interpolate the LFO'd taps */
    int ir0=(int)rpr, ir1=(ir0+1)%DBL_BUF; double rf=rpr-(double)ir0; ir0%=DBL_BUF;
    double dblL=ps->dblBuf[il0]*(1.0-lf)+ps->dblBuf[il1]*lf;
    double dblR=ps->dblBuf[ir0]*(1.0-rf)+ps->dblBuf[ir1]*rf;
    double g=(double)ps->dblGain;
    *sl=*sl*(1.0-0.2*g)+dblL*0.5*g; *sr=*sr*(1.0-0.2*g)+dblR*0.5*g;   /* dry unity at g=0: no step when the hold ends */
}
static inline void punch_slot_process(loopex_t *s, PunchSlot *ps, int n, double *outL, double *outR){
    const PunchDef *d=&PUNCH_DEFS[ps->idx];
    for(int j=0;j<4;j++) ps->pSm[j]+=(s->punchParams[ps->idx][j]-ps->pSm[j])*0.004f;   /* ~6 ms: knob detents do not step the sound */
    float *P=ps->pSm; int toneOn=(P[2]<0.98f);
    /* Pressure first: the PalFX pad returns just below, and its block processing reads pressSm too
     * (it used to be skipped, so PalFX pressure never did anything). */
    { double pt=(double)s->punchPress[ps->idx];
      if(s->sync) ps->pressSm+=(pt-ps->pressSm)*0.002;                             /* ~11 ms: SYNC steps it anyway */
      else ps->pressSm+=(pt-ps->pressSm)*((pt>ps->pressSm)?0.0015:0.00035); }      /* ASYNC: in ~15 ms, blooms out over ~65 ms */
    if(d->mech==PM_PALETTE){   /* one Palette effect as a punch: this block in, last block out */
        ps->pinL[n]=ps->ringL[ps->w]; ps->pinR[n]=ps->ringR[ps->w];
        *outL=(double)ps->poutL[n]; *outR=(double)ps->poutR[n]; return; }
    double press=ps->pressSm;
    /* per-effect LFO (knobs 1-4 = dest, shape, speed, depth): modulates one fx param */
    { const float *Lf=s->punchLfo[ps->idx]; int dest=(int)(Lf[0]*4.99f);
      if(dest>0){ if(!ps->lfoInit){ ps->lfoInit=1; ps->lfoRng=0x2545f491u+(uint32_t)ps->idx*2654435761u; ps->lfoTgt=ps->lfoCur=0.0f; }
        int shape=(int)(Lf[1]*7.99f); double ph=ps->lfoPh; int wrapped=0;
        if(s->sync){   /* SYNC: a note value (8 bars .. 1/32, triplets included), phase-locked to the bar - slewed on, never a jump */
            static const double LB[12]={32.0,16.0,8.0,4.0,2.0,1.0,2.0/3.0,0.5,1.0/3.0,0.25,1.0/6.0,0.125};
            int li=(int)lround((double)Lf[2]*11.0); if(li<0)li=0; if(li>11)li=11;
            double per=LB[li], tgt=fmod(s->beatPos/per,1.0); if(tgt<0.0)tgt+=1.0;
            double e=tgt-ps->lfoPh; e-=floor(e+0.5);
            ps->lfoPh+=1.0/(per*punch_beat())+e*0.002; }
        else ps->lfoPh+=0.05*pow(400.0,(double)Lf[2])/SR;
        if(ps->lfoPh>=1.0){ ps->lfoPh-=1.0; wrapped=1; } else if(ps->lfoPh<0.0) ps->lfoPh+=1.0;
        double v;
        switch(shape){
          case 1: v=1.0-4.0*fabs(ph-0.5); break;                         /* triangle */
          case 2: v=1.0-2.0*ph; break;                                   /* saw down */
          case 3: v=2.0*ph-1.0; break;                                   /* ramp up */
          case 4: v=(ph<0.5)?1.0:-1.0; break;                            /* square */
          case 5: v=(ph<0.25)?1.0:-1.0; break;                           /* pulse 25% */
          case 6: if(wrapped) ps->lfoCur=(float)(lb_rand(&ps->lfoRng)*2.0); v=ps->lfoCur; break;   /* S&H */
          case 7: if(wrapped) ps->lfoTgt=(float)(lb_rand(&ps->lfoRng)*2.0); ps->lfoCur+=(ps->lfoTgt-ps->lfoCur)*0.002f; v=ps->lfoCur; break; /* smoothed random */
          default: v=sin(TWOPI*ph); }                                    /* sine */
        int di=dest-1; float mv=P[di]+(float)(v*(double)Lf[3]*0.5); ps->pSm[di]=mv<0?0:(mv>1?1:mv); } }
    double pm=(d->mech==PM_CHOP)?1.0:pow(2.0,((double)P[1]-0.5)*2.0);   /* Chop: knob 2 is the pattern, not pitch */
    if(d->mech==PM_HAZE||d->mech==PM_SMEAR){   /* granular clouds: P0=Size P1=Pitch P2=Density; pressure = density */
        int smear=(d->mech==PM_SMEAR);
        double dur =smear?((0.15+(double)P[0]*0.65)*SR):((0.03+(double)P[0]*0.4)*SR);
        double dens=(smear?(1.0+(double)P[2]*12.0):(2.0+(double)P[2]*40.0))*(1.0+press*3.0);
        double pr=pm;
        ps->gSched+=dens/SR;
        if(ps->gSched>=1.0){ ps->gSched-=1.0; if(ps->gSched>1.0)ps->gSched=0.0;
            double back=dur*(0.5+(pr>1.0?pr:1.0))+PRND(ps->gRng)*dur*3.0;
            /* Keep the whole grain inside the ring AND behind the write head. Smear's grains
             * reach 0.8 s and its random offset multiplies that by up to 4.5, asking for a
             * read 158k samples back when PUNCH_BUF is only 88200 - so the position wrapped
             * past w into audio about to be overwritten, and clicked on every wrap. Haze
             * fitted, but with 3%% to spare. Clamp both ends: far enough back that the grain
             * never catches w, near enough that it never outruns the buffer. */
            { double trav=dur*((pr>1.0)?pr:1.0);
              double minB=trav+64.0, maxB=(double)PUNCH_BUF-trav-256.0;
              if(maxB<minB) maxB=minB;
              if(back<minB) back=minB; else if(back>maxB) back=maxB; }
            double pos=(double)ps->w-back;
            double pan=(PRND(ps->gRng)*2.0-1.0)*(smear?0.9:0.6);
            double rate=pr; if(smear&&PRND(ps->gRng)<0.5){ rate=-pr; pos+=dur*rate*-1.0; }   /* reversed grains land ahead of their read */
            punch_grain(ps,pos,dur,rate,pan);
            if(ps->gPrime){ ps->gPrime=0;   /* engage: a second grain already at full window so the cloud is audible at once */
                int gi=punch_grain(ps,pos-dur*0.5*rate,dur,rate,-pan); if(gi>=0)ps->gAge[gi]=dur*0.5; } }
        double sl,sr; punch_grains_out(ps,&sl,&sr);
        double g=smear?0.8:0.9; *outL=sl*g; *outR=sr*g; return; }
    if(d->mech==PM_MOSAIC){   /* grid-synced re-sequencer: P0=Grid P1=Pitch P2=Var; pressure = grid x2 */
        double beat=punch_beat(); int dv=1<<(int)((double)P[0]*3.99); double grid=beat/(double)dv;
        int fire;
        if(s->sync){   /* SYNC: pressure steps to the next subdivision; grains fire ON the grid lines, live audio until the first */
            if(press_step(&ps->pStep,press,2))grid*=0.5;
            double gp=s->beatPos*beat; long c=(long)floor(gp/grid);
            if(grid!=ps->gUnit){ ps->gUnit=grid; ps->gCell=c; }   /* new unit: resync, no extra grain */
            fire=(c!=ps->gCell); ps->gCell=c; if(fire&&ps->gridWait){ ps->gridWait=0; ps->liveMix=1.0; } }
        else { if(ps->gridWait){ ps->gridWait=0; ps->liveMix=1.0; }   /* switched to ASYNC mid-wait: go now */
            grid*=pow(0.5,press);   /* ASYNC: pressure tightens the grid smoothly, 1/1 .. 1/2 */
            ps->gSched+=1.0; fire=(ps->gSched>=grid); if(fire){ ps->gSched-=grid; if(ps->gSched>grid)ps->gSched=0.0; } }
        if(fire){
            double var=(double)P[2];
            int cell=1+(int)(PRND(ps->gRng)*(1.0+var*7.0));            /* which earlier grid cell to quote */
            double pos=(double)ps->w-(double)cell*grid;
            if(var>0.0) pos-=PRND(ps->gRng)*grid*var*0.5;
            double rate=(PRND(ps->gRng)<var*0.6)?-pm:pm;
            if(rate<0) pos+=grid;                                     /* read backwards from the cell end */
            { double need=grid*0.95*(rate>0?rate:0.0)+64.0, ar=fabs(rate);
              double maxB=(double)PUNCH_BUF-grid*(0.95+0.475)*ar-256.0; if(maxB<need)maxB=need;   /* and inside the 2 s ring: cell 8 of a 1/4 grid */
              double bk=(double)ps->w-pos; if(bk<need) pos=(double)ps->w-need; else if(bk>maxB) pos=(double)ps->w-maxB; }   /* stay behind the write head */
            double pan=(ps->gIdx&1)?0.6:-0.6; ps->gIdx++;
            punch_grain(ps,pos,grid*0.95,rate,pan);
            if(ps->gPrime){ ps->gPrime=0; int gi=punch_grain(ps,pos-grid*0.475*rate,grid*0.95,rate,-pan); if(gi>=0)ps->gAge[gi]=grid*0.475; } }
        double sl,sr; punch_grains_out(ps,&sl,&sr);
        if(ps->gridWait){ sl=ps->inL; sr=ps->inR; }
        else if(ps->liveMix>0.0){ sl+=(ps->inL-sl)*ps->liveMix; sr+=(ps->inR-sr)*ps->liveMix; ps->liveMix-=1.0/256.0; }
        *outL=sl; *outR=sr; return; }
    if(d->mech==PM_STRUM){   /* arpeggiated grain cascade: P0=Rate P1=Dir/Range P2=Tone; pressure = faster + wider */
        double ivl; int fire;
        if(s->sync){   /* SYNC: Rate is a note value (1/4 .. 1/32, triplets included); pressure steps to faster ones; on the grid */
            static const double SB[7]={1.0,2.0/3.0,0.5,1.0/3.0,0.25,1.0/6.0,0.125}; static const double PF[4]={1.0,0.75,0.55,0.4};
            int ri=(int)lround((double)P[0]*6.0); if(ri<0)ri=0; if(ri>6)ri=6;
            double beat=punch_beat(); ivl=nv_snap(SB[ri]*PF[press_step(&ps->pStep,press,4)],SB[ri])*beat;
            long c=(long)floor(s->beatPos*beat/ivl);
            if(ivl!=ps->gUnit){ ps->gUnit=ivl; ps->gCell=c; }
            fire=(c!=ps->gCell); ps->gCell=c; if(fire&&ps->gridWait){ ps->gridWait=0; ps->liveMix=1.0; } }
        else { if(ps->gridWait){ ps->gridWait=0; ps->liveMix=1.0; }
            ivl=(0.06+(1.0-(double)P[0])*0.4)*SR*(1.0-press*0.6);
            ps->gSched+=1.0; fire=(ps->gSched>=ivl);
            if(fire){ ps->gSched-=ivl*(1.0+(PRND(ps->gRng)-0.5)*0.12*(0.3+press)); if(ps->gSched>ivl)ps->gSched=0.0; } }   /* ASYNC: a human hand - each stroke a little early or late, looser as you press */
        if(fire){
            static const double up[4]={0,7,12,19}, dn[4]={0,-5,-12,-17};
            int k=ps->gIdx&3; double semis=((double)P[1]>=0.5)?up[k]:dn[k];
            if(s->sync){ if(press>0.7) semis+=((double)P[1]>=0.5)?12.0:-12.0; }
            else { double oc=(press-0.4)/0.5; oc=oc<0?0:(oc>1?1:oc); oc=oc*oc*(3.0-2.0*oc);   /* ASYNC: the octave creeps in with pressure, stroke by stroke */
                   if(PRND(ps->gRng)<oc) semis+=((double)P[1]>=0.5)?12.0:-12.0; }
            double rate=pow(2.0,semis/12.0);
            double pos=(double)ps->w-ivl*2.0-200.0; if(rate>1.0) pos-=ivl*rate;   /* faster reads need more room */
            double tr=ivl*1.6*(rate>1.0?rate:1.0), minB=tr+64.0, maxB=(double)PUNCH_BUF-tr-256.0-ivl*0.8*rate;   /* inside the ring and behind w - */
            if(maxB<minB)maxB=minB;                                                                              /* a SYNC 1/4 stroke asked 2 beats back */
            /* Each cycle of four strokes latches the newest attack in the ring and strums THAT note, with a
             * pluck-shaped window so the stroke starts on the hit. An attack still too close to the head for
             * this stroke's read (long or fast strokes) waits - the cycle's later strokes pick it up as it
             * ages; one older than the ring can hold, or none at all (pads, drones), keeps the running read. */
            if(k==0) ps->stAt=(ps->onN>0)?ps->onAt[ps->onHead]:-1;
            int onNote=0;
            if(ps->stAt>=0){ double bk=(double)(ps->wc-ps->stAt); if(bk>=minB&&bk<=maxB){ pos=(double)ps->w-bk; onNote=1; } }
            { double bk=(double)ps->w-pos;
              if(bk>maxB)pos=(double)ps->w-maxB; else if(bk<minB)pos=(double)ps->w-minB; }
            double pan=-0.7+(double)k/3.0*1.4;
            { int gi=punch_grain(ps,pos,ivl*1.6,rate,pan); if(onNote)ps->gShp[gi]=1; } ps->gIdx++;
            if(ps->gPrime){ ps->gPrime=0; int gi=punch_grain(ps,pos-ivl*0.8*rate,ivl*1.6,rate,pan); if(gi>=0)ps->gAge[gi]=ivl*0.8; } }
        double sl,sr; punch_grains_out(ps,&sl,&sr);
        if(toneOn){ sl=bq_L(&ps->toneFilt,sl); sr=bq_R(&ps->toneFilt,sr); }
        if(ps->gridWait){ sl=ps->inL; sr=ps->inR; }
        else if(ps->liveMix>0.0){ sl+=(ps->inL-sl)*ps->liveMix; sr+=(ps->inR-sr)*ps->liveMix; ps->liveMix-=1.0/256.0; }
        *outL=sl; *outR=sr; return; }
    if(d->mech==PM_STRETCH){   /* Freeze/Stretch as a lush multi-grain wash: FOUR grains, each with a
                                * randomised length and (as the hold approaches freeze) a read position that
                                * wanders backward through the held 2 s ring, given its own stereo place and a
                                * small L/R micro-offset. Summed as a weighted average (floored) so the level
                                * stays flat and never rings or clicks, and the random lengths keep the four
                                * respawns from ever sharing a period -> a non-periodic hall-of-mirrors hold.
                                * P0 = stretch (1 = freeze) · P1 = Pitch · P2 = Grain size; pressure -> freeze */
        double dur=(0.09+(double)P[2]*0.5)*SR, pr=pm;                 /* 90..590 ms: longer, smoother windows */
        double srate=(1.0-(double)P[0])*(1.0-press);
        ps->stGrid+=srate;
        { double ahead=fmod((double)ps->w-ps->stGrid,(double)PUNCH_BUF); if(ahead<0)ahead+=PUNCH_BUF;   /* keep the read span behind the head */
          double need=dur*(pr>1.0?pr:1.0)+256.0; if(ahead<need) ps->stGrid=(double)ps->w-need; }
        double frz=1.0-srate; if(frz<0.0)frz=0.0;                    /* 0 moving -> 1 frozen: more wander + wider spread when held */
        for(int i=0;i<4;i++){ if(!ps->gAct[i]||ps->gAge[i]>=ps->gDur[i]){   /* (re)spawn grain i */
            ps->gAct[i]=1;
            ps->gDur[i]=dur*(0.75+0.5*PRND(ps->gRng));               /* random length: respawns never share a period */
            ps->gRate[i]=pr;                                          /* latched: Pitch takes effect at the next grain */
            ps->gPos[i]=ps->stGrid-PRND(ps->gRng)*frz*dur*2.0;        /* wander backward into the frozen buffer */
            double pan=(PRND(ps->gRng)*2.0-1.0)*(0.35+0.5*frz);       /* stereo place, wider toward freeze */
            ps->gGl[i]=cos((pan+1.0)*0.25*M_PI); ps->gGr[i]=sin((pan+1.0)*0.25*M_PI);
            ps->gAge[i]=ps->gPrime?((double)i*0.25*ps->gDur[i]):0.0;  /* engage: spread the four across the window so they overlap at once */
        } }
        ps->gPrime=0;
        double numL=0.0,numR=0.0,wsum=0.5;                            /* wsum floor guards the divide (staggered grains keep it ~2) */
        for(int i=0;i<4;i++){ double a=ps->gAge[i]; double wph=a/ps->gDur[i]; if(wph>=1.0){ps->gAct[i]=0;continue;}
            double win=0.5-0.5*cos(TWOPI*wph), rp=ps->gPos[i]+a*ps->gRate[i];
            double roff=(double)(97+i*211);                          /* per-grain L/R micro-offset -> decorrelated stereo */
            numL+=(double)ring_read(ps->ringL,rp)*win*(double)ps->gGl[i];
            numR+=(double)ring_read(ps->ringR,rp+roff)*win*(double)ps->gGr[i];
            wsum+=win; ps->gAge[i]+=1.0; }
        double norm=1.6/wsum;                                         /* weighted average = flat level; 1.6 makeup for the constant-power spread */
        double sl=numL*norm, sr=numR*norm;
        punch_doubler(ps,&sl,&sr);   /* extra stereo width */
        *outL=sl; *outR=sr; return; }
    if(d->mech==PM_SHIMMER){   /* octave-up shifter in band-limited feedback: P0=Regen P1=Pitch (0.5 = +1 oct) P2=Tone; pressure = regen */
        double ratio=pow(2.0,(double)P[1]*2.0), regen=(double)P[0]*0.85+press*0.3; if(regen>0.95)regen=0.95;
        double inL=(double)ps->ringL[ps->w]+ps->shFbL, inR=(double)ps->ringR[ps->w]+ps->shFbR;
        ps->shL[ps->shW]=(float)inL; ps->shR[ps->shW]=(float)inR;
        /* same 2-head Hann-crossfaded delay-line shifter as Oct+/Oct-, on the feedback buffer */
        const double W=4096.0;
        ps->shR1+=(1.0-ratio); while(ps->shR1>=W)ps->shR1-=W; while(ps->shR1<0)ps->shR1+=W;
        double d1=ps->shR1, d2=d1+W*0.5; if(d2>=W)d2-=W;
        double lim=(double)ps->shFill-1.0; if(lim<1.0)lim=1.0;   /* engage: only read what has been written (no zero-seam click) */
        if(d1>lim)d1=lim; if(d2>lim)d2=lim;
        double w1=0.5-0.5*cos(TWOPI*d1/W), w2=0.5-0.5*cos(TWOPI*d2/W), ws=w1+w2+1e-9;
        double rp1=(double)ps->shW-d1, rp2=(double)ps->shW-d2;
        double l=((double)buf_read(ps->shL,rp1,SHBUF)*w1+(double)buf_read(ps->shL,rp2,SHBUF)*w2)/ws;
        double r=((double)buf_read(ps->shR,rp1,SHBUF)*w1+(double)buf_read(ps->shR,rp2,SHBUF)*w2)/ws;
        ps->shW++; if(ps->shW>=SHBUF)ps->shW=0; if(ps->shFill<SHBUF)ps->shFill++;
        double fl=l,fr=r; if(toneOn){ fl=bq_L(&ps->toneFilt,fl); fr=bq_R(&ps->toneFilt,fr); }
        ps->shFbL=lb_dcblock(lb_tanh(fl*regen),&ps->shDcXL,&ps->shDcYL);   /* each pass climbs another interval: the shimmer */
        ps->shFbR=lb_dcblock(lb_tanh(fr*regen),&ps->shDcXR,&ps->shDcYR);
        punch_doubler(ps,&l,&r);   /* stereo width */
        *outL=l; *outR=r; return; }
    if(d->mech==PM_PITCH){   /* delay-line pitch shift: 2 heads a half-window apart, Hann-crossfaded (click-free) */
        double ratio=d->param*pm*(1.0+((double)P[0]-0.5)*0.1);
        const double W=4096.0;
        ps->readPhase+=(1.0-ratio); while(ps->readPhase>=W)ps->readPhase-=W; while(ps->readPhase<0)ps->readPhase+=W;
        double d1=ps->readPhase, d2=d1+W*0.5; if(d2>=W)d2-=W;
        double w1=0.5-0.5*cos(TWOPI*d1/W), w2=0.5-0.5*cos(TWOPI*d2/W), ws=w1+w2+1e-9;
        double rp1=(double)ps->w-d1, rp2=(double)ps->w-d2;
        double l=((double)ring_read(ps->ringL,rp1)*w1+(double)ring_read(ps->ringL,rp2)*w2)/ws;
        double r=((double)ring_read(ps->ringR,rp1)*w1+(double)ring_read(ps->ringR,rp2)*w2)/ws;
        if(toneOn){ l=bq_L(&ps->toneFilt,l); r=bq_R(&ps->toneFilt,r); }
        punch_doubler(ps,&l,&r);   /* stereo width */
        *outL=l; *outR=r; return; }
    /* ---- slice-based mechs: REPEAT / REVERSE / GLIDE / CHOP (all autopanned to their cycle) ---- */
    /* Target slice length from the knob + pressure; the length IN USE (elCur) only
     * changes when a slice wraps, where the edge fade already sits at zero - so
     * pressure sweeps the repeat rate continuously (no stairs) and never mid-slice. */
    if(ps->gridWait>0){   /* SYNC: live until the grid line, then cut the slice that just played */
        if(--ps->gridWait>0){ *outL=ps->inL; *outR=ps->inR; return; }
        punch_slice_arm(s,ps,d,P,punch_beat(),1); }
    double elT=ps->sliceLen;
    if(s->sync){   /* SYNC: pressure steps through grid subdivisions */
        if(d->mech==PM_REPEAT){ static const double RF[4]={1.0,0.5,1.0/3.0,0.25}; elT=ps->sliceLen*RF[press_step(&ps->pStep,press,4)]; }   /* 1 -> 1/2 -> 1/3 -> 1/4 */
        else if(d->mech==PM_REVERSE){ static const double PF[4]={1.0,0.75,0.55,0.4}; double beat=punch_beat();
            elT=rev_el(nv_snap(ps->fullT/beat*PF[press_step(&ps->pStep,press,4)],ps->fullT/beat)*beat); }   /* shorter note values */
        else if(d->mech==PM_CHOP) elT=ps->sliceLen*(press_step(&ps->pStep,press,2)?0.5:1.0);
        if(elT>ps->sliceLen)elT=ps->sliceLen; }   /* never past the frozen slice (a big tempo drop while held) */
    else {         /* ASYNC: continuous - the rate follows the finger */
        if(d->mech==PM_REPEAT)       elT=ps->sliceLen*pow(0.5,press*2.0);   /* 1/1 .. 1/4 */
        else if(d->mech==PM_REVERSE) elT=ps->sliceLen*(1.0-press*0.6);
        else if(d->mech==PM_CHOP)    elT=ps->sliceLen*pow(0.5,press); }     /* 1/1 .. 1/2 */
    if(elT<128.0)elT=128.0;
    /* SYNC keeps the repeats on the grid: a new subdivision only takes over on a FULL slice line (where every
     * subdivision meets). A pitched or gliding repeat has left the grid anyway, so those latch at any wrap. */
    int onFull=1;
    if(s->sync && d->mech!=PM_GLIDE && fabs(pm-1.0)<0.001 && ps->sliceStartT<0.0 && ps->fullT>0.0){
        double r=fmod(ps->runT+1.0,ps->fullT); onFull=(r<3.0||ps->fullT-r<3.0); }
    ps->runT+=1.0;
    if(ps->elCur<=0.0)ps->elCur=elT;
    if(ps->readPhase>=ps->elCur)ps->readPhase=ps->elCur-1.0;   /* guard: the fade below must never see a negative e */
    if(ps->readPhase<0.0)ps->readPhase=0.0;
    double pos, pos2=-1.0, xf=0.0, gate=1.0, bf=1.0, el=ps->elCur;
    #define PUNCH_LATCH() do{ if(onFull){ ps->elCur=elT; el=elT; } if(ps->sliceStartT>=0.0){ ps->sliceStart=ps->sliceStartT; ps->sliceStartT=-1.0; ps->runT=0.0; } }while(0)
    if(d->mech==PM_REPEAT){
        pos=ps->sliceStart+ps->readPhase; ps->readPhase+=pm;
        if(ps->readPhase>=el){ ps->readPhase-=el; PUNCH_LATCH(); while(ps->readPhase>=el)ps->readPhase-=el; } }
    else if(d->mech==PM_REVERSE){
        /* Constant-power loop crossfade. The edge fade below is sequential - it ramps the
         * slice DOWN to silence at one end and back UP from the other - so every slice edge
         * carried an ~9 ms hole. Reverse slices are the longest of the four mechs (0.25-1.75
         * beats), so on sustained material that hole reads as a periodic tick. Instead the
         * pass hops back by (el - XF) and the tail overlaps the head for XF samples, which
         * is a real crossfade: the level never dips. */
        double XF=el*0.25; if(XF>1024.0)XF=1024.0;
        double hop=el-XF; if(hop<XF){ XF=el*0.5; hop=el-XF; }   /* tiny slices: split it evenly */
        pos=ps->sliceStart+ps->readPhase;
        if(ps->readPhase<XF){ pos2=pos+hop; xf=1.0-ps->readPhase/XF; }   /* 0 -> 1 into the incoming head */
        ps->readPhase-=pm;
        if(ps->readPhase<0){ ps->readPhase+=hop;   /* hop from the OLD geometry: the fade just handed over at exactly this point */
            PUNCH_LATCH(); while(ps->readPhase<0)ps->readPhase+=el; if(ps->readPhase>=el)ps->readPhase=el-1.0; } }
    else if(d->mech==PM_GLIDE){      /* each repeat re-pitches: P1 = down/up, pressure = harder glide */
        pos=ps->sliceStart+ps->readPhase; ps->readPhase+=pm*ps->glRate;
        if(ps->readPhase>=el){
            ps->readPhase-=el; PUNCH_LATCH(); while(ps->readPhase>=el)ps->readPhase-=el;
            double amt=((double)P[1]-0.5)*(0.5+press*1.0);              /* -0.75..+0.75 per cycle */
            ps->glRate*=pow(2.0,amt*0.5); ps->glCycle++;
            if(ps->glRate<0.2||ps->glRate>5.0||ps->glCycle>=8){ ps->glRate=1.0; ps->glCycle=0; } } }
    else {                           /* CHOP: repeat the last hit on a seeded pattern; pressure doubles the rate */
        pos=ps->sliceStart+ps->readPhase; ps->readPhase+=pm;
        if(ps->readPhase>=el){ ps->readPhase-=el; PUNCH_LATCH(); while(ps->readPhase>=el)ps->readPhase-=el; ps->chopStep++; }
        { int ci=(int)((double)P[1]*(NUM_CHOP_PAT-0.01)); if(ci<0)ci=0; if(ci>=NUM_CHOP_PAT)ci=NUM_CHOP_PAT-1; ps->chopIdx=ci; }   /* Patrn knob, live */
        gate=CHOP_PAT[ps->chopIdx][ps->chopStep&15]?1.0:0.0;
        double gp=ps->readPhase/el; if(gp>0.85)gate*=(1.0-gp)/0.15;     /* short tail so hits stay separate */ }
    #undef PUNCH_LATCH
    double FD=el*0.25; if(FD>192.0)FD=192.0;                                 /* edge fade: up to ~4 ms */
    if(d->mech==PM_REVERSE)FD=0.0;                                           /* superseded by the loop crossfade */
    double e=ps->readPhase<el-ps->readPhase?ps->readPhase:el-ps->readPhase; if(FD>0.0&&e<FD)bf=e/FD;
    if(bf<0.0)bf=0.0; else if(bf>1.0)bf=1.0;   /* gain, never a sign flip */
    double l=(double)ring_read(ps->ringL,pos), r=(double)ring_read(ps->ringR,pos);
    if(pos2>=0.0){ double ca=cos(xf*0.5*M_PI), sa=sin(xf*0.5*M_PI);          /* equal power across the overlap */
        l=l*ca+(double)ring_read(ps->ringL,pos2)*sa;
        r=r*ca+(double)ring_read(ps->ringR,pos2)*sa; }
    l*=gate*bf; r*=gate*bf;
    double cyc=ps->readPhase/el; if(d->mech==PM_CHOP) cyc=(double)(ps->chopStep&1);   /* chop: alternate L/R per hit */
    punch_autopan(cyc,0.7,&l,&r);
    if(toneOn){ l=bq_L(&ps->toneFilt,l); r=bq_R(&ps->toneFilt,r); }
    if(d->mech==PM_CHOP) punch_doubler(ps,&l,&r);   /* stereo width */
    if(ps->liveMix>0.0){ l+=(ps->inL-l)*ps->liveMix; r+=(ps->inR-r)*ps->liveMix; ps->liveMix-=1.0/256.0; }   /* SYNC: out of the live audio in ~6 ms */
    *outL=l; *outR=r;
}

/* Read a voice's buffer at an absolute phase (wrapped + linear-interpolated). */
static inline void vbuf_read(Voice *v,double ph,double *l,double *r){
    int L=__atomic_load_n(&v->loopLen,__ATOMIC_ACQUIRE); if(L<1||!v->bufferL||!v->bufferR){*l=0.0;*r=0.0;return;}
    double q=ph; while(q<0)q+=(double)L; while(q>=(double)L)q-=(double)L;
    lb_loop_read(v->bufferL,v->bufferR,L,q,l,r);
}

/* Move a playhead by d samples click-free: head 0 through the scatter crossfade,
 * heads 1-3 through their own 64-sample crossfade from the old position. */
static inline void head_jump(Voice *v, int k, double d){
    double L=(double)v->loopLen; if(L<1.0)return;
    if(k==0){ v->scatXfadePhase=v->playPhase; v->scatXfade=XF_N; v->playPhase+=d;
        while(v->playPhase>=L)v->playPhase-=L; while(v->playPhase<0.0)v->playPhase+=L; return; }
    Playhead *P=&v->ph[k]; P->xfPhase=P->phase; P->xf=XF_N; P->phase+=d;
    while(P->phase>=L)P->phase-=L; while(P->phase<0.0)P->phase+=L;
}
/* ---- Voice Render (stereo) ---- */
/* True when the voice has nothing to render this sample (empty slot, or stopped with the
 * release fully decayed). Shared by voice_render and the mix loop: profiling showed the
 * 16 x 128 calls into an early-returning voice_render costing ~86 us a block on a BLANK
 * session - a third of the whole idle floor - just in call overhead and zeroing outputs.
 * Carries the one side effect the early-out had (parking playEnv at 0). */
/* ---- Tape Wear -------------------------------------------------------------------------------
 * Basinski's Disintegration Loops: the oxide flaked off the tape a little more on every pass over
 * the head, so the damage lived at PLACES on the loop, grew where it had started, and sped up at
 * the end. The map holds oxide lost per ~5.8 ms cell. Every time a playhead crosses a cell it
 * wears it:  d += rate * (seed + 4d) * (1-d)  - weak spots (seeded per cell) crack first, damage
 * accelerates, and a little spreads to the neighbours. Every active head wears the tape.
 * Reading the map (interpolated): spacing loss from the Wallace formula 54.6*gap/wavelength dB -
 * a gap of 6d um at cassette speed puts the -3 dB point at 5220/(6d) Hz, so treble goes first -
 * then the oxide loss itself (level falls to nothing), a per-lap flicker in damaged cells, and a
 * little crackle. The knob is a RATE: 0 freezes the damage where it is; only Reset heals.
 * Non-destructive: the recorded audio and the saved WAVs stay clean. */
static inline double wear_weak(uint32_t h){ h^=h>>16; h*=0x7feb352dU; h^=h>>15; h*=0x846ca68bU; h^=h>>16; return (double)(h&0xFFFFFF)/16777216.0; }
/* One track. The weakness of a spot is 70% shared by both tracks (a flake is bigger than the
 * gap between them, so holes mostly line up) and 30% its own; the edge track (L) wears 15%
 * faster, and 10% of each track's wear spills onto the other. So a hole often opens on one
 * side first, then takes both, and the image wanders as the loop dies. */
static inline void wear_cross(Voice *v, int vi, int ch, int c0, int c1, int nc){
    double ws=wear_weak((uint32_t)c0*2654435761U+(uint32_t)vi*97u);
    double wt=wear_weak((uint32_t)c0*2246822519U+(uint32_t)vi*131u+(uint32_t)ch*3266489917U);
    double w=0.7*ws+0.3*wt, w3=w*w*w, seed=0.004+0.12*w3*w3;
    float *mp=v->wmap[ch], *mo=v->wmap[ch^1];
    double inc=v->wearRate*(ch==0?1.15:1.0)*(seed+4.0*(double)mp[c0])*(1.0-(double)mp[c0]);
    int a=(c0>0)?c0-1:nc-1;
    mp[c0]+=(float)inc; mp[a]+=(float)(0.15*inc); mp[c1]+=(float)(0.15*inc); mo[c0]+=(float)(0.10*inc);
    if(mp[c0]>1.0f)mp[c0]=1.0f; if(mp[a]>1.0f)mp[a]=1.0f; if(mp[c1]>1.0f)mp[c1]=1.0f; if(mo[c0]>1.0f)mo[c0]=1.0f;
}
static inline double wear_track(Voice *v, int ch, double x, double d, double *lp, double *gcur, double tgt){
    double sp=6.0*d, kk=1.0;                                                      /* head-to-tape gap, um */
    if(sp>0.02){ double fc=5220.0/sp; if(fc<16000.0){ double q=TWOPI*fc/SR; kk=q/(1.0+q); } }
    if(d>0.05 && (lb_rand(&v->rng)*0.5+0.5)<d*0.0015) x+=0.05*d*lb_rand(&v->rng);   /* a flake passing the head */
    *lp+=kk*(x-*lp);
    *gcur+=(tgt-*gcur)*0.01;                                                     /* ~2 ms: flicker never clicks */
    (void)ch; return *lp*(1.0-d)*(1.0+0.5*d)**gcur;                               /* oxide loss: level falls to nothing */
}
static inline void wear_apply(Voice *v, int vi, int k, double pos, double *l, double *r, int moving){
    if(!v->wearAny && v->wear<0.005f) return;
    int LEN=v->loopLen; if(LEN<=0) return;
    while(pos<0)pos+=LEN; while(pos>=LEN)pos-=LEN;
    int nc=(LEN+WEAR_CELL-1)/WEAR_CELL; if(nc>WEAR_MAX-1)nc=WEAR_MAX-1;
    double cp=pos/(double)WEAR_CELL; int c0=(int)cp; if(c0>=nc)c0=nc-1; int c1=c0+1; if(c1>=nc)c1=0;
    if(moving && c0!=v->wLast[k]){ v->wLast[k]=c0;                            /* the head crosses into a new cell */
        if(v->wear>=0.005f){
            if(v->wear!=v->wearCache){ v->wearRate=0.0005*pow(400.0,(double)v->wear); v->wearCache=v->wear; }   /* ~6 h -> ~1 min to collapse on an 8 s loop */
            wear_cross(v,vi,0,c0,c1,nc); wear_cross(v,vi,1,c0,c1,nc); v->wearAny=1; }
        double ra=lb_rand(&v->rng)*0.5+0.5, rb=lb_rand(&v->rng)*0.5+0.5;          /* this lap's flicker, per track */
        v->wTL[k]=1.0-(double)v->wmap[0][c0]*ra*ra; v->wTR[k]=1.0-(double)v->wmap[1][c0]*rb*rb; }
    if(!v->wearAny) return;
    double fr=cp-(double)(int)cp;
    double dL=(double)v->wmap[0][c0]+((double)v->wmap[0][c1]-(double)v->wmap[0][c0])*fr;
    double dR=(double)v->wmap[1][c0]+((double)v->wmap[1][c1]-(double)v->wmap[1][c0])*fr;
    *l=wear_track(v,0,*l,dL,&v->wLpL[k],&v->wGL[k],v->wTL[k]);
    *r=wear_track(v,1,*r,dR,&v->wLpR[k],&v->wGR[k],v->wTR[k]);
}
static inline int voice_idle(Voice *v) {
    int playing=(v->state==VS_PLAYING||v->state==VS_OVERDUBBING);
    int scrubbing=(v->scrubTimer>0)||(v->scrubMix>0.0005f);   /* stay alive through the ease-out */
    int LEN=__atomic_load_n(&v->loopLen,__ATOMIC_ACQUIRE);            /* snapshot: the worker may zero it mid-render */
    if((!playing && !scrubbing && v->playEnv<0.0005)||LEN<=0||!v->bufferL||!v->bufferR){ if(!playing)v->playEnv=0.0; return 1; }
    return 0;
}
static void voice_render(Voice *v, loopex_t *s, int n, double *outL, double *outR, double *sendAL, double *sendAR, double *sendBL, double *sendBR) {
    *outL=*outR=*sendAL=*sendAR=*sendBL=*sendBR=0.0;
    if(voice_idle(v)) return;
    int playing=(v->state==VS_PLAYING||v->state==VS_OVERDUBBING);
    int scrubbing=(v->scrubTimer>0)||(v->scrubMix>0.0005f);
    int LEN=__atomic_load_n(&v->loopLen,__ATOMIC_ACQUIRE);
#ifdef LOOPEX_HOSTED
    /* voice_idle() checked its own load of loopLen; the sio worker (session load, clone) may have zeroed it since, and
     * with LEN 0 the wrap `while(ap>=(double)LEN) ap-=(double)LEN` below never ends: the audio thread hung there in
     * lx_stress (gdb: voice_render, loopex.c `while(ap>=LEN)`). The Move build has the same window (not changed here). */
    if(LEN<=0) return;
#endif
    /* The window GLIDES (~7.5 ms) instead of jumping per detent: a teleported window moved the
     * playhead's position relative to it - the edge-fade gain jumped, and a window leaping past the
     * head wrapped it instantly mid-signal: clicks when scrubbing Start. Sliding, every edge is
     * crossed inside its fade. A new recording (length change) snaps. */
    { double tS=(double)v->loopStart*(double)LEN, tL=(double)v->loopEnd*(double)LEN;
      if(v->winLEN!=LEN){ v->winS=tS; v->winL=tL; v->winLEN=LEN; }
      v->winS+=(tS-v->winS)*0.003; v->winL+=(tL-v->winL)*0.003; }
    int effStart=(int)v->winS; if(effStart<0)effStart=0; if(effStart>LEN-1)effStart=LEN-1;
    int avail=LEN-effStart; if(avail<1)avail=1;                        /* End is loop LENGTH from Start */
    /* End is a LENGTH - a fraction of the whole loop, clamped to what is left after Start - so a
     * window keeps its size while Start slides it through the sample (0.9.5; it used to be a
     * fraction of what was left, which shrank the window as Start moved right). */
    int effLen=(int)v->winL; if(effLen<256)effLen=256; if(effLen>avail)effLen=avail;
    int effEnd=effStart+effLen;
    if(v->retrigPend){   /* un-pause = restart from Start. Heads 1-3 run at their own mult and
                          * diverge permanently, so this is also the only way to re-phase a voice.
                          * Declick through the existing jump crossfades: ampRel reaches 5 s, so a
                          * quick pause/un-pause can land here while playEnv is still ringing. */
        v->retrigPend=0;
        v->scatXfadePhase=v->playPhase; v->scatXfade=XF_N;
        v->playPhase=(double)effStart; v->playHead=effStart; v->ph[0].dir=1;
        for(int k=1;k<4;k++){ Playhead *P=&v->ph[k];
            P->xfPhase=P->phase; P->xf=XF_N; P->phase=(double)effStart; P->dir=1; }
        v->glLastSlice=-1;   /* Seed: don't let the slice tracker overwrite our crossfade */
    }
    /* voice_render runs per SAMPLE, so these three transcendentals were being evaluated
     * 128x a block per voice for values that only change at knob rate. Cached on their
     * inputs. pow() is strictly positive and cos^2+sin^2=1 (so the pan pair is never both
     * zero), which makes a zeroed field an unambiguous "never computed" - no init needed. */
    if(v->pitchPow<=0.0||v->pitchPowCache!=v->pitch){ v->pitchPow=pow(2.0,(double)v->pitch); v->pitchPowCache=v->pitch; }
    /* SYNC follows Move's tempo tape-style: speed (and pitch) scale by now/recorded tempo, glided ~110 ms
     * so a tempo change or a mode switch is a smooth tape bend, never a step. ASYNC glides back to 1. */
    { double tg=(s->sync&&v->recBpm>1.0)?s->bpm/v->recBpm:1.0; if(tg<0.25)tg=0.25; if(tg>4.0)tg=4.0;
      if(v->tempoSm<=0.0)v->tempoSm=1.0; v->tempoSm+=(tg-v->tempoSm)*0.0002; }
    double rate=v->pitchPow*s->tapeSpd*v->tempoSm;if(v->reverse>0.5f)rate=-rate;
    /* Perform: Scan - a tape fast-forward, so pitch rides with speed. 2.0x is exactly one
     * octave; the old 3.5x was 1.807 octaves, landing 2.3 semitones short of two and
     * reading as a near-miss rather than a deliberate interval. */
    if(s->scanTimer>0)rate*=2.0;
    /* head 0 mode/speed */
    { Playhead *P0=&v->ph[0];
      if(P0->spd!=P0->spdCache){ P0->mult=0.25*pow(16.0,(double)P0->spd); P0->spdCache=P0->spd; }
      rate*=P0->mult;
      if(P0->mode==2) rate=-rate;
      else if(P0->mode==3) rate*=(double)P0->dir; }
    /* Jog scrub: the jog rocks the tape. A detent sets a TARGET rate and the actual rate glides
     * toward it, so consecutive detents merge instead of stepping. When you stop turning the
     * scrub eases back into the transport's own rate (or to a standstill on a paused loop)
     * rather than cutting out. */
    if(scrubbing){
        if(v->scrubTimer>0){ v->scrubTimer--; v->scrubMix += (1.0f - v->scrubMix)*0.005f; }
        else                v->scrubMix += (0.0f - v->scrubMix)*0.0002f;   /* ~110 ms tape-inertia glide back */
        v->scrubRate += (v->scrubTgt - v->scrubRate)*0.002;                /* ~11 ms between detents */
        double settle = playing ? rate : 0.0;                              /* where it lands when you let go */
        double mx=(double)v->scrubMix;
        rate = settle*(1.0-mx) + v->scrubRate*mx;
        if(v->scrubTimer<=0 && v->scrubMix<=0.0005f){ v->scrubMix=0.0f; v->scrubRate=0.0; v->scrubTgt=0.0; }
    }
    double baseRate=rate;
    if(playing && v->scatter>0.01f){ if(--v->scatterCnt<=0){
        int slices=4+(int)(v->scatter*12.0f); int sliceLen=effLen/slices; if(sliceLen<256)sliceLen=256;
        if(s->sync){ double g=loop_beatS(s,v)*0.25; int k=(int)((double)sliceLen/g+0.5); if(k<1)k=1; sliceLen=(int)(k*g); if(sliceLen<256)sliceLen=256; }   /* slices on the 1/16 grid */
        v->scatterCnt=sliceLen;
        if((lb_rand(&v->rng)*0.5+0.5)<(double)v->scatter){ int sl=(int)((lb_rand(&v->rng)*0.5+0.5)*(double)slices); if(sl>=slices)sl=slices-1;
            v->scatXfadePhase=v->playPhase; v->scatXfade=XF_N;   /* crossfade out of the old position */
            v->playPhase=(double)(effStart+sl*sliceLen); } } }
    /* Seed: a knob move used to rewrite glOrder/glRev IMMEDIATELY, which re-mapped the slice
     * that was mid-playback - the read position jumped and it clicked on every new seed.
     * glitch_regen also cleared glLastSlice, which then suppressed the very crossfade that
     * would have covered it. Defer the regen to the next slice boundary instead, where the
     * existing 64-sample crossfade already sits, so the pattern morphs rather than snaps. */
    int glOn=(v->glitch>=0.02f);
    if(glOn && v->glitch!=v->glKnobCache){ v->glKnobCache=v->glitch; v->glRegenPend=1; }
    if(glOn && v->glN<=0){ glitch_regen(v); v->glRegenPend=0; }   /* first engage: nothing to morph from */
    double relPhase=v->playPhase-(double)effStart;
    while(relPhase<0)relPhase+=(double)effLen;while(relPhase>=(double)effLen)relPhase-=(double)effLen;
    double boundRel=relPhase;   /* linear phase for the loop-boundary fade (pre-remap) */
    if(glOn && playing && v->glN>0){   /* Seed: play slices in a seeded order (some reversed) */
        int gN=v->glN; while(gN>2 && effLen/gN<XF_N) gN>>=1;   /* keep a slice at least one crossfade long */
        double sl=(double)effLen/(double)gN; int slice=(int)(relPhase/sl);
        if(slice<0)slice=0; if(slice>=gN)slice=gN-1;
        double within=relPhase-(double)slice*sl; int mapped=v->glOrder[slice]%gN;
        double mRel=v->glRev[slice]?((double)mapped*sl+(sl-1.0-within)):((double)mapped*sl+within);
        if(slice!=v->glLastSlice){
            if(v->glLastSlice>=0){ v->scatXfadePhase=v->glPrevAbs; v->scatXfade=XF_N; }
            if(v->glRegenPend){   /* swap the pattern here, under cover of that crossfade */
                int keep=v->glLastSlice; glitch_regen(v); v->glLastSlice=keep; v->glRegenPend=0;
                gN=v->glN; while(gN>2 && effLen/gN<XF_N) gN>>=1;
                sl=(double)effLen/(double)gN; slice=(int)(relPhase/sl);
                if(slice<0)slice=0; if(slice>=gN)slice=gN-1;
                within=relPhase-(double)slice*sl; mapped=v->glOrder[slice]%gN;
                mRel=v->glRev[slice]?((double)mapped*sl+(sl-1.0-within)):((double)mapped*sl+within); }
            v->glLastSlice=slice; }
        relPhase=mRel; if(relPhase<0)relPhase=0; if(relPhase>=(double)effLen)relPhase=(double)effLen-1.0;
    }
    double absPhase=(double)effStart+relPhase; v->glPrevAbs=absPhase;
    double rawL,rawR;
    { double ap=absPhase; while(ap<0)ap+=(double)LEN; while(ap>=(double)LEN)ap-=(double)LEN;
      lb_loop_read(v->bufferL,v->bufferR,LEN,ap,&rawL,&rawR); }
    if(v->scatXfade>0){   /* raised-cosine crossfade from the pre-jump position (scatter declick) */
        double op=v->scatXfadePhase; while(op<0)op+=(double)LEN; while(op>=(double)LEN)op-=(double)LEN;
        double oL,oR; lb_loop_read(v->bufferL,v->bufferR,LEN,op,&oL,&oR);
        double t=0.5-0.5*cos(M_PI*(1.0-(double)v->scatXfade/(double)XF_N));
        rawL=oL*(1.0-t)+rawL*t; rawR=oR*(1.0-t)+rawR*t;
        v->scatXfadePhase+=rate; v->scatXfade--; }
    voice_antiimage(v,0,baseRate,&rawL,&rawR);   /* head 0 reads at baseRate */
    wear_apply(v,(int)(v-s->voice),0,absPhase,&rawL,&rawR,playing||scrubbing);   /* Tape Wear, where head 1 actually is on the tape */
    /* Keep the tape rolling while the release is still open. Pausing only clears `playing`,
     * so the playhead used to FREEZE the moment you hit pause - the release envelope then
     * faded out one repeated sample, i.e. DC, which is silent. That made Release (and the
     * release half of any pause) sound instantaneous no matter where the knob sat. */
    int moving=playing||scrubbing||(v->playEnv>0.0005);
    if(moving){ v->playPhase+=rate;double dEnd=(double)effEnd,dStart=(double)effStart;
        /* Ping: REFLECT by the overshoot (was a clamp to the edge: a jump of up to 4 samples at 4x) */
        if(v->ph[0].mode==3&&!scrubbing){ if(v->playPhase>=dEnd){v->playPhase=2.0*(dEnd-1.0)-v->playPhase; if(v->playPhase<dStart)v->playPhase=dStart; v->ph[0].dir=-1;}
            else if(v->playPhase<dStart){v->playPhase=2.0*dStart-v->playPhase; if(v->playPhase>=dEnd)v->playPhase=dEnd-1.0; v->ph[0].dir=1;} }
        else { while(v->playPhase>=dEnd)v->playPhase-=(double)effLen;while(v->playPhase<dStart)v->playPhase+=(double)effLen; }
        if(v->ph[0].mode==4&&!scrubbing){ if(--v->ph[0].jumpCd<=0){         /* Jump: forward with periodic random leaps */
            v->ph[0].jumpCd=s->sync?(int)(sync_beatS(s)*0.25*(1+(int)((lb_rand(&v->rng)*0.5+0.5)*7.999))):(int)(SR*(0.06+0.5*(lb_rand(&v->rng)*0.5+0.5)));   /* SYNC: 1-8 sixteenths */
            v->scatXfadePhase=v->playPhase; v->scatXfade=XF_N;                 /* declick the leap */
            if(s->sync){ double g=loop_beatS(s,v)*0.25; int n16=(int)((double)effLen/g); if(n16<1)n16=1; v->playPhase=dStart+(double)(int)((lb_rand(&v->rng)*0.5+0.5)*(n16-0.001))*g; }   /* onto a 1/16 */
            else v->playPhase=dStart+(lb_rand(&v->rng)*0.5+0.5)*(double)effLen;
            while(v->playPhase>=dEnd)v->playPhase-=(double)effLen; } }
        v->playHead=(int)v->playPhase; }
    /* Amp envelope: attack fades in on trigger/unmute, release fades out on mute/pause/stop.
     * Attack 3ms..3s, Release 3ms..5s (param 0 = click-free floor); coeffs cached, recomputed on change. */
    if(v->ampAtk!=v->ampAtkCache){ double T=0.003*pow(1000.0,(double)v->ampAtk);    double k=1.0/(T*SR); if(k>1.0)k=1.0; v->ampAtkK=(float)k; v->ampAtkCache=v->ampAtk; }
    if(v->ampRel!=v->ampRelCache){ double T=0.003*pow(1666.667,(double)v->ampRel); double k=1.0/(T*SR); if(k>1.0)k=1.0; v->ampRelK=(float)k; v->ampRelCache=v->ampRel; }
    double gate=((playing||scrubbing) && !v->muted)?1.0:0.0;
    double ek=(gate>v->playEnv)?(double)v->ampAtkK:(double)v->ampRelK;
    v->playEnv += (gate-v->playEnv)*ek;
    /* Loop-boundary fade (click-free wrap), measured on the linear phase. The window is in
     * BUFFER samples, so at rate R the head crosses it in 128/R OUTPUT samples — at Speed +2 oct
     * (4x) that is 0.7 ms, and under tape wind (up to 32x, and pitch stacks on top) it collapses
     * to a hard edge that clicks on every wrap. Widen it with the read rate so the fade keeps a
     * constant ~2.9 ms of output time. At rate <= 1 this is exactly the old 128, so normal and
     * slowed playback are bit-identical; only the fast end changes. Clamped so a short loop can
     * never be swallowed by its own fades. */
    double _r0=fabs(baseRate); double _FD=128.0*(_r0>1.0?_r0:1.0);
    { double _cap=(double)effLen*0.25; if(_FD>_cap)_FD=_cap; }
    double _bf=1.0;
    if(boundRel<_FD)_bf=boundRel/_FD; else if(boundRel>(double)effLen-_FD)_bf=((double)effLen-boundRel)/_FD;
    if(_bf<0.0)_bf=0.0;
    /* Head 0 fades with its own mode; heads 1-3 add their own reads. */
    { Playhead *P0=&v->ph[0]; double t0=(P0->mode>0)?1.0:0.0; P0->env+=(t0-P0->env)*0.002;
      rawL*=P0->env; rawR*=P0->env; }
    double envSum=v->ph[0].env;
    for(int k=1;k<4;k++){ Playhead *P=&v->ph[k];
        double tg=(P->mode>0)?1.0:0.0; P->env+=(tg-P->env)*0.002;
        if(P->env<0.0005&&P->mode==0) continue;
        if(P->spd!=P->spdCache){ P->mult=0.25*pow(16.0,(double)P->spd); P->spdCache=P->spd; }
        double hl,hr; vbuf_read(v,P->phase,&hl,&hr);
        if(P->xf>0){ double ol,orr; vbuf_read(v,P->xfPhase,&ol,&orr); double w=(double)P->xf/(double)XF_N;   /* jump crossfade */
            hl=hl*(1.0-w)+ol*w; hr=hr*(1.0-w)+orr*w;
            if(moving) P->xfPhase+=baseRate*P->mult*((P->mode==2)?-1.0:(P->mode==3)?(double)P->dir:1.0);
            P->xf--; }
        voice_antiimage(v,k,baseRate*P->mult,&hl,&hr);   /* each head has its own rate */
        wear_apply(v,(int)(v-s->voice),k,P->phase,&hl,&hr,moving);   /* every head wears the tape */
        double hrel=P->phase-(double)effStart;
        while(hrel<0)hrel+=(double)effLen; while(hrel>=(double)effLen)hrel-=(double)effLen;
        double _rk=fabs(baseRate*P->mult); double _FDk=128.0*(_rk>1.0?_rk:1.0);   /* same rate-scaled fade, per head */
        { double _cap=(double)effLen*0.25; if(_FDk>_cap)_FDk=_cap; }
        double hbf=1.0; if(hrel<_FDk)hbf=hrel/_FDk; else if(hrel>(double)effLen-_FDk)hbf=((double)effLen-hrel)/_FDk;
        if(hbf<0.0)hbf=0.0;
        double hv=(double)v->hVol[k], hp=(double)v->hPan[k];   /* per-head Vol + balance (center = unity, no level change) */
        double hpl=(hp<=0.0)?1.0:(1.0-hp), hpr=(hp>=0.0)?1.0:(1.0+hp);
        double hg=P->env*hbf*hv;
        rawL+=hl*hg*hpl; rawR+=hr*hg*hpr; envSum+=P->env;
        if(moving){ double pr=baseRate*P->mult;   /* heads 1-3 roll through the release too */
            if(P->mode==2) pr=-pr; else if(P->mode==3) pr*=(double)P->dir;
            P->phase+=pr;
            if(P->mode==3){ if(P->phase>=(double)effEnd){P->phase=2.0*((double)effEnd-1.0)-P->phase; if(P->phase<(double)effStart)P->phase=(double)effStart; P->dir=-1;}   /* reflect */
                            else if(P->phase<(double)effStart){P->phase=2.0*(double)effStart-P->phase; if(P->phase>=(double)effEnd)P->phase=(double)effEnd-1.0; P->dir=1;} }
            else { while(P->phase>=(double)effEnd)P->phase-=(double)effLen;
                   while(P->phase<(double)effStart)P->phase+=(double)effLen; }
            if(P->mode==4){ if(--P->jumpCd<=0){                              /* Jump: periodic random leaps */
                P->jumpCd=s->sync?(int)(sync_beatS(s)*0.25*(1+(int)((lb_rand(&v->rng)*0.5+0.5)*7.999))):(int)(SR*(0.06+0.5*(lb_rand(&v->rng)*0.5+0.5)));
                P->xfPhase=P->phase; P->xf=XF_N;
                if(s->sync){ double g=loop_beatS(s,v)*0.25; int n16=(int)((double)effLen/g); if(n16<1)n16=1; P->phase=(double)effStart+(double)(int)((lb_rand(&v->rng)*0.5+0.5)*(n16-0.001))*g; }
                else P->phase=(double)effStart+(lb_rand(&v->rng)*0.5+0.5)*(double)effLen;
                while(P->phase>=(double)effEnd)P->phase-=(double)effLen; } } } }
    if(envSum>1.0){ double nrm=1.0/sqrt(envSum); rawL*=nrm; rawR*=nrm; }   /* keep level sane as heads stack */
    /* Pitch (P2 knob 1): Signalsmith Stretch, independent of the playback rate.
     * The shifter runs one 128-frame block late (psIn this block -> psOut next block).
     * Engage: feed it, wait its latency, then crossfade to its output while nudging
     * every playhead forward by that latency so the loop stays in time. Disengage:
     * crossfade back and nudge the heads back. */
    { int want=(v->clock>0.005f||v->clock<-0.005f);
      /* No ps_reset() here. Signalsmith's reset() zeroes the STFT hop counter, so every
       * shifter engaged in the same block (a session load) re-aligned and their FFTs all
       * fired in one callback: profiled at 650 us peak against 160 avg. It is also not
       * needed: psLat is a full window + 128, so the warm-up flushes anything from a
       * previous engagement before the crossfade opens. */
      if(want&&!v->psActive&&v->ps){ v->psActive=1; v->psWarm=0; v->psMix=0.0; v->psLat=ps_latency(v->ps)+128*(PS_D+1); v->psCache=-99.0f;
          v->psEngBlock=s->blockNo; v->psLate=0; v->psReady=1.0; }
      if(v->psActive){
        if(v->clock!=v->psCache&&want){ atomic_store_explicit(&v->psSemiReq,v->clock*12.0f,memory_order_relaxed); v->psCache=v->clock; }   /* the worker applies it */
        v->psInL[n]=(float)rawL; v->psInR[n]=(float)rawR;
        double target=0.0;
        if(want){ if(v->psWarm<v->psLat){ v->psWarm++; if(v->psWarm==v->psLat) v->psNudge=v->psLat; } else target=1.0; }
        else if(v->psWarm>=0){ int _n=(v->psWarm>=v->psLat); v->psWarm=-1; if(_n)v->psNudge=-v->psLat; }   /* only undo the forward nudge if it happened */
        v->psMix+=(target-v->psMix)*0.004;   /* ~6 ms ramp */
        if(v->psNudge){ double d=(double)v->psNudge; v->psNudge=0;   /* keep time: the shifted stream lags by psLat */
            for(int k=0;k<4;k++) head_jump(v,k,d); }
        v->psReady+=((v->psLate?0.0:1.0)-v->psReady)*0.015;   /* worker late: ride to dry over ~3 ms, back when results resume */
        { double m=v->psMix*v->psReady;
          rawL=rawL*(1.0-m)+(double)v->psOutL[n]*m; rawR=rawR*(1.0-m)+(double)v->psOutR[n]*m; }
        if(!want&&v->psMix<0.0005){ v->psActive=0; v->psMix=0.0; }
      } }
    double _amp=v->playEnv*_bf;
    double sL=rawL,sR=rawR;
    sL=voice_saturate(sL,(double)v->saturation);sR=voice_saturate(sR,(double)v->saturation);
    voice_wowflutter_stereo(v,&sL,&sR,(double)v->wowFlutter);
    dj_filter_stereo(v,s->loopFilterMode,&sL,&sR);
    tilt_eq_stereo(v,&sL,&sR);studer_eq_stereo(v,&sL,&sR);
    if(s->stability>0.005f){sL=apply_stability(sL,(double)s->stability,&v->rng);sR=apply_stability(sR,(double)s->stability,&v->rng);
        double stabK=0.2+(double)s->stability*0.6;
        v->stabLpStateL+=stabK*(sL-v->stabLpStateL);sL=v->stabLpStateL;
        v->stabLpStateR+=stabK*(sR-v->stabLpStateR);sR=v->stabLpStateR;}
    /* Per-track clock degradation (SR hold + aliasing hiss, Mood-style) and compressor. */
    master_comp(&sL,&sR,(double)v->comp,&v->cEnvL,&v->cEnvR);
    sL*=s->tapeGain; sR*=s->tapeGain;
    v->volSm+=((double)v->volume-v->volSm)*0.00227;   /* ~10ms smoothing (no zipper) */
    v->panSm+=((double)v->pan   -v->panSm)*0.00227;
    double vol=v->volSm*_amp,pn=v->panSm;   /* _amp = click-free env x boundary fade */
    /* panSm is smoothed per sample but converges: once the knob stops, pn stops moving and
     * the pair is reused. 1e-4 of pan is ~0.0008 dB, far under the dither floor. */
    if((v->panL_c==0.0&&v->panR_c==0.0)||fabs(pn-(double)v->panTrigCache)>1e-4){
        v->panL_c=cos((pn+1.0)*0.25*M_PI); v->panR_c=sin((pn+1.0)*0.25*M_PI); v->panTrigCache=(float)pn; }
    double panL=v->panL_c,panR=v->panR_c;
    *outL=sL*vol*panL;*outR=sR*vol*panR;
    /* Sends are STEREO, post-pan: the bus gets what you hear from the loop. They were a
     * mono sum, which made every delay-type Palette effect (Collage, Cascade, Reels,
     * Reverse) come back mono on a stereo loop - the reverbs only hid it because they
     * generate their own width (user report, 0.9.0). */
    double sGL=sL*vol*panL, sGR=sR*vol*panR;
    *sendAL=sGL*(double)v->send;  *sendAR=sGR*(double)v->send;    /* Send A -> delay bus */
    *sendBL=sGL*(double)v->sendB; *sendBR=sGR*(double)v->sendB;   /* Send B -> reverb bus */
}

/* ---- Disintegration pass ---- */
static void voice_disintegrate_pass(Voice *v) {
    if(v->loopLen<=0||!v->bufferL||!v->bufferR)return;
    /* PROGRESSIVE dissolve. The old pass used a fixed one-pole at k=0.15 — about a 1 kHz
     * low-pass — slammed onto the whole buffer, so the very FIRST overdub was already as dark
     * as the effect ever gets. Now the coefficient starts at ~0.85 (a gentle roll-off near
     * 13 kHz) and falls toward that old 0.15 over roughly six passes, with the saturation,
     * wow/flutter and level loss ramping in alongside. Each pass also compounds on the last,
     * so the loop genuinely dissolves step by step instead of in one jump:
     *   pass 1 ~13 kHz, 2 ~5.4 kHz, 3 ~3.2 kHz, 4 ~2.2 kHz, 5 ~1.7 kHz ... -> ~1.1 kHz */
    if(v->disintFade<=0.0||v->disintCache!=(float)v->disintGen){
        v->disintFade=pow(0.55,(double)v->disintGen); v->disintCache=(float)v->disintGen; }
    double fade=v->disintFade;                             /* 1.0 on the first pass -> 0 */
    double stabK=0.15+0.70*fade;
    double satAmt=(double)v->saturation*0.3*(1.0-0.5*fade);
    double wfAmt =(double)v->wowFlutter*0.2*(1.0-0.5*fade);
    double trim  =1.0-0.02*(1.0-fade);                     /* no level loss on the first pass */
    for(int i=0;i<v->loopLen;i++){
        double xL=(double)v->bufferL[i]/32768.0,xR=(double)v->bufferR[i]/32768.0;
        xL=voice_saturate(xL,satAmt);xR=voice_saturate(xR,satAmt);
        voice_wowflutter_stereo(v,&xL,&xR,wfAmt);
        v->stabLpStateL+=stabK*(xL-v->stabLpStateL);xL=v->stabLpStateL;
        v->stabLpStateR+=stabK*(xR-v->stabLpStateR);xR=v->stabLpStateR;xL*=trim;xR*=trim;
        v->bufferL[i]=lb_quant16(lb_clampd(xL,-1.0,1.0),&v->ditRng);   /* dithered: a Disint pass re-quantizes the whole buffer */
        v->bufferR[i]=lb_quant16(lb_clampd(xR,-1.0,1.0),&v->ditRng);}
    if(v->disintGen<64)v->disintGen++;                     /* next pass goes further */
}

/* ---- MIDI-keyboard polyphony (plays a loop's buffer pitched, through its FX) ---- */
static void poly_note_on(loopex_t *s, int loopIdx, int note, int vel) {
    if(loopIdx<0||loopIdx>=NUM_VOICES)return;
    Voice *lp=&s->voice[loopIdx]; if(lp->loopLen<=0)return;   /* nothing recorded yet */
    int slot=-1; for(int i=0;i<POLY_VOICES;i++) if(!s->poly[i].active){slot=i;break;}
    if(slot<0){ double lo=1e9; for(int i=0;i<POLY_VOICES;i++) if(s->poly[i].env<lo){lo=s->poly[i].env;slot=i;} } /* steal quietest */
    PolyVoice *pv=&s->poly[slot];
    int effStart=(int)(lp->loopStart*(float)lp->loopLen);
    pv->active=1; pv->releasing=0; pv->note=note; pv->loopIdx=loopIdx;
    pv->phase=(double)effStart; pv->rate=pow(2.0,(double)(note-s->rootNote)/12.0);
    pv->env=0.0; pv->vel=(float)vel/127.0f; pv->djMode=lp->djMode;
    bq_reset(&pv->djA);bq_reset(&pv->eqLow);bq_reset(&pv->eqMid);bq_reset(&pv->eqHigh);bq_reset(&pv->tiltLo);bq_reset(&pv->tiltHi);
}
static void poly_note_off(loopex_t *s, int note) {   /* match by note only -> never a stuck note */
    for(int i=0;i<POLY_VOICES;i++){ PolyVoice *pv=&s->poly[i]; if(pv->active&&!pv->releasing&&pv->note==note)pv->releasing=1; }
}
/* per-block: refresh each active poly voice's filter/EQ coeffs from its loop */
static void poly_prep(loopex_t *s) {
    for(int i=0;i<POLY_VOICES;i++){ PolyVoice *pv=&s->poly[i]; if(!pv->active)continue;
        if(pv->loopIdx<0||pv->loopIdx>=NUM_VOICES){pv->active=0;continue;}
        Voice *lp=&s->voice[pv->loopIdx]; pv->djMode=lp->djMode;
        if(lp->djMode<0)bq_copy_coeffs(&pv->djA,&lp->djLpA); else if(lp->djMode>0)bq_copy_coeffs(&pv->djA,&lp->djHpA);
        bq_copy_coeffs(&pv->eqLow,&lp->eqLow);bq_copy_coeffs(&pv->eqMid,&lp->eqMid);bq_copy_coeffs(&pv->eqHigh,&lp->eqHigh);
        bq_copy_coeffs(&pv->tiltLo,&lp->tiltLo);bq_copy_coeffs(&pv->tiltHi,&lp->tiltHi);
    }
}
/* per-sample: read buffer pitched, apply loop FX (sat/filter/tilt/EQ), pan/vol, accumulate */
static inline void poly_sample(loopex_t *s, double *mixL, double *mixR, double *sAL, double *sAR, double *sBL, double *sBR) {
    for(int pi=0;pi<POLY_VOICES;pi++){ PolyVoice *pv=&s->poly[pi]; if(!pv->active)continue;
        Voice *lp=&s->voice[pv->loopIdx]; if(lp->loopLen<=0){pv->active=0;continue;}
        int effStart=(int)(lp->loopStart*(float)lp->loopLen); if(effStart<0)effStart=0; if(effStart>lp->loopLen-1)effStart=lp->loopLen-1;
        int avail=lp->loopLen-effStart; if(avail<1)avail=1;
        int effLen=(int)((double)lp->loopEnd*(double)lp->loopLen); if(effLen<256)effLen=256; if(effLen>avail)effLen=avail;   /* End = length */
        int effEnd=effStart+effLen;
        while(pv->phase>=(double)effEnd)pv->phase-=(double)effLen; while(pv->phase<(double)effStart)pv->phase+=(double)effLen;
        double l,r;
        { double pq=pv->phase; int PL=lp->loopLen;
          while(pq<0)pq+=(double)PL; while(pq>=(double)PL)pq-=(double)PL;
          lb_loop_read(lp->bufferL,lp->bufferR,PL,pq,&l,&r); }
        pv->phase+=pv->rate;
        if(pv->releasing){ pv->env+=(0.0-pv->env)*0.00015; if(pv->env<0.0004){pv->active=0;continue;} }
        else pv->env+=(1.0-pv->env)*0.0045;
        double g=pv->env*(double)pv->vel; l*=g; r*=g;
        l=voice_saturate(l,(double)lp->saturation); r=voice_saturate(r,(double)lp->saturation);
        if(pv->djMode!=0){ l=bq_L(&pv->djA,l); r=bq_R(&pv->djA,r); }
        if(fabs(lp->tiltEQ)>=0.01){ l=bq_L(&pv->tiltLo,l);l=bq_L(&pv->tiltHi,l); r=bq_R(&pv->tiltLo,r);r=bq_R(&pv->tiltHi,r); }
        if(fabs(lp->eqBass)>0.007){l=bq_L(&pv->eqLow,l);r=bq_R(&pv->eqLow,r);}
        if(fabs(lp->eqPresAmt)>0.007){l=bq_L(&pv->eqMid,l);r=bq_R(&pv->eqMid,r);}
        if(fabs(lp->eqTreble)>0.007){l=bq_L(&pv->eqHigh,l);r=bq_R(&pv->eqHigh,r);}
        double vol=(double)lp->volume,pn=(double)lp->pan;
        double panL=cos((pn+1.0)*0.25*M_PI),panR=sin((pn+1.0)*0.25*M_PI);
        *mixL+=l*vol*panL; *mixR+=r*vol*panR;
        { double gl=l*vol*panL, gr=r*vol*panR;   /* stereo, post-pan, same as voice_render */
          *sAL+=gl*(double)lp->send; *sAR+=gr*(double)lp->send; *sBL+=gl*(double)lp->sendB; *sBR+=gr*(double)lp->sendB; }
    }
}

/* ---- Lifecycle ---- */
#define DRIFT_N 4
static const int DRIFT_LEN[DRIFT_N] = { 24001, 41011, 62003, 89017 };  /* ~0.54/0.93/1.41/2.02 s, coprime line lengths */
static void *create_instance(const char *module_dir, const char *json_defaults) {
    pfx_order_init();
    (void)module_dir;(void)json_defaults;
    loopex_t *s=(loopex_t*)calloc(1,sizeof(loopex_t));if(!s)return NULL;
    for(int i=0;i<NUM_VOICES;i++){Voice *v=&s->voice[i];
        { size_t nb=(size_t)LOOP_SAMPLES*sizeof(int16_t);   /* mmap, like the undo slots they get swapped with: one uniform set, one way to free it */
          v->bufferL=(int16_t*)mmap(NULL,nb,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
          v->bufferR=(int16_t*)mmap(NULL,nb,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
          if(v->bufferL==MAP_FAILED||v->bufferR==MAP_FAILED){ for(int j=0;j<=i;j++){ if(s->voice[j].bufferL&&s->voice[j].bufferL!=MAP_FAILED)munmap(s->voice[j].bufferL,nb); if(s->voice[j].bufferR&&s->voice[j].bufferR!=MAP_FAILED)munmap(s->voice[j].bufferR,nb); } free(s); return NULL; } }
        v->flutNextMax=0.5;v->rng=12345+i*7919;v->ditRng=0x9E3779B9u+(uint32_t)i*2654435761u;   /* instance state, not settings */
        v->psCache=-99.0f;v->psActive=0;v->psMix=0.0;v->psNudge=0;
        voice_defaults(v);   /* every user-settable value: shared with Sessions > Reset */
        /* Stagger the STFT hop phase so the 16 FFTs (one per 512-sample interval each) never
         * land in one callback. Interleaved, not consecutive: (i*512)/16 put loops 1-4 all in
         * the same 128-sample block phase, which is the common "Pitch on the first few loops"
         * case. i%4 picks the block phase, i/4 the offset inside it. Blocks are always 128,
         * which divides 512, so the phase set here holds for the life of the instance. */
        v->ps=ps_create(44100.0f,128,(i%4)*128+(i/4)*32);
    }
    s->globalSat=0.0f;s->masterComp=0.0f;s->masterLoCut=20.0f;s->masterHiCut=20000.0f;s->masterVol=1.0f;
    s->preamp=1.0f;s->overdubMode=1.0f;s->stability=0.0f;s->selTrack=1;s->rng=42;   /* 1 = Clean; overdub 1 = Multiply default */
    s->midiIn=0;s->midiOut=0;s->midiOutPrev=0;s->armThresh=0.08f;
    s->tapeNoise=0.5f;s->tapeDrive=0.0f;s->tapeHF=1.0f;s->tapeLoCut=0.0f;s->tapeWow=0.0f;s->tapeFlut=0.0f;s->tapeGen=0.0f;
    s->globalWowFlut=0.0f;s->inputMonitor=0.5f;s->inputGain=1.0f;s->gFlutNextMax=0.5;
    for(int k=0;k<3;k++){ bq_reset(&s->masterLo[k]); bq_reset(&s->masterHi[k]); }
    s->loOneL=s->loOneR=s->hiOneL=s->hiOneR=0.0; s->loOneK=s->hiOneK=0.0; s->eqPoles=2;
    s->cpuPct=0.0; s->cpuPeak=0.0; s->rootNote=60;
    atomic_store(&s->waveReq,0); atomic_store(&s->waveRdy,-1); s->waveOutTrack[0]=s->waveOutTrack[1]=-1;   /* C3 plays the loop at its recorded speed */
    for(int i=0;i<NUM_PSLOTS;i++){s->pslot[i].idx=-1;bq_reset(&s->pslot[i].toneFilt);}
    for(int i=0;i<NUM_PUNCH;i++){s->punchParams[i][0]=0.5f;s->punchParams[i][1]=0.5f;s->punchParams[i][2]=1.0f;s->punchParams[i][3]=1.0f;s->punchPress[i]=0.0f;}
    s->punchParams[15][0]=1.0f;   /* PalFX: Veil, the last effect in the list, as the UI default */
    s->inLow=0.0f;s->inMid=0.0f;s->inMidFreq=0.5f;s->inHigh=0.0f;s->inHighFreq=0.748f;   /* 0.748 on the log sweep = 10 kHz, the 424's shelf */
    s->inLowFreq=0.39794f;   /* 40*10^0.398 = 100 Hz, the 424's shelf */
    s->dynMode=0;s->dynSense=0.5f;s->dynSize=8;s->dynSpread=16;   /* defaults: Size = Free (record until quiet), Spread = all 16 pads */s->dynError=0.0f;s->dynSustain=1.0f;
    s->dynRecVoice=-1;s->dynRecLeft=0;s->dynHold=0;s->dynRounded=0;s->dynOverwrite=0;s->dynWait=0;s->dynFull=0;s->clkTick=0;s->clkAge=1<<29;s->clkFire=0;s->clkSeenStart=0;s->sync=0;s->bpm=120.0;s->beatPos=0.0;s->beatIdx=0;s->barIdx=0;s->startEvt=0;s->gridLocked=0;s->dynSizeS=4;s->dynClkIdx=-1;s->fx.syncIdx=-999999;s->dynSenseCache=-1.0f;s->dynThrCache=0.0;s->dynArmed=0;s->dynCursor=0;s->dynClockLeft=1;s->dynCount=0;s->dynLastPad=-1;
    bq_reset(&s->inEqLo);bq_reset(&s->inEqMid);bq_reset(&s->inEqHi);bq_reset(&s->inTapeLp);bq_reset(&s->inTapeHp);
    bq_reset(&s->inBump); s->bumpCache=-1.0f;
    s->busA=pfx_create(44100.0f); s->busB=pfx_create(44100.0f); s->punchFx=pfx_create(44100.0f);
    if(s->punchFx)pfx_select(s->punchFx,28);   /* Veil */
    for(int i=0;i<3;i++){ atomic_store(&s->fxSel[i],-1); atomic_store(&s->fxBusy[i],0); }
    /* Undo slots come from mmap, not calloc: glibc served 320 MB of calloc from the heap and
     * zeroed it (used memory jumped 360 MB). Anonymous mmap pages stay virtual until written. */
    for(int k=0;k<UNDO_N;k++){ UndoRec *r=&s->hist[k]; size_t nb=(size_t)LOOP_SAMPLES*sizeof(int16_t);
        r->bufL=(int16_t*)mmap(NULL,nb,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        r->bufR=(int16_t*)mmap(NULL,nb,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        r->gen =(uint16_t*)mmap(NULL,nb,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        r->type=UR_NONE; r->genCur=1;
        if(r->bufL==MAP_FAILED||r->bufR==MAP_FAILED||r->gen==MAP_FAILED){
            for(int j=0;j<=k;j++){ if(s->hist[j].bufL!=MAP_FAILED&&s->hist[j].bufL)munmap(s->hist[j].bufL,nb); if(s->hist[j].bufR!=MAP_FAILED&&s->hist[j].bufR)munmap(s->hist[j].bufR,nb); if(s->hist[j].gen!=MAP_FAILED&&s->hist[j].gen)munmap(s->hist[j].gen,nb); }
            for(int j=0;j<NUM_VOICES;j++){ munmap(s->voice[j].bufferL,nb); munmap(s->voice[j].bufferR,nb); } free(s); return NULL; } }
    s->histTop=0; s->histN=0; s->histGroup=0; s->odRec=-1; s->undoMsg[0]=0; atomic_store(&s->undoReq,0); atomic_store(&s->disintReq,0);
    s->tapeHold=0; s->tapeLs=0.0; s->tapeSpd=1.0; s->tapeGain=1.0;
    fxseq_init(&s->fx); s->punchFxId=28;   /* PalFX punch defaults to Veil */
    for(int i=0;i<DRIFT_N;i++){ s->drLen[i]=DRIFT_LEN[i];
        s->drL[i]=(float*)calloc((size_t)s->drLen[i],sizeof(float));
        s->drR[i]=(float*)calloc((size_t)s->drLen[i],sizeof(float));
        s->drW[i]=0; s->drPh[i]=0.25*i; s->drDL[i]=0.0f; s->drDR[i]=0.0f;
        s->drDcXL[i]=s->drDcYL[i]=s->drDcXR[i]=s->drDcYR[i]=0.0f; }
    s->selfDcXL=s->selfDcYL=s->selfDcXR=s->selfDcYR=0.0f;
    s->outDitRng=0x9E3779B9u;
    for(int i=0;i<DRIFT_N;i++) if(!s->drL[i]||!s->drR[i]){ for(int j=0;j<DRIFT_N;j++){ free(s->drL[j]); free(s->drR[j]); s->drL[j]=NULL; s->drR[j]=NULL; } break; }   /* partial alloc: disable Drift (guarded by drL[0]) */
    s->drInEnv=0.0; s->drSilent=0; s->drBleed=1.0f;
    s->driftAmt=0.0f; s->driftRate=0.30f; s->driftSize=0.50f; s->driftFb=0.60f;
    s->driftSupr=0.0f; s->driftBlur=0.40f; s->driftDamp=0.40f; s->driftMix=0.0f;
    s->driftSm[0]=0.0f; s->driftSm[1]=0.30f; s->driftSm[2]=0.50f; s->driftSm[3]=0.60f;
    s->driftSm[4]=0.0f; s->driftSm[5]=0.40f; s->driftSm[6]=0.40f; s->driftSm[7]=0.0f;
    s->mfCut=1.0f; s->mfReso=0.0f; s->mfCutSm=1.0f; s->mfResoSm=0.0f; s->mfMode=0; s->mClock=0.5f; s->mClockMode=0; s->mClockSpot=0; s->mclkRatioSm=1.0f; s->mclkWet=0.0f;
    s->perfTrem=0.0f; s->perfTremRate=0.08f; s->punchWidth=0.5f;   /* rate default -> di 0 = one pump per beat */
    s->masterEQ=1; s->masterGlue=0.0f;   /* 1 = MEQ_962 (enum declared later); asserted below */ s->tapeLimit=0.0f; master_eq_update(s); s->inSource=0; s->inChan=0; s->inSrcLive=1; s->tdCache=-1.0f; s->tdG=1.0; s->tdMk=1.0; s->loopFilterMode=0;
    s->laShm=NULL; s->laFd=-1; s->laRead=0; s->laSlotCur=-1;
#ifdef LOOPEX_HOSTED
    /* hosted: the S1-4 and M1-4 rings are private memory the host fills once per block through
     * loopex_hosted_feed_stems() (a stem the host does not give falls back to Line), same ring layout and same
     * private-cursor read as the shm. */
    s->laShm=(la_in_shm_t*)calloc(1,sizeof(la_in_shm_t));
    if(s->laShm){ s->laShm->magic=LA_IN_MAGIC; s->laShm->version=1; }
    s->bpaShm=NULL; s->bpaFd=-1; s->bpaRead=0; s->bpaSlotCur=-1;
    s->bpaShm=(bpa_shm_t*)calloc(1,sizeof(bpa_shm_t));
    if(s->bpaShm){ s->bpaShm->magic=BPA_MAGIC; s->bpaShm->version=1; }
#else
    { int fd=shm_open(LA_IN_SHM_NAME,O_RDONLY,0);   /* map Move's per-track audio if the host is streaming it */
      if(fd>=0){ void *p=mmap(NULL,sizeof(la_in_shm_t),PROT_READ,MAP_SHARED,fd,0);
        if(p!=MAP_FAILED) { s->laShm=(la_in_shm_t*)p; s->laFd=fd; } else close(fd); } }
    s->bpaShm=NULL; s->bpaFd=-1; s->bpaRead=0; s->bpaSlotCur=-1;
    { int fd=shm_open(BPA_SHM_NAME,O_RDONLY,0);     /* map Schwung's published stems if link_audio_publish is on */
      if(fd>=0){ void *p=mmap(NULL,sizeof(bpa_shm_t),PROT_READ,MAP_SHARED,fd,0);
        if(p!=MAP_FAILED) { s->bpaShm=(bpa_shm_t*)p; s->bpaFd=fd; } else close(fd); } }
#endif
    s->sendAType=14;s->sendBType=17;s->sendAM1=0.4f;s->sendAM2=0.5f;s->sendADrift=0.2f;s->sendBM1=0.5f;s->sendBM2=0.5f;s->sendBDrift=0.2f;
    if(s->busA)pfx_select(s->busA,s->sendAType); if(s->busB)pfx_select(s->busB,s->sendBType);
    s->stMix=0.0f;s->stStep=0.3f;s->stOdds=0.5f;s->stSize=0.5f;s->stReach=0.3f;s->stKind=0;s->stStepLeft=1;s->stRng=0x2233aa55u;
    s->dropAmt=0.0f;s->dropLeft=1;s->dropRng=0x9911bb77u;s->dropG=1.0;
    /* Session worker: demoted to SCHED_OTHER and pinned to cores 0-2 so it can never
     * starve the FIFO-70 audio callback (it would otherwise inherit that priority). */
    atomic_store(&s->sio.request,0); atomic_store(&s->sio.cancel,0);
    atomic_store(&s->sio.busy,0); atomic_store(&s->sio.applyState,0);
    atomic_store(&s->sio.status,0); atomic_store(&s->sio.slot,1);
    s->webSeen=-1000000000L; atomic_store(&s->webLoadVoice,-1);
    if(pthread_create(&s->sio.th,NULL,session_worker,s)==0){
        s->sio.active=1;
#ifndef LOOPEX_HOSTED   /* hosted: the host's OS schedules the workers, no pinning to Move's cores 0-2 */
        struct sched_param sp; memset(&sp,0,sizeof sp);
        pthread_setschedparam(s->sio.th,SCHED_OTHER,&sp);
        cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(0,&cs); CPU_SET(1,&cs); CPU_SET(2,&cs);
        pthread_setaffinity_np(s->sio.th,sizeof(cs),&cs);
        pthread_setname_np(s->sio.th,"lpx-sio");   /* visible as the thread comm under /proc (world-readable, unlike maps) */
#endif
        atomic_store(&s->sio.request,4);   /* populate the slot-name cache off the callback */
    }
    /* Pitch-shifter worker: same discipline (SCHED_OTHER, cores 0-2), woken per block by sem_post. */
    atomic_store(&s->psCancel,0); s->blockNo=0;
    for(int w=0;w<2;w++){ s->psArg[w].s=s; s->psArg[w].parity=w;
        if(sem_init(&s->psSem[w],0,0)==0 && pthread_create(&s->psTh[w],NULL,ps_worker,&s->psArg[w])==0){
            s->psThActive[w]=1;
#ifndef LOOPEX_HOSTED
            struct sched_param sp2; memset(&sp2,0,sizeof sp2);
            pthread_setschedparam(s->psTh[w],SCHED_OTHER,&sp2);
            cpu_set_t cs2; CPU_ZERO(&cs2); CPU_SET(0,&cs2); CPU_SET(1,&cs2); CPU_SET(2,&cs2);
            pthread_setaffinity_np(s->psTh[w],sizeof(cs2),&cs2);
            pthread_setname_np(s->psTh[w],w?"lpx-ps1":"lpx-ps0");
#endif
        } }
    /* Overtake: no sample browser (file I/O forbidden on the audio callback; live
     * looping records from the input). Browser stays empty and harmless. */
    return s;
}
static void destroy_instance(void *inst){loopex_t *s=(loopex_t*)inst;if(!s)return;
    if(s->sio.active){ atomic_store(&s->sio.cancel,1); atomic_store(&s->sio.request,1); /* wake */
        pthread_join(s->sio.th,NULL); s->sio.active=0; }   /* join BEFORE freeing buffers */
    atomic_store(&s->psCancel,1);
    for(int w=0;w<2;w++) if(s->psThActive[w]){ sem_post(&s->psSem[w]); pthread_join(s->psTh[w],NULL); s->psThActive[w]=0; sem_destroy(&s->psSem[w]); }   /* join BEFORE ps_destroy */
    { size_t nb=(size_t)LOOP_SAMPLES*sizeof(int16_t); for(int i=0;i<NUM_VOICES;i++){ munmap(s->voice[i].bufferL,nb); munmap(s->voice[i].bufferR,nb); ps_destroy(s->voice[i].ps); } }
    for(int i=0;i<4;i++){free(s->drL[i]);free(s->drR[i]);}
#ifdef LOOPEX_HOSTED
    free(s->laShm); free(s->bpaShm);
#else
    if(s->laShm)munmap(s->laShm,sizeof(la_in_shm_t)); if(s->laFd>=0)close(s->laFd);
    if(s->bpaShm)munmap(s->bpaShm,sizeof(bpa_shm_t)); if(s->bpaFd>=0)close(s->bpaFd);
#endif
    if(s->busA)pfx_destroy(s->busA); if(s->busB)pfx_destroy(s->busB); if(s->punchFx)pfx_destroy(s->punchFx);
    { size_t nb=(size_t)LOOP_SAMPLES*sizeof(int16_t); for(int k=0;k<UNDO_N;k++){ munmap(s->hist[k].bufL,nb); munmap(s->hist[k].bufR,nb); munmap(s->hist[k].gen,nb); } }   /* voice + record buffers are one permuted set: unmapping both frees all */
    free(s);}

/* ---- MIDI Handler ---- */
static void on_midi(void *inst, const uint8_t *msg, int len, int source) {
    loopex_t *s=(loopex_t*)inst;
    if(len>=1 && msg[0]>=0xF8 && source!=MOVE_MIDI_SOURCE_INTERNAL){   /* Move's clock (24 per beat) for Dynamic > Clock */
        if(msg[0]==0xF8){ s->clkTick++; s->clkAge=0;
            if(s->gridLocked){ double e=(double)s->clkTick/24.0-s->beatPos; if(fabs(e)>0.25) s->beatPos+=e; else s->beatPos+=e*0.1; }   /* pull the grid onto Move */
            long per=(long)(DYN_BEATS[dyn_size_idx(s)]*24.0+0.5); if(per<1)per=1;
            if(s->clkTick%per==0) s->clkFire=1; }
        else if(msg[0]==0xFA){ s->clkTick=0; s->clkSeenStart=1; s->clkAge=0; s->clkFire=1;   /* Start: bar 1, beat 1 */
            s->beatPos=0.0; s->beatIdx=-1; s->barIdx=-1; s->gridLocked=1; s->startEvt=1; }
        return; }
    if(len<3)return;
    if(msg[0]==0xF2){ long spp=(long)(msg[1]&0x7F)|((long)(msg[2]&0x7F)<<7);   /* Song Position (16ths): the bar without a Start */
        s->beatPos=(double)spp/4.0; s->clkTick=spp*6; s->beatIdx=(long)floor(s->beatPos); s->barIdx=(long)floor(s->beatPos/4.0); s->gridLocked=1; s->clkSeenStart=1; return; }
    uint8_t status=msg[0]&0xF0,d1=msg[1],d2=msg[2];

    /* Overtake: internal pad/knob input is owned by ui.js, which drives the DSP
     * via set_param("cmd", "tap:N" / "odub:N" / "clear:N" / "sel:N"). */
    if(source==MOVE_MIDI_SOURCE_INTERNAL) return;

    if(source==MOVE_MIDI_SOURCE_EXTERNAL) {
        if(s->midiIn!=1) return;   /* poly plays only in Keys mode (Off=ignore, Ctrl=LCXL handled by ui.js) */
        /* MIDI keyboard playing: ch1 -> selected loop, ch2..16 -> loops 2..16; 8-voice poly */
        int chan = msg[0] & 0x0F;
        int loopIdx = chan;   /* Keys: MIDI channel 1..16 -> loop 1..16, directly */
        if(status==0x90 && d2>0) { poly_note_on(s, loopIdx, (int)d1, (int)d2); return; }
        if(status==0x80 || (status==0x90 && d2==0)) { poly_note_off(s, (int)d1); return; }
        return;
    }
}

/* ---- Input EQ (record chain) ---- */
static void input_eq_update(loopex_t *s){
    /* Input EQ (0.9.5): a blend of the Studer 962 presence band (150 Hz-7 kHz, the wider and
     * more musical sweep) and the Tascam 424 MkII/MkIII channel EQ (100 Hz and 10 kHz shelf
     * points, +-12 dB mid - owner's manual p.11/36, spec p.45): 2nd-order shelves +-15 dB
     * with a sweepable low corner (40-400 Hz, default 100 = the 424's point) and a high
     * corner 3-15 kHz (default 10 kHz), mid +-12 dB. Every sweep is log, so each octave
     * gets the same knob travel. */
    double lDb=(double)s->inLow*15.0, mDb=(double)s->inMid*12.0, hDb=(double)s->inHigh*15.0;
    double lF=40.0*pow(10.0,(double)s->inLowFreq);                                                    /* 40 -> 400 Hz */
    double mF=150.0*pow(7000.0/150.0,(double)s->inMidFreq), hF=3000.0*pow(5.0,(double)s->inHighFreq);   /* 3 -> 15 kHz */
    if(fabs(lDb)>0.1)bq_set_lowshelf(&s->inEqLo,lF,lDb,0.7); else bq_reset(&s->inEqLo);
    if(fabs(mDb)>0.1)bq_set_peak(&s->inEqMid,mF,mDb,0.7); else bq_reset(&s->inEqMid);
    if(fabs(hDb)>0.1)bq_set_highshelf(&s->inEqHi,hF,hDb,0.7); else bq_reset(&s->inEqHi);
    if(s->tapeHF<0.99f){ double cut=2000.0*pow(20000.0/2000.0,(double)s->tapeHF); bq_set_lp(&s->inTapeLp,cut,0.707); }  /* tape HF rolloff */
    if(s->tapeLoCut>0.01f){ bq_set_hp(&s->inTapeHp,20.0*pow(40.0,(double)s->tapeLoCut),0.707); }                          /* tape low cut, 20 -> 800 Hz log */
}

/* ---- Tape transport wobble on the RECORD path (Wow = slow, Flutter = fast) ---- */
static inline void input_wowflutter(loopex_t *s, double *l, double *r, double wow, double flut){
    if(wow<0.005&&flut<0.005)return;
    int wr=s->iFlutWr; s->iFlutBufL[wr]=*l; s->iFlutBufR[wr]=*r;
    s->iFlutPhW+=TWOPI*0.7/SR;  if(s->iFlutPhW>TWOPI)s->iFlutPhW-=TWOPI;   /* ~0.7 Hz wow    */
    s->iFlutPhF+=TWOPI*7.3/SR;  if(s->iFlutPhF>TWOPI)s->iFlutPhF-=TWOPI;   /* ~7.3 Hz flutter */
    double off=2.0+wow*wow*60.0*(0.5+0.5*sin(s->iFlutPhW))+flut*flut*12.0*(0.5+0.5*sin(s->iFlutPhF));
    int cnt=wr+(int)floor(off); double frac=off-floor(off);
    int i0=cnt&(FLUTTER_BUF-1),i1=(cnt+1)&(FLUTTER_BUF-1);
    *l=s->iFlutBufL[i0]*(1.0-frac)+s->iFlutBufL[i1]*frac;
    *r=s->iFlutBufR[i0]*(1.0-frac)+s->iFlutBufR[i1]*frac;
    s->iFlutWr=(wr-1+FLUTTER_BUF)&(FLUTTER_BUF-1);
}
/* Generations: approximate N tape dubs — soft-sat + progressive darkening + hiss. */
/* Generations = N passes through the SAME machine, so the playhead loss filter is applied
 * N TIMES, not once with a lower cutoff. That distinction is audible: real generation
 * loss gets STEEPER as well as darker - a 4th-generation dub has an HF cliff a
 * 1st-generation one simply does not, because the slope compounds at 6 dB/oct per pass.
 * It also makes Generations depend on WHICH machine you are dubbing through, which it
 * previously did not: four passes through a 15 ips reel barely touch the signal, four
 * through VHS linear audio are devastating. That asymmetry is the physics, not a bug. */
#define GEN_PASSES 4
/* Generations: the input as if it had ALREADY been dubbed g*4 times on this machine - static,
 * not a process. Per pass: the machine's head loss (cascaded), its head bump (re-applied,
 * so reel dubs get boomier as well as darker), soft saturation and a little more hiss; the
 * fractional last pass is crossfaded so the knob is continuous. Wow per pass is added at
 * the input_wowflutter call. */
static inline void input_generations(loopex_t *s, double *l, double *r, double g,
                                     double lossK, uint32_t *rng){
    if(g<0.005)return;
    double mk=1.0/(1.0+g*0.4);
    *l=lb_tanh(*l*(1.0+g*0.8))*mk; *r=lb_tanh(*r*(1.0+g*0.8))*mk;
    if(lossK<0.999){                       /* Tapeless/Clean/Warp have no head to lose to */
        double passes=g*(double)GEN_PASSES; int nfull=(int)passes; double frac=passes-nfull;
        for(int i=0;i<GEN_PASSES;i++){
            double amt=(i<nfull)?1.0:((i==nfull)?frac:0.0);
            if(amt<=0.0)break;             /* fractional last stage keeps the knob smooth */
            s->genLpL[i]+=lossK*(*l-s->genLpL[i]); *l+=(s->genLpL[i]-*l)*amt;
            s->genLpR[i]+=lossK*(*r-s->genLpR[i]); *r+=(s->genLpR[i]-*r)*amt;
            if(s->genBumpOn){ double bl=bq_L(&s->genBump[i],*l), br=bq_R(&s->genBump[i],*r); *l+=(bl-*l)*amt; *r+=(br-*r)*amt; }   /* one more pass over the head */
        }
    }
    double n=lb_rand(rng)*0.004*g; *l+=n; *r+=n;
}

/* ---- Perform: Stumble (free-running probabilistic step glitch on the master) ---- */
static inline void stumble_sample(loopex_t *s, double *mixL, double *mixR){
    if(s->stMix<=0.001f)return;
    s->stRingL[s->stW]=(float)*mixL; s->stRingR[s->stW]=(float)*mixR;
    if(--s->stStepLeft<=0){
        int stepSamp=(int)((20.0+(double)s->stStep*980.0)*44.1);
        int left=0;
        if(s->sync){ static const double NB[9]={0.125,1.0/6.0,0.25,1.0/3.0,0.5,2.0/3.0,1.0,2.0,4.0};   /* 1/32 1/16T 1/16 1/8T 1/8 1/4T 1/4 1/2 1 bar */
            int ni=(int)((double)s->stStep*8.999); if(ni<0)ni=0; if(ni>8)ni=8; double bs=sync_beatS(s);
            stepSamp=(int)(NB[ni]*bs); double ph=fmod(s->beatPos,NB[ni]); left=(int)((NB[ni]-ph)*bs); }   /* on the grid */
        if(stepSamp<441)stepSamp=441; if(stepSamp>PUNCH_BUF/2)stepSamp=PUNCH_BUF/2; if(left<64||left>stepSamp)left=stepSamp;
        s->stStepLen=stepSamp; s->stStepLeft=left; s->stStepPos=0;
        s->stActive = (PRND(s->stRng) < (double)s->stOdds);
        if(s->stActive){
            s->stEffect = (s->stKind==0)? (int)(PRND(s->stRng)*4.0) : (s->stKind-1); if(s->stEffect>4)s->stEffect=4; if(s->stEffect<0)s->stEffect=0;   /* Random picks the 4 slice glitches, not the bitcrush */
            int slice=(int)((double)stepSamp*(0.05+0.95*(double)s->stSize)); if(slice<256)slice=256; if(slice>PUNCH_BUF/2)slice=PUNCH_BUF/2; s->stSliceLen=slice;
            int back=slice; if(s->stReach>0.0f){ int span=PUNCH_BUF-slice-2; if(span>0)back+=(int)(PRND(s->stRng)*(double)span*(double)s->stReach); }
            s->stSliceStart=((s->stW-back)%PUNCH_BUF+PUNCH_BUF)%PUNCH_BUF;
            s->stReadPhase=(s->stEffect==1)?(double)(slice-1):0.0; s->stGatePos=0; s->stRate=1.0;
        }
    }
    s->stStepPos++;
    if(s->stActive){
        double wl=*mixL,wr=*mixR; int e=s->stEffect;
        if(e==3){ int half=s->stSliceLen/2; double env=(s->stGatePos<half)?1.0:0.0; wl=*mixL*env; wr=*mixR*env; if(++s->stGatePos>=s->stSliceLen)s->stGatePos=0; }
        else if(e==4){ double lv=180.0; wl=floor(*mixL*lv+0.5)/lv; wr=floor(*mixR*lv+0.5)/lv; }   /* gentler crush */
        else { double pos=(double)s->stSliceStart+s->stReadPhase; wl=(double)ring_read(s->stRingL,pos); wr=(double)ring_read(s->stRingR,pos);
            double sp=s->stReadPhase, ep=(sp<s->stSliceLen-sp)?sp:s->stSliceLen-sp; const double SEF=48.0;  /* fade slice-loop edges */
            if(ep<SEF){ double f=ep/SEF; wl*=f; wr*=f; }
            if(e==1){ s->stReadPhase-=1.0; if(s->stReadPhase<0)s->stReadPhase+=s->stSliceLen; }
            else { s->stReadPhase+=s->stRate; if(s->stReadPhase>=s->stSliceLen)s->stReadPhase-=s->stSliceLen; if(e==2)s->stRate*=0.99997; } }
        double fade=1.0; const int FD=66;
        if(s->stStepPos<FD)fade=(double)s->stStepPos/FD; int rem=s->stStepLen-s->stStepPos; if(rem>=0&&rem<FD){double f=(double)rem/FD; if(f<fade)fade=f;}
        double m=(double)s->stMix*fade;
        *mixL=*mixL+(wl-*mixL)*m; *mixR=*mixR+(wr-*mixR)*m;
    }
    s->stW++; if(s->stW>=PUNCH_BUF)s->stW=0;
}
static inline void dropout_sample(loopex_t *s, double *mixL, double *mixR){
    if(s->dropAmt<=0.001f && s->dropG>0.9995){ return; }
    if(--s->dropLeft<=0){ s->dropLeft=(int)(SR*(0.02+PRND(s->dropRng)*0.15)); s->dropActive=(PRND(s->dropRng)<(double)s->dropAmt*0.4); }
    double target=s->dropActive?(1.0-(double)s->dropAmt):1.0;
    s->dropG += (target - s->dropG)*0.02;   /* ~1 ms glide: no click on the random edges */
    *mixL*=s->dropG; *mixR*=s->dropG;
}

/* ---- Master limiter: analog-style fast-attack peak duck + soft ceiling ---- */
/* ═══ Perform page 2 + Settings page 2 master stages ═══════════════════════ */



/* ---- Master low-pass filter — 12 voicings ported from Fizzik ---------------
 * Every mode is a LOW-PASS; the mode picks the analog character (SVF family:
 * Clean/SEM/MS-20/Steiner/Sallen-Key with diode-clipped resonance on MS-20/K35;
 * ladder family: 1/2/4-pole, Prophet, Oberheim, Diode-303, Vintage — ZDF with
 * tanh feedback for bounded self-oscillation). Clean-room VA math (Cytomic SVF +
 * Zavalishin ladder), the same engine as Fizzik's global filter. */
static const char *mfmode_opts[MF_NVOICE] = {
    "Clean","SEM","MS-20","Steiner","Ladder4","Ladder2","Ladder1","Prophet","Oberheim","Diode","K35","Vintage" };
static inline float mf_tanh(float x){ if(x<-3.0f)return -1.0f; if(x>3.0f)return 1.0f; float x2=x*x; return x*(27.0f+x2)/(27.0f+9.0f*x2); }
/* one channel, one sample; st = {ic1,ic2,z1,z2,z3,z4} */
static inline float mf_run(float *st, float x, float g, float reso, int voicing){
    if(reso<0)reso=0; if(reso>1)reso=1;
    if(voicing==0||voicing==1||voicing==2||voicing==3||voicing==10){   /* SVF family, LP out */
        float kmin,krange,drive=1.0f,trim;
        switch(voicing){
            case 1:  kmin=0.20f;  krange=1.65f; trim=0.68f; break;              /* SEM */
            case 2:  kmin=0.030f; krange=1.97f; drive=1.8f; trim=0.82f; break;  /* MS-20 */
            case 3:  kmin=0.10f;  krange=1.85f; drive=1.2f; trim=0.75f; break;  /* Steiner */
            case 10: kmin=0.050f; krange=1.90f; drive=1.5f; trim=0.78f; break;  /* Sallen-Key K35 */
            default: kmin=0.060f; krange=1.94f; trim=0.68f; break;              /* Clean */
        }
        float k=kmin+krange*(1.0f-reso);
        float a1=1.0f/(1.0f+g*(g+k)), a2=g*a1, a3=g*a2;
        float xin=(drive>1.01f)? mf_tanh(x*drive)*(1.0f/drive) : x;
        float v3=xin-st[1], v1=a1*st[0]+a2*v3, v2=st[1]+a2*st[0]+a3*v3;
        st[0]=2.0f*v1-st[0]+1e-20f; st[1]=2.0f*v2-st[1];
        return v2*(1.0f-(1.0f-trim)*reso);   /* low-pass; trim compensates resonance only, unity at reso 0 */
    }
    float G=g/(1.0f+g); int poles; float kmax,drive;
    switch(voicing){
        case 5:  poles=2; kmax=3.6f; drive=1.2f;  break;   /* Ladder 2-pole (12 dB) */
        case 6:  poles=1; kmax=2.4f; drive=1.1f;  break;   /* Ladder 1-pole (6 dB) */
        case 7:  poles=4; kmax=3.7f; drive=1.0f;  break;   /* Prophet — clean, creamy 24 dB */
        case 8:  poles=2; kmax=4.3f; drive=1.15f; break;   /* Oberheim — resonant 12 dB (SEM-ish) */
        case 9:  poles=4; kmax=4.5f; drive=1.8f;  break;   /* Diode / 303 — squelchy */
        case 11: poles=4; kmax=4.0f; drive=2.6f;  break;   /* Vintage — warm, heavily driven */
        default: poles=4; kmax=4.0f; drive=1.3f;  break;   /* Ladder 4-pole (24 dB) */
    }
    float k=kmax*reso;
    float xin=(drive>1.01f)? mf_tanh(x*drive)*(1.0f/drive) : x;
    float G2=G*G,G3=G2*G,G4=G3*G;
    float S1=st[2]*(1.0f-G),S2=st[3]*(1.0f-G),S3=st[4]*(1.0f-G),S4=st[5]*(1.0f-G);
    float Sigma=G3*S1+G2*S2+G*S3+S4;
    float y4lin=(G4*xin+Sigma)/(1.0f+k*G4);
    float u=xin-k*mf_tanh(y4lin);
    float v,y1,y2,y3,y4;
    v=(u -st[2])*G; y1=v+st[2]; st[2]=y1+v+1e-20f;
    v=(y1-st[3])*G; y2=v+st[3]; st[3]=y2+v;
    v=(y2-st[4])*G; y3=v+st[4]; st[4]=y3+v;
    v=(y3-st[5])*G; y4=v+st[5]; st[5]=y4+v;
    float lp=(poles==1)?y1:(poles==2)?y2:y4;
    float comp=1.0f+0.5f*k;
    return lp*comp;
}
static inline void master_filter(loopex_t *s, double *l, double *r){
    /* ~5 ms one-pole glide on cutoff + reso: sweeps are continuous, never stepped */
    s->mfCutSm  += (s->mfCut  - s->mfCutSm ) * 0.006f;
    s->mfResoSm += (s->mfReso - s->mfResoSm) * 0.006f;
    if(s->mfCutSm>=0.998f && s->mfResoSm<0.002f) return;   /* wide open, no reso = transparent */
    double fc = 30.0*pow(20000.0/30.0,(double)s->mfCutSm); if(fc>18000.0)fc=18000.0;
    float g=(float)tan(M_PI*fc/SR);
    int voic=s->mfMode; if(voic<0)voic=0; if(voic>=MF_NVOICE)voic=MF_NVOICE-1;
    *l=(double)mf_run(s->mfStL,(float)*l,g,s->mfResoSm,voic);
    *r=(double)mf_run(s->mfStR,(float)*r,g,s->mfResoSm,voic);
}

/* ---- Master Clock (Chase Bliss Mood-style): pitch shift + SR-crush ---------

 * K4 sets the ratio; musical mode snaps it to wide intervals (octaves / fifths /

 * thirds), continuous mode slides. A 2-head crossfaded delay pitches the master

 * without drift (same shifter as the per-loop Pitch); the further from 1x, the

 * more sample-rate decimation crush, for Mood's lo-fi grind. */

#define MCLK_W 4096

static inline double mclk_rd(const float *b, double pos){

    while(pos<0)pos+=MCLK_W; while(pos>=MCLK_W)pos-=MCLK_W;

    int i0=(int)pos, i1=i0+1; if(i1>=MCLK_W)i1=0; double f=pos-(double)i0;

    return (double)b[i0]*(1.0-f)+(double)b[i1]*f;

}

static const int MCLK_SEMI[13] = { -24,-19,-17,-12,-7,-5,0,5,7,12,17,19,24 };

static inline void master_clock(loopex_t *s, double *l, double *r){

    double _dryL=*l,_dryR=*r;

    /* The snap search and pow() depend only on the two knobs, yet ran every sample - and
     * so did the whole shifter below, at unity, crossfaded to dry with wet=0. Profiled at
     * ~100 us a block for nothing. Both are now cached / bypassed; pow() is strictly
     * positive, so mclkRatio==0 doubles as "never computed" with no init. */
    if(s->mclkRatio<=0.0 || s->mClock!=s->mclkKnobCache || s->mClockMode!=s->mclkModeCache){
        double semis=((double)s->mClock-0.5)*48.0;             /* +-24 st */
        if(s->mClockMode==0){ int best=6; double bd=1e9;         /* snap to musical intervals */
            for(int i=0;i<13;i++){ double dd=fabs(semis-MCLK_SEMI[i]); if(dd<bd){bd=dd;best=i;} } semis=MCLK_SEMI[best]; }
        s->mclkSemis=semis; s->mclkRatio=pow(2.0,semis/12.0);
        s->mclkKnobCache=s->mClock; s->mclkModeCache=s->mClockMode; }
    double semis=s->mclkSemis;

    float _wetT=(fabs(semis)<0.5)?0.0f:1.0f; s->mclkWet+=(_wetT-s->mclkWet)*0.02f;   /* crossfade dry<->shifted */

    double ratio = s->mclkRatio;           /* ~1 near unity; the wet crossfade fades it to true dry */

    s->mclkRatioSm += ((float)ratio - s->mclkRatioSm)*0.02f;  /* glide ratio: no zipper on K4 */

    double rr = s->mclkRatioSm;

    s->mclkBufL[s->mclkW]=(float)*l; s->mclkBufR[s->mclkW]=(float)*r;
    /* Unity: the output IS the dry signal. Ring stays warm (written above) so an engage
     * never reads stale audio; the write head still advances. */
    if(s->mclkWet<1e-4f && _wetT==0.0f){ s->mclkW=(s->mclkW+1)&(MCLK_W-1); return; }

    const double W=MCLK_W;

    s->mclkPh += (1.0 - rr); while(s->mclkPh>=W)s->mclkPh-=W; while(s->mclkPh<0)s->mclkPh+=W;

    double d1=s->mclkPh, d2=d1+W*0.5; if(d2>=W)d2-=W;

    double w1=0.5-0.5*cos(TWOPI*d1/W), w2=0.5-0.5*cos(TWOPI*d2/W), ws=w1+w2+1e-9;

    double rp1=(double)s->mclkW-d1, rp2=(double)s->mclkW-d2;

    double oL=(mclk_rd(s->mclkBufL,rp1)*w1+mclk_rd(s->mclkBufL,rp2)*w2)/ws;

    double oR=(mclk_rd(s->mclkBufR,rp1)*w1+mclk_rd(s->mclkBufR,rp2)*w2)/ws;

    s->mclkW=(s->mclkW+1)&(MCLK_W-1);

    /* SR-decimation crush: heavier as we pitch away from unity (down side hardest) */

    double dist = (rr<1.0)? (1.0/rr-1.0) : (rr-1.0);

    int df = 1 + (int)(dist*3.5); if(df<1)df=1; if(df>6)df=6;

    if(df>1){ if(++s->mclkCnt>=df){ s->mclkHoldL=oL; s->mclkHoldR=oR; s->mclkCnt=0; } oL=s->mclkHoldL; oR=s->mclkHoldR; }

    double _w=(double)s->mclkWet; *l=_dryL+(oL-_dryL)*_w; *r=_dryR+(oR-_dryR)*_w;

}

static inline void master_clockfilter(loopex_t *s, double *l, double *r){

    master_clock(s,l,r);

    master_filter(s,l,r);   /* filter sits after the clock */

}



/* ---- Perform K7/K8: rhythmic ducking pump, synced to the transport ---------
 * A sidechain-style volume duck on every beat division: gain drops hard on the
 * downbeat and breathes back up over the cycle. K7 = depth, K8 = rate (the beat
 * division). Locked to the Move tempo (punch_beat), so it sits with the loops. */
static const double PUMP_DIV[6] = { 1.0, 0.5, 1.0/3.0, 0.25, 1.0/6.0, 0.125 };  /* beats per cycle */
static inline void perf_pump(loopex_t *s, double *l, double *r){
    if(s->perfTrem<0.002f) return;
    int di=(int)((double)s->perfTremRate*5.99); if(di<0)di=0; if(di>5)di=5;
    double period=punch_beat()*PUMP_DIV[di]; if(period<64.0)period=64.0;
    s->tremPh += 1.0/period;
    if(s->sync){ double tgt=fmod(s->beatPos*punch_beat()/period,1.0), e=tgt-s->tremPh; e-=floor(e+0.5); s->tremPh+=e*0.0005; }   /* SYNC: slew onto the grid - never a jump */
    while(s->tremPh>=1.0)s->tremPh-=1.0; while(s->tremPh<0.0)s->tremPh+=1.0;
    double d=(double)s->perfTrem;
    /* Duck deepest at the downbeat (phase 0), recover over the cycle, then a short
     * smoothstep attack ducks back down just before the wrap. Both ends of the cycle
     * meet at the same gain (1-d), so there is no step and no click at the wrap. */
    double up=s->tremPh, env, a=0.10;                        /* attack = last 10% of the cycle */
    if(up < 1.0-a){ double t=up/(1.0-a); env=(1.0-d)+d*(t*t*(3.0-2.0*t)); }   /* release: (1-d) -> 1 */
    else          { double t=(up-(1.0-a))/a; env=1.0-d*(t*t*(3.0-2.0*t)); }   /* attack:  1 -> (1-d) */
    *l*=env; *r*=env;
}
/* ---- Master character / colour EQ (hardware console + sampler models) ------

 * Each preset = optional bit/SR crush -> saturation -> low shelf + mid peak +

 * high shelf, with a unity-ish makeup. Coefficients are clean-room voicings in

 * the spirit of the named units, not measured curves. */

/* Display order is a GRITTINESS RAMP: bypass, then the analogue voicings ordered by how hard
 * they saturate (962 0.03 -> Ampex 0.40), then the samplers by how harsh their converter is
 * (MPC60 30 kHz -> SP-1200 26 kHz -> Emu SP 22 kHz). The knob sweeps transparent to destroyed.
 * Sessions store the NAME, not this index, so the list can be reordered freely; legacy
 * sessions that stored a raw index are remapped in set_param. */
enum { MEQ_OFF=0, MEQ_962, MEQ_AIR, MEQ_SSL, MEQ_NEVE, MEQ_TRIDENT, MEQ_STUDER, MEQ_API, MEQ_AMPEX, MEQ_MPC, MEQ_S950, MEQ_SP12, MEQ_EMU, MEQ_N };
_Static_assert(MEQ_962==1, "create_instance defaults masterEQ to the literal 1");

static const char *meq_opts[MEQ_N] = { "Off","962","Air","SSL","Neve","Trident","Studer","API","Ampex","MPC","S950","SP12","Emu" };

/* {loHz,loDb, midHz,midDb,midQ, hiHz,hiDb, sat, crushHz(0=none), makeupDb, grit, bits, clip, asym, compand, bwHz} */
/* bwHz: RECONSTRUCTION-FILTER ceiling, 0 = none. Documented for all four samplers, so this
 *       is fact rather than voicing: the E-mus have NO recon filter at all (bare zero-order
 *       hold - the imaging is the sound), the MPC60 has a real 20 Hz-18 kHz output path, and
 *       the S950 runs a 6-pole 36 dB/oct MF6CN switched-capacitor filter whose cutoff the
 *       firmware locks to fc = fs*0.4 (Akai service manual voice block diagram). Built here
 *       as 3 cascaded biquads = 6th-order Butterworth.
 * poles: LoCut/HiCut order, so the Output filters behave like the selected machine's.
 *       DOCUMENTED: Neve 1073 HPF 18 dB/oct, SSL (Origin, '242-derived) HPF 18 dB/oct,
 *       Focusrite ISA 110 HPF and LPF both 18 dB/oct, API 550b/560 12 dB/oct, Akai S950
 *       6-pole 36 dB/oct MF6CN. Trident publish no slope (Softube's emulation says ~12),
 *       and the tape machines and E-mus publish none either - those stay at 2.
 * glueAtk/glueRel/glueKnee/glueDist: the Output compressor behaves like the dynamics unit the
 *       SAME maker built in the SAME era, since most of these consoles have no compressor of
 *       their own. Neve 1073 -> 33609 (the 2254 diode bridge as a stereo bus box): 3 ms, Auto
 *       release, soft knee reaching full ratio +6 dB over threshold, and THD that RISES with
 *       gain reduction - 0.075%% bypassed, 0.2%% compressing, 0.45%% limiting. That last figure
 *       is what glueDist models, and Neve is the only maker here who publishes it.
 *       Focusrite ISA 110 -> ISA 130 (VCA, documented soft knee, NO auto mode).
 *       API 550A -> API 2500 bus compressor. NOTE this pairing is by FUNCTION, not era: the
 *       550A is 1967 and the 2500 is 2000s, unlike Neve->33609 or ISA 110->ISA 130 which are
 *       genuine contemporaries. Chosen because it is the API bus compressor people actually
 *       use, and because it is exhaustively documented. Attack 3 ms and release 200 ms are
 *       real switch positions. glueDist is 0.00 and that is a FINDING, not laziness: no
 *       independent THD-under-gain-reduction measurement of a 2500 exists anywhere, and a
 *       2500-as-built THD under GR is unmeasured, but the THAT 2180 VCA inside it has a
 *       plotted datasheet FFT: 2nd harmonic -80.1 dB, 3rd -104 dB, and THD rising 3-4x
 *       once the VCA pulls gain. So API gets a SMALL, EVEN-order grit (-0.05) against
 *       the Neve's larger odd-order 0.35 - component-level data, not whole-unit, and
 *       the 2510/2520 and output transformer remain undocumented. Knee width: a choice.
 * thrust: API's patented THRUST sidechain filter (US 5,170,437), the one mechanism nothing
 *       else here has. It tilts the signal feeding the DETECTOR - not the audio - by
 *       +10 dB/decade, -15 dB at 20 Hz to +15 dB at 20 kHz, pivoting near 632 Hz. Bass
 *       therefore stops driving the gain reduction, which is why an API keeps its low end
 *       while compressing. Modelled as a first-order tilt, an approximation of the patent's
 *       five-stage RC ladder.
 *       Studer -> its own desk limiter (PDM/VCA, program-dependent release).
 *       Trident -> CB9146 (FET). NOTE: every CB9146 figure is a forum reading of a panel
 *       photograph - no manufacturer documentation exists - so treat it as the weakest row.
 *       Ampex made no compressor, and neither did E-mu or Akai in this era: confirmed, so the
 *       tape and sampler rows get class-appropriate timings rather than a borrowed unit.
 * limCeil: where Limit starts working, following each unit's documented headroom (API clips
 *       at +30 dBm, highest here; Ampex is the most gradual at 0.3%% -> 3%% over +9 VU). The
 *       KNEE follows `clip`, so converters rail where consoles and tape bend. */
/* bits: converter word length, 0 = none (only the 12-bit samplers quantise).
 * clip: 0 = soft tanh (valve, transformer, tape), 1 = hard (a converter has a rail).
 * compand: quantise on a mu-law curve rather than linearly. The MPC60's service manual calls
 *       its format "12 bit sample resolution, special non-linear format, reduced noise" -
 *       companded, so its quantisation noise scales with signal instead of sitting at a fixed
 *       floor. Akai never say WHICH law, so mu-law (mu=255) is MY CHOICE: period-correct and
 *       it behaves as they describe. The E-mus are documented 12-bit LINEAR and stay at 0.
 * asym: 0..1 even-harmonic content from an asymmetric transfer - what "warmth" actually is.
 *       NOTE: transformer-coupled does NOT imply even-harmonic. Sound On Sound's bench
 *       measurement of a 1073N found the Neve THIRD-harmonic dominant, so its asym is low
 *       despite the Marinair/LO1166 transformers. Where a unit's harmonic order is not
 *       documented (Trident A-Range), asym is left modest and that gap is recorded here
 *       rather than guessed at. After researching all of these: NO manufacturer states the
 *       harmonic order behind any of its THD figures. The Neve is the single exception, via
 *       an independent bench measurement. So asym is deliberately NOT used as a big
 *       differentiator - doing that would be inventing character the sources do not support.
 *       Three independent confirmations that the folk premise is wrong: Sound On Sound measured
 *       the Neve 1073 THIRD-harmonic dominant; Studer specify the A800's THD explicitly as 3rd
 *       and publish no even-order figure at all; Ampex document the ATR-102 at <0.3% 3rd but
 *       <0.1% even-order at reference. Transformers and tape do NOT imply even harmonics.
 * `Air` = Focusrite ISA 110, the EQ Rupert Neve designed in 1985 for the Focusrite Studio
 * Console built for AIR Studios Montserrat - hence the name, and hence the nickname its top
 * end still carries. Voiced for what that range is known for: an HF shelf higher than anything
 * else here (the ISA's shelf switches 8/12/16 kHz - this takes 16), a little upper-mid relief
 * so it reads open rather than forward, a firm-but-not-fat LF near the ISA's 110 Hz shelf
 * point, and modest even-harmonic content from its Lundahl input transformer. Unlike the 962
 * this is a clean-room voicing in the spirit of the unit, NOT fitted to measured curves. */
/* `962` = the Studer 961/962 mixing DESK, per its service manual 1.7.2: response
 * +0.5/-1 dB, -3 dB at 4.5 Hz and 45 kHz, THD <0.03% at +6 dBu, EIN <=-125 dBu. A
 * broadcast desk built to be transparent, so it is voiced as almost nothing: a touch of
 * LF tightening for the 4.5 Hz corner, -0.7 dB at 16 kHz for the band edge, and barely
 * any saturation. It is the same machine whose channel EQ studer_eq_update models.
 * `Studer` stays the A800 TAPE machine - a different device, hence the head bump. */
/* `grit` (0..1) relaxes the loop reader back toward a vintage sampler's: it crossfades the
 * Hermite read to plain linear AND blends out the rate-aware anti-imaging filter. At 1.0 the
 * slow-down path is exactly what it was before both upgrades - interpolation images and all.
 * That artefact IS the sound of a 12-bit sampler pitched down, so it belongs to the sampler
 * voicings and nowhere else; the console and tape models stay clean, because a console has no
 * interpolator to be dirty with. */

static const double MEQ_DEF[MEQ_N][23] = {

    {   0,0,     0,0,0,        0,0,      0.00,     0, 0.0 , 0.00,     0,0,0.00,0,0,2,10,250, 6,0.00,0.90,0.00 },   /* Off — bypassed */

    {  40,-0.5,    0, 0.0,0.7, 16000,-0.7, 0.03,     0, -0.1 , 0.00,     0,0,0.00,0,0,2,3,250, 4,0.00,0.94,0.00 },   /* Studer 961/962 desk — transparent by design (see note) */

    {  95, 1.0, 2200,-0.8,0.8, 15000, 3.0, 0.06,     0, -0.6 , 0.00,     0,0,0.10,0,0,3,5,400, 8,0.00,0.94,0.00 },   /* Air — ISA 110: 95/15k are reported shelf points; 2.2k inside its 600-6k band */

    { 200,-1.0, 1500, 1.5,0.9,  9000, 1.5, 0.10,     0, -0.8 , 0.00,     0,0,0.05,0,0,3,3,300, 5,0.00,0.92,0.00 },   /* SSL bus — tight lows, present mids */

    { 110, 2.5,  700,-1.0,0.7, 12000, 3.5, 0.14,     0, -1.8 , 0.00,     0,0,0.08,0,0,3,3,400, 6,0.35,0.90,0.00 },   /* Neve 1073 — 110 Hz/700 Hz/12 kHz are documented points; 3rd-harmonic dominant */

    {  80, 1.5, 1000, 1.5,1.3, 12000, 2.0, 0.16,     0, -1.2 , 0.00,     0,0,0.10,0,0,2,1,200, 2,0.15,0.90,0.00 },   /* Trident A-Range — 80 Hz/1 kHz/12 kHz documented; Q 1.3; asym NOT documented */

    {  60, 1.5, 3500, 1.0,0.8, 12000, 2.5, 0.18,     0, -1.5 , 0.00,     0,0,0.10,0,0,2,30,600,10,0.00,0.85,0.00 },   /* Studer A800 — head bump ~60 Hz (measured siblings); Studer specs 3rd harmonic */

    { 100, 1.0,  800, 2.5,1.1,  7000, 1.0, 0.20,     0, -1.6 , 0.00,     0,0,0.10,0,0,2,    3,200, 6,-0.05,0.96,1.00 },   /* API 550A — 100/800/7k documented; dynamics from the 2500 bus comp (see note) */

    {  70, 2.0,  400, 0.5,0.6, 10000, 1.0, 0.40,     0, -2.4 , 0.00,     0,0,0.12,0,0,2,35,700,12,0.00,0.82,0.00 },   /* Ampex ATR-102 — LF within its documented +/-2 dB bound; even-order is 1/3 of 3rd */

    { 110, 3.0,  700, 0.5,0.7,  8000,-2.0, 0.24, 40000, -1.2 , 0.25,    12,1,0.00,1,18000,2,10,250, 6,0.00,0.98,0.00 },   /* MPC60 — 40 kHz, 16-bit conv + companded 12-bit, real 18 kHz output filter */

    {  90, 0.5, 1200, 0.0,0.8, 12000,-1.0, 0.26, 25000, -1.0 , 0.60,    12,1,0.00,0,10000,6,10,250, 6,0.00,0.98,0.00 },   /* Akai S950 - 12-bit LINEAR (no companding); 6-pole MF6CN recon filter at fc = fs*0.4 */

    {  80, 2.0, 1800,-1.5,0.8,  7000,-3.0, 0.30, 26040, -1.0 , 1.00,    12,1,0.00,0,0,2,10,250, 6,0.00,1.00,0.00 },   /* SP-1200 — 26.04 kHz, 12-bit linear, NO recon filter, drop-sample */

    {  70, 1.5, 2200,-1.0,0.9,  5500,-4.5, 0.34, 26040, -0.6 , 1.00,    12,1,0.00,0,0,2,10,250, 6,0.00,1.00,0.00 },   /* Emu SP-12 — same 26.04 kHz clock; darker fixed output filters */

};




static void master_eq_update(loopex_t *s){

    int p=s->masterEQ; if(p<0)p=0; if(p>=MEQ_N)p=MEQ_N-1;

    const double *d=MEQ_DEF[p];
    g_interpGrit=(float)d[10];   /* sampler voicings relax the loop reader; consoles and tape do not */

    if(fabs(d[1])>0.05) bq_set_lowshelf(&s->eqLoSh,d[0],d[1],0.7); else bq_reset(&s->eqLoSh);

    if(fabs(d[3])>0.05) bq_set_peak(&s->eqMidPk,d[2],d[3],d[4]); else bq_reset(&s->eqMidPk);

    if(fabs(d[6])>0.05) bq_set_highshelf(&s->eqHiSh,d[5],d[6],0.7); else bq_reset(&s->eqHiSh);

    s->eqSat=(float)d[7];
    s->eqBits=(d[11]>1.0)?(int)(d[11]+0.5):0;   /* 0 = no quantiser */
    s->eqClip=(d[12]>0.5)?1:0;
    s->eqCompand=(d[14]>0.5)?1:0;
    s->eqBwHz=d[15];
    s->eqPoles=(int)(d[16]+0.5); if(s->eqPoles<2)s->eqPoles=2; if(s->eqPoles>6)s->eqPoles=6;
    s->glueAtk=d[17]*0.001; s->glueRel=d[18]*0.001; s->glueKnee=d[19];
    s->glueDist=d[20];      s->limCeil=d[21];
    if(s->glueAtk<1e-6)s->glueAtk=1e-6; if(s->glueRel<1e-4)s->glueRel=1e-4;
    if(s->limCeil<0.5)s->limCeil=0.90;
    s->glueThrust=d[22]; s->thrK=1.0-exp(-TWOPI*632.0/SR);   /* 632 Hz = the THRUST pivot */
    if(s->eqBwHz>100.0){   /* 6th-order Butterworth = three biquads at these Q's */
        static const double BQ[3]={0.51763809,0.70710678,1.93185165};
        double f=s->eqBwHz; if(f>SR*0.45)f=SR*0.45;
        for(int k=0;k<3;k++) bq_set_lp(&s->eqBw[k],f,BQ[k]); }
    else for(int k=0;k<3;k++) bq_reset(&s->eqBw[k]);
    s->eqAsym=(float)d[13];
    /* the shaper just changed, so the cached antiderivative belongs to the old one */
    s->adaaFL=s->eqClip?adaa_F_clip(s->adaaUL):adaa_F_tanh(s->adaaUL);
    s->adaaFR=s->eqClip?adaa_F_clip(s->adaaUR):adaa_F_tanh(s->adaaUR);

    s->eqCrush=(d[8]>1.0)? (int)(SR/d[8]+0.5) : 0; if(s->eqCrush<1)s->eqCrush=0;

    s->eqMakeup=(float)pow(10.0,d[9]/20.0);

}

static inline void master_character(loopex_t *s, double *l, double *r){

    if(s->masterEQ<=MEQ_OFF) return;

    double L=*l,R=*r;

    /* Converter stage: sample-rate hold, then word length. Deliberately UNDITHERED -
     * a 12-bit sampler did not dither, and that raw quantisation floor is most of what
     * it sounds like. */
    if(s->eqCrush>1){ if(++s->eqCrushCnt>=s->eqCrush){ s->eqCrushHoldL=L; s->eqCrushHoldR=R; s->eqCrushCnt=0; } L=s->eqCrushHoldL; R=s->eqCrushHoldR; }
    if(s->eqBits>0){ double q=(double)(1<<(s->eqBits-1));
        if(s->eqCompand){ L=lb_mulaw_quant(L,q); R=lb_mulaw_quant(R,q); }
        else            { L=floor(L*q+0.5)/q;    R=floor(R*q+0.5)/q; } }

    if(s->eqBwHz>100.0){ L=bq_L(&s->eqBw[0],L); L=bq_L(&s->eqBw[1],L); L=bq_L(&s->eqBw[2],L);
                         R=bq_R(&s->eqBw[0],R); R=bq_R(&s->eqBw[1],R); R=bq_R(&s->eqBw[2],R); }
    /* Saturator. `a` biases the curve so it is no longer odd-symmetric, which is what puts
     * EVEN harmonics in: transformer and valve warmth. Subtracting the curve's value at
     * the bias point removes the DC the bias would otherwise leave. Both paths are
     * normalised by their own value at full scale, so at asym=0 clip=0 this is exactly
     * the old tanh(L*dr)/tanh(dr). */
    if(s->eqSat>0.001f){ double dr=1.0+(double)s->eqSat*3.0, a=(double)s->eqAsym*0.25;
        int hard=s->eqClip;
        double c0  = hard? lb_clampd(a,-1.0,1.0) : tanh(a);          /* removes the bias DC */
        double den = (hard? lb_clampd(dr+a,-1.0,1.0) : tanh(dr+a)) - c0;
        if(fabs(den)<1e-6)den=1e-6;                                  /* normalise at full scale */
        L=(adaa_run(L*dr+a,&s->adaaUL,&s->adaaFL,hard)-c0)/den;
        R=(adaa_run(R*dr+a,&s->adaaUR,&s->adaaFR,hard)-c0)/den; }

    L=bq_L(&s->eqLoSh,L); L=bq_L(&s->eqMidPk,L); L=bq_L(&s->eqHiSh,L);

    R=bq_R(&s->eqLoSh,R); R=bq_R(&s->eqMidPk,R); R=bq_R(&s->eqHiSh,R);

    *l=L*(double)s->eqMakeup; *r=R*(double)s->eqMakeup;

}



/* ---- Master glue compressor (slow bus comp, program-dependent) ------------- */

static inline void master_glue(loopex_t *s, double *l, double *r){

    if(s->masterGlue<0.01f) return;

    double amt=(double)s->masterGlue, det=fmax(fabs(*l),fabs(*r));
    if(s->glueThrust>0.001){   /* THRUST: tilt what the DETECTOR hears, not the audio. */
        double m=0.5*(*l+*r);
        s->thrLpL += (m - s->thrLpL)*s->thrK;          /* one-pole at the 632 Hz pivot */
        double hi=m - s->thrLpL;
        double tl=fabs(hi*2.37 + s->thrLpL*0.42);      /* +/-7.5 dB first-order tilt */
        det += (tl - det)*s->glueThrust; }

    double atk=exp(-1.0/(SR*s->glueAtk)), rel=exp(-1.0/(SR*s->glueRel));   /* era-matched */

    double env=fmax(s->glueEnvL,s->glueEnvR);

    env = (det>env)? atk*env+(1.0-atk)*det : rel*env+(1.0-rel)*det;

    s->glueEnvL=s->glueEnvR=env;

    double thDb=-12.0*amt, db=20.0*log10(env+1e-9), ratio=1.5+amt*2.5;

    /* Soft knee. The Neve 33609 reaches full ratio about 6 dB above threshold, the only
     * knee width anyone here publishes; API's 525 has no knee control at all. */
    double over=db-thDb, kn=s->glueKnee, slope=1.0-1.0/ratio, grDb=0.0;
    if(kn>0.01){ if(over>=kn) grDb=(over-kn*0.5)*slope;
                 else if(over>0.0) grDb=(over*over/(2.0*kn))*slope; }
    else if(over>0.0) grDb=over*slope;
    double g=pow(10.0,-grDb/20.0);

    double mk=pow(10.0,(-thDb)*(1.0-1.0/ratio)*0.45/20.0*amt);

    *l*=g*mk; *r*=g*mk;
    /* Diode-bridge grit. AMS Neve publish the 33609's THD per mode - 0.075% bypassed,
     * 0.2% compressing, 0.45% limiting - distortion that rises WITH gain reduction. Nobody
     * else here publishes a figure under GR, so only the diode-bridge and FET rows carry
     * this; the VCA voicings stay clean, which is what a VCA does. */
    if(fabs(s->glueDist)>0.001 && grDb>0.05){
        /* SIGN carries harmonic order, magnitude carries amount.
         *   +  odd  - symmetric curve. Neve 33609 diode bridge, Trident FET.
         *   -  even - biased curve. The THAT 2180 VCA in the API 2500 measures
         *      2nd at -80.1 dB against 3rd at -104 dB (datasheet FFT, Fig 13),
         *      and its THD triples to quadruples once the VCA pulls gain. */
        double gd=fabs(s->glueDist), d=gd*(grDb/10.0); if(d>gd)d=gd;
        double b=(s->glueDist<0.0)?0.18:0.0, t0=lb_tanh(b);
        *l+=((lb_tanh(*l*1.6+b)-t0)*0.92-*l)*d;
        *r+=((lb_tanh(*r*1.6+b)-t0)*0.92-*r)*d; }



}



/* ---- Analog tape limiter (replaces the plain master limiter; drive = colour) */

static inline void tape_limiter(loopex_t *s, double *l, double *r){
    if(s->tapeLimit<=0.001f) return;                          /* true bypass */
    double drv=1.0+(double)s->tapeLimit*2.5;
    double det=fmax(fabs(*l),fabs(*r))*drv;
    const double atk=0.9285, rel=0.99977;
    s->tapeLimEnv = (det>s->tapeLimEnv)? atk*s->tapeLimEnv+(1.0-atk)*det : rel*s->tapeLimEnv+(1.0-rel)*det;
    /* Ceiling follows documented headroom (API clips at +30 dBm, highest here; the ATR-102
     * is most gradual at 0.3% -> 3% over +9 VU). KNEE follows `clip`: a converter has a
     * rail, a console or tape machine bends. */
    double ceil=s->limCeil; double gr=(s->tapeLimEnv>ceil)? ceil/s->tapeLimEnv:1.0;
    double nrm=1.0/fmax(1.0, lb_tanh(drv)*1.287);             /* no upward makeup; output stays <= 1 */
    if(s->eqClip && s->masterEQ>MEQ_OFF){
        *l=lb_clampd(*l*drv*gr,-ceil,ceil); *r=lb_clampd(*r*drv*gr,-ceil,ceil); }
    else { *l=lb_tanh(*l*drv*gr)*nrm; *r=lb_tanh(*r*drv*gr)*nrm; }
}



/* Flush-to-zero: on aarch64 the FPCR FZ bit is per-thread and -ffast-math's
 * crtfastmath only sets it on the loading thread, not the SPI audio callback.
 * Set it explicitly each block so decaying filter/envelope states can't fall
 * into the denormal range and spike CPU. */
static inline void lb_enable_ftz(void){
#if defined(__aarch64__)
    uint64_t v; __asm__ __volatile__("mrs %0, fpcr" : "=r"(v));
    v |= (1ull<<24);   /* FZ */
    __asm__ __volatile__("msr fpcr, %0" :: "r"(v));
#elif defined(LOOPEX_HOSTED)
    lx_enable_ftz();   /* x86: MXCSR FTZ + DAZ, per thread (lx_compat.h) */
#endif
}

#ifdef LOOPEX_HOSTED
#define LX_BPA_ACTIVE && s->bpaShm->slots[bpaSlot].active   /* the host marks a stem it did not give this block as not there */
#else
#define LX_BPA_ACTIVE
#endif
/* ---- Render Block ---- */
/* ---- Drift: a global drifting-delay memory, after Soma COSMOS -------------
 * Four delay lines of coprime length, each read at a slowly drifting tap, with
 * a feedback matrix that morphs from self-feedback (Blur 0) to a normalized
 * Hadamard cross-mix (Blur 1). The loop mix feeds it (Drift = feed level); the
 * memory recirculates (Feedback = sustain, tanh-limited); loud new input erases
 * old content (Suppress); a one-pole damps the tail (Damp); Mix blends the wet
 * ambient layer back into the master. The coprime lengths plus per-line async
 * LFOs mean the recombination never lands on an exact repeat. */
static inline void drift_sample(loopex_t *s, double *l, double *r){
    if(!s->drL[0]) return;
    float *sm=s->driftSm;
    const float tgt[8]={s->driftAmt,s->driftRate,s->driftSize,s->driftFb,s->driftSupr,s->driftBlur,s->driftDamp,s->driftMix};
    for(int i=0;i<8;i++) sm[i]+=(tgt[i]-sm[i])*0.002f;
    float amt=sm[0],rate=sm[1],size=sm[2],fb=sm[3],supr=sm[4],blur=sm[5],damp=sm[6],mix=sm[7];
    if(mix<0.0008f && amt<0.0008f) return;                 /* fully idle: leave the memory frozen */
    double inL=*l, inR=*r;
    double ie=fabs(inL)+fabs(inR); s->drInEnv += (ie - s->drInEnv)*0.0016;   /* input level for the suppressor */
    double sg = 1.0 - (double)supr*fmin(1.0, s->drInEnv*3.0);
    /* Silence bleed: once nothing has fed the memory for ~8 s, ramp the feedback
     * down so an abandoned tail always dies instead of droning forever. */
    if(s->drInEnv > 0.0008) s->drSilent = 0; else if(s->drSilent < (1<<30)) s->drSilent++;
    float bleedTgt = (s->drSilent > (int)(8.0*SR)) ? 0.0f : 1.0f;
    s->drBleed += (bleedTgt - s->drBleed) * 2.6e-5f;   /* ~4 s ramp to silence */
    double yL[DRIFT_N], yR[DRIFT_N];
    double tapFrac = 0.12 + 0.80*(double)size;
    double baseRate = (0.05 + 0.9*(double)rate)/(double)SR;
    if(s->sync){ static const double PB[8]={32,16,8,4,2,1,0.5,0.25}; int ri=(int)((double)rate*7.999); if(ri<0)ri=0; if(ri>7)ri=7;   /* 8 bars .. 1/16 per cycle */
        baseRate=1.0/(PB[ri]*sync_beatS(s)); }
    for(int i=0;i<DRIFT_N;i++){
        int len=s->drLen[i];
        s->drPh[i]+= baseRate*(1.0+0.137*i); if(s->drPh[i]>=1.0)s->drPh[i]-=1.0;
        double lfo=lb_sin01(s->drPh[i]);   /* was libm sin(): 4 per sample, see lb_sin01 */
        double modS = lfo*(double)amt*(double)len*0.03;
        double rp = (double)s->drW[i] - tapFrac*(double)len + modS;
        while(rp<0)rp+=len; while(rp>=len)rp-=len;
        int i0=(int)rp; double fr=rp-i0; int i1=i0+1; if(i1>=len)i1=0;
        yL[i]=s->drL[i][i0]+(s->drL[i][i1]-s->drL[i][i0])*fr;
        yR[i]=s->drR[i][i0]+(s->drR[i][i1]-s->drR[i][i0])*fr;
    }
    double hL0=0.5*( yL[0]+yL[1]+yL[2]+yL[3]), hL1=0.5*( yL[0]-yL[1]+yL[2]-yL[3]);
    double hL2=0.5*( yL[0]+yL[1]-yL[2]-yL[3]), hL3=0.5*( yL[0]-yL[1]-yL[2]+yL[3]);
    double hR0=0.5*( yR[0]+yR[1]+yR[2]+yR[3]), hR1=0.5*( yR[0]-yR[1]+yR[2]-yR[3]);
    double hR2=0.5*( yR[0]+yR[1]-yR[2]-yR[3]), hR3=0.5*( yR[0]-yR[1]-yR[2]+yR[3]);
    double hL[4]={hL0,hL1,hL2,hL3}, hR[4]={hR0,hR1,hR2,hR3};
    double b=(double)blur, fbg=(double)fb*0.97*(double)s->drBleed;   /* capped < 1 so the tail always fades */
    double dco=0.05+0.9*(1.0-(double)damp);                 /* Damp 1 -> heavy low-pass in the tail */
    for(int i=0;i<DRIFT_N;i++){
        int len=s->drLen[i];
        double fL=(1.0-b)*yL[i]+b*hL[i], fR=(1.0-b)*yR[i]+b*hR[i];
        s->drDL[i]+= (float)((fL - s->drDL[i])*dco); s->drDR[i]+= (float)((fR - s->drDR[i])*dco);
        fL=s->drDL[i]; fR=s->drDR[i];
        fL=lb_dcblock(fL,&s->drDcXL[i],&s->drDcYL[i]);   /* blocker INSIDE the loop, before the tanh */
        fR=lb_dcblock(fR,&s->drDcXR[i],&s->drDcYR[i]);
        double wL=(double)mf_tanh((float)(inL*(double)amt + fL*fbg*sg));
        double wR=(double)mf_tanh((float)(inR*(double)amt + fR*fbg*sg));
        s->drL[i][s->drW[i]]=(float)(wL+1e-25); s->drR[i][s->drW[i]]=(float)(wR+1e-25);
        s->drW[i]++; if(s->drW[i]>=len)s->drW[i]=0;
    }
    double wetL=0.5*(yL[0]+yL[1]+yL[2]+yL[3]), wetR=0.5*(yR[0]+yR[1]+yR[2]+yR[3]);
    *l = inL + wetL*(double)mix;
    *r = inR + wetR*(double)mix;
}
/* LaunchControl XL LED feedback: mirror each loop's transport state to its Track
 * Focus button (row 1) and its mute to the Track Control button (row 2), for both
 * templates at once (the controller ignores notes not on its active template).
 * Sent through the host's external MIDI out; capped at 8 packets/block. */
/* LED feedback goes out on this channel (2 = index 1). The Move reflects only its
 * own channel-1 note-ons to the pad LEDs, so a non-1 channel keeps the Track Focus
 * notes (68-83) off the Move pads. Set the LaunchControl templates to this channel. */
#define LCXL_CH 0x01
static inline void lcxl_leds(loopex_t *s){
    if(!g_host||!g_host->midi_send_external) return;
    const uint8_t ST = 0x90 | LCXL_CH;
    if(s->midiOut!=s->midiOutPrev){ for(int i=0;i<16;i++){ s->ledFocusCache[i]=0xFF; s->ledMuteCache[i]=0xFF; } s->midiOutPrev=s->midiOut; }
    int sent=0;
    for(int i=0;i<NUM_VOICES && sent<8;i++){
        uint8_t fc=0, mc=0;
        if(s->midiOut){ int st=(int)s->voice[i].state;
            fc = (st==VS_RECORDING)?15 : (st==VS_PLAYING||st==VS_OVERDUBBING)?60 : (st==VS_PAUSED)?62 : 0;   /* red/green/amber */
            mc = s->voice[i].muted ? 15 : 0; }                                                              /* red = muted */
        int fn=(i<8)?(68+i):(76+(i-8)), mn=(i<8)?(36+i):(44+(i-8));
        if(fc!=s->ledFocusCache[i]){ uint8_t m[4]={0x09,ST,(uint8_t)fn,fc}; g_host->midi_send_external(m,4); s->ledFocusCache[i]=fc; sent++; }
        if(mc!=s->ledMuteCache[i]){ uint8_t m[4]={0x09,ST,(uint8_t)mn,mc}; g_host->midi_send_external(m,4); s->ledMuteCache[i]=mc; sent++; }
    }
}
static void render_block(void *inst, int16_t *out_interleaved_lr, int frames) {
    loopex_t *s=(loopex_t*)inst;
    if(frames>128)frames=128; if(frames<0)frames=0;   /* host is fixed at 128; guard the per-block arrays */
    lb_enable_ftz();   /* denormal flush-to-zero on the audio thread */
    struct timespec _t0; clock_gettime(CLOCK_MONOTONIC,&_t0);
    uint64_t _pc=lb_cyc();
    /* A finished session load hands back a settings blob — apply it here (bounded
     * string parse, no I/O), once, at block start. */
    if(atomic_load(&s->sio.applyState)){ atomic_store(&s->sio.applyState,0); set_param(s,"state",s->sio.stateBuf);
        if(!atomic_load(&s->undoReq)){ s->histN=0; s->odRec=-1; }
        if(s->dynMode!=0) set_param(s,"dynMode","Off"); }   /* a loaded session never starts sampling by itself: its Dynamic knobs come back, the sampler stays off */   /* a loaded session starts a fresh history: Undo must not put the last session's audio on its pads */
    int16_t *micBuf=NULL,*mixBuf=NULL;
    if(g_host&&g_host->mapped_memory){ micBuf=(int16_t*)(g_host->mapped_memory+g_host->audio_in_offset);
        mixBuf=(int16_t*)(g_host->mapped_memory+g_host->audio_out_offset); }
    int useMaster=(s->inSource==1)&&mixBuf;   /* Settings p2: record the Move mix bus instead of line-in */
    int useSelf=(s->inSource==10);            /* ...or Loopex's own master out (resample / bounce) */
    int laSlot=(s->inSource>=6&&s->inSource<=9)?(s->inSource-6):-1; uint32_t laBase=0; int laOn=0;
    if(laSlot>=0 && s->laShm && s->laShm->magic==LA_IN_MAGIC){
        la_in_slot_t *LS=&s->laShm->slots[laSlot];
        if(LS->active){ uint32_t wp=__atomic_load_n(&LS->write_pos,__ATOMIC_ACQUIRE); uint32_t need=(uint32_t)(frames*2);
            if(s->laSlotCur!=laSlot){ s->laRead=wp-need; s->laSlotCur=laSlot; }
            uint32_t avail=wp - s->laRead;
            if(avail > (LA_IN_RING_SAMPLES-LA_IN_RING_SAMPLES/4)){ s->laRead=wp-need; avail=need; }   /* catch up if the producer runs away */
            if(avail>=need){ laBase=s->laRead; s->laRead+=need; laOn=1; }   /* else starve -> block reads silence */
        }
    }
    /* Schwung published stems (InSrc Sch1-4 / SchM): read one pub-audio slot with a
     * private cursor. We gate purely on write_pos advancing (the master stem carries
     * active=0 yet valid), and never advance past wp, so a stem that stops just goes
     * silent instead of looping stale samples. */
    int bpaSlot=(s->inSource>=2&&s->inSource<=5)?(s->inSource-2):-1; uint32_t bpaBase=0; int bpaOn=0;
    if(bpaSlot>=0 && s->bpaShm && s->bpaShm->magic==BPA_MAGIC LX_BPA_ACTIVE){
        bpa_slot_t *PS=&s->bpaShm->slots[bpaSlot];
        uint32_t wp=__atomic_load_n(&PS->write_pos,__ATOMIC_ACQUIRE); uint32_t need=(uint32_t)(frames*2);
        if(s->bpaSlotCur!=bpaSlot){ s->bpaRead=wp-need; s->bpaSlotCur=bpaSlot; }
        uint32_t avail=wp - s->bpaRead;
        if(avail > (BPA_RING_SAMPLES-BPA_RING_SAMPLES/4)){ s->bpaRead=wp-need; avail=need; }   /* fell behind -> resync */
        if(avail>=need){ bpaBase=s->bpaRead; s->bpaRead+=need; bpaOn=1; }
    }
    /* Tell the UI when a stem source is not there (host < 1.4, or link_audio_publish off):
     * the fallback to Line below is right, but it used to be silent (user report). */
    s->inSrcLive=(useSelf||useMaster)?1:(laSlot>=0?laOn:(bpaSlot>=0?bpaOn:(micBuf?1:0)));
    int selIdx=s->selTrack-1;
    for(int vi=0;vi<NUM_VOICES;vi++){ Voice *fv=&s->voice[vi];
        fv->filterSm+=(fv->filter-fv->filterSm)*0.25f;      /* ~10ms at 2.9ms/block */
        int wantSide=(fv->filterSm<=0.5f)?-1:1;
        if(fabsf(fv->filter-fv->filterSm)>0.0002f || wantSide!=fv->djMode || fabsf(fv->djWet-fv->djWetTgt)>0.001f) dj_filter_update(fv); }   /* keep updating while a deferred LP<->HP swap or fade is still settling */
    if(selIdx>=0&&selIdx<NUM_VOICES){Voice *sv=&s->voice[selIdx];dj_filter_update(sv);studer_eq_update(sv);tilt_eq_update(sv);}
    if(s->preamp!=s->bumpCache){   /* speed-scaled LF head bump, per tape model */
        int pm=(int)lb_clampf(s->preamp,0.0f,12.0f);
        if(TAPE_BUMP_DB[pm]>0.05){ bq_set_peak(&s->inBump,TAPE_BUMP_HZ[pm],TAPE_BUMP_DB[pm],0.8); for(int g=0;g<4;g++) bq_set_peak(&s->genBump[g],TAPE_BUMP_HZ[pm],TAPE_BUMP_DB[pm],0.8); s->genBumpOn=1; }
        else { bq_reset(&s->inBump); for(int g=0;g<4;g++) bq_reset(&s->genBump[g]); s->genBumpOn=0; }
        s->bumpCache=s->preamp; }
    /* Butterworth cascades at the order the selected machine actually uses. 3-pole needs a
     * real pole alongside its quadratic, which is what the one-pole sections are for. */
    { static const double Q2[1]={0.70710678}, Q3[1]={1.0},
                          Q6[3]={0.51763809,0.70710678,1.93185165};
      int np=s->eqPoles, nb=(np==6)?3:1; const double *qq=(np==6)?Q6:((np==3)?Q3:Q2);
      if(s->masterLoCut>21.0f){ double f=(double)s->masterLoCut;
          for(int k=0;k<nb;k++) bq_set_hp(&s->masterLo[k],f,qq[k]);
          s->loOneK=1.0-exp(-TWOPI*f/SR); }
      if(s->masterHiCut<19999.0f){ double f=(double)s->masterHiCut;
          for(int k=0;k<nb;k++) bq_set_lp(&s->masterHi[k],f,qq[k]);
          s->hiOneK=1.0-exp(-TWOPI*f/SR); } }
    OverdubMode odMode=(OverdubMode)(int)lb_clampf(s->overdubMode,0.0f,2.0f);
    poly_prep(s);   /* refresh keyboard-poly FX coeffs from their loops */
    if(s->scanTimer>0){ s->scanTimer-=frames; if(s->scanTimer<0)s->scanTimer=0; }
    input_eq_update(s);   /* record-chain EQ + tape-speed */
    punch_prep(s);   /* per-block: punch slot tone-filter coeffs */
    fxseq_tick(s,frames);   /* FX sequencer: step clock, chance, gate */
    if(s->clkAge<(1<<29)) s->clkAge+=frames;   /* samples since Move's last clock tick */
    { double b=(g_host&&g_host->get_bpm)?(double)g_host->get_bpm():120.0; if(b<20.0||b>400.0)b=120.0; s->bpm=b; }
    for(int vi=0;vi<NUM_VOICES;vi++){ Voice *v=&s->voice[vi];   /* Dynamic Sustain: a capture's time is up -> pause, its Decay fades it */
        if(v->dynDie>0){ v->dynDie-=frames; if(v->dynDie<=0){ v->dynDie=0; if(v->state==VS_PLAYING){ v->state=VS_PAUSED; v->dynSpent=1; if(s->dynWait){ s->dynWait=0; s->dynFull=0; } } } } }   /* a freed pad wakes a parked sampler */   /* spent: free for the next capture */

    PROF(0);
    for(int n=0;n<frames;n++){

        /* Tape transport gesture: Left brakes to a stop (~3 s), Right winds up to a tone (~2.5 s),

         * release eases back to 1x. Linear in log2(speed) = a constant glide in semitones. */

        { const double LS_MIN=-9.0, LS_MAX=5.0;

          if(s->tapeHold<0){ s->tapeLs-=3.0/SR; if(s->tapeLs<LS_MIN)s->tapeLs=LS_MIN; }

          else if(s->tapeHold>0){ s->tapeLs+=2.0/SR; if(s->tapeLs>LS_MAX)s->tapeLs=LS_MAX; }

          else if(s->tapeLs!=0.0){ s->tapeLs+=(0.0-s->tapeLs)*(1.0/(SR*0.35)); if(fabs(s->tapeLs)<1e-4)s->tapeLs=0.0; }

          s->tapeSpd=(s->tapeLs==0.0)?1.0:exp2(s->tapeLs);

          double g=(s->tapeLs+9.0)/3.0; s->tapeGain=(g<0.0)?0.0:(g>1.0)?1.0:g; }   /* the last three octaves fade out */

        double inL=0.0,inR=0.0;
        if(bpaOn){ double ig=(double)s->inputGain; const int16_t *rg=s->bpaShm->slots[bpaSlot].ring;
            uint32_t idx=(bpaBase+(uint32_t)(n*2))&BPA_RING_MASK;
            inL=(double)rg[idx]/32768.0*ig; inR=(double)rg[(idx+1)&BPA_RING_MASK]/32768.0*ig;
            double aL=fabs(inL),aR=fabs(inR);if(aL>s->inputPeakL)s->inputPeakL=aL;if(aR>s->inputPeakR)s->inputPeakR=aR; }
        else if(laOn){ double ig=(double)s->inputGain; const int16_t *rg=s->laShm->slots[laSlot].ring;
            uint32_t idx=(laBase+(uint32_t)(n*2))&LA_IN_RING_MASK;
            inL=(double)rg[idx]/32768.0*ig; inR=(double)rg[(idx+1)&LA_IN_RING_MASK]/32768.0*ig;
            double aL=fabs(inL),aR=fabs(inR);if(aL>s->inputPeakL)s->inputPeakL=aL;if(aR>s->inputPeakR)s->inputPeakR=aR; }
        else if(useSelf){ double ig=(double)s->inputGain;
            /* Loopex's OWN post-master output, one block (2.9 ms) old: resample the whole mix
             * - every loop, the punch chain, the sends and the master stage - back into a loop.
             * Deliberately NO feedback guard here (unlike Master): the regeneration IS the
             * point. tape_limiter sits at the end of the master chain, so it saturates
             * rather than diverging. */
            inL=lb_dcblock((double)s->selfPrevL[n]*ig,&s->selfDcXL,&s->selfDcYL);
            inR=lb_dcblock((double)s->selfPrevR[n]*ig,&s->selfDcXR,&s->selfDcYR);
            double aL=fabs(inL),aR=fabs(inR);if(aL>s->inputPeakL)s->inputPeakL=aL;if(aR>s->inputPeakR)s->inputPeakR=aR; }
        else if(useMaster){ double ig=(double)s->inputGain;
            /* Master mix bus minus our own previous-block output, so recording the
             * master captures the other tracks and monitor, not our own loops (no runaway). */
            inL=((double)mixBuf[n*2]/32768.0 - (double)s->selfPrevL[n])*ig;
            inR=((double)mixBuf[n*2+1]/32768.0 - (double)s->selfPrevR[n])*ig;
            double aL=fabs(inL),aR=fabs(inR);if(aL>s->inputPeakL)s->inputPeakL=aL;if(aR>s->inputPeakR)s->inputPeakR=aR; }
        else if(micBuf){double ig=(double)s->inputGain;inL=(double)micBuf[n*2]/32768.0*ig;inR=(double)micBuf[n*2+1]/32768.0*ig;
            double aL=fabs(inL),aR=fabs(inR);if(aL>s->inputPeakL)s->inputPeakL=aL;if(aR>s->inputPeakR)s->inputPeakR=aR;}
        /* Input channels: a mono synth on one jack arrives on one side only. */
        if(s->inChan==1) inR=inL; else if(s->inChan==2) inL=inR; else if(s->inChan==3){ double m=0.5*(inL+inR); inL=m; inR=m; }
        int preModel=(int)lb_clampf(s->preamp,0.0f,12.0f);
        /* The Input Tape knobs act on EVERY model. They were gated on preModel>0, so on
         * Tapeless the whole page was silently dead - and on Clean, Drive was x4 then /4
         * around a model that does not saturate: a no-op on the DEFAULT model (user
         * report, v0.8.7). Tapeless/Clean now clip softly under Drive; the coloured models
         * keep their own curves inside apply_preamp_sample. Tapeless still has no hiss
         * floor and no head loss or bump: it bypasses the MACHINE, not the knobs. */
        /* Drive: up to x16 (+24 dB) into the curve, square-law so the first third is gentle,
         * with g^-0.8 makeup. The old x4-with-exact-unity-makeup never reached the knee from a
         * line-level source (-20 dBFS x4 = 0.4 -> half a dB, 1% THD): "Drive does nothing",
         * twice reported. Now quiet material rises and loud material compresses - which is
         * what driving tape does - and the level stays roughly put. */
        if(s->tapeDrive!=s->tdCache){ double d=(double)s->tapeDrive; s->tdG=1.0+d*d*15.0; s->tdMk=pow(s->tdG,-0.8); s->tdCache=s->tapeDrive; }
        double tdG=s->tdG, tdMk=s->tdMk;
        int drv=(s->tapeDrive>0.001f);
        if(drv){ inL*=tdG; inR*=tdG; if(preModel<=1){ inL=lb_tanh(inL); inR=lb_tanh(inR); } }
        apply_preamp_sample(&inL,&inR,preModel,&s->casLpL,&s->casLpR,&s->vhsCmpL,&s->vhsCmpR,&s->rng,(double)s->tapeNoise);
        if(drv){ inL*=tdMk; inR*=tdMk; }
        if(TAPE_BUMP_DB[preModel]>0.05){ inL=bq_L(&s->inBump,inL); inR=bq_R(&s->inBump,inR); }
        if(s->tapeHF<0.99f){ inL=bq_L(&s->inTapeLp,inL); inR=bq_R(&s->inTapeLp,inR); }
        if(s->tapeLoCut>0.01f){ inL=bq_L(&s->inTapeHp,inL); inR=bq_R(&s->inTapeHp,inR); }
        input_wowflutter(s,&inL,&inR,(double)s->tapeWow+(double)s->tapeGen*0.2,(double)s->tapeFlut);   /* every dub adds its own speed error */
        input_generations(s,&inL,&inR,(double)s->tapeGen,TAPE_LOSS_K[preModel],&s->rng);
        if(fabs(s->inLow)>0.007f){inL=bq_L(&s->inEqLo,inL);inR=bq_R(&s->inEqLo,inR);}
        if(fabs(s->inMid)>0.007f){inL=bq_L(&s->inEqMid,inL);inR=bq_R(&s->inEqMid,inR);}
        if(fabs(s->inHigh)>0.007f){inL=bq_L(&s->inEqHi,inL);inR=bq_R(&s->inEqHi,inR);}
        int16_t inSL=(int16_t)lb_clampd(inL*32767.0,-32767.0,32767.0);
        int16_t inSR=(int16_t)lb_clampd(inR*32767.0,-32767.0,32767.0);
        s->dynPreL[s->dynPreW]=inSL; s->dynPreR[s->dynPreW]=inSR; if(++s->dynPreW>=DYN_PRE)s->dynPreW=0;   /* 100 ms of input history, always: SYNC late taps + Dynamic pre-roll */
        { s->beatPos+=s->bpm/(60.0*SR); long bi=(long)floor(s->beatPos), br=(long)floor(s->beatPos/4.0);
          int be=(bi!=s->beatIdx), ba=(br!=s->barIdx); s->beatIdx=bi; s->barIdx=br;
          if(be||ba||s->startEvt) sync_events(s,be,ba); }
        if(s->dynMode>0||s->dynRecVoice>=0) dyn_sample(s,inSL,inSR);   /* Dynamic sampler: may open or close a recording */

        /* Threshold-armed record: an armed track starts the moment input crosses. */
        { double lvl=fabs(inL)>fabs(inR)?fabs(inL):fabs(inR);
          if(lvl>(double)s->armThresh){
            for(int vi=0;vi<NUM_VOICES;vi++){ Voice *v=&s->voice[vi];
                if(v->armed){ v->armed=0; if(s->sync) v->syncPend=1; else sync_rec_begin(s,v,0); } } } }   /* SYNC: the crossing arms the next beat */
        PROF(1);
        for(int vi=0;vi<NUM_VOICES;vi++){Voice *v=&s->voice[vi];
            if(v->state==VS_RECORDING){if(v->recHead<LOOP_SAMPLES){v->bufferL[v->recHead]=inSL;v->bufferR[v->recHead]=inSR;v->recHead++;}
                if(v->recTarget>0 && v->recHead>=v->recTarget){ v->loopLen=v->recTarget; v->recTarget=0; v->playHead=0; v->playPhase=0.0; v->state=VS_PLAYING; }   /* SYNC: the bar line */
                else if(v->recHead>=LOOP_SAMPLES){v->loopLen=LOOP_SAMPLES;v->recTarget=0;v->playHead=0;v->playPhase=0.0;v->state=VS_PLAYING;}}
            else if(v->state==VS_OVERDUBBING){ v->dubSamples++;   /* cumulative dub time for the DUB readout */
              if(v->playHead<v->loopLen){
                if(s->odRec>=0){ UndoRec *r=&s->hist[s->odRec];   /* save the original before it is overwritten (once per sample) */
                    if(r->track==vi&&r->len==v->loopLen){ int ui=v->playHead; if(r->gen[ui]!=r->cur){ r->bufL[ui]=v->bufferL[ui]; r->bufR[ui]=v->bufferR[ui]; r->gen[ui]=r->cur; r->count++; } } }
                /* Seam crossfade. The input is continuous but the buffer wraps, so whatever is
                   playing at the end of a lap abuts whatever was playing at its start -> a click
                   on every lap once the overdub runs past one loop length. Ramp the incoming
                   layer across the seam so the overdub loops as cleanly as the original take. */
                double odg=1.0;
                { int XF=(int)(SR*0.012); if(XF>v->loopLen/4)XF=v->loopLen/4; if(XF<1)XF=1;
                  int pos=v->playHead;
                  if(pos<XF)                   odg=(double)pos/(double)XF;
                  else if(pos>=v->loopLen-XF)  odg=(double)(v->loopLen-pos)/(double)XF; }
                double xL=inL*odg,xR=inR*odg;
                switch(odMode){
                case OD_REPLACE:{double oL=(double)v->bufferL[v->playHead]/32768.0,oR=(double)v->bufferR[v->playHead]/32768.0;
                    /* blend rather than overwrite, or the ramp would punch a hole of silence at the seam */
                    v->bufferL[v->playHead]=lb_quant16(lb_clampd(oL*(1.0-odg)+xL,-1.0,1.0),&v->ditRng);
                    v->bufferR[v->playHead]=lb_quant16(lb_clampd(oR*(1.0-odg)+xR,-1.0,1.0),&v->ditRng);break;}
                case OD_MULTIPLY:{double oL=(double)v->bufferL[v->playHead]/32768.0,oR=(double)v->bufferR[v->playHead]/32768.0;
                    double dg=0.5+(double)v->decay*0.5;   /* dithered: this mix re-quantizes the whole loop every lap */
                    v->bufferL[v->playHead]=lb_quant16(lb_clampd(oL*dg+xL,-1.0,1.0),&v->ditRng);
                    v->bufferR[v->playHead]=lb_quant16(lb_clampd(oR*dg+xR,-1.0,1.0),&v->ditRng);break;}
                case OD_DISINTEGRATION:{double oL=(double)v->bufferL[v->playHead]/32768.0,oR=(double)v->bufferR[v->playHead]/32768.0;
                    v->bufferL[v->playHead]=lb_quant16(lb_clampd(oL*0.85+xL,-1.0,1.0),&v->ditRng);
                    v->bufferR[v->playHead]=lb_quant16(lb_clampd(oR*0.85+xR,-1.0,1.0),&v->ditRng);break;}}}}}

        double mixL=0.0,mixR=0.0,sAL=0.0,sAR=0.0,sBL=0.0,sBR=0.0;
        PROF(2);
        for(int vi=0;vi<NUM_VOICES;vi++){ if(voice_idle(&s->voice[vi]))continue;   /* skip the call entirely, see voice_idle */
            double vL,vR,aL,aR,bL,bR;
            voice_render(&s->voice[vi],s,n,&vL,&vR,&aL,&aR,&bL,&bR);mixL+=vL;mixR+=vR;sAL+=aL;sAR+=aR;sBL+=bL;sBR+=bR;}
        poly_sample(s,&mixL,&mixR,&sAL,&sAR,&sBL,&sBR);   /* MIDI-keyboard poly layer */
        if(s->inputMonitor>0.005f){double mg=(double)s->inputMonitor;mixL+=inL*mg;mixR+=inR*mg;}

        PROF(3);
        /* Global FX: add the previous block's Palette send returns; capture this block's inputs */
        mixL += (double)s->sretAL[n] + (double)s->sretBL[n];
        mixR += (double)s->sretAR[n] + (double)s->sretBR[n];
        s->sbufAL[n]=(float)sAL; s->sbufAR[n]=(float)sAR;
        s->sbufBL[n]=(float)sBL; s->sbufBR[n]=(float)sBR;
        master_wowflutter_stereo(s,&mixL,&mixR,(double)s->globalWowFlut);
        master_comp(&mixL,&mixR,(double)s->masterComp,&s->compEnvL,&s->compEnvR);
        stumble_sample(s,&mixL,&mixR);   /* Perform: master stochastic glitch */
        dropout_sample(s,&mixL,&mixR);
        if(s->mClockSpot==0) master_clockfilter(s,&mixL,&mixR);   /* Clock+filter pre-punch (default) */
        /* Punch-in FX: up to 4 slots in series, each with its own capture ring */
        { double xl=mixL,xr=mixR;
          for(int si=0;si<NUM_PSLOTS;si++){ PunchSlot *ps=&s->pslot[si];
              if(ps->idx<0){ ps->ringL[ps->w]=(float)xl; ps->ringR[ps->w]=(float)xr; punch_onset(ps,xl,xr); }   /* idle: cache the chain signal at this slot (no engage boundary) */
              else { int hold=punch_holds_ring(s,ps);
                  if(!hold){ ps->ringL[ps->w]=(float)xl; ps->ringR[ps->w]=(float)xr; punch_onset(ps,xl,xr); }         /* active: capture chain input */
                  ps->inL=xl; ps->inR=xr;   /* live input: SYNC waits play it until the grid line */
                  double wl,wr; punch_slot_process(s,ps,n,&wl,&wr);
                  /* Loudness match: windowed grains, gated hits and slice fades all lose level
                   * against the dry signal. Track both powers (~100 ms) and make the wet up,
                   * never down, capped so gated effects do not get pumped into hits. */
                  ps->dPow+=(xl*xl+xr*xr-ps->dPow)*2.2e-4; ps->wPow+=(wl*wl+wr*wr-ps->wPow)*2.2e-4;
                  { double tg=1.0; if(ps->wPow>1e-7&&ps->dPow>1e-7){ tg=sqrt(ps->dPow/ps->wPow);
                        double cap=(PUNCH_DEFS[ps->idx].mech==PM_CHOP)?1.4:2.5; if(tg>cap)tg=cap; if(tg<1.0)tg=1.0; }
                    ps->mkGain+=(tg-ps->mkGain)*0.002; wl*=ps->mkGain; wr*=ps->mkGain; }
                  if(hold){ ps->w--; if(ps->w<0)ps->w=PUNCH_BUF-1; }                          /* net: w stays put while holding */
                  if(ps->restartPend&&!ps->releasing){ ps->env+=(0.0-ps->env)*0.06; if(ps->env<0.01) punch_slot_start(s,ps,ps->idx); }   /* queued retrigger */
                  else { int mm=PUNCH_DEFS[ps->idx].mech;
                         int slice=(mm==PM_REPEAT||mm==PM_REVERSE||mm==PM_GLIDE||mm==PM_CHOP);
                         double ak=ps->releasing?0.003:(slice?0.02:0.0013);   /* slice mechs stay punchy; shifters/grains fade in ~18ms so engage never clicks */
                         ps->env += ((ps->releasing?0.0:1.0)-ps->env)*ak; }
                  { double wf=(double)s->punchWidth*2.0, wm=0.5*(wl+wr), wsd=0.5*(wl-wr)*wf; wl=wm+wsd; wr=wm-wsd; }   /* effect stereo width: 0 mono .. 0.5 normal .. 1 wide (wet only) */
                  float *P=ps->pSm; double em=(PUNCH_DEFS[ps->idx].mech==PM_PALETTE)?ps->env:((double)P[3]+(1.0-(double)P[3])*ps->pressSm)*ps->env; if(em>1.0)em=1.0;
                  xl=xl+(wl-xl)*em; xr=xr+(wr-xr)*em;
                  if(ps->releasing && ps->env<0.004) ps->idx=-1; }
              ps->w++; if(ps->w>=PUNCH_BUF)ps->w=0; }
          mixL=xl; mixR=xr; }
        if(s->mClockSpot==1) master_clockfilter(s,&mixL,&mixR);   /* Clock+filter post-punch */
        drift_sample(s,&mixL,&mixR);         /* Drift: global COSMOS memory layer (Sample menu) */
        PROF(4);
        perf_pump(s,&mixL,&mixR);            /* Perform K7/K8: rhythmic ducking pump */
        /* ---- OUTPUT STAGE ---------------------------------------------------------
         * gSat, LoCut and HiCut used to sit BEFORE the punch bank, which meant the
         * output machine was colouring the signal three stages downstream of filters
         * and drive that were supposed to be part of it. Moved here so everything the
         * Output page controls is one contiguous block after every generator, effect
         * and modulator - the machine the loops actually reach the world through.
         * Side effect, and a good one: gSat now sits immediately before Character, so
         * it reads as how hard you DRIVE the machine.
         * Consequence to know: punch, Drift and Pump now receive the raw summed mix -
         * full bandwidth and unbounded, where global_saturate used to quietly clamp
         * everything downstream of it. */
        /* gSat now sits immediately before Character, so it IS the drive into the machine -
         * and it should therefore break up the way that machine does. Hard-clipping
         * converters rail; valve/tape/console voicings bend, asymmetrically where the
         * voicing says so. Off keeps the original sine-fold, which is its own colour. */
        if(s->globalSat>=0.005f && s->masterEQ>MEQ_OFF){
            double amt=(double)s->globalSat, dr=1.0+amt*4.0, a=(double)s->eqAsym*0.25;
            double w=(amt<0.05)?amt/0.05:1.0;   /* blend in: no curve step off zero */
            double c0,den,yL,yR;
            if(s->eqClip){ c0=lb_clampd(a,-1.0,1.0); den=lb_clampd(dr+a,-1.0,1.0)-c0;
                yL=(lb_clampd(mixL*dr+a,-1.0,1.0)-c0); yR=(lb_clampd(mixR*dr+a,-1.0,1.0)-c0); }
            else{ c0=tanh(a); den=tanh(dr+a)-c0;
                yL=(tanh(mixL*dr+a)-c0); yR=(tanh(mixR*dr+a)-c0); }
            if(fabs(den)<1e-6)den=1e-6;
            mixL+=(yL/den-mixL)*w; mixR+=(yR/den-mixR)*w;
        } else { mixL=global_saturate(mixL,(double)s->globalSat);
                 mixR=global_saturate(mixR,(double)s->globalSat); }
        { int np=s->eqPoles, nb=(np==6)?3:1;
          if(s->masterLoCut>21.0f){
              for(int k=0;k<nb;k++){ mixL=bq_L(&s->masterLo[k],mixL); mixR=bq_R(&s->masterLo[k],mixR); }
              if(np==3){ s->loOneL+=(mixL-s->loOneL)*s->loOneK; mixL-=s->loOneL;
                         s->loOneR+=(mixR-s->loOneR)*s->loOneK; mixR-=s->loOneR; } }
          if(s->masterHiCut<19999.0f){
              for(int k=0;k<nb;k++){ mixL=bq_L(&s->masterHi[k],mixL); mixR=bq_R(&s->masterHi[k],mixR); }
              if(np==3){ s->hiOneL+=(mixL-s->hiOneL)*s->hiOneK; mixL=s->hiOneL;
                         s->hiOneR+=(mixR-s->hiOneR)*s->hiOneK; mixR=s->hiOneR; } } }
        master_character(s,&mixL,&mixR);     /* Settings: console/sampler colour */
        master_glue(s,&mixL,&mixR);          /* Settings: bus glue comp */
        mixL*=(double)s->masterVol; mixR*=(double)s->masterVol;   /* master output level */
        tape_limiter(s,&mixL,&mixR);         /* Settings: analog tape limiter (final) */
        s->selfPrevL[n]=(float)mixL; s->selfPrevR[n]=(float)mixR;   /* feed the master-record feedback guard next block */
        /* Dither the FINAL quantise too. Every loop-buffer write already goes through
         * lb_quant16; this last step to the hardware was still a truncating cast, which
         * both biases toward zero and leaves the error signal-correlated - audible as
         * grit on quiet tails, which is exactly the material this instrument makes. */
        out_interleaved_lr[n*2]  =lb_quant16(lb_clampd(mixL,-1.0,1.0),&s->outDitRng);
        out_interleaved_lr[n*2+1]=lb_quant16(lb_clampd(mixR,-1.0,1.0),&s->outDitRng);
        PROF(5);
    }
    { double pl=s->outPeakL*0.95, pr=s->outPeakR*0.95;   /* output peak meter, same ~50 ms decay as the input's */
      for(int n=0;n<frames&&n<128;n++){ double a=fabs((double)s->selfPrevL[n]), b=fabs((double)s->selfPrevR[n]); if(a>pl)pl=a; if(b>pr)pr=b; }
      s->outPeakL=pl; s->outPeakR=pr; }
    lcxl_leds(s);   /* mirror loop state to the LaunchControl XL LEDs (when MIDI Out is on) */
    /* Process the two Palette send buses over the whole block (result feeds the next block) */
    { float bt=s->sync?(float)punch_beat():0.0f, rt=(float)s->rootNote;   /* Resonate's key, Afterimage's grid */
      pfx_set_context(s->busA,rt,bt); pfx_set_context(s->busB,rt,bt); pfx_set_context(s->punchFx,rt,bt); }
    if(s->busA&&!atomic_load(&s->fxBusy[0])){ pfx_process(s->busA,s->sbufAL,s->sbufAR,frames,s->sendAM1,s->sendAM2,s->sendADrift);
        memcpy(s->sretAL,s->sbufAL,(size_t)frames*sizeof(float)); memcpy(s->sretAR,s->sbufAR,(size_t)frames*sizeof(float)); }
    else { memset(s->sretAL,0,(size_t)frames*sizeof(float)); memset(s->sretAR,0,(size_t)frames*sizeof(float)); }
    PROF(6);
    if(s->busB&&!atomic_load(&s->fxBusy[1])){ pfx_process(s->busB,s->sbufBL,s->sbufBR,frames,s->sendBM1,s->sendBM2,s->sendBDrift);
        memcpy(s->sretBL,s->sbufBL,(size_t)frames*sizeof(float)); memcpy(s->sretBR,s->sbufBR,(size_t)frames*sizeof(float)); }
    else { memset(s->sretBL,0,(size_t)frames*sizeof(float)); memset(s->sretBR,0,(size_t)frames*sizeof(float)); }
    PROF(7);
    /* Per-loop pitch shifters, off the callback (ps_worker): submit this block, collect the
     * result from PS_D blocks ago for the next block's voice_render. Two memcpys per
     * pitched loop and one sem_post are all that runs here. */
    { long k=s->blockNo; int any=0;
      for(int vi=0;vi<NUM_VOICES;vi++){ Voice *v=&s->voice[vi]; if(!v->psActive||!v->ps)continue;
        int sl=(int)(k%PS_NQ);
        memcpy(v->qInL[sl],v->psInL,sizeof v->psInL); memcpy(v->qInR[sl],v->psInR,sizeof v->psInR);
        atomic_store_explicit(&v->qSub,k+1,memory_order_release); any=1;
        long r=k-PS_D; if(r<v->psEngBlock){ v->psLate=0; continue; }   /* warm-up: nothing due yet (psMix is 0) */
        long done=atomic_load_explicit(&v->qDone,memory_order_acquire);
        if(done>r){ int rs=(int)(r%PS_NQ);
            memcpy(v->psOutL,v->qOutL[rs],sizeof v->psOutL); memcpy(v->psOutR,v->qOutR[rs],sizeof v->psOutR); v->psLate=0; }
        else { if(!v->psLate){ v->psLateCount++; v->psLateRun=0; } v->psLate=1; if(++v->psLateRun>v->psLateMax)v->psLateMax=v->psLateRun; }   /* keep the last block; voice_render rides to dry */
      }
      if(any){ sem_post(&s->psSem[0]); sem_post(&s->psSem[1]); }
      s->blockNo=k+1; }
    PROF(8);
    /* Palette punch slot: process the block it captured, ready for the next one */
    for(int si=0;si<NUM_PSLOTS;si++){ PunchSlot *ps=&s->pslot[si]; if(ps->idx<0||PUNCH_DEFS[ps->idx].mech!=PM_PALETTE)continue;
        memcpy(ps->poutL,ps->pinL,sizeof ps->poutL); memcpy(ps->poutR,ps->pinR,sizeof ps->poutR);
        float *P=ps->pSm, amt=P[1], mac=P[2];
        if(s->punchFxId==pfxRingId) mac=P[2]+(1.0f-P[2])*(float)ps->pressSm;   /* Ring: pressure sweeps Macro (the carrier) from the knob to the top */
        else amt=P[1]+(1.0f-P[1])*(float)ps->pressSm;                                            /* the rest: pressure pushes Amount */
        if(s->punchFx&&!atomic_load(&s->fxBusy[2])) pfx_process(s->punchFx,ps->poutL,ps->poutR,frames,amt,mac,P[3]);
        else { memset(ps->poutL,0,sizeof ps->poutL); memset(ps->poutR,0,sizeof ps->poutR); } }

    /* Decay input peak meters (~50ms decay) */
    s->inputPeakL*=0.95;s->inputPeakR*=0.95;

    /* CPU meter: render time as % of the block budget (frames/SR), smoothed. */
    PROF(9);
    { double k=1e6/(double)lb_cycfrq();
      for(int i=0;i<PROF_N;i++){ double us=(double)s->profAcc[i]*k; s->profAcc[i]=0;
          s->profAvg[i]+=0.1*(us-s->profAvg[i]); if(us>s->profPk[i])s->profPk[i]=us; } }
    struct timespec _t1; clock_gettime(CLOCK_MONOTONIC,&_t1);
    double _us=(double)(_t1.tv_sec-_t0.tv_sec)*1e6+(double)(_t1.tv_nsec-_t0.tv_nsec)/1e3;
    double _budget=(double)frames/SR*1e6;
    double _pct=(_budget>0.0)?100.0*_us/_budget:0.0;
    s->cpuPct+=0.1*(_pct-s->cpuPct);
    if(_pct>s->cpuPeak)s->cpuPeak=_pct;   /* peak-hold: the average hides the block that clicks */
}

/* ---- Parameters ---- */
#define SETFR(k,field,lo,hi) if(strcmp(key,k)==0){s->field=lb_clampf((float)atof(val),(float)(lo),(float)(hi));return;}
#define SETVFR(k,field,lo,hi) if(strcmp(key,k)==0){v->field=lb_clampf((float)atof(val),(float)(lo),(float)(hi));return;}
static const char *preamp_opts[]={"Tapeless","Clean","Cass1","Cass2","VHS1","VHS2","Reel15","Reel7","Reel3","4trk","Porta","Dub","Warp"};
#define NUM_PREAMP 13
static const char *odmode_opts[]={"Replace","Multiply","Disint"};
static const char *insrc_opts[]={"Line","Master","S1","S2","S3","S4","M1","M2","M3","M4","Self"};
static const char *inchan_opts[]={"Stereo","Left","Right","Sum"};
static const char *sync_opts[]={"ASYNC","SYNC"};
static const char *dynmode_opts[]={"Off","Level","Onset","Phrase","Pitch","Novelty","Clock"};
static const char *dynsize_opts[]={"1/16","1/8","1/4","1/2","1 bar","2 bars","4 bars","8 bars","Free"};
static const char *midiin_opts[]={"Off","Keys","Ctrl"};   /* external MIDI: ignore / keyboard poly / LCXL control */
static const char *reverse_opts[]={"Normal","Reverse"};
static const char *stkind_opts[]={"Tumble","Stutter","Reverse","Tape","Gate","Crush"};
static int match_enum(const char *value, const char **opts, int count){for(int i=0;i<count;i++)if(strcmp(value,opts[i])==0)return i;return -1;}

/* ---- Overtake control (driven from ui.js via set_param("cmd", ...)) ---- */
/* Single-tap gesture: cycle Empty->Rec->Play<->Pause; from Odub -> Play. */
static void voice_tap(loopex_t *s, int vi) {
    if(vi<0||vi>=NUM_VOICES)return; Voice *v=&s->voice[vi]; s->selTrack=vi+1;
    v->dynDie=0; v->dynSpent=0;   /* your tap makes the pad yours: no Sustain timer, not free for the sampler */
    switch(v->state){
    case VS_EMPTY:
        if(s->sync){   /* SYNC: on the next beat - or now, if the tap came just after one (up to 1/8 beat late, taken from the input history) */
            if(v->syncPend==1){ v->syncPend=0; break; }   /* a second tap cancels */
            double bs=sync_beatS(s); int late=(int)((s->beatPos-floor(s->beatPos))*bs);
            if(late<=(int)(bs*0.125) && late<DYN_PRE-1) sync_rec_begin(s,v,late); else v->syncPend=1;
            break; }
        sync_rec_begin(s,v,0); break;   /* fresh take: Disint starts gentle again */
    case VS_RECORDING:
        if(s->sync){ int t=sync_round_len(s,v->recHead);   /* SYNC: whole bars - keep going to the bar line, or trim */
            if(v->recTarget>0 || t<=v->recHead){ if(t>v->recHead)t=v->recHead; v->recTarget=0; v->loopLen=t; v->playHead=0; v->playPhase=0.0; v->state=VS_PLAYING; }
            else v->recTarget=t;
            break; }
        v->loopLen=v->recHead; v->playHead=0; v->playPhase=0.0; v->state=VS_PLAYING; break;
    case VS_PLAYING: v->state=VS_PAUSED; v->syncPend=0; break;
    case VS_PAUSED: if(s->sync){ v->syncPend=(v->syncPend==2)?0:2; break; }   /* SYNC: back in on the next bar */
        v->state=VS_PLAYING; v->retrigPend=1; break;   /* un-pause restarts from Start, not where it froze */
    case VS_OVERDUBBING: if((int)s->overdubMode==OD_DISINTEGRATION)atomic_store(&s->disintReq,vi+1); v->state=VS_PLAYING; break;
    }
}
/* Overdub gesture (double-tap): Play/Pause -> Overdub; Odub -> Play; Rec -> Play. */
static void voice_odub(loopex_t *s, int vi) {
    if(vi<0||vi>=NUM_VOICES)return; Voice *v=&s->voice[vi]; s->selTrack=vi+1;
    v->dynDie=0; v->dynSpent=0;
    switch(v->state){
    case VS_PLAYING: case VS_PAUSED: v->state=VS_OVERDUBBING; v->recHead=v->playHead; v->dubSamples=0;   /* DUB readout counts this pass */
        { s->histGroup++; UndoRec *r=undo_push(s,UR_OVERDUB,vi); r->len=v->loopLen; r->genCur++; if(!r->genCur)r->genCur=1; r->cur=r->genCur; s->odRec=(int)(r-s->hist); } break;   /* fresh undo point */
    case VS_OVERDUBBING: if((int)s->overdubMode==OD_DISINTEGRATION)atomic_store(&s->disintReq,vi+1); v->state=VS_PLAYING; break;
    case VS_RECORDING: v->loopLen=v->recHead; v->playHead=0; v->playPhase=0.0; v->state=VS_PLAYING; break;
    default: break;
    }
}

#ifdef LOOPEX_HOSTED   /* the same arithmetic as the statement-expression PFX_REMAP below, for compilers without ({ }) */
static float lx_pfx_remap(float x, float span){ int id=(int)(x*span+0.5f); if(id<0)id=0; if(id>=PFX_NUM)id=PFX_NUM-1; return (float)pfxIdPos[id]/(float)(PFX_NUM-1); }
#endif
static void set_param(void *inst, const char *key, const char *val) {
    loopex_t *s=(loopex_t*)inst;if(!key||!val)return;
    /* State restore: the host hands back the whole blob from get_param("state").
     * Split "key=value" lines and replay each through this same dispatcher.
     * Bounded string work only — no I/O, no alloc — so it is callback-safe. */
    if(strcmp(key,"state")==0){
        const char *p=val; char k[64],v[192];
        if(strstr(val,"pfx15=")){ for(int i=0;i<FXSEQ_STEPS;i++) memset(&s->fx.st[i],0,sizeof s->fx.st[i]); }   /* a full state (it always has pfx15)
                                                                     * replaces the whole pattern: empty steps are not written */
        while(*p){
            const char *eol=strchr(p,'\n'); if(!eol)eol=p+strlen(p);
            while(p<eol&&(*p==' '||*p=='\t'||*p=='\r'))p++;            /* skip leading space */
            const char *eq=(const char*)memchr(p,'=',(size_t)(eol-p));
            if(eq){
                int kl=(int)(eq-p);      if(kl>63) kl=63;
                int vl=(int)(eol-eq-1);  if(vl>191)vl=191; if(vl<0)vl=0;
                memcpy(k,p,(size_t)kl); k[kl]='\0';
                memcpy(v,eq+1,(size_t)vl); v[vl]='\0';
                while(kl>0&&(k[kl-1]==' '||k[kl-1]=='\t'||k[kl-1]=='\r'))k[--kl]='\0';
                while(vl>0&&(v[vl-1]==' '||v[vl-1]=='\t'||v[vl-1]=='\r'))v[--vl]='\0';
                if(k[0]&&strcmp(k,"state")!=0) set_param(inst,k,v);    /* never recurse on state */
            }
            p=(*eol)?eol+1:eol;
        }
        /* A 0.9.1 state (no LowF knob yet): its LoCut and high-shelf corner were LINEAR sweeps and its low
         * shelf sat at 120 Hz. Translate them onto 0.9.5's log knobs so an old set or session sounds the same. */
        if(!strstr(val,"inLowFreq=")){ char b[32];
            if(strstr(val,"tapeLoCut=")&&s->tapeLoCut>0.01f){ snprintf(b,sizeof b,"%.5f",log((20.0+(double)s->tapeLoCut*780.0)/20.0)/log(40.0)); set_param(inst,"tapeLoCut",b); }
            if(strstr(val,"inHighFreq=")){ snprintf(b,sizeof b,"%.5f",log((3000.0+(double)s->inHighFreq*12000.0)/3000.0)/log(5.0)); set_param(inst,"inHighFreq",b); }
            if(strstr(val,"inLow=")){ snprintf(b,sizeof b,"%.5f",log10(3.0)); set_param(inst,"inLowFreq",b); }   /* 40*10^0.477 = 120 Hz */
        }
        /* Before 0.9.6 the PalFX punch knob (pad 16, knob 5) was an engine id spread over 29 effects (0..28).
         * Now it is a position in PFX_ORDER over 30. Re-place the stored effect by identity - Veil stays Veil -
         * in the pad's own setting and in every FX-sequencer lock of that pad. (A 0.9.6 dev build wrote
         * pfxv=30: an engine id over 30.) */
        if(!strstr(val,"pfxo=") && strstr(val,"pfx15=")){ float span=strstr(val,"pfxv=")?29.0f:28.0f; char b[48];
#ifdef LOOPEX_HOSTED
            #define PFX_REMAP(x) lx_pfx_remap((x),span)
#else
            #define PFX_REMAP(x) ({ int _id=(int)((x)*span+0.5f); if(_id<0)_id=0; if(_id>=PFX_NUM)_id=PFX_NUM-1; (float)pfxIdPos[_id]/(float)(PFX_NUM-1); })
#endif
            snprintf(b,sizeof b,"15:0:%.6f",(double)PFX_REMAP(s->punchParams[15][0])); set_param(inst,"pfx",b);
            for(int i=0;i<FXSEQ_STEPS;i++){ FxStep *st=&s->fx.st[i];
                for(int k=0;k<st->n&&k<FXSEQ_MAXPADS;k++) if(st->pad[k]==15) st->lock[k][0]=PFX_REMAP(st->lock[k][0]); }
            #undef PFX_REMAP
        }
        /* 0.9.7 added Afterimage, Resonate and Tunnel inside the list: a 0.9.6 position (pfxo=1, over 29) or a
         * dev build's (pfxo=2, over 31) is re-placed by name - Veil stays Veil - in the pad's setting and in
         * every FX-sequencer lock of that pad. */
        { const char *const *ol=strstr(val,"pfxo=1")?PFX_ORDER_096:(strstr(val,"pfxo=2")?PFX_ORDER_097A:NULL);
          int oc=strstr(val,"pfxo=1")?30:32;
          if(ol && strstr(val,"pfx15=")){ char b[48];
            snprintf(b,sizeof b,"15:0:%.6f",(double)pfx_pos_from(s->punchParams[15][0],ol,oc)); set_param(inst,"pfx",b);
            for(int i=0;i<FXSEQ_STEPS;i++){ FxStep *st=&s->fx.st[i];
                for(int k=0;k<st->n&&k<FXSEQ_MAXPADS;k++) if(st->pad[k]==15) st->lock[k][0]=pfx_pos_from(st->lock[k][0],ol,oc); } } }
        if(!strstr(val,"inLowFreq=")){
            if(strstr(val,"v0.end="))   /* 0.9.1's End was a fraction of what was left after Start; now it is a length */
                for(int i=0;i<NUM_VOICES;i++){ Voice *vv=&s->voice[i]; vv->loopEnd=lb_clampf(vv->loopEnd*(1.0f-vv->loopStart),0,1); } }
        return;
    }
    /* Loopex Live edits a punch effect: "i:j:v" for knob j (webPfx) or LFO param j (webPfl). Same setters as the
     * Move's knobs; webRev tells ui.js to re-read its punch mirrors, or its next pad press would push stale values. */
    if(strcmp(key,"webPfx")==0){ set_param(inst,"pfx",val); s->webRev++; return; }
    if(strcmp(key,"webPfl")==0){ set_param(inst,"pflfo",val); s->webRev++; return; }
    if(strcmp(key,"webWatch")==0){ s->webSeen=s->blockNo; return; }   /* Loopex Live is looking: keep the snapshot coming */
    if(strcmp(key,"webSet")==0){   /* "N:v_key:value": a loop-page knob of loop N (1-16), through the knob's own setter */
        int vi=atoi(val)-1; const char *c1=strchr(val,':'); const char *c2=c1?strchr(c1+1,':'):NULL;
        if(vi<0||vi>=NUM_VOICES||!c2||c2-c1-1<3||c2-c1-1>=24||strncmp(c1+1,"v_",2)!=0) return;
        char k2[24]; memcpy(k2,c1+1,(size_t)(c2-c1-1)); k2[c2-c1-1]=0;
        int keep=s->selTrack; s->selTrack=vi+1; set_param(s,k2,c2+1); s->selTrack=keep;   /* the v_ setters act on the selected loop */
        s->webRev++; return; }   /* Loopex Live is looking: keep the snapshot coming */
    if(strcmp(key,"webG")==0){   /* "key=value": a global menu param or an FX-sequencer edit from Loopex Live, through its own setter */
        const char *eq=strchr(val,'='); if(!eq||eq==val||eq-val>=24) return;
        char k2[24]; memcpy(k2,val,(size_t)(eq-val)); k2[eq-val]=0;
        static const char *const SEQK[]={"fxstep","fxstepn","fxext","fxchance","fxseqClear"};
        int ok=0;
        for(int i=0;i<(int)(sizeof LIVE_GKEYS/sizeof LIVE_GKEYS[0])&&!ok;i++) ok=(strcmp(k2,LIVE_GKEYS[i])==0);
        for(int i=0;i<(int)(sizeof SEQK/sizeof SEQK[0])&&!ok;i++) ok=(strcmp(k2,SEQK[i])==0);
        if(!ok||strcmp(k2,"sessSlot")==0) return;   /* the slot belongs to ui.js (its local knob), not settable here */
        set_param(s,k2,eq+1); s->webRev++; return; }
    if(strcmp(key,"webLoad")==0){   /* "N:P:/data/UserData/.../x.wav" - loop N (1-16), P = 1 play after loading */
        int vi=atoi(val)-1; const char *c1=strchr(val,':'); const char *c2=c1?strchr(c1+1,':'):NULL;
        if(vi<0||vi>=NUM_VOICES||!c2) return;
        const char *path=c2+1; size_t pl=strlen(path);
        if(pl<20||pl>=sizeof s->webLoadPath||LX_WEBLOAD_BAD(path)||strstr(path,"..")) return;
        if(atomic_load(&s->sio.request)||atomic_load(&s->sio.busy)||atomic_load(&s->sio.applyState)||undo_holds(s,vi)) return;
        Voice *v=&s->voice[vi]; if(v->state==VS_RECORDING||v->state==VS_OVERDUBBING) return;
        if(s->dynRecVoice==vi) return;
        s->histGroup++; loop_clear(s,v);   /* what was there goes to Undo, like a clear */
        v->armed=0; v->syncPend=0; v->recTarget=0; v->dynDie=0; v->dynSpent=0; v->recBpm=0.0; v->tempoSm=1.0; wear_zero(v);
        memcpy(s->webLoadPath,path,pl+1); s->webLoadPlay=(c1[1]=='1');
        { const char *b=strrchr(path,'/'); b=b?b+1:path; size_t k=0;
          for(;b[k]&&k<sizeof s->webName[vi]-1;k++) s->webName[vi][k]=b[k]; s->webName[vi][k]=0;
          char *dot=strrchr(s->webName[vi],'.'); if(dot) *dot=0; }
        s->webNameLen[vi]=-1;
        atomic_store(&s->webLoadVoice,vi); atomic_store(&s->sio.status,2); atomic_store(&s->sio.request,5);
        return; }
    if(strcmp(key,"cmd")==0){
        const char *c=strchr(val,':'); int vi=c?atoi(c+1):-1;
        if(atomic_load(&s->sio.status)==2 && (atomic_load(&s->sio.busy)||atomic_load(&s->sio.request)) && strncmp(val,"sel",3)!=0 && strncmp(val,"mute",4)!=0) return;   /* loading: pads are being filled, no tap / dub / arm / clear / undo */
        if((strncmp(val,"odub",4)==0||strncmp(val,"clear",5)==0||strncmp(val,"arm",3)==0) && vi>=0 && undo_holds(s,vi)) return;   /* its overdub undo is still being written back */
        if(strncmp(val,"tap",3)==0)        voice_tap(s,vi);
        else if(strncmp(val,"odub",4)==0)  voice_odub(s,vi);
        else if(strncmp(val,"clear",5)==0){ if(vi>=0&&vi<NUM_VOICES){ s->histGroup++; loop_clear(s,&s->voice[vi]); } }
        else if(strncmp(val,"reset",5)==0){ if(vi>=0&&vi<NUM_VOICES){ s->histGroup++; loop_reset(s,&s->voice[vi]); } }   /* Shift+Undo+pad */
        else if(strncmp(val,"unclr",5)==0){ if(vi>=0&&vi<NUM_VOICES)voice_unclear(&s->voice[vi]); }
        else if(strncmp(val,"undo",4)==0) undo_pop(s);   /* the newest gesture, whatever it was */
        else if(strncmp(val,"mute",4)==0){ if(vi>=0&&vi<NUM_VOICES)s->voice[vi].muted=!s->voice[vi].muted; }
        else if(strncmp(val,"sel",3)==0){ if(vi>=0&&vi<NUM_VOICES)s->selTrack=vi+1; }
        else if(strncmp(val,"arm",3)==0){ if(vi>=0&&vi<NUM_VOICES){ Voice *v=&s->voice[vi];
            v->armed=!v->armed; if(v->armed){ if(v->loopLen>0){ s->histGroup++; loop_clear(s,v); } else { v->state=VS_EMPTY; v->recHead=0; } } } }
        else if(strncmp(val,"clone",5)==0){   /* "clone:SRC:DST" — the worker does the big copy */
            const char *c2=c?strchr(c+1,':'):NULL; int dst=c2?atoi(c2+1):-1;
            if(vi>=0&&vi<NUM_VOICES&&dst>=0&&dst<NUM_VOICES&&vi!=dst&&s->sio.active&&!atomic_load(&s->sio.busy)){
                atomic_store(&s->sio.cloneSrc,vi); atomic_store(&s->sio.cloneDst,dst);
                atomic_store(&s->sio.request,3); } }
        return;
    }
    /* Sessions: "session" = "save:N" / "load:N" (N = 1..32). Only sets atomics —
     * the worker does every file operation off the callback. */
    if(strcmp(key,"session")==0){
        const char *c=strchr(val,':'); int n=c?atoi(c+1):1; if(n<1)n=1; if(n>NUM_SLOTS)n=NUM_SLOTS;
        if(atomic_load(&s->sio.busy)||!s->sio.active) return;
        atomic_store(&s->sio.slot,n);
        if(strncmp(val,"save",4)==0){
            get_param(s,"state",s->sio.stateBuf,(int)sizeof(s->sio.stateBuf));  /* snapshot settings */
            atomic_store(&s->sio.request,1);
        } else if(strncmp(val,"load",4)==0){   /* from here the worker owns the pads: nothing on this thread may write them */
            s->dynOverwrite=0; if(s->dynMode!=0) set_param(s,"dynMode","Off");
            if(!atomic_load(&s->undoReq)){ s->histN=0; s->odRec=-1; }   /* no Undo swapping a buffer the loader is filling */
            atomic_store(&s->sio.request,2); }
        else if(strncmp(val,"delete",6)==0) atomic_store(&s->sio.request,5);
        return; }
    if(strcmp(key,"punch")==0){ const char *c=strchr(val,':'); int n=c?atoi(c+1):-1;
        if(n<0||n>=NUM_PUNCH)return;
        if(strncmp(val,"on",2)==0){ s->fx.userHeld[n]=1; punch_on(s,n); }
        else if(strncmp(val,"off",3)==0){ s->fx.userHeld[n]=0; if(!s->fx.seqHeld[n]) punch_off(s,n); }   /* the sequencer may still own it */
        return; }
    if(strcmp(key,"pfx")==0){ int idx=atoi(val); const char *c1=strchr(val,':'); if(!c1)return; int p=atoi(c1+1);
        const char *c2=strchr(c1+1,':'); if(!c2)return; float v=lb_clampf((float)atof(c2+1),0.0f,1.0f);
        if(idx>=0&&idx<NUM_PUNCH&&p>=0&&p<4){ s->punchParams[idx][p]=v;
            if(p==0){ if(PUNCH_DEFS[idx].mech==PM_PALETTE){ int id=pfx_pos_id(v); if(id!=s->punchFxId){ s->punchFxId=id; atomic_store(&s->fxSel[2],id); } }
                      else for(int i=0;i<NUM_PSLOTS;i++) if(s->pslot[i].idx==idx) punch_slot_retune(s,&s->pslot[i],idx); } }
        return; }
    /* State restore for punch params: "pfx0" .. "pfx15" = "rate,pitch,tone,mix" */
    if(strcmp(key,"pflfo")==0){ int idx=atoi(val); const char *c1=strchr(val,':'); if(!c1)return; int p=atoi(c1+1);
        const char *c2=strchr(c1+1,':'); if(!c2)return; float v=lb_clampf((float)atof(c2+1),0.0f,1.0f);
        if(idx>=0&&idx<NUM_PUNCH&&p>=0&&p<4) s->punchLfo[idx][p]=v; return; }
    if(strncmp(key,"pfl",3)==0&&key[3]>='0'&&key[3]<='9'){   /* state: pflN = dest,shape,speed,depth */
        int idx=atoi(key+3); if(idx>=0&&idx<NUM_PUNCH){ float a=0,b=0,c=0,d=0;
            if(sscanf(val,"%f,%f,%f,%f",&a,&b,&c,&d)==4){ s->punchLfo[idx][0]=lb_clampf(a,0,1); s->punchLfo[idx][1]=lb_clampf(b,0,1);
                s->punchLfo[idx][2]=lb_clampf(c,0,1); s->punchLfo[idx][3]=lb_clampf(d,0,1); } } return; }
    SETFR("mfCut",mfCut,0.0,1.0) SETFR("mfReso",mfReso,0.0,1.0)
    if(strcmp(key,"mfMode")==0){ int i=match_enum(val,mfmode_opts,MF_NVOICE); s->mfMode=(i>=0)?i:(int)lb_clampf((float)atof(val),0,MF_NVOICE-1); return; }
    SETFR("mClock",mClock,0.0,1.0)
    if(strcmp(key,"mClockMode")==0){ static const char*o[]={"Music","Free"}; int i=match_enum(val,o,2); s->mClockMode=(i>=0)?i:(atof(val)>0.5?1:0); return; }
    if(strcmp(key,"mClockSpot")==0){ static const char*o[]={"Pre","Post"}; int i=match_enum(val,o,2); s->mClockSpot=(i>=0)?i:(atof(val)>0.5?1:0); return; }
    if(strcmp(key,"inSource")==0){ int i=match_enum(val,insrc_opts,11); s->inSource=(i>=0)?i:(int)lb_clampf((float)atof(val),0,10); return; }
    if(strcmp(key,"inChan")==0){ int i=match_enum(val,inchan_opts,4); s->inChan=(i>=0)?i:(int)lb_clampf((float)atof(val),0,3); return; }
    SETFR("perfTrem",perfTrem,0.0,1.0) SETFR("perfTremRate",perfTremRate,0.0,1.0) SETFR("punchWidth",punchWidth,0.0,1.0)
    if(strcmp(key,"masterEQ")==0){ int i=match_enum(val,meq_opts,MEQ_N);
        if(i<0&&strcmp(val,"Juno")==0)    i=MEQ_AIR;       /* renamed; keep old saves resolving */
        if(i<0&&strcmp(val,"Console")==0) i=MEQ_TRIDENT;   /* ditto */
        if(i<0){   /* sessions written before the reorder stored a raw index in the old order */
            static const int MEQ_LEGACY[12]={0,6,4,3,7,11,9,12,8,2,5,1};
            i=MEQ_LEGACY[(int)lb_clampf((float)atof(val),0,11)]; }
        s->masterEQ=i; master_eq_update(s); return; }
    if(strcmp(key,"loopFiltMode")==0){ int i=match_enum(val,mfmode_opts,MF_NVOICE); s->loopFilterMode=(i>=0)?i:(int)lb_clampf((float)atof(val),0,MF_NVOICE-1); return; }
    SETFR("masterGlue",masterGlue,0.0,1.0) SETFR("tapeLimit",tapeLimit,0.0,1.0)
    SETFR("driftAmt",driftAmt,0.0,1.0) SETFR("driftRate",driftRate,0.0,1.0)
    SETFR("driftSize",driftSize,0.0,1.0) SETFR("driftFb",driftFb,0.0,1.0)
    SETFR("driftSupr",driftSupr,0.0,1.0) SETFR("driftBlur",driftBlur,0.0,1.0)
    SETFR("driftDamp",driftDamp,0.0,1.0) SETFR("driftMix",driftMix,0.0,1.0)
    if(strncmp(key,"pfx",3)==0&&key[3]>='0'&&key[3]<='9'){
        int idx=atoi(key+3);
        if(idx>=0&&idx<NUM_PUNCH){ float a=0,b=0,c=0,d=0;
            if(sscanf(val,"%f,%f,%f,%f",&a,&b,&c,&d)==4){
                s->punchParams[idx][0]=lb_clampf(a,0.0f,1.0f); s->punchParams[idx][1]=lb_clampf(b,0.0f,1.0f);
                s->punchParams[idx][2]=lb_clampf(c,0.0f,1.0f); s->punchParams[idx][3]=lb_clampf(d,0.0f,1.0f); } }
        return; }
    /* FX sequencer */
    if(strcmp(key,"fxseqRun")==0){ int on=(strcmp(val,"On")==0||atof(val)>0.5); if(on&&!s->fx.run)s->fx.restart=1; s->fx.run=on; return; }
    if(strcmp(key,"fxseqSpeed")==0){ int i=match_enum(val,fxspeed_opts,7); if(i<0)i=(int)lb_clampf((float)atof(val),0.0f,6.0f); s->fx.speed=i; return; }
    if(strcmp(key,"fxseqLen")==0){ int n=atoi(val); if(n<1)n=1; if(n>FXSEQ_STEPS)n=FXSEQ_STEPS; s->fx.len=n; return; }
    if(strcmp(key,"fxseqGate")==0){ s->fx.gate=lb_clampf((float)atof(val),0.1f,1.0f); return; }
    if(strcmp(key,"fxseqSwing")==0){ s->fx.swing=lb_clampf((float)atof(val),0.5f,0.75f); return; }
    if(strcmp(key,"fxseqDir")==0){ int i=match_enum(val,fxdir_opts,4); if(i<0)i=(int)lb_clampf((float)atof(val),0.0f,3.0f); s->fx.dir=i; return; }
    if(strcmp(key,"fxseqClear")==0){ if(atof(val)>0.5){ fxseq_off_all(s); for(int i=0;i<FXSEQ_STEPS;i++) memset(&s->fx.st[i],0,sizeof(FxStep)); } return; }
    if(strcmp(key,"fxseq")==0){   /* "restart" (Play pressed) or the state line "run,spd,len,gate,swing,dir" */
        if(strncmp(val,"restart",7)==0){ s->fx.restart=1; return; }
        int run=0,spd=1,len=16,dir=0; float gate=1,sw=0.5f;
        if(sscanf(val,"%d,%d,%d,%f,%f,%d",&run,&spd,&len,&gate,&sw,&dir)==6){
            s->fx.speed=(spd<0||spd>6)?1:spd; s->fx.len=(len<1||len>FXSEQ_STEPS)?16:len; s->fx.gate=lb_clampf(gate,0.1f,1.0f);
            s->fx.swing=lb_clampf(sw,0.5f,0.75f); s->fx.dir=(dir<0||dir>3)?0:dir; if(run&&!s->fx.run)s->fx.restart=1; s->fx.run=run?1:0; }
        return; }
    if(strcmp(key,"fxstep")==0){   /* "IDX:K:PAD:L0:L1:L2:L3:PRESS" — one pad entry of a step */
        int i=0,k=0,pad=0; float l0=0,l1=0,l2=0,l3=0,pr=0;
        if(sscanf(val,"%d:%d:%d:%f:%f:%f:%f:%f",&i,&k,&pad,&l0,&l1,&l2,&l3,&pr)==8&&i>=0&&i<FXSEQ_STEPS&&k>=0&&k<FXSEQ_MAXPADS&&pad>=0&&pad<NUM_PUNCH){
            FxStep *st=&s->fx.st[i]; st->pad[k]=(uint8_t)pad;
            st->lock[k][0]=lb_clampf(l0,0,1); st->lock[k][1]=lb_clampf(l1,0,1); st->lock[k][2]=lb_clampf(l2,0,1); st->lock[k][3]=lb_clampf(l3,0,1); st->press[k]=lb_clampf(pr,0,1); }
        return; }
    if(strcmp(key,"fxstepn")==0){ int i=atoi(val); const char *c=strchr(val,':'); int n=c?atoi(c+1):0;   /* pad count; 0 clears the step */
        if(i>=0&&i<FXSEQ_STEPS){ if(n<0)n=0; if(n>FXSEQ_MAXPADS)n=FXSEQ_MAXPADS; s->fx.st[i].n=(uint8_t)n; if(n==0){ s->fx.st[i].ext=0; s->fx.st[i].cycles=0; } } return; }
    if(strcmp(key,"fxchance")==0){ int i=atoi(val); const char *c=strchr(val,':'); int ch=c?atoi(c+1):0; if(i>=0&&i<FXSEQ_STEPS){ if(ch<0)ch=0; if(ch>13)ch=13; s->fx.st[i].chance=(uint8_t)ch; } return; }
    if(strcmp(key,"fxext")==0){ int i=atoi(val); const char *c=strchr(val,':'); int e=c?atoi(c+1):0; if(i>=0&&i<FXSEQ_STEPS){ s->fx.st[i].ext=e?1:0; if(e)s->fx.st[i].n=0; } return; }
    if(strncmp(key,"fxs",3)==0&&key[3]>='0'&&key[3]<='9'){   /* state: fxsN = n,ext,chance,pad:l0,l1,l2,l3,pr;... */
        int i=atoi(key+3); if(i<0||i>=FXSEQ_STEPS)return; FxStep *st=&s->fx.st[i]; memset(st,0,sizeof *st);
        int n=0,ext=0,ch=0,used=0; if(sscanf(val,"%d,%d,%d%n",&n,&ext,&ch,&used)<3)return;
        st->ext=ext?1:0; st->chance=(uint8_t)((ch<0||ch>13)?0:ch); const char *q=val+used; int k=0;
        while(*q&&k<FXSEQ_MAXPADS&&k<n){ if(*q==','||*q==';')q++; int pad=0; float l0=0,l1=0,l2=0,l3=0,pr=0; int u2=0;
            if(sscanf(q,"%d:%f,%f,%f,%f,%f%n",&pad,&l0,&l1,&l2,&l3,&pr,&u2)<6)break;
            st->pad[k]=(uint8_t)(pad&15); st->lock[k][0]=lb_clampf(l0,0,1); st->lock[k][1]=lb_clampf(l1,0,1); st->lock[k][2]=lb_clampf(l2,0,1); st->lock[k][3]=lb_clampf(l3,0,1); st->press[k]=pr; k++; q+=u2; }
        st->n=(uint8_t)k; return; }
    if(strcmp(key,"punchPress")==0){ int idx=atoi(val); const char *c=strchr(val,':'); float v=c?lb_clampf((float)atof(c+1),0.0f,1.0f):0.0f; if(idx>=0&&idx<NUM_PUNCH)s->punchPress[idx]=v; return; }
    SETFR("globalSat",globalSat,0.0,2.0) SETFR("masterComp",masterComp,0.0,1.0)
    SETFR("masterLoCut",masterLoCut,20.0,1000.0) SETFR("masterHiCut",masterHiCut,1000.0,20000.0)
    SETFR("masterVol",masterVol,0.0,1.5)
    if(strcmp(key,"preamp")==0){int idx=match_enum(val,preamp_opts,NUM_PREAMP);if(idx>=0)s->preamp=(float)idx;else s->preamp=lb_clampf((float)atof(val),0.0f,(float)(NUM_PREAMP-1));return;}
    if(strcmp(key,"overdubMode")==0){int idx=match_enum(val,odmode_opts,3);if(idx>=0)s->overdubMode=(float)idx;else s->overdubMode=lb_clampf((float)atof(val),0.0f,2.0f);return;}
    SETFR("stability",stability,0.0,1.0) SETFR("globalWowFlut",globalWowFlut,0.0,1.0) SETFR("inputMonitor",inputMonitor,0.0,1.0) SETFR("inputGain",inputGain,0.0,2.0)
    SETFR("inLow",inLow,-1.0,1.0) SETFR("inMid",inMid,-1.0,1.0) SETFR("inMidFreq",inMidFreq,0.0,1.0)
    SETFR("inHigh",inHigh,-1.0,1.0) SETFR("inHighFreq",inHighFreq,0.0,1.0) SETFR("inLowFreq",inLowFreq,0.0,1.0)
    SETFR("dynSense",dynSense,0.0,1.0) SETFR("dynError",dynError,0.0,1.0) SETFR("dynSustain",dynSustain,0.0,1.0)
    if(strcmp(key,"dynMode")==0){ int i=match_enum(val,dynmode_opts,7); int nm=(i>=0)?i:(int)lb_clampf((float)atof(val),0,6);
        if(nm!=s->dynMode){ s->dynOverwrite=0; s->dynWait=0; s->dynFull=0; if(s->dynMode==0&&nm!=0){ s->dynBase=s->selTrack-1; s->dynCursor=0; } }   /* a fresh start asks again before overwriting */
        s->dynMode=nm; s->dynClockLeft=1; s->dynArmed=0; return; }
    if(strcmp(key,"dynOverwrite")==0){ s->dynOverwrite=(atof(val)>0.5); return; }
    if(strcmp(key,"dynResume")==0){ s->dynWait=0; s->dynFull=0; return; }
    if(strcmp(key,"dynSize")==0){ int i=match_enum(val,dynsize_opts,9); i=(i>=0)?i:(int)lb_clampf((float)atof(val),0,8); if(s->sync)s->dynSizeS=i; else s->dynSize=i; return; }
    if(strcmp(key,"dynSizeS")==0){ s->dynSizeS=(int)lb_clampf((float)atof(val),0,8); return; }   /* state restore of the SYNC Size */
    if(strcmp(key,"dynSizeA")==0){ s->dynSize=(int)lb_clampf((float)atof(val),0,8); return; }    /* ...and of the ASYNC Size, whatever mode is on */
    if(strcmp(key,"syncMode")==0){ int i=match_enum(val,sync_opts,2); int nv=(i>=0)?i:(atof(val)>0.5);
        if(nv!=s->sync){ s->sync=nv; s->fx.syncIdx=-999999; s->dynClkIdx=-1; s->dynRounded=0;
            if(!nv){ sync_events(s,1,1); for(int k=0;k<NUM_VOICES;k++) if(s->voice[k].recTarget>0) s->voice[k].recTarget=s->voice[k].recHead+1; } }   /* ASYNC: pending starts now, a take waiting for its bar line closes at once */
        return; }
    if(strcmp(key,"dynSpread")==0){ s->dynSpread=(int)lb_clampf((float)atof(val),1,16); return; }
    SETFR("tapeNoise",tapeNoise,0.0,1.0) SETFR("tapeDrive",tapeDrive,0.0,1.0) SETFR("tapeHF",tapeHF,0.0,1.0)
    if(strcmp(key,"midiIn")==0){ int i=match_enum(val,midiin_opts,3); if(i<0)i=(strcmp(val,"On")==0)?1:(int)lb_clampf((float)atof(val),0,2); s->midiIn=i; return; }
    if(strcmp(key,"midiOut")==0){ s->midiOut=(strcmp(val,"On")==0||atof(val)>0.5)?1:0; return; }
    SETFR("armThresh",armThresh,0.0,1.0)
    if(strcmp(key,"tapeHold")==0){ int h=atoi(val); s->tapeHold=(h<0)?-1:(h>0)?1:0; return; }
    SETFR("tapeLoCut",tapeLoCut,0.0,1.0) SETFR("tapeWow",tapeWow,0.0,1.0) SETFR("tapeFlut",tapeFlut,0.0,1.0) SETFR("tapeGen",tapeGen,0.0,1.0)
    if(strcmp(key,"sendAType")==0){int id=-1; for(int i=0;i<PFX_NUM;i++) if(strcmp(val,pfx_name(i))==0){id=i;break;} if(id<0)id=pfxOrdId[(int)lb_clampf((float)atof(val),0.0f,(float)(PFX_NUM-1))]; s->sendAType=id; atomic_store(&s->fxSel[0],id); return;}   /* worker swaps it (may alloc) */
    if(strcmp(key,"sendBType")==0){int id=-1; for(int i=0;i<PFX_NUM;i++) if(strcmp(val,pfx_name(i))==0){id=i;break;} if(id<0)id=pfxOrdId[(int)lb_clampf((float)atof(val),0.0f,(float)(PFX_NUM-1))]; s->sendBType=id; atomic_store(&s->fxSel[1],id); return;}
    SETFR("sendAM1",sendAM1,0.0,1.0) SETFR("sendAM2",sendAM2,0.0,1.0) SETFR("sendADrift",sendADrift,0.0,1.0)
    SETFR("sendBM1",sendBM1,0.0,1.0) SETFR("sendBM2",sendBM2,0.0,1.0) SETFR("sendBDrift",sendBDrift,0.0,1.0)
    SETFR("stMix",stMix,0.0,1.0) SETFR("stStep",stStep,0.0,1.0) SETFR("stOdds",stOdds,0.0,1.0)
    SETFR("stSize",stSize,0.0,1.0) SETFR("stReach",stReach,0.0,1.0) SETFR("dropAmt",dropAmt,0.0,1.0)
    if(strcmp(key,"stKind")==0){int i=match_enum(val,stkind_opts,6); s->stKind=(i>=0)?i:(int)lb_clampf((float)atof(val),0.0f,5.0f); return;}
    if(strcmp(key,"jump")==0){ if((float)atof(val)>0.5f){ for(int i=0;i<NUM_VOICES;i++){Voice *v=&s->voice[i];
        if((v->state==VS_PLAYING||v->state==VS_OVERDUBBING)&&v->loopLen>0){ int es=(int)(v->loopStart*(float)v->loopLen); if(es<0)es=0; if(es>v->loopLen-1)es=v->loopLen-1;
            int av=v->loopLen-es; if(av<1)av=1; int el=(int)((double)v->loopEnd*(double)v->loopLen); if(el<256)el=256; if(el>av)el=av;   /* End = length */
            double frac=lb_rand(&v->rng)*0.5+0.5;
            v->scatXfadePhase=v->playPhase; v->scatXfade=XF_N;   /* declick the jump */
            v->playPhase=(double)es+frac*(double)el; } } } return; }
    if(strcmp(key,"scan")==0){ if((float)atof(val)>0.5f)s->scanTimer=(int)(SR*0.4); return; }
    /* Jog scrub: nudge the selected loop's playhead, declicked by the scatter crossfade. */
    if(strcmp(key,"scrub")==0){ int si=s->selTrack-1; if(si<0||si>=NUM_VOICES)return; Voice *v=&s->voice[si];
        if(v->loopLen<=0)return;
        /* Magneto-style: the jog rocks the tape — the head travels for ~120ms and you hear it. */
        double _sv=atof(val); if(_sv>100.0)_sv=100.0; if(_sv<-100.0)_sv=-100.0;
        /* Hybrid step: a fixed 30 ms of audio PLUS 0.2% of the loop. Chosen by ear over a pure
         * 1%-of-loop step, which ran away on long material (it bottomed out at 3.75x on a 45 s
         * loop, so slow scrubbing was impossible there). */
        double step=0.03*SR + (double)v->loopLen*0.002;
        double dist=_sv*step, win=SR*0.12;
        double tgt=dist/win;
        /* Long loop + fast spin could otherwise reach absurd rates; cap near the tape-wind range. */
        { const double SCRUB_MAX=24.0;
          if(tgt>SCRUB_MAX)tgt=SCRUB_MAX; else if(tgt<-SCRUB_MAX)tgt=-SCRUB_MAX; }
        v->scrubTgt=tgt;                  /* the render glides scrubRate toward this, so consecutive
                                           * detents blend into one continuous move instead of stepping */
        v->scrubTimer=(int)win;
        return; }
    if(strcmp(key,"headpos")==0){ int si=s->selTrack-1; if(si<0||si>=NUM_VOICES)return; Voice *v=&s->voice[si];
        const char *c=strchr(val,':'); int hi=atoi(val); double d=c?atof(c+1):0.0; if(d>100.0)d=100.0; if(d<-100.0)d=-100.0;
        if(hi<0||hi>3||v->loopLen<=0)return;
        double mv=d*(double)v->loopLen*0.01;
        if(hi==0){ v->scatXfadePhase=v->playPhase; v->scatXfade=XF_N; v->playPhase+=mv;
            while(v->playPhase>=(double)v->loopLen)v->playPhase-=(double)v->loopLen;
            while(v->playPhase<0.0)v->playPhase+=(double)v->loopLen; }
        else head_jump(v,hi,mv);
        return; }
    if(strcmp(key,"rootNote")==0){s->rootNote=(int)lb_clampf((float)atof(val),24.0f,96.0f); return;}
    if(strcmp(key,"selTrack")==0){s->selTrack=(int)lb_clampf((float)atof(val),1.0f,16.0f);return;}
    if(strcmp(key,"clearSel")==0){float t=(float)atof(val);if(t>0.5f){int ci=s->selTrack-1;
        if(ci>=0&&ci<NUM_VOICES)voice_clear(&s->voice[ci]);}return;}
    if(strcmp(key,"clearAll")==0){float t=(float)atof(val);if(t>0.5f && !undo_holds(s,-1)){ s->histGroup++;   /* Sessions > Clear: audio AND every loop setting, one undo group */
        for(int ci=0;ci<NUM_VOICES;ci++){ Voice *v=&s->voice[ci]; undo_audio_set(s,v); voice_clear(v); voice_defaults(v); }}return;}
    if(strcmp(key,"rndSel")==0){ if(atof(val)>0.5){ int ci=s->selTrack-1; if(ci>=0&&ci<NUM_VOICES){ s->histGroup++; undo_settings(s,&s->voice[ci]); voice_randomize(&s->voice[ci],1.0); } } return; }   /* Dynamic > Rnd Pad */
    if(strcmp(key,"rndAll")==0){ if(atof(val)>0.5){ s->histGroup++; for(int ci=0;ci<NUM_VOICES;ci++){ undo_settings(s,&s->voice[ci]); voice_randomize(&s->voice[ci],1.0); } } return; }   /* Dynamic > Rnd All */
    if(strcmp(key,"resetAll")==0){ if(atof(val)>0.5){ s->histGroup++; for(int ci=0;ci<NUM_VOICES;ci++) loop_reset(s,&s->voice[ci]); } return; }   /* Sessions > Reset All: settings of all 16, recordings untouched, one undo group */
    if(strcmp(key,"resetSel")==0){float t=(float)atof(val);if(t>0.5f){int ci=s->selTrack-1;   /* Sessions > Reset: every SETTING back to factory; the audio and the transport stay */
        if(ci>=0&&ci<NUM_VOICES){ s->histGroup++; loop_reset(s,&s->voice[ci]); }}return;}
    int selIdx=s->selTrack-1;if(selIdx<0||selIdx>=NUM_VOICES)return;Voice *v=&s->voice[selIdx];
    SETVFR("v_start",loopStart,0.0,1.0) SETVFR("v_end",loopEnd,0.0,1.0)
    if(strcmp(key,"v_reverse")==0){int idx=match_enum(val,reverse_opts,2);if(idx>=0)v->reverse=(float)idx;else v->reverse=lb_clampf((float)atof(val),0.0f,1.0f);return;}
    SETVFR("v_sat",saturation,0.0,1.0) SETVFR("v_wowflut",wowFlutter,0.0,1.0)
    SETVFR("v_sendA",send,0.0,1.0) SETVFR("v_sendB",sendB,0.0,1.0)
    SETVFR("v_scatter",scatter,0.0,1.0) SETVFR("v_glitch",glitch,0.0,1.0) SETVFR("v_tilt",tiltEQ,-1.0,1.0)
    SETVFR("v_eqBass",eqBass,-1.0,1.0) SETVFR("v_eqPresFrq",eqPresFreq,0.0,1.0)
    SETVFR("v_eqPresAmt",eqPresAmt,-1.0,1.0) SETVFR("v_eqTreble",eqTreble,-1.0,1.0)
    SETVFR("v_pitch",pitch,-2.0,2.0) SETVFR("v_filter",filter,0.0,1.0)
    SETVFR("v_pan",pan,-1.0,1.0) SETVFR("v_volume",volume,0.0,1.0) SETVFR("v_decay",decay,0.0,1.0)
    SETVFR("v_hvol2",hVol[1],0.0,1.0) SETVFR("v_hvol3",hVol[2],0.0,1.0) SETVFR("v_hvol4",hVol[3],0.0,1.0)
    SETVFR("v_hpan2",hPan[1],-1.0,1.0) SETVFR("v_hpan3",hPan[2],-1.0,1.0) SETVFR("v_hpan4",hPan[3],-1.0,1.0)
    SETVFR("v_atk",ampAtk,0.0,1.0) SETVFR("v_rel",ampRel,0.0,1.0) SETVFR("v_wear",wear,0.0,1.0)
    if(strncmp(key,"v_ph",4)==0&&key[4]>='1'&&key[4]<='4'){
        int hi=key[4]-'1'; const char *sub=key+5;
        if(strcmp(sub,"mode")==0){
            static const char *mo[]={"Off","Fwd","Bwd","Ping","Jump"};
            int m=match_enum(val,mo,5); if(m<0)m=(int)lb_clampf((float)atof(val),0.0f,4.0f);
            int was=v->ph[hi].mode; v->ph[hi].mode=m;
            if(m>0&&was==0){   /* turning a head on always restarts it at the loop start */
                int es=(int)(v->loopStart*(float)v->loopLen); if(es<0)es=0;
                v->ph[hi].phase=(double)es; v->ph[hi].dir=1;
                if(hi==0){ v->playPhase=(double)es; v->scatXfade=0; } }
            return; }
        if(strcmp(sub,"spd")==0){ v->ph[hi].spd=lb_clampf((float)atof(val),0.0f,1.0f); return; }
        return; }
    if(strcmp(key,"v_djReso")==0){v->djReso=lb_clampf((float)atof(val),0.0f,1.0f);dj_filter_update(v);return;}
    SETVFR("v_comp",comp,0.0,1.0) SETVFR("v_clock",clock,-2.0,2.0)
    /* State restore: indexed voice params v0.pitch=0.0 ... v15.volume=0.8 */
    if(key[0]=='v'&&key[1]>='0'&&key[1]<='9'){
        int vi=-1;const char *sub=NULL;
        if(key[2]=='.'){vi=key[1]-'0';sub=key+3;}
        else if(key[2]>='0'&&key[2]<='9'&&key[3]=='.'){vi=(key[1]-'0')*10+(key[2]-'0');sub=key+4;}
        if(vi>=0&&vi<NUM_VOICES&&sub){Voice *vr=&s->voice[vi];float fv=(float)atof(val);
            if(strcmp(sub,"srt")==0)vr->loopStart=lb_clampf(fv,0,1);
            else if(strcmp(sub,"end")==0)vr->loopEnd=lb_clampf(fv,0,1);
            else if(strcmp(sub,"rev")==0)vr->reverse=lb_clampf(fv,0,1);
            else if(strcmp(sub,"sat")==0)vr->saturation=lb_clampf(fv,0,1);
            else if(strcmp(sub,"wf")==0)vr->wowFlutter=lb_clampf(fv,0,1);
            else if(strcmp(sub,"snd")==0)vr->send=lb_clampf(fv,0,1);
            else if(strcmp(sub,"sdB")==0)vr->sendB=lb_clampf(fv,0,1);
            else if(strcmp(sub,"sct")==0)vr->scatter=lb_clampf(fv,0,1);
            else if(strcmp(sub,"gli")==0)vr->glitch=lb_clampf(fv,0,1);
            else if(strcmp(sub,"tlt")==0)vr->tiltEQ=lb_clampf(fv,-1,1);
            else if(strcmp(sub,"eB")==0)vr->eqBass=lb_clampf(fv,-1,1);
            else if(strcmp(sub,"ePF")==0)vr->eqPresFreq=lb_clampf(fv,0,1);
            else if(strcmp(sub,"ePA")==0)vr->eqPresAmt=lb_clampf(fv,-1,1);
            else if(strcmp(sub,"eT")==0)vr->eqTreble=lb_clampf(fv,-1,1);
            else if(strcmp(sub,"pit")==0)vr->pitch=lb_clampf(fv,-2,2);
            else if(strcmp(sub,"fil")==0){vr->filter=lb_clampf(fv,0,1);dj_filter_update(vr);}
            else if(strcmp(sub,"pan")==0)vr->pan=lb_clampf(fv,-1,1);
            else if(strcmp(sub,"vol")==0)vr->volume=lb_clampf(fv,0,1);
            else if(strcmp(sub,"dec")==0)vr->decay=lb_clampf(fv,0,1);
            else if(strcmp(sub,"rso")==0){vr->djReso=lb_clampf(fv,0,1);dj_filter_update(vr);}
            else if(strcmp(sub,"atk")==0)vr->ampAtk=lb_clampf(fv,0,1);
            else if(strcmp(sub,"wr")==0)vr->wear=lb_clampf(fv,0,1);
            else if(strcmp(sub,"bpm")==0)vr->recBpm=(fv>20.0f&&fv<400.0f)?(double)fv:0.0;
            else if(strcmp(sub,"rel")==0)vr->ampRel=lb_clampf(fv,0,1);
            else if(strcmp(sub,"cmp")==0)vr->comp=lb_clampf(fv,0,1);
            else if(strcmp(sub,"pit2")==0)vr->clock=lb_clampf(fv,-2,2);   /* old "clk" (a rate) is ignored: not the same parameter any more */
            else if(strcmp(sub,"ph")==0){ int m[4]; float sp[4];
                if(sscanf(val,"%d,%f,%d,%f,%d,%f,%d,%f",&m[0],&sp[0],&m[1],&sp[1],&m[2],&sp[2],&m[3],&sp[3])==8)
                    for(int k=0;k<4;k++){ vr->ph[k].mode=(m[k]<0||m[k]>4)?0:m[k];
                        vr->ph[k].spd=lb_clampf(sp[k],0,1); vr->ph[k].env=(vr->ph[k].mode>0)?1.0:0.0; } }
            else if(strcmp(sub,"hvp")==0){ float hv[3],hp[3];
                if(sscanf(val,"%f,%f,%f,%f,%f,%f",&hv[0],&hp[0],&hv[1],&hp[1],&hv[2],&hp[2])==6)
                    for(int k=0;k<3;k++){ vr->hVol[k+1]=lb_clampf(hv[k],0,1); vr->hPan[k+1]=lb_clampf(hp[k],-1,1); } }
            studer_eq_update(vr);tilt_eq_update(vr);}return;}
}

#define GETP(k,f) if(strcmp(key,k)==0)return snprintf(buf,buf_len,"%.4f",(double)s->f);
#define GETVP(k,f) if(strcmp(key,k)==0)return snprintf(buf,buf_len,"%.4f",(double)v->f);
/* Start / End read back at sample-level precision: the knob reloads from here, and 4 decimals would
 * snap a fine trim back by up to 4.5 ms on a 45 s loop. */
#define GETVP7(k,f) if(strcmp(key,k)==0)return snprintf(buf,buf_len,"%.7f",(double)v->f);
#define GETE(k,f,opts,cnt) do{if(strcmp(key,k)==0){int _i=(int)roundf(s->f);if(_i<0)_i=0;if(_i>=(cnt))_i=(cnt)-1;return snprintf(buf,buf_len,"%s",(opts)[_i]);}}while(0)

/* ui_hierarchy JSON - MUST be returned from get_param for sound generators */
static const char *UI_HIERARCHY_JSON =
    "{\"modes\":null,\"levels\":{"
    "\"root\":{\"name\":\"Loopex\","
    "\"knobs\":[\"v_pitch\",\"v_filter\",\"v_pan\",\"v_volume\",\"v_start\",\"v_end\",\"v_reverse\",\"v_sendA\"],"
    "\"params\":[{\"level\":\"LOOP\",\"label\":\"Loop\"},{\"level\":\"INPUT\",\"label\":\"Input\"},{\"level\":\"FX\",\"label\":\"Global FX\"},{\"level\":\"MASTER\",\"label\":\"Master\"}]},"
    "\"LOOP\":{\"label\":\"Loop\","
    "\"knobs\":[\"v_pitch\",\"v_filter\",\"v_pan\",\"v_volume\",\"v_start\",\"v_end\",\"v_reverse\",\"v_sendA\"],"
    "\"params\":[\"v_pitch\",\"v_filter\",\"v_pan\",\"v_volume\",\"v_start\",\"v_end\",\"v_reverse\",\"v_sendA\","
    "\"v_clock\",\"v_djReso\",\"v_sat\",\"v_comp\",\"v_wowflut\",\"v_scatter\",\"v_glitch\",\"v_sendB\","
    "\"v_eqBass\",\"v_eqPresFrq\",\"v_eqPresAmt\",\"v_eqTreble\",\"v_tilt\",\"v_atk\",\"v_rel\",\"v_wear\"]},"
    "\"INPUT\":{\"label\":\"Input\","
    "\"knobs\":[\"inputMonitor\",\"preamp\",\"inputGain\",\"tapeDrive\",\"tapeWow\",\"tapeFlut\",\"tapeNoise\",\"tapeGen\"],"
    "\"params\":[\"inputMonitor\",\"preamp\",\"inputGain\",\"tapeDrive\",\"tapeWow\",\"tapeFlut\",\"tapeNoise\",\"tapeGen\","
    "\"tapeLoCut\",\"tapeHF\",\"inLowFreq\",\"inLow\",\"inMid\",\"inMidFreq\",\"inHigh\",\"inHighFreq\"]},"
    "\"DYNAMIC\":{\"label\":\"Dynamic\","
    "\"knobs\":[\"dynMode\",\"dynSense\",\"dynSize\",\"dynSpread\",\"dynError\",\"dynSustain\"],"
    "\"params\":[\"dynMode\",\"dynSense\",\"dynSize\",\"dynSpread\",\"dynError\",\"dynSustain\"]},"
    "\"FX\":{\"label\":\"Global FX\","
    "\"knobs\":[\"sendAType\",\"sendAM1\",\"sendAM2\",\"sendADrift\",\"sendBType\",\"sendBM1\",\"sendBM2\",\"sendBDrift\"],"
    "\"params\":[\"sendAType\",\"sendAM1\",\"sendAM2\",\"sendADrift\",\"sendBType\",\"sendBM1\",\"sendBM2\",\"sendBDrift\","
    "\"stMix\",\"stStep\",\"stOdds\",\"stSize\",\"stReach\",\"stKind\",\"dropAmt\"]},"
    "\"MASTER\":{\"label\":\"Master\","
    "\"knobs\":[\"masterVol\",\"rootNote\",\"overdubMode\",\"masterLoCut\",\"masterHiCut\",\"globalSat\",\"midiIn\",\"armThresh\"],"
    "\"params\":[\"masterVol\",\"rootNote\",\"overdubMode\",\"masterLoCut\",\"masterHiCut\",\"globalSat\",\"midiIn\",\"armThresh\","
    "\"masterComp\",\"stability\",\"globalWowFlut\"]}"
    "}}";

/* chain_params JSON */
static const char *CHAIN_PARAMS_JSON =
    "[{\"key\":\"globalSat\",\"name\":\"Sat\",\"type\":\"float\",\"min\":0,\"max\":2,\"step\":0.01},"
    "{\"key\":\"masterComp\",\"name\":\"Comp\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"masterLoCut\",\"name\":\"LoCut\",\"type\":\"int\",\"min\":20,\"max\":1000,\"step\":1},"
    "{\"key\":\"masterHiCut\",\"name\":\"HiCut\",\"type\":\"int\",\"min\":1000,\"max\":20000,\"step\":200},"
    "{\"key\":\"stability\",\"name\":\"Stabil\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"globalWowFlut\",\"name\":\"W/Flut\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"inputMonitor\",\"name\":\"InMon\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"masterVol\",\"name\":\"Out\",\"type\":\"float\",\"min\":0,\"max\":1.5,\"step\":0.01},"
    "{\"key\":\"sendAType\",\"name\":\"A Fx\",\"type\":\"enum\",\"options\":[\"Off\",\"Filter\",\"Squash\",\"Swell\",\"Sweeten\",\"Drive\",\"Fuzz\",\"Fold\",\"Howl\",\"Tremolo\",\"Vibrato\",\"Doubler\",\"Phaser\",\"Pitch\",\"Shift\",\"Ring\",\"Cassette\",\"Interference\",\"Broken\",\"Cascade\",\"Reels\",\"Reverse\",\"Collage\",\"Space\",\"Bloom\",\"Halo\",\"Plate\",\"Quartz\",\"Prism\",\"Veil\"]},"
    "{\"key\":\"sendAM1\",\"name\":\"A Amt\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"sendAM2\",\"name\":\"A Mac\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"sendADrift\",\"name\":\"A Drf\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"sendBType\",\"name\":\"B Fx\",\"type\":\"enum\",\"options\":[\"Off\",\"Filter\",\"Squash\",\"Swell\",\"Sweeten\",\"Drive\",\"Fuzz\",\"Fold\",\"Howl\",\"Tremolo\",\"Vibrato\",\"Doubler\",\"Phaser\",\"Pitch\",\"Shift\",\"Ring\",\"Cassette\",\"Interference\",\"Broken\",\"Cascade\",\"Reels\",\"Reverse\",\"Collage\",\"Space\",\"Bloom\",\"Halo\",\"Plate\",\"Quartz\",\"Prism\",\"Veil\"]},"
    "{\"key\":\"sendBM1\",\"name\":\"B Amt\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"sendBM2\",\"name\":\"B Mac\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"sendBDrift\",\"name\":\"B Drf\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"preamp\",\"name\":\"Preamp\",\"type\":\"enum\",\"options\":[\"Tapeless\",\"Clean\",\"Cass1\",\"Cass2\",\"VHS1\",\"VHS2\",\"Reel15\",\"Reel7\",\"Reel3\",\"4trk\",\"Porta\",\"Dub\",\"Warp\"]},"
    "{\"key\":\"tapeNoise\",\"name\":\"Noise\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"tapeDrive\",\"name\":\"TpDrv\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"tapeHF\",\"name\":\"TpHF\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"tapeLoCut\",\"name\":\"TpLoC\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"tapeWow\",\"name\":\"TpWow\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"tapeFlut\",\"name\":\"TpFlt\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"tapeGen\",\"name\":\"TpGen\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"inLowFreq\",\"name\":\"LowF\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"dynMode\",\"name\":\"Dyn\",\"type\":\"enum\",\"options\":[\"Off\",\"Level\",\"Onset\",\"Phrase\",\"Pitch\",\"Novelty\",\"Clock\"]},"
    "{\"key\":\"dynSense\",\"name\":\"Sense\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"dynSize\",\"name\":\"Size\",\"type\":\"enum\",\"options\":[\"1/16\",\"1/8\",\"1/4\",\"1/2\",\"1 bar\",\"2 bars\",\"4 bars\",\"8 bars\",\"Free\"]},"
    "{\"key\":\"dynSpread\",\"name\":\"Spread\",\"type\":\"int\",\"min\":1,\"max\":16,\"step\":1},"
    "{\"key\":\"dynError\",\"name\":\"Error\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"dynSustain\",\"name\":\"Sustain\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"overdubMode\",\"name\":\"OdMode\",\"type\":\"enum\",\"options\":[\"Replace\",\"Multiply\",\"Disint\"]},"
    "{\"key\":\"inputGain\",\"name\":\"InGain\",\"type\":\"float\",\"min\":0,\"max\":2,\"step\":0.01},"
    "{\"key\":\"clearSel\",\"name\":\"ClrSel\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"clearAll\",\"name\":\"ClrAll\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"selTrack\",\"name\":\"Track\",\"type\":\"int\",\"min\":1,\"max\":16,\"step\":1},"
    "{\"key\":\"v_start\",\"name\":\"Start\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_end\",\"name\":\"End\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_reverse\",\"name\":\"Rev\",\"type\":\"enum\",\"options\":[\"Normal\",\"Reverse\"]},"
    "{\"key\":\"v_sat\",\"name\":\"Sat\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_wowflut\",\"name\":\"W/Flut\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_send\",\"name\":\"Send\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_glitch\",\"name\":\"Seed\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_tilt\",\"name\":\"Tilt\",\"type\":\"float\",\"min\":-1,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_eqBass\",\"name\":\"Bass\",\"type\":\"float\",\"min\":-1,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_eqPresFrq\",\"name\":\"MidF\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_eqPresAmt\",\"name\":\"MidG\",\"type\":\"float\",\"min\":-1,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_eqTreble\",\"name\":\"Treble\",\"type\":\"float\",\"min\":-1,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_pitch\",\"name\":\"Speed\",\"type\":\"float\",\"min\":-2,\"max\":2,\"step\":0.01},"
    "{\"key\":\"v_filter\",\"name\":\"Filter\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_pan\",\"name\":\"Pan\",\"type\":\"float\",\"min\":-1,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_volume\",\"name\":\"Vol\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_decay\",\"name\":\"Decay\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_djReso\",\"name\":\"Reso\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_atk\",\"name\":\"Atk\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_rel\",\"name\":\"Rel\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_wear\",\"name\":\"Wear\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_comp\",\"name\":\"Comp\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
    "{\"key\":\"v_clock\",\"name\":\"Pitch\",\"type\":\"float\",\"min\":-2,\"max\":2,\"step\":0.01}]";

#define APP(...) do{ if(p<buf_len){ int _n=snprintf(buf+p,(size_t)(buf_len-p),__VA_ARGS__); if(_n>0)p+=_n; if(p>buf_len)p=buf_len; } }while(0)
static int get_param(void *inst, const char *key, char *buf, int buf_len) {
    loopex_t *s=(loopex_t*)inst;if(!key)return -1;
    if(strncmp(key,"pfxq",4)==0){ int i=atoi(key+4); if(i<0||i>=NUM_PUNCH)return -1;
        return snprintf(buf,buf_len,"%.4f,%.4f,%.4f,%.4f",(double)s->punchParams[i][0],(double)s->punchParams[i][1],(double)s->punchParams[i][2],(double)s->punchParams[i][3]); }
    if(strncmp(key,"pflq",4)==0){ int i=atoi(key+4); if(i<0||i>=NUM_PUNCH)return -1;
        return snprintf(buf,buf_len,"%.4f,%.4f,%.4f,%.4f",(double)s->punchLfo[i][0],(double)s->punchLfo[i][1],(double)s->punchLfo[i][2],(double)s->punchLfo[i][3]); }

    /* Overtake: Manager discovery + UI feedback */
    if(strcmp(key,"module_id")==0)return snprintf(buf,buf_len,"loopex");
    if(strcmp(key,"cpu")==0){   /* "avg/peak"; reading it RESETS the peak so each poll is a fresh window */
        double pk=s->cpuPeak; s->cpuPeak=0.0;
        return snprintf(buf,buf_len,"%.0f/%.0f",s->cpuPct,pk); }
    if(strcmp(key,"sessStatus")==0){ static const char *st[]={"","Saving..","Loading..","OK","Empty"};
        int i=atomic_load(&s->sio.status); if(i<0||i>4)i=0; return snprintf(buf,buf_len,"%s",st[i]); }
    if(strcmp(key,"sessSlot")==0)return snprintf(buf,buf_len,"%d",atomic_load(&s->sio.slot));
    if(strcmp(key,"sessName")==0){ int n=atomic_load(&s->sio.slot); if(n<1||n>NUM_SLOTS)n=1; return snprintf(buf,buf_len,"%s",s->sio.names[n]); }
    if(strcmp(key,"sessNames")==0){ int p=0; for(int n=1;n<=NUM_SLOTS&&p<buf_len-2;n++) APP("%s%s",s->sio.names[n],(n<NUM_SLOTS)?";":""); return p; }
    if(strcmp(key,"wave")==0){   /* 128 columns x (max,lo): computed on the WORKER, see wave_compute */
        int si=s->selTrack-1; if(si<0||si>=NUM_VOICES)return -1; Voice *v=&s->voice[si];
        if(v->loopLen<=0||buf_len<258){ buf[0]=0; return 0; }   /* empty slot: an empty string, so the UI clears */
        atomic_store(&s->waveReq,si+1);                          /* ask for a fresh one (coalesces: latest wins) */
        int r=atomic_load(&s->waveRdy);
        if(r<0||s->waveOutTrack[r]!=si)return -1;                /* nothing for THIS loop yet: UI keeps its (cleared) state */
        memcpy(buf,s->waveOut[r],257); return 256; }
    if(strcmp(key,"webRev")==0) return snprintf(buf,buf_len,"%d",s->webRev);   /* ui.js: the page changed a knob, re-read them */
    if(strcmp(key,"rui_poll")==0) return snprintf(buf,buf_len,"1:0:0:%d",(int)(s->bpm+0.5));   /* Remote UI tool feed: a constant rev, so the manager reads
                                                                     * "state" once per subscribe instead of every tick (Loopex Live has its own feed) */
    if(strcmp(key,"heads")==0){   /* "m,pos" x4 — pos 0..999 across the loop */
        int si=s->selTrack-1; if(si<0||si>=NUM_VOICES)return -1; Voice *v=&s->voice[si];
        int p=0; double L=(v->loopLen>0)?(double)v->loopLen:1.0;
        for(int k=0;k<4;k++){ double ph=(k==0)?v->playPhase:v->ph[k].phase;
            while(ph<0)ph+=L; while(ph>=L)ph-=L;
            int pos=(int)(ph/L*999.0); if(pos<0)pos=0; if(pos>999)pos=999;
            APP("%d,%d%s",v->ph[k].mode,pos,(k<3)?";":""); }
        return p; }
    if(strcmp(key,"fxseqRun")==0)return snprintf(buf,buf_len,"%s",s->fx.run?"On":"Off");
    if(strcmp(key,"fxseqSpeed")==0)return snprintf(buf,buf_len,"%s",fxspeed_opts[s->fx.speed]);
    if(strcmp(key,"fxseqLen")==0)return snprintf(buf,buf_len,"%d",s->fx.len);
    if(strcmp(key,"fxseqGate")==0)return snprintf(buf,buf_len,"%.4f",(double)s->fx.gate);
    if(strcmp(key,"fxseqSwing")==0)return snprintf(buf,buf_len,"%.4f",(double)s->fx.swing);
    if(strcmp(key,"fxseqDir")==0)return snprintf(buf,buf_len,"%s",fxdir_opts[s->fx.dir]);
    if(strcmp(key,"fxseqClear")==0)return snprintf(buf,buf_len,"0");
    if(strcmp(key,"fxpat")==0){   /* "pos;................" . empty  o pads  - extension */
        int p=snprintf(buf,buf_len,"%d;",s->fx.run?s->fx.pos:-1);
        for(int i=0;i<FXSEQ_STEPS&&p<buf_len-1;i++) buf[p++]=s->fx.st[i].ext?'-':(s->fx.st[i].n?'o':'.');
        buf[p]=0; return p; }
    if(strncmp(key,"fxstep",6)==0&&key[6]>='0'&&key[6]<='9'){ int i=atoi(key+6); if(i<0||i>=FXSEQ_STEPS)return -1; const FxStep *st=&s->fx.st[i];
        int p=snprintf(buf,buf_len,"%d,%d,%d",st->n,st->ext,st->chance);
        for(int k=0;k<st->n&&k<FXSEQ_MAXPADS;k++) APP(";%d:%.4f,%.4f,%.4f,%.4f,%.4f",st->pad[k],(double)st->lock[k][0],(double)st->lock[k][1],(double)st->lock[k][2],(double)st->lock[k][3],(double)st->press[k]);
        return p; }
    GETP("mfCut",mfCut) GETP("mfReso",mfReso)
    if(strcmp(key,"mfMode")==0)return snprintf(buf,buf_len,"%s",mfmode_opts[s->mfMode]);
    GETP("mClock",mClock)
    if(strcmp(key,"mClockMode")==0)return snprintf(buf,buf_len,"%s",s->mClockMode?"Free":"Music");
    if(strcmp(key,"mClockSpot")==0)return snprintf(buf,buf_len,"%s",s->mClockSpot?"Post":"Pre");
    GETP("perfTrem",perfTrem) GETP("perfTremRate",perfTremRate) GETP("punchWidth",punchWidth)
    if(strcmp(key,"masterEQ")==0)return snprintf(buf,buf_len,"%s",meq_opts[s->masterEQ]);
    GETP("masterGlue",masterGlue) GETP("tapeLimit",tapeLimit)
    GETP("driftAmt",driftAmt) GETP("driftRate",driftRate) GETP("driftSize",driftSize) GETP("driftFb",driftFb)
    GETP("driftSupr",driftSupr) GETP("driftBlur",driftBlur) GETP("driftDamp",driftDamp) GETP("driftMix",driftMix)
    if(strcmp(key,"undoAvail")==0){ if(s->histN<=0) return snprintf(buf,buf_len,"0");
        const UndoRec *r=&s->hist[(s->histTop-1+UNDO_N)%UNDO_N]; static const char *nm[]={"?","overdub","audio","settings","overdub"};
        return snprintf(buf,buf_len,"%d:T%d %s",s->histN,r->track+1,nm[r->type<5?r->type:0]); }
    if(strcmp(key,"undoMsg")==0) return snprintf(buf,buf_len,"%s",s->undoMsg);
    if(strcmp(key,"armed")==0){ int p=0;
        for(int i=0;i<NUM_VOICES&&p<buf_len-1;i++) buf[p++]=(char)('0'+(s->voice[i].armed?1:0));
        buf[p]='\0'; return p; }
    if(strcmp(key,"states")==0){ int p=0;
        for(int i=0;i<NUM_VOICES&&p<buf_len-1;i++) buf[p++]=(char)('0'+(int)s->voice[i].state);
        buf[p]='\0'; return p; }
    if(strcmp(key,"speeds")==0){   /* per loop: 0 = 0.5x, 1 = 2x, 2 = 1x, 3 = anything else - the UI tints the pad from this */
        if(buf_len<NUM_VOICES+1)return -1;
        for(int i=0;i<NUM_VOICES;i++){ float p=s->voice[i].pitch; buf[i]=(fabsf(p+1.0f)<0.01f)?'0':(fabsf(p-1.0f)<0.01f)?'1':(fabsf(p)<0.01f)?'2':'3'; }
        buf[NUM_VOICES]=0; return NUM_VOICES; }
    if(strcmp(key,"mutes")==0){ int p=0;
        for(int i=0;i<NUM_VOICES&&p<buf_len-1;i++) buf[p++]=(char)('0'+(s->voice[i].muted?1:0));
        buf[p]='\0'; return p; }

    /* Sound generators MUST return ui_hierarchy from get_param */
    if(strcmp(key,"ui_hierarchy")==0){int len=(int)strlen(UI_HIERARCHY_JSON);if(len>=buf_len)return -1;
        memcpy(buf,UI_HIERARCHY_JSON,len+1);return len;}
    if(strcmp(key,"chain_params")==0){int len=(int)strlen(CHAIN_PARAMS_JSON);if(len>=buf_len)return -1;
        memcpy(buf,CHAIN_PARAMS_JSON,len+1);return len;}
    if(strcmp(key,"name")==0)return snprintf(buf,buf_len,"Loopex");

    GETP("globalSat",globalSat) GETP("masterComp",masterComp)
    if(strcmp(key,"masterLoCut")==0)return snprintf(buf,buf_len,"%d",(int)s->masterLoCut);
    if(strcmp(key,"masterHiCut")==0)return snprintf(buf,buf_len,"%d",(int)s->masterHiCut);
    GETP("masterVol",masterVol)
    GETE("preamp",preamp,preamp_opts,NUM_PREAMP); GETE("overdubMode",overdubMode,odmode_opts,3); GETE("inSource",inSource,insrc_opts,11); GETE("inChan",inChan,inchan_opts,4);
    if(strcmp(key,"inSrcLive")==0) return snprintf(buf,buf_len,"%d",s->inSrcLive); GETE("loopFiltMode",loopFilterMode,mfmode_opts,MF_NVOICE);
    GETP("stability",stability) GETP("globalWowFlut",globalWowFlut) GETP("inputMonitor",inputMonitor) GETP("inputGain",inputGain)
    GETP("inLow",inLow) GETP("inMid",inMid) GETP("inMidFreq",inMidFreq) GETP("inHigh",inHigh) GETP("inHighFreq",inHighFreq) GETP("inLowFreq",inLowFreq)
    GETP("dynSense",dynSense) GETP("dynError",dynError) GETP("dynSustain",dynSustain)
    GETE("dynMode",dynMode,dynmode_opts,7);
    if(strcmp(key,"dynSize")==0){ int i=dyn_size_raw(s); if(i<0)i=0; if(i>8)i=8; return snprintf(buf,buf_len,"%s",dynsize_opts[i]); }
    if(strcmp(key,"syncMode")==0) return snprintf(buf,buf_len,"%s",sync_opts[s->sync?1:0]);
    if(strcmp(key,"syncPend")==0){ if(buf_len<NUM_VOICES+1)return -1; for(int i=0;i<NUM_VOICES;i++) buf[i]=(char)('0'+s->voice[i].syncPend); buf[NUM_VOICES]=0; return NUM_VOICES; }
    if(strcmp(key,"dynSpread")==0) return snprintf(buf,buf_len,"%d",s->dynSpread);
    if(strcmp(key,"dynCount")==0) return snprintf(buf,buf_len,"%ld,%d",s->dynCount,s->dynLastPad+1);   /* captures so far, last pad */
    if(strcmp(key,"dynFull")==0) return snprintf(buf,buf_len,"%d",s->dynFull);
    if(strcmp(key,"clkInfo")==0) return snprintf(buf,buf_len,"%s tick=%ld start=%d",(s->clkAge<(int)(SR*0.5))?"live":"none",s->clkTick,s->clkSeenStart);
    if(strcmp(key,"dynOverwrite")==0||strcmp(key,"dynResume")==0) return snprintf(buf,buf_len,"%d",s->dynOverwrite);
    GETP("tapeNoise",tapeNoise) GETP("tapeDrive",tapeDrive) GETP("tapeHF",tapeHF)
    if(strcmp(key,"midiIn")==0){ int i=s->midiIn; if(i<0||i>2)i=0; return snprintf(buf,buf_len,"%s",midiin_opts[i]); }
    if(strcmp(key,"midiOut")==0)return snprintf(buf,buf_len,"%s",s->midiOut?"On":"Off");
    GETP("armThresh",armThresh)
    GETP("tapeLoCut",tapeLoCut) GETP("tapeWow",tapeWow) GETP("tapeFlut",tapeFlut) GETP("tapeGen",tapeGen)
    if(strcmp(key,"rootNote")==0)return snprintf(buf,buf_len,"%d",s->rootNote);
    if(strcmp(key,"sendAType")==0)return snprintf(buf,buf_len,"%s",pfx_name(s->sendAType));
    if(strcmp(key,"sendBType")==0)return snprintf(buf,buf_len,"%s",pfx_name(s->sendBType));
    GETP("sendAM1",sendAM1) GETP("sendAM2",sendAM2) GETP("sendADrift",sendADrift)
    GETP("sendBM1",sendBM1) GETP("sendBM2",sendBM2) GETP("sendBDrift",sendBDrift)
    GETP("stMix",stMix) GETP("stStep",stStep) GETP("stOdds",stOdds) GETP("stSize",stSize) GETP("stReach",stReach) GETP("dropAmt",dropAmt)
    if(strcmp(key,"stKind")==0)return snprintf(buf,buf_len,"%s",stkind_opts[s->stKind]);
    if(strcmp(key,"jump")==0||strcmp(key,"scan")==0)return snprintf(buf,buf_len,"0");
    if(strcmp(key,"inputPeak")==0)return snprintf(buf,buf_len,"%.3f",fmax(s->inputPeakL,s->inputPeakR));
    if(strcmp(key,"selTrack")==0)return snprintf(buf,buf_len,"%d",s->selTrack);
    if(strcmp(key,"clearSel")==0||strcmp(key,"clearAll")==0||strcmp(key,"resetSel")==0||strcmp(key,"resetAll")==0||strcmp(key,"rndSel")==0||strcmp(key,"rndAll")==0)return snprintf(buf,buf_len,"0");

    int selIdx=s->selTrack-1;if(selIdx<0||selIdx>=NUM_VOICES)return -1;Voice *v=&s->voice[selIdx];
    GETVP7("v_start",loopStart) GETVP7("v_end",loopEnd)
    if(strcmp(key,"v_grid")==0){ if(!s->sync||v->loopLen<=0) return snprintf(buf,buf_len,"0");
        double bs=loop_beatS(s,v); return snprintf(buf,buf_len,"%.7f,%.7f",bs*0.25/(double)v->loopLen,bs*4.0/(double)v->loopLen); }
    if(strcmp(key,"v_bars")==0){   /* length (or the running take) as bars.beats, for the SYNC header */
        int L=(v->state==VS_RECORDING)?v->recHead:v->loopLen; double bs=(v->state==VS_RECORDING)?sync_beatS(s):loop_beatS(s,v);
        int beats=(int)floor((double)L/bs+1e-6); return snprintf(buf,buf_len,"%d.%d",beats/4,beats%4); }
    if(strcmp(key,"v_reverse")==0){int _i=(int)roundf(v->reverse);if(_i<0)_i=0;if(_i>1)_i=1;return snprintf(buf,buf_len,"%s",reverse_opts[_i]);}
    GETVP("v_sat",saturation) GETVP("v_wowflut",wowFlutter)
    GETVP("v_sendA",send) GETVP("v_sendB",sendB) GETVP("v_scatter",scatter)
    GETVP("v_glitch",glitch) GETVP("v_tilt",tiltEQ)
    GETVP("v_eqBass",eqBass) GETVP("v_eqPresFrq",eqPresFreq) GETVP("v_eqPresAmt",eqPresAmt)
    GETVP("v_eqTreble",eqTreble) GETVP("v_pitch",pitch) GETVP("v_filter",filter)
    GETVP("v_pan",pan) GETVP("v_volume",volume) GETVP("v_decay",decay)
    GETVP("v_hvol2",hVol[1]) GETVP("v_hvol3",hVol[2]) GETVP("v_hvol4",hVol[3])
    GETVP("v_hpan2",hPan[1]) GETVP("v_hpan3",hPan[2]) GETVP("v_hpan4",hPan[3])
    GETVP("v_djReso",djReso) GETVP("v_atk",ampAtk) GETVP("v_rel",ampRel) GETVP("v_wear",wear) GETVP("v_comp",comp) GETVP("v_clock",clock)
    if(strncmp(key,"v_ph",4)==0&&key[4]>='1'&&key[4]<='4'){
        int hi=key[4]-'1'; const char *sub=key+5;
        static const char *mo[]={"Off","Fwd","Bwd","Ping","Jump"};
        if(strcmp(sub,"mode")==0){ int m=v->ph[hi].mode; if(m<0||m>4)m=0; return snprintf(buf,buf_len,"%s",mo[m]); }
        if(strcmp(sub,"spd")==0) return snprintf(buf,buf_len,"%.4f",(double)v->ph[hi].spd); }

    if(strcmp(key,"v_state")==0){static const char *sts[]={"Empty","Rec","Play","Pause","Odub"};
        int st=(int)v->state;if(st<0||st>4)st=0;return snprintf(buf,buf_len,"%s",sts[st]);}
    if(strcmp(key,"v_loopLen")==0)      /* committed loop length (0 until the take is stopped) */
        return snprintf(buf,buf_len,"%.2f",(double)v->loopLen/SR);
    if(strcmp(key,"v_takeTime")==0){    /* live counter behind the REC / DUB readout */
        double sec;
        if(v->state==VS_RECORDING)        sec=(double)v->recHead/SR;    /* take length so far */
        else if(v->state==VS_OVERDUBBING) sec=(double)v->dubSamples/SR; /* cumulative dub time, across laps */
        else                              sec=0.0;
        return snprintf(buf,buf_len,"%.2f",sec); }

    /* State serialization: dump all global + all 16 voices' params */
    if(strcmp(key,"state")==0){int p=0; int trunc=0;
        /* Truncation-aware APP for the state blob: a state that doesn't fit the
         * caller's buffer must fail with -1 (host stores nothing) rather than
         * hand back a truncated blob that restores half the voices. */
        #undef APP
        #define APP(...) do{ int _r=buf_len-p; if(_r>0){ int _n=snprintf(buf+p,(size_t)_r,__VA_ARGS__); if(_n<0){trunc=1;} else if(_n>=_r){p=buf_len;trunc=1;} else p+=_n; } else trunc=1; }while(0)
        #define WF(k,val) APP("%s=%.4f\n",k,(double)(val))
        #define WI(k,val) APP("%s=%d\n",k,(int)(val))
        #define WS(k,val) APP("%s=%s\n",k,(val))
        WI("pfxo",3);   /* the PalFX knob is a position in PFX_ORDER over 32 (0.9.7); pfxo=2 was over 31 (dev), 1 over 29 (0.9.6), none = an engine id */
        WF("globalSat",s->globalSat);WF("masterComp",s->masterComp);
        WI("masterLoCut",(int)s->masterLoCut);WI("masterHiCut",(int)s->masterHiCut);
        WI("preamp",(int)s->preamp);WI("overdubMode",(int)s->overdubMode);
        WF("stability",s->stability);WF("globalWowFlut",s->globalWowFlut);WF("inputMonitor",s->inputMonitor);WF("inputGain",s->inputGain);
        WI("selTrack",s->selTrack);
        /* Global FX send buses (by effect NAME so ids stay stable across versions) */
        APP("sendAType=%s\nsendBType=%s\n",pfx_name(s->sendAType),pfx_name(s->sendBType));
        WF("sendAM1",s->sendAM1);WF("sendAM2",s->sendAM2);WF("sendADrift",s->sendADrift);
        WF("sendBM1",s->sendBM1);WF("sendBM2",s->sendBM2);WF("sendBDrift",s->sendBDrift);
        /* Perform */
        WF("stMix",s->stMix);WF("stStep",s->stStep);WF("stOdds",s->stOdds);
        WF("stSize",s->stSize);WF("stReach",s->stReach);WI("stKind",s->stKind);WF("dropAmt",s->dropAmt);
        WF("mfCut",s->mfCut);WF("mfReso",s->mfReso);WI("mfMode",s->mfMode);
        WF("mClock",s->mClock);WI("mClockMode",s->mClockMode);WI("mClockSpot",s->mClockSpot);
        WF("perfTrem",s->perfTrem);WF("perfTremRate",s->perfTremRate);WF("punchWidth",s->punchWidth);
        WS("masterEQ",meq_opts[s->masterEQ]);WF("masterGlue",s->masterGlue);WF("tapeLimit",s->tapeLimit);
        for(int pi=0;pi<NUM_PUNCH;pi++) APP("pfl%d=%.4f,%.4f,%.4f,%.4f\n",pi,
            (double)s->punchLfo[pi][0],(double)s->punchLfo[pi][1],(double)s->punchLfo[pi][2],(double)s->punchLfo[pi][3]);
        /* Input / Tape chain */
        WF("inLow",s->inLow);WF("inMid",s->inMid);WF("inMidFreq",s->inMidFreq);
        WF("inHigh",s->inHigh);WF("inHighFreq",s->inHighFreq);WF("inLowFreq",s->inLowFreq);
        WI("dynSizeA",s->dynSize);WI("syncMode",s->sync);WI("dynSizeS",s->dynSizeS);WI("dynMode",s->dynMode);WF("dynSense",s->dynSense);   /* dynSizeA: the ASYNC Size by name - "dynSize" means the CURRENT mode's Size */WI("dynSpread",s->dynSpread);WF("dynError",s->dynError);WF("dynSustain",s->dynSustain);
        WF("tapeNoise",s->tapeNoise);WF("tapeDrive",s->tapeDrive);WF("tapeHF",s->tapeHF);
        WI("midiIn",s->midiIn);WI("midiOut",s->midiOut);WF("armThresh",s->armThresh);WF("tapeLoCut",s->tapeLoCut);WF("tapeWow",s->tapeWow);WF("tapeFlut",s->tapeFlut);WF("tapeGen",s->tapeGen);
        /* Master + keyboard */
        WF("masterVol",s->masterVol);WI("rootNote",s->rootNote);WI("inSource",s->inSource);WI("inChan",s->inChan);WI("loopFiltMode",s->loopFilterMode);
        WF("driftAmt",s->driftAmt);WF("driftRate",s->driftRate);WF("driftSize",s->driftSize);WF("driftFb",s->driftFb);
        WF("driftSupr",s->driftSupr);WF("driftBlur",s->driftBlur);WF("driftDamp",s->driftDamp);WF("driftMix",s->driftMix);
        /* FX sequencer */
        APP("fxseq=%d,%d,%d,%.3f,%.3f,%d\n",s->fx.run,s->fx.speed,s->fx.len,(double)s->fx.gate,(double)s->fx.swing,s->fx.dir);
        for(int i=0;i<FXSEQ_STEPS;i++){ const FxStep *st=&s->fx.st[i]; if(!st->n&&!st->ext)continue;
            APP("fxs%d=%d,%d,%d",i,st->n,st->ext,st->chance);
            for(int k=0;k<st->n&&k<FXSEQ_MAXPADS;k++) APP(";%d:%.3f,%.3f,%.3f,%.3f,%.3f",st->pad[k],(double)st->lock[k][0],(double)st->lock[k][1],(double)st->lock[k][2],(double)st->lock[k][3],(double)st->press[k]);
            APP("\n"); }
        /* Punch-in FX per-effect params */
        for(int pi=0;pi<NUM_PUNCH;pi++)
            APP("pfx%d=%.4f,%.4f,%.4f,%.4f\n",pi,
                (double)s->punchParams[pi][0],(double)s->punchParams[pi][1],
                (double)s->punchParams[pi][2],(double)s->punchParams[pi][3]);
        for(int i=0;i<NUM_VOICES;i++){Voice *vi=&s->voice[i];
            APP("v%d.srt=%.7f\nv%d.end=%.7f\nv%d.rev=%.4f\n",i,(double)vi->loopStart,i,(double)vi->loopEnd,i,(double)vi->reverse);
            APP("v%d.sat=%.4f\nv%d.wf=%.4f\nv%d.snd=%.4f\n",i,(double)vi->saturation,i,(double)vi->wowFlutter,i,(double)vi->send);
            APP("v%d.gli=%.4f\nv%d.tlt=%.4f\n",i,(double)vi->glitch,i,(double)vi->tiltEQ);
            APP("v%d.eB=%.4f\nv%d.ePF=%.4f\nv%d.ePA=%.4f\nv%d.eT=%.4f\n",i,(double)vi->eqBass,i,(double)vi->eqPresFreq,i,(double)vi->eqPresAmt,i,(double)vi->eqTreble);
            APP("v%d.pit=%.4f\nv%d.fil=%.4f\nv%d.pan=%.4f\nv%d.vol=%.4f\nv%d.dec=%.4f\n",
                i,(double)vi->pitch,i,(double)vi->filter,i,(double)vi->pan,i,(double)vi->volume,i,(double)vi->decay);
            APP("v%d.rso=%.4f\nv%d.atk=%.4f\nv%d.rel=%.4f\n",i,(double)vi->djReso,i,(double)vi->ampAtk,i,(double)vi->ampRel);
            if(vi->wear>0.0f) APP("v%d.wr=%.4f\n",i,(double)vi->wear);
            if(vi->recBpm>1.0) APP("v%d.bpm=%.3f\n",i,vi->recBpm);
            APP("v%d.cmp=%.4f\nv%d.pit2=%.4f\n",i,(double)vi->comp,i,(double)vi->clock);
            APP("v%d.sdB=%.4f\nv%d.sct=%.4f\n",i,(double)vi->sendB,i,(double)vi->scatter);
            APP("v%d.ph=%d,%.4f,%d,%.4f,%d,%.4f,%d,%.4f\n",i,vi->ph[0].mode,(double)vi->ph[0].spd,vi->ph[1].mode,(double)vi->ph[1].spd,vi->ph[2].mode,(double)vi->ph[2].spd,vi->ph[3].mode,(double)vi->ph[3].spd);
            APP("v%d.hvp=%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",i,(double)vi->hVol[1],(double)vi->hPan[1],(double)vi->hVol[2],(double)vi->hPan[2],(double)vi->hVol[3],(double)vi->hPan[3]);}
        #undef WF
        #undef WI
        return trunc?-1:p;}

    /* CRITICAL: return -1 for unknown keys, NOT 0 */
    return -1;
}

static int get_error(void *inst, char *buf, int buf_len) { (void)inst;(void)buf;(void)buf_len; return 0; }

/* ---- API v2 export ---- */
static plugin_api_v2_t api = {
    .api_version      = MOVE_PLUGIN_API_VERSION_2,
    .create_instance  = create_instance,
    .destroy_instance = destroy_instance,
    .on_midi          = on_midi,
    .set_param        = set_param,
    .get_param        = get_param,
    .get_error        = get_error,   /* REQUIRED - missing shifts render_block pointer = SIGSEGV */
    .render_block     = render_block,
};

plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host) { g_host = host; return &api; }
#ifdef LOOPEX_HOSTED
/* Audio thread, once per block, BEFORE render_block with the same frame count: put the host's stems into the rings.
 * stem[0..3] = InSrc S1-4 (the bpa rings), stem[4..7] = M1-4 (the la_in rings); each = interleaved int16 L/R (frames*2),
 * or NULL = that stem is not there (the slot is marked inactive and an InSrc pointing at it falls back to Line).
 * Same SPSC layout the Move's shm publishers write; render_block reads it with its own cursor, exactly as on the Move. */
void loopex_hosted_feed_stems(void *inst, const int16_t *const stem[8], int frames){
    loopex_t *s=(loopex_t*)inst; if(!s||!s->bpaShm||!s->laShm) return;
    if(frames>128)frames=128; if(frames<0)frames=0;
    for(int i=0;i<4;i++){ bpa_slot_t *PS=&s->bpaShm->slots[i];
        if(!stem[i]){ PS->active=0; continue; }
        uint32_t wp=PS->write_pos;
        for(int k=0;k<frames*2;k++) PS->ring[(wp+(uint32_t)k)&BPA_RING_MASK]=stem[i][k];
        __atomic_store_n(&PS->write_pos,wp+(uint32_t)(frames*2),__ATOMIC_RELEASE);
        PS->active=1; }
    for(int i=0;i<4;i++){ la_in_slot_t *LS=&s->laShm->slots[i];
        if(!stem[4+i]){ LS->active=0; continue; }
        uint32_t wp=LS->write_pos;
        for(int k=0;k<frames*2;k++) LS->ring[(wp+(uint32_t)k)&LA_IN_RING_MASK]=stem[4+i][k];
        __atomic_store_n(&LS->write_pos,wp+(uint32_t)(frames*2),__ATOMIC_RELEASE);
        LS->active=1; }
}
/* Tests only (lx_stress clock): the engine's beat grid, read on the thread that renders. */
double loopex_hosted_beat(void *inst){ return inst?((loopex_t*)inst)->beatPos:0.0; }
#endif
