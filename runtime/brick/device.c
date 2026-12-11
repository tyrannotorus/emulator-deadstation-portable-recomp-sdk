/* See device.h. */
#include "device.h"

#include <stdlib.h>
#include <string.h>

int brick_device(void)
{
	static int kind = -1;	/* (first asked on the game's thread, before any other starts) */
	if (kind < 0) {
		const char *platform = getenv("PLATFORM");
		kind = platform == NULL ? BRICK_DEVICE_NONE
				: strcmp(platform, "tg5040") == 0 ? BRICK_DEVICE_BRICK
				: strcmp(platform, "h700") == 0 ? BRICK_DEVICE_H700 : BRICK_DEVICE_NONE;
	}
	return kind;
}
