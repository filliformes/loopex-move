/* loopex_hosted - the Loopex engine (Ableton Move / Schwung Overtake module) as a library inside another
 * host program (Spatif). Float in / float out, 44100 Hz, blocks of at most 128 frames.
 *
 * One live instance per process (the engine keeps its host callbacks and paths in file scope).
 * Threads, exactly as on the Move:
 *   - lx_hosted_create / lx_hosted_destroy: main thread (allocate ~145 MB, start the engine's worker threads).
 *   - lx_hosted_render: the audio thread only. Real-time safe: no alloc, no lock, no I/O, no printf.
 *     (With a pitched loop it also wakes the pitch-shifter worker with one semaphore post per block.)
 *   - lx_hosted_set_param / lx_hosted_get_param: any thread(s). On the Move the engine's set_param/get_param run on the
 *     audio callback, between two blocks, never at the same time as render_block (they mutate voices with no lock), so
 *     the wrapper queues them and lx_hosted_render applies them at the start of its next block, in order (at most 64
 *     per block). set_param returns at once; get_param waits for its answer: up to one render call (one device period
 *     if the host renders a device buffer in a burst). Called from the thread that renders, between two renders, they
 *     apply at once. When no block has been rendered for 100 ms (audio stopped, instance detached) the caller applies
 *     the queue itself; a render arriving during that renders one silent block.
 * The strings are the ones overtake-shell/src/ui.js sends: see COMMANDS.md. */
#ifndef LOOPEX_HOSTED_H
#define LOOPEX_HOSTED_H
#ifdef __cplusplus
extern "C" {
#endif

typedef struct lx_hosted lx_hosted;

typedef struct {
    const char *data_dir;   /* sessions/ (64 slots), WAV library for webLoad, profiler files. Created if missing. <= 150 chars, '/' or '\' */
    const char *live_dir;   /* Loopex Live feed: live.json + wNN.bin, ~10x a second while a page pings "webWatch". <= 300 chars */
} lx_hosted_cfg;

/* NULL on failure (bad paths, out of memory). */
lx_hosted *lx_hosted_create(const lx_hosted_cfg *cfg);
void lx_hosted_destroy(lx_hosted *h);

/* Audio thread only, frames <= 128 (more is cut to 128), always at 44100 Hz.
 *   line[2]       the line input L/R (what the Move's jack gives; InSrc "Line"); NULL = silence
 *   stems[8][2]   the host's per-instrument stems: 0..3 = InSrc S1..S4, 4..7 = M1..M4 (the host decides what each one is;
 *                 the wrapper adds nothing up). A NULL stems[i] (or stems[i][0]) = "not there" and the engine falls back to
 *                 Line while that InSrc is chosen, as it does on the Move for a missing stem. stems[i][1] NULL = right silent.
 *   mix[2]        the host's master = the mix of all instruments (InSrc "Master"); NULL = silence
 *   bpm, beat_at_block_start (in beats), running   -> the MIDI clock the engine expects (0xFA on running 0->1,
 *                 0xFC on 1->0, one 0xF8 per 1/24 beat, a Song Position 0xF2 after a start away from beat 0 or a jump)
 *   out_l/out_r   frames samples each, overwritten. */
void lx_hosted_render(lx_hosted *h, const float *const line[2], const float *const stems[8][2], const float *const mix[2],
                      double bpm, double beat_at_block_start, int running, float *out_l, float *out_r, int frames);

/* Any non-audio thread. get_param: returns the string length, or -1 for an unknown key (like the Move). */
void lx_hosted_set_param(lx_hosted *h, const char *key, const char *val);
int  lx_hosted_get_param(lx_hosted *h, const char *key, char *buf, int len);

#ifdef __cplusplus
}
#endif
#endif
