/* theme.c - the pale-blue light theme, taken over from lvmon's theme.c. */
#include "theme.h"

static const theme_t k_light = {
    .name = "light",
    .bg_top = 0xEEF8FE, .bg_bot = 0xE2EFFB,
    .card = 0xFBFDFF, .card_border = 0xD2E4F3,
    .shadow = 0x6FA8D6, .shadow_opa = 26,
    .text = 0x2E6A9B, .text_dim = 0x84A8C4, .line = 0x4E8CBF,
    .accent = 0x4C87C4, .accent_hi = 0x7FB4E0, .on_accent = 0xFFFFFF,
    .pill_bg = 0xFFFFFF,
    .track = 0xDDEBF8, .row_sel = 0xE3F1FC,
    .bad = 0xD05A54, .warn = 0xD9A038, .ok = 0x3FA77C,
    .scrim = 0x2E6A9B, .scrim_opa = 77,
    .kb_key = 0xFFFFFF, .kb_key_border = 0xD2E4F3,
};

const theme_t *theme_cur(void)
{
    return &k_light;
}
