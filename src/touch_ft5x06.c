/* FT5x06 user-space touch driver: shared by bambu-panel (src/ui.c) and touch-calibrate. */
#include "touch_ft5x06.h"
#include "log.h"

#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The controller scans the panel in portrait: **chip X (0..272) feeds the display's
 * vertical axis and chip Y (0..480) the horizontal one** — measured on this exact
 * cape by lvmon's corner taps (chip (7,5)→screen (4,6) top-left, chip (265,469)→
 * screen (468,264) bottom-right). Used until a calibration file provides the exact
 * affine transform. */
#define FT5X06_MAX_X 272
#define FT5X06_MAX_Y 480
#define FT_I2C_DEFAULT "i2c:2:0x38"

static int i2c_read_reg(int fd, uint8_t reg, uint8_t *buf, int len)
{
    if (write(fd, &reg, 1) != 1) return -1;
    if (read(fd, buf, (size_t)len) != len) return -1;
    return 0;
}

int ft_open(ft_dev *dev, const char *spec)
{
    memset(dev, 0, sizeof *dev);
    /* min/max are in the controller's own coordinate space (portrait scan). */
    dev->min_x = 0;
    dev->max_x = FT5X06_MAX_X;
    dev->min_y = 0;
    dev->max_y = FT5X06_MAX_Y;
    if (!spec || !*spec || strcmp(spec, "auto") == 0) spec = FT_I2C_DEFAULT;

    int bus = 2, addr = 0x38;
    if (sscanf(spec, "i2c:%i:%i", &bus, &addr) < 1) return -1;
    char path[32];
    snprintf(path, sizeof path, "/dev/i2c-%d", bus);
    /* RDWR: reading a register = write the register number, then read; O_RDONLY would
     * make that leading write() fail with EBADF. */
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOGW("touch: cannot open %s (%s)", path, strerror(errno));
        return -1;
    }
    if (ioctl(fd, I2C_SLAVE_FORCE, addr) < 0) {
        LOGW("touch: I2C_SLAVE_FORCE 0x%02x failed (%s)", addr, strerror(errno));
        close(fd);
        return -1;
    }
    uint8_t id[4];
    if (i2c_read_reg(fd, 0xA8, id, 4) != 0) {
        LOGW("touch: no FT5x06 responding at 0x%02x on %s (%s)", addr, path, strerror(errno));
        close(fd);
        return -1;
    }
    LOGI("touch: FT5x06 at %s addr 0x%02x, firmware %02x.%02x.%02x.%02x", path, addr,
         id[0], id[1], id[2], id[3]);

    /* The panel firmware boots into monitor (low-power) mode with touch scanning idle:
     * force power mode = active (0xA7 ID_G_CTRL bit[1:0] = 00) before polling. */
    uint8_t active[2] = { 0xA7, 0x00 };
    if (write(fd, active, 2) != 2)
        LOGW("touch: cannot switch FT5x06 out of monitor mode (%s)", strerror(errno));

    dev->fd = fd;
    dev->addr = addr;
    return 0;
}

void ft_close(ft_dev *dev)
{
    if (dev->fd >= 0) close(dev->fd);
    dev->fd = -1;
}

int ft_poll(ft_dev *dev, int *sx, int *sy)
{
    int rx, ry;
    if (ft_poll_raw(dev, &rx, &ry) != 1) return 0;
    int x, y;
    if (dev->calibrated) {
        x = (int)(dev->ca * rx + dev->cb * ry + dev->cc);
        y = (int)(dev->cd * rx + dev->ce * ry + dev->cf);
    } else {
        /* Portrait scan: chip Y drives screen X, chip X drives screen Y (lvmon-verified).
         * swap/invert remain available as screen-axis fixups for other hardware. */
        x = (int)((long)(ry - dev->min_y) * (480 - 1) / (dev->max_y - dev->min_y + 1));
        y = (int)((long)(rx - dev->min_x) * (272 - 1) / (dev->max_x - dev->min_x + 1));
        if (dev->swap) { int t = x; x = y; y = t; }
        if (dev->inv_x) x = 480 - 1 - x;
        if (dev->inv_y) y = 272 - 1 - y;
    }
    *sx = x < 0 ? 0 : (x > 479 ? 479 : x);
    *sy = y < 0 ? 0 : (y > 271 ? 271 : y);
    return 1;
}

int ft_poll_raw(ft_dev *dev, int *rx, int *ry)
{
    uint8_t r[8];
    if (i2c_read_reg(dev->fd, 0x00, r, sizeof r) != 0) return -1;
    /* TD_STATUS (0x02) = number of touch points 0..5; 0xFF = "frame not updated". */
    int n = r[2] & 0x07;
    if (r[2] == 0xFF || n < 1 || n > 5) return 0;
    *rx = (int)(((r[3] & 0x0F) << 8) | r[4]);
    *ry = (int)(((r[5] & 0x0F) << 8) | r[6]);
    return 1;
}

void ft_set_calibration(ft_dev *dev, float a, float b, float c, float d, float e, float f)
{
    dev->ca = a; dev->cb = b; dev->cc = c;
    dev->cd = d; dev->ce = e; dev->cf = f;
    dev->calibrated = 1;
}

int ft_load_calibration(ft_dev *dev, const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    float a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;
    int got = 0;
    char line[128];
    while (fgets(line, sizeof line, fp)) {
        float v[3];
        if (sscanf(line, " cal_x = %f %f %f", &v[0], &v[1], &v[2]) == 3) {
            a = v[0]; b = v[1]; c = v[2];
            got |= 1;
        } else if (sscanf(line, " cal_y = %f %f %f", &v[0], &v[1], &v[2]) == 3) {
            d = v[0]; e = v[1]; f = v[2];
            got |= 2;
        }
    }
    fclose(fp);
    if (got != 3) {
        LOGW("touch: %s is incomplete, using built-in mapping", path);
        return 0;
    }
    ft_set_calibration(dev, a, b, c, d, e, f);
    LOGI("touch: calibration loaded from %s", path);
    return 1;
}
