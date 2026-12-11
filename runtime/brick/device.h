/* The handheld a module plays on, by NextUI's $PLATFORM, as Deadstation Portable reads it: the TrimUI Brick (tg5040) or an
 * Anbernic H700 handheld (h700). Any other is none: the module ends at the start (gui_brick.c). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum { BRICK_DEVICE_NONE, BRICK_DEVICE_BRICK, BRICK_DEVICE_H700 };
int brick_device(void);

#ifdef __cplusplus
}
#endif
