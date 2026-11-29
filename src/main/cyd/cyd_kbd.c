/* On-screen keyboard shared by WI-FI SETUP and WI-FI WATCH (cyd_kbd.h). */
#include "cyd_kbd.h"

#include <stdio.h>
#include <string.h>

#include "cyd_plugin.h"

/* \x01 shift, \x02 symbols, \x03 delete, \x04 space */
static const char *const kb[3][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl\x03", "\x01zxcvbnm\x02\x04"},
    {"1234567890", "QWERTYUIOP", "ASDFGHJKL\x03", "\x01ZXCVBNM\x02\x04"},
    {"!@#$%^&*()", "-_=+[]{}\\|", ";:'\",.<>/\x03", "\x01?`~.,-_\x02\x04"},
};

void kbd_build(int id0, int layer) {
    for (int r = 0; r < 4; r++) {
        const char *row = kb[layer][r];
        for (int k = 0; k < 10; k++) {
            int x0 = k * 32, y0 = KBD_Y0 + r * KBD_H;
            char c = row[k], lab[4] = {c, 0};
            const char *label = lab;
            if (c == 1) label = layer ? "abc" : "ABC";
            else if (c == 2) label = layer == 2 ? "abc" : "#+=";
            else if (c == 3) label = "DEL";
            else if (c == 4) label = "SPC";
            ui_button(x0 + 1, y0 + 1, x0 + 31, y0 + KBD_H - 2, id0 + r * 10 + k, false, label);
        }
    }
}

void kbd_field(const char *text) {
    char b[56];
    ui_rect(2, 41, UI_W - 3, 59, ui_col.panel, true, ui_col.border);
    size_t l = strlen(text);
    /* a text item holds 47 characters */
    snprintf(b, sizeof(b), "%s_", l > 46 ? text + l - 46 : text);
    ui_text(6, 47, 1, ui_col.text, b);
}

void kbd_key(int key, char *buf, size_t max, int *layer) {
    if (key < 0 || key >= KBD_KEYS) return;
    char c = kb[*layer][key / 10][key % 10];
    size_t l = strlen(buf);
    if (c == 1) *layer = *layer == 0 ? 1 : 0;
    else if (c == 2) *layer = *layer == 2 ? 0 : 2;
    else if (c == 3) {
        if (l) buf[l - 1] = 0;
    } else if (l + 1 < max) {
        buf[l] = c == 4 ? ' ' : c;
        buf[l + 1] = 0;
        if (*layer == 1) *layer = 0; /* shift is for one letter */
    }
}
