/* Seam between the Loopex engine (src/loopex.c, built with -DLOOPEX_HOSTED) and the hosted wrapper.
 * Never included by the Move build. */
#ifndef LOOPEX_HOSTED_ENGINE_H
#define LOOPEX_HOSTED_ENGINE_H
#include <stdint.h>

#define LX_DIR_MAX  150   /* longest data_dir (sessions, WAV library, profiler files live under it) */
#define LX_LIVE_MAX 300   /* longest live_dir (live.json + wNN.bin) */

#ifdef __cplusplus
extern "C" {
#endif
/* Main thread, BEFORE create_instance. Copies both paths (use '/' as the separator). 0 = refused (too long / empty).
 * The engine keeps them in file-scope variables: one hosted instance per process. */
int  loopex_hosted_set_dirs(const char *data_dir, const char *live_dir);
/* Audio thread, once per block before render_block, same frame count. stem[i] = interleaved int16 L/R or NULL (not there). */
void loopex_hosted_feed_stems(void *inst, const int16_t *const stem[8], int frames);   /* 0..3 = S1..S4, 4..7 = M1..M4 */
/* Tests only (lx_stress): the engine's beat grid (beatPos), directly and through the wrapper. On the rendering thread. */
double loopex_hosted_beat(void *inst);
struct lx_hosted;
double lx_hosted_debug_beat(struct lx_hosted *h);
#ifdef __cplusplus
}
#endif
#endif
