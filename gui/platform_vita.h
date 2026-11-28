#ifndef VANILLA_PI_PLATFORM_VITA_H
#define VANILLA_PI_PLATFORM_VITA_H

#ifdef __vita__

#include <SDL.h>
#include <libavutil/frame.h>

#include "ui/ui.h"

/**
 * PlayStation Vita support
 *
 * The Vita is missing several of the Wii U GamePad's controls, so they are
 * provided like this:
 *
 *   ZL / ZR        Rear touchpad (top part, size set in Settings), left / right half
 *   HOME           SELECT + START
 *   TV             SELECT + Square
 *   L3 / R3        SELECT + L / SELECT + R
 *   Vanilla menu   SELECT + Triangle
 *   -              SELECT (tap)
 *   Gyro/accel     Built-in motion sensors
 *   Touch screen   Front touch screen
 */

// Call once at startup before anything else (clocks, data folder, logging)
void vpi_vita_init(void);

// Call once at shutdown
void vpi_vita_quit(void);

// Gives the Vita layer a chance to handle an SDL event first. Returns 1 if
// the event was consumed and should not be processed any further.
int vpi_vita_handle_event(vui_context_t *vui, const SDL_Event *ev);

// Call once per main loop iteration
void vpi_vita_update(vui_context_t *vui);

// Writes a line to ux0:data/Vanilla/vanilla.log (homebrew has no console)
void vpi_vita_log_va(const char *fmt, va_list va);

// Diagnostics: records what the app is currently doing. A watchdog thread
// writes it to the log every few seconds, so a freeze shows where it's stuck.
void vpi_vita_stage(const char *stage, int log);
void vpi_vita_frame_presented(void);

// Time from a video frame reaching the frontend to it being presented
void vpi_vita_record_frame_latency(int64_t us);

// Latency trace of video frames through the Vita side, down to the vblank
// where the display starts showing them. Call begin right before
// SDL_RenderPresent (frame = the video frame being shown, or NULL for a
// present without new video) and end right after it.
int vpi_vita_trace_available(void);
unsigned int vpi_vita_trace_begin_present(const AVFrame *frame, int64_t picked_up);
void vpi_vita_trace_end_present(unsigned int tag);

#define VITA_STAGE(s)       vpi_vita_stage((s), 1)
#define VITA_LOOP_STAGE(s)  vpi_vita_stage((s), 0)

#else

#define VITA_STAGE(s)
#define VITA_LOOP_STAGE(s)

#endif // __vita__

#endif // VANILLA_PI_PLATFORM_VITA_H
