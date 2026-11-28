#ifndef VANILLA_PI_PLATFORM_VITA_H
#define VANILLA_PI_PLATFORM_VITA_H

#ifdef __vita__

#include <SDL.h>

#include "ui/ui.h"

/**
 * PlayStation Vita support
 *
 * The Vita is missing several of the Wii U GamePad's controls, so they are
 * provided like this:
 *
 *   ZL / ZR        Rear touchpad, left half / right half
 *   HOME           SELECT + Triangle
 *   TV             SELECT + Square
 *   L3 / R3        SELECT + L / SELECT + R
 *   Vanilla menu   SELECT + START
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

#endif // __vita__

#endif // VANILLA_PI_PLATFORM_VITA_H
