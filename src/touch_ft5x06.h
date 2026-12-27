#ifndef TOUCH_FT5X06_H
#define TOUCH_FT5X06_H
/* User-space driver for the FocalTech FT5x06 capacitive touch controller on the
 * Element14/Adafruit 4.3" LCD cape (i2c-2 @ 0x38). Shared by bambu-panel and the
 * touch-calibrate tool. */
#include <stdint.h>

typedef struct {
    int fd;                       /* i2c bus fd */
    int addr;
    /* affine calibration screen = (a*X + b*Y + c, d*X + e*Y + f); b/e are 0 unless
     * the panel needs rotation, produced by touch-calibrate */
    float ca, cb, cc, cd, ce, cf;
    int calibrated;
    /* fallback linear map (used until a calibration file is loaded) */
    int min_x, max_x, min_y, max_y;
    int swap, inv_x, inv_y;
} ft_dev;

/* spec: "auto" (FT5x06 probe, then let caller fall back to evdev),
 *       "i2c:<bus>:<addr>" or "" for the default i2c:2:0x38.
 * Returns 0 on success (dev->fd valid). */
int  ft_open(ft_dev *dev, const char *spec);
/* Poll one frame. Returns 1 with sx, sy = mapped screen coords while touching,
 * 0 on release, -1 on bus error. */
int  ft_poll(ft_dev *dev, int *sx, int *sy);
/* Same frame, but the untouched raw controller coordinates (for the calibrator). */
int  ft_poll_raw(ft_dev *dev, int *rx, int *ry);
void ft_set_calibration(ft_dev *dev, float a, float b, float c, float d, float e, float f);
/* Load a calibration file written by touch-calibrate: lines "cal_x = a b c" and
 * "cal_y = d e f" (screen = M * raw + t). Returns 1 if loaded, 0 if the file is missing. */
int  ft_load_calibration(ft_dev *dev, const char *path);
/* Inverse mapping (screen -> raw), used by the calibrator to compare candidates. */
void ft_close(ft_dev *dev);

#endif
