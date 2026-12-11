/* loopex_hosted.c - see loopex_hosted.h. Gives the unchanged engine the host it expects (Schwung's host_api_v1:
 * a mailbox with the line input and the mix at fixed offsets, a tempo callback, a MIDI-out that goes nowhere)
 * and the MIDI clock it follows. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdatomic.h>
#include "plugin_api_v1.h"
#include "lx_compat.h"
#define LX_MKDIR(p) mkdir((p), 0777)   /* MSVC: lx_compat's UTF-8 mkdir */
#include "loopex_hosted.h"
#include "loopex_hosted_engine.h"

plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host);   /* the engine's entry point (src/loopex.c) */

#define LX_BLOCK 128
#define LX_MAX_TICKS 6
/* Song Position only reaches 16383 sixteenths (4095.75 beats). Past it the engine is told the host's position modulo
 * LX_SPP_WRAP beats (768 bars of 4/4, a multiple of every grid the engine uses incl. triplets and dotted values), and the
 * ticks follow that same origin: the bar phase stays exact, the engine's absolute beat number is the host's minus a
 * multiple of 3072. (Before: the position was clamped to 4095.75, then up to 6 catch-up ticks per block ran the grid
 * ~43x fast for ~10 s, firing every SYNC start and FX-sequencer step on the way.) */
#define LX_SPP_WRAP 3072.0

/* ---- command queue ---------------------------------------------------------------------------------------------
 * On the Move every entry point (set_param, get_param, render_block) runs on the ONE audio callback thread: the
 * engine's set_param mutates voices, swaps buffer pointers, rebuilds filters with no lock, because nothing else runs
 * at the same time. Calling it from another thread while render_block runs is a data race the Move never has (proved
 * by lx_stress: ~1000 ThreadSanitizer races per 20 s, and the render thread hung for good in voice_render's
 * `while(ap>=LEN) ap-=LEN` once a clear zeroed the loop under it). So the wrapper puts every set_param / get_param in a
 * byte ring, and lx_hosted_render applies them on the audio thread at the start of the next block, in order, exactly
 * where the Move applies them. get_param waits for its answer (one block period, as host_module_get_param does on the
 * Move). When nobody renders (audio stopped, instance detached), the caller applies the queue itself after
 * LX_STALL_MS, under the `own` flag that lx_hosted_render also takes (it renders a silent block in the rare case it
 * finds the flag held: audio starting during such a call). */
#define LX_Q_BYTES   (1u << 17)   /* 128 KB: several 16 KB state blobs */
#define LX_Q_DRAIN   64           /* records applied per block at most: bounds the cost a burst adds to one block */
#define LX_Q_BLOCK_BYTES 4096     /* ... and bytes, after the first record: one state blob per block */
#define LX_STALL_MS  100          /* no block for this long = nobody renders: apply the queue on the caller's thread */
enum { LX_REC_PAD = 0, LX_REC_SET = 1, LX_REC_GET = 2 };
enum { LX_OWN_FREE = 0, LX_OWN_AUDIO = 1, LX_OWN_CALLER = 2 };

struct lx_hosted {
    plugin_api_v2_t *api;
    void *inst;
    host_api_v1_t host;
    uint8_t mem[4096];                 /* the mailbox: mix at MOVE_AUDIO_OUT_OFFSET, line at MOVE_AUDIO_IN_OFFSET */
    int16_t stem[4][LX_BLOCK * 2];     /* S1..S4 as interleaved int16 */
    int16_t out[LX_BLOCK * 2];
    int prev_running, have_expect, started;
    double expect_beat;                /* where the host's beat should be at the start of the next block */
    double spp_base;                   /* host beat that the engine counts as 0 (a multiple of LX_SPP_WRAP) */
    long long ticks_sent;              /* MIDI clock ticks sent since the last start / song position */
    /* command queue (see above) */
    uint8_t q[LX_Q_BYTES];
    atomic_uint q_head, q_tail;        /* bytes written / consumed, mod 2^32 */
    atomic_int prod;                   /* producer lock: callers of set/get_param (never the audio thread) */
    atomic_int own;                    /* who may apply the queue and run the engine: LX_OWN_* */
    atomic_uint get_done;              /* sequence number of the last answered get */
    unsigned get_seq;                  /* producer side, under `prod` */
    char *get_buf; int get_len, get_ret;
    sem_t get_sem; int get_sem_ok;
    atomic_uint blocks;                /* rendered blocks, to see whether anyone renders */
    atomic_uintptr_t render_tid;       /* the thread that renders: its own set/get calls apply at once */
};

/* The engine's tempo callback has no context argument: one live instance per process. */
static volatile double g_lx_bpm = 120.0;
static float lx_get_bpm(void) { return (float)g_lx_bpm; }
static int lx_midi_null(const uint8_t *msg, int len) { (void)msg; (void)len; return 0; }
static int lx_clock_status(void) { return MOVE_CLOCK_STATUS_RUNNING; }

static void lx_mkdir_p(const char *path) {
    char b[512]; size_t n = strlen(path); if (n >= sizeof b) return;
    memcpy(b, path, n + 1);
    for (size_t i = 1; i < n; i++)
        if (b[i] == '/') { b[i] = 0; LX_MKDIR(b); b[i] = '/'; }
    LX_MKDIR(b);
}
static int lx_copy_path(const char *src, char *dst, size_t cap) {   /* '\' -> '/', no trailing '/' */
    size_t n = src ? strlen(src) : 0;
    if (n == 0 || n >= cap) return 0;
    for (size_t i = 0; i < n; i++) dst[i] = (src[i] == '\\') ? '/' : src[i];
    while (n > 1 && dst[n - 1] == '/') n--;
    dst[n] = 0; return 1;
}

lx_hosted *lx_hosted_create(const lx_hosted_cfg *cfg) {
    char data[LX_DIR_MAX + 8], live[LX_LIVE_MAX + 8];
    if (!cfg || !lx_copy_path(cfg->data_dir, data, LX_DIR_MAX) || !lx_copy_path(cfg->live_dir, live, LX_LIVE_MAX)) return NULL;
    lx_mkdir_p(data); lx_mkdir_p(live);
    if (!loopex_hosted_set_dirs(data, live)) return NULL;
    lx_hosted *h = (lx_hosted *)calloc(1, sizeof *h); if (!h) return NULL;
    atomic_init(&h->q_head, 0); atomic_init(&h->q_tail, 0); atomic_init(&h->prod, 0); atomic_init(&h->own, LX_OWN_FREE);
    atomic_init(&h->get_done, 0); atomic_init(&h->blocks, 0); atomic_init(&h->render_tid, 0);
    if (sem_init(&h->get_sem, 0, 0) != 0) { free(h); return NULL; }
    h->get_sem_ok = 1;
    h->host.api_version = MOVE_PLUGIN_API_VERSION;
    h->host.sample_rate = MOVE_SAMPLE_RATE;
    h->host.frames_per_block = MOVE_FRAMES_PER_BLOCK;
    h->host.mapped_memory = h->mem;
    h->host.audio_out_offset = MOVE_AUDIO_OUT_OFFSET;
    h->host.audio_in_offset = MOVE_AUDIO_IN_OFFSET;
    h->host.midi_send_internal = lx_midi_null;
    h->host.midi_send_external = lx_midi_null;   /* no LaunchControl LEDs in the host */
    h->host.get_clock_status = lx_clock_status;
    h->host.get_bpm = lx_get_bpm;
    h->api = move_plugin_init_v2(&h->host);
    h->inst = h->api ? h->api->create_instance("", NULL) : NULL;
    if (!h->inst) { sem_destroy(&h->get_sem); free(h); return NULL; }
    return h;
}

void lx_hosted_destroy(lx_hosted *h) {
    if (!h) return;
    h->api->destroy_instance(h->inst);
    if (h->get_sem_ok) sem_destroy(&h->get_sem);
    free(h);
}

/* ---- the queue: consumer side (whoever holds `own`) ---- */
static void lx_q_apply(lx_hosted *h, int max, unsigned max_bytes) {
    unsigned tail = atomic_load_explicit(&h->q_tail, memory_order_relaxed), start = tail;
    unsigned head = atomic_load_explicit(&h->q_head, memory_order_acquire);
    /* at most `max` records and, past the first, `max_bytes` (the audio thread: a whole-state blob replays ~500 lines) */
    for (int n = 0; tail != head && n < max && (n == 0 || tail - start < max_bytes); ) {
        const uint8_t *r = h->q + (tail & (LX_Q_BYTES - 1));
        uint32_t size, type; memcpy(&size, r, 4); memcpy(&type, r + 4, 4);
        if (type != LX_REC_PAD) {
            const char *key = (const char *)r + 8, *val = key + strlen(key) + 1;
            if (type == LX_REC_SET) h->api->set_param(h->inst, key, val);
            else {
                h->get_ret = h->api->get_param(h->inst, key, h->get_buf, h->get_len);
                atomic_store_explicit(&h->get_done, h->get_seq, memory_order_release);
                sem_post(&h->get_sem);   /* a non-blocking wake, like the engine's own sem_post to its pitch workers */
            }
            n++;
        }
        tail += size;
        atomic_store_explicit(&h->q_tail, tail, memory_order_release);
    }
}
/* Caller side: apply the queue here when nobody renders. 1 = done. */
static int lx_q_apply_if_idle(lx_hosted *h, unsigned *seen_blocks, int *idle_ms, int waited_ms) {
    unsigned b = atomic_load(&h->blocks);
    if (b != *seen_blocks) { *seen_blocks = b; *idle_ms = 0; return 0; }
    *idle_ms += waited_ms;
    if (b != 0 && *idle_ms < LX_STALL_MS) return 0;   /* never rendered yet: no need to wait */
    int expect = LX_OWN_FREE;
    if (!atomic_compare_exchange_strong(&h->own, &expect, LX_OWN_CALLER)) return 0;
    lx_q_apply(h, 1 << 30, ~0u);
    atomic_store(&h->own, LX_OWN_FREE);
    return 1;
}
/* The rendering thread calling set/get_param between two blocks: nothing runs concurrently, apply now (as the Move does). */
static int lx_on_render_thread(lx_hosted *h) { return atomic_load(&h->render_tid) == lx_thread_id(); }
static void lx_take_own_here(lx_hosted *h) {
    int expect;
    do { expect = LX_OWN_FREE; } while (!atomic_compare_exchange_weak(&h->own, &expect, LX_OWN_AUDIO) && (lx_yield(), 1));
}

/* ---- producer side ---- */
static void lx_prod_lock(lx_hosted *h) { int e; do { e = 0; } while (!atomic_compare_exchange_weak(&h->prod, &e, 1) && (lx_yield(), 1)); }
static void lx_prod_unlock(lx_hosted *h) { atomic_store(&h->prod, 0); }
/* Append one record; waits while the ring is full. 0 = too big for the ring. Caller holds `prod`. */
static int lx_q_push(lx_hosted *h, uint32_t type, const char *key, const char *val) {
    size_t kl = strlen(key), vl = strlen(val);
    uint32_t need = (uint32_t)((8 + kl + 1 + vl + 1 + 7) & ~(size_t)7);
    if (kl + vl + 10 > LX_Q_BYTES / 4) return 0;
    unsigned seen = atomic_load(&h->blocks); int idle = 0;
    for (;;) {
        unsigned head = atomic_load_explicit(&h->q_head, memory_order_relaxed);
        unsigned tail = atomic_load_explicit(&h->q_tail, memory_order_acquire);
        unsigned pos = head & (LX_Q_BYTES - 1), to_end = LX_Q_BYTES - pos;
        unsigned want = need + (need > to_end ? to_end : 0);
        if (LX_Q_BYTES - (head - tail) >= want) {
            if (need > to_end) {   /* never split a record: pad to the end of the ring */
                uint32_t pad[2] = { to_end, LX_REC_PAD }; memcpy(h->q + pos, pad, 8);
                head += to_end; pos = 0;
            }
            uint8_t *r = h->q + pos; uint32_t hd[2] = { need, type };
            memcpy(r, hd, 8); memcpy(r + 8, key, kl + 1); memcpy(r + 8 + kl + 1, val, vl + 1);
            atomic_store_explicit(&h->q_head, head + need, memory_order_release);
            return 1;
        }
        usleep(1000);
        lx_q_apply_if_idle(h, &seen, &idle, 1);
    }
}

void lx_hosted_set_param(lx_hosted *h, const char *key, const char *val) {
    if (!h || !key || !val) return;
    if (lx_on_render_thread(h)) {
        lx_take_own_here(h); lx_q_apply(h, 1 << 30, ~0u); h->api->set_param(h->inst, key, val); atomic_store(&h->own, LX_OWN_FREE);
        return;
    }
    lx_prod_lock(h);
    lx_q_push(h, LX_REC_SET, key, val);
    lx_prod_unlock(h);
}
int lx_hosted_get_param(lx_hosted *h, const char *key, char *buf, int len) {
    if (!h || !key || !buf || len <= 0) return -1;
    if (lx_on_render_thread(h)) {
        lx_take_own_here(h); lx_q_apply(h, 1 << 30, ~0u); int r = h->api->get_param(h->inst, key, buf, len); atomic_store(&h->own, LX_OWN_FREE);
        return r;
    }
    lx_prod_lock(h);
    h->get_buf = buf; h->get_len = len; h->get_ret = -1;
    unsigned seq = ++h->get_seq;   /* read by the consumer only after it sees this record (release on q_head) */
    if (!lx_q_push(h, LX_REC_GET, key, "")) { lx_prod_unlock(h); return -1; }
    unsigned seen = atomic_load(&h->blocks); int idle = 0;
    if (seen == 0) lx_q_apply_if_idle(h, &seen, &idle, 0);   /* nothing ever rendered: answer at once */
    while (atomic_load_explicit(&h->get_done, memory_order_acquire) != seq) {
        lx_sem_wait_ms(&h->get_sem, 10);
        if (atomic_load_explicit(&h->get_done, memory_order_acquire) == seq) break;
        lx_q_apply_if_idle(h, &seen, &idle, 10);
    }
    int r = h->get_ret;
    lx_prod_unlock(h);
    return r;
}

static inline int16_t lx_i16(float v) {
    if (!(v == v)) return 0;
    v *= 32768.0f;
    if (v >= 32767.0f) return 32767;
    if (v <= -32768.0f) return -32768;
    return (int16_t)lrintf(v);
}
static void lx_pack(int16_t *dst, const float *l, const float *r, int frames) {   /* NULL channel = silence */
    for (int i = 0; i < frames; i++) { dst[i * 2] = l ? lx_i16(l[i]) : 0; dst[i * 2 + 1] = r ? lx_i16(r[i]) : 0; }
}
static void lx_midi(lx_hosted *h, uint8_t a, uint8_t b, uint8_t c, int len) {
    uint8_t m[3]; m[0] = a; m[1] = b; m[2] = c;
    h->api->on_midi(h->inst, m, len, MOVE_MIDI_SOURCE_HOST);
}
static void lx_song_position(lx_hosted *h, double beat) {   /* 0xF2: position in 16ths, then our tick count follows it */
    double rel = beat - h->spp_base;
    if (rel < 0.0 || rel * 4.0 > 16383.0) { h->spp_base = floor(beat / LX_SPP_WRAP) * LX_SPP_WRAP; rel = beat - h->spp_base; }
    long spp = (long)floor(rel * 4.0 + 1e-6); if (spp < 0) spp = 0; if (spp > 16383) spp = 16383;
    lx_midi(h, 0xF2, (uint8_t)(spp & 0x7F), (uint8_t)((spp >> 7) & 0x7F), 3);
    h->ticks_sent = (long long)spp * 6;
}

void lx_hosted_render(lx_hosted *h, const float *const line[2], const float *const stems[4][2], const float *const mix[2],
                      double bpm, double beat, int running, float *out_l, float *out_r, int frames) {
    if (frames > LX_BLOCK) frames = LX_BLOCK;
    if (frames <= 0) return;
    atomic_store_explicit(&h->render_tid, lx_thread_id(), memory_order_relaxed);
    { int expect = LX_OWN_FREE;   /* a caller is applying the queue because no block came for LX_STALL_MS: skip this one */
      if (!atomic_compare_exchange_strong(&h->own, &expect, LX_OWN_AUDIO)) {
          memset(out_l, 0, sizeof(float) * (size_t)frames); memset(out_r, 0, sizeof(float) * (size_t)frames); return; } }
    lx_q_apply(h, LX_Q_DRAIN, LX_Q_BLOCK_BYTES);                   /* set/get_param from other threads, in order, before the block (as on the Move) */
    unsigned csr = lx_fp_save();                 /* the engine sets flush-to-zero on this thread: give it back as found */
    /* mailbox: Line and Master */
    lx_pack((int16_t *)(h->mem + MOVE_AUDIO_IN_OFFSET), line ? line[0] : NULL, line ? line[1] : NULL, frames);
    lx_pack((int16_t *)(h->mem + MOVE_AUDIO_OUT_OFFSET), mix ? mix[0] : NULL, mix ? mix[1] : NULL, frames);
    /* stems: S1-S3 = Res, Essaim, Phasma; S4 = their sum */
    const int16_t *sp[4] = { NULL, NULL, NULL, NULL }; int any = 0;
    for (int i = 0; i < 3; i++)
        if (stems && stems[i][0]) { lx_pack(h->stem[i], stems[i][0], stems[i][1], frames); sp[i] = h->stem[i]; any = 1; }
    if (any) {
        for (int k = 0; k < frames * 2; k++) {
            int v = 0; for (int i = 0; i < 3; i++) if (sp[i]) v += sp[i][k];
            h->stem[3][k] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)); }
        sp[3] = h->stem[3];
    }
    loopex_hosted_feed_stems(h->inst, sp, frames);

    /* transport -> MIDI clock */
    if (!(bpm > 0.0 && bpm < 100000.0)) bpm = 120.0;   /* also NaN / inf */
    g_lx_bpm = bpm;
    if (!(beat > -1e12 && beat < 1e12)) running = 0;    /* a NaN / inf beat: hold the clock rather than feed floor(NaN) to a long */
    /* A count-in (beat < 0) is not yet running for the engine: its Start must land on the host's beat 0, not on the first
     * pre-roll block (before: started at beat -2, the engine's grid ran 2 beats ahead for good). */
    int run = running && beat >= -1e-9;
    if (run) {
        if (!h->started) {
            lx_midi(h, 0xFA, 0, 0, 1);           /* Start: bar 1 beat 1 */
            h->ticks_sent = 0; h->spp_base = 0.0; h->started = 1;
            if (beat >= 0.25) lx_song_position(h, beat);
        } else if (h->have_expect && fabs(beat - h->expect_beat) > 0.05) {
            lx_song_position(h, beat);           /* the host jumped (loop, locate) */
        }
        long long target = (long long)floor((beat - h->spp_base) * 24.0 + 1e-6);
        long long n = target - h->ticks_sent;
        if (n > LX_MAX_TICKS) n = LX_MAX_TICKS;
        for (long long i = 0; i < n; i++) lx_midi(h, 0xF8, 0, 0, 1);
        if (n > 0) h->ticks_sent += n; else if (n < 0) h->ticks_sent = target;
        h->expect_beat = beat + (double)frames / 44100.0 * bpm / 60.0;
        h->have_expect = 1;
    } else {
        if (h->started) lx_midi(h, 0xFC, 0, 0, 1);   /* Stop (the engine ignores it, as on the Move) */
        h->started = 0; h->have_expect = 0;
    }
    h->prev_running = running ? 1 : 0;

    h->api->render_block(h->inst, h->out, frames);
    for (int i = 0; i < frames; i++) { out_l[i] = (float)h->out[i * 2] * (1.0f / 32768.0f); out_r[i] = (float)h->out[i * 2 + 1] * (1.0f / 32768.0f); }
    lx_fp_restore(csr);
    atomic_store(&h->own, LX_OWN_FREE);
    atomic_fetch_add_explicit(&h->blocks, 1, memory_order_relaxed);
}

double lx_hosted_debug_beat(lx_hosted *h) { return h ? loopex_hosted_beat(h->inst) : 0.0; }
