#ifndef VANILLA_VITA_AVCDEC_H
#define VANILLA_VITA_AVCDEC_H

#include <libavutil/frame.h>
#include <stddef.h>
#include <stdint.h>

/**
 * PlayStation Vita hardware H.264 decoder (sceAvcdec).
 *
 * The Vita's codec engine decodes into physically contiguous memory. Decoded
 * pictures are handed out as NV12 AVFrames pointing straight at that memory
 * (no copy); the Y and UV planes are contiguous, so the renderer can move a
 * whole picture into a texture with a single DMA transfer.
 */

// Initializes the decoder for the Wii U gamepad stream (854x480).
// Returns 0 on success, or a negative SCE error code.
int vita_avcdec_open(void);

// Decodes one access unit (Annex B, as produced by libvanilla).
// Returns 1 if a picture was written to `frame`, 0 if the decoder produced no
// picture yet, or a negative SCE error code (caller should request an IDR).
// `arrival` is when the access unit reached the frontend; the output frame's
// pts is set to the arrival time of the input it was decoded from.
int vita_avcdec_decode(const uint8_t *data, size_t size, int64_t arrival, AVFrame *frame);

// How many frames the decoder holds back before returning a picture (since
// the last call), and how many decode calls returned no picture at all
void vita_avcdec_get_depth_stats(unsigned int *avg_x10, unsigned int *max, unsigned int *no_output, unsigned int *skipped);

// The decoder is set up with as few reference frames as possible. If it
// keeps failing, call this to reopen it with the next larger setting.
// Returns 0 on success, -1 if there's nothing larger to try.
int vita_avcdec_escalate(void);

// How many decode errors in a row should trigger vita_avcdec_escalate()
unsigned int vita_avcdec_errors_before_escalate(void);

// Releases all decoder resources. Safe to call if open failed or was never
// called.
void vita_avcdec_close(void);

// Discards all decoder state (e.g. after a decode error). The next access
// unit fed to the decoder must be an IDR frame.
int vita_avcdec_reset(void);

// How long the current decode call has been running, 0 if not decoding
unsigned int vita_avcdec_busy_ms(void);

// The decoder has been holding more pictures back than a fresh one would.
// The caller should request an IDR frame and call vita_avcdec_resync() right
// before feeding it.
int vita_avcdec_wants_resync(void);
int vita_avcdec_resync(void);

// How many pictures a fresh decoder holds, how long decode calls were delayed
// to space them out (ms, since the last call), total resyncs, pictures
// collected early with sceAvcdecDecodeStop (since the last call) and whether
// that works (0 untested, 1 works, 2 doesn't)
void vita_avcdec_get_backlog_stats(unsigned int *baseline, unsigned int *paced_ms, unsigned int *resyncs, unsigned int *stop_recovered, int *stop_mode);

// Output frames carry pipeline timestamps (all av_gettime_relative()):
// pts = arrival of the access unit, pkt_dts = start of the decode call that
// returned it, duration = how long that call took, best_effort_timestamp =
// arrival of the access unit fed in that call (differs from pts when the
// decoder held pictures back).

// Cumulative statistics for diagnostics
void vita_avcdec_get_stats(unsigned int *decoded, unsigned int *dropped, unsigned int *errors, unsigned long long *decode_us);

#endif // VANILLA_VITA_AVCDEC_H
