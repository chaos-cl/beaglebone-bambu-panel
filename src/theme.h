/* theme.h - panel colour themes (currently the pale-blue light theme from lvmon). */
#ifndef THEME_H
#define THEME_H

#include <stdint.h>

typedef struct {
    const char *name;

    uint32_t bg_top, bg_bot;
    uint32_t card, card_border;
    uint32_t shadow;
    int      shadow_opa;

    uint32_t text, text_dim, line;
    uint32_t accent, accent_hi, on_accent, pill_bg;
    uint32_t track, row_sel;
    uint32_t bad, warn, ok;

    uint32_t scrim;
    int      scrim_opa;

    uint32_t kb_key, kb_key_border;
} theme_t;

const theme_t *theme_cur(void);

#endif /* THEME_H */
