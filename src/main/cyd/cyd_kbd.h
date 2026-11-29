#pragma once
/* On-screen keyboard for plugins: 4 rows of 10 keys, full width. */
#include <stddef.h>

#define KBD_Y0   64
#define KBD_H    36
#define KBD_KEYS 40

/* Draws the keys as ui_button()s with ids id0 .. id0 + KBD_KEYS - 1. layer: 0
 * lower case, 1 upper case (for one letter), 2 symbols. */
void kbd_build(int id0, int layer);
/* The text line above the keys (its end when it is long). */
void kbd_field(const char *text);
/* Key 0..39 was tapped: edits buf (at most max - 1 characters) and *layer. */
void kbd_key(int key, char *buf, size_t max, int *layer);
