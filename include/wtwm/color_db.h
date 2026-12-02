/* SPDX-License-Identifier: MIT */
#ifndef WTWM_COLOR_DB_H
#define WTWM_COLOR_DB_H

#include <stddef.h>
#include <stdint.h>

struct wtwm_color_db_entry {
	const char *name;
	uint8_t red;
	uint8_t green;
	uint8_t blue;
};

extern const struct wtwm_color_db_entry wtwm_color_db[];
extern const size_t wtwm_color_db_count;

#endif
