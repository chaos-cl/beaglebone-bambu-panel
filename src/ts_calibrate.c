/* touch-calibrate — 5-point touch calibration for the FT5x06 panel.
 *
 * Draws cross-hairs on the framebuffer at five positions, records the raw touch
 * coordinates for each, solves the affine transform (least squares)
 *     screen_x = a*raw_x + b*raw_y + c
 *     screen_y = d*raw_x + e*raw_y + f
 * and writes it to /etc/bambu-panel/touch-cal.conf (or -o PATH). Afterwards a live
 * verification loop paints a dot under the mapped finger position until Ctrl-C.
 *
 * usage: sudo touch-calibrate [-o OUT_FILE] [-d FB_DEVICE]
 */
#include "log.h"
#include "touch_ft5x06.h"

#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <unistd.h>

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 480
#define H 272
#define CROSS 22          /* half-length of the cross arms */
#define SAMPLES 31        /* raw frames averaged per calibration point */
#define DEFAULT_OUT "/etc/bambu-panel/touch-cal.conf"

static volatile sig_atomic_t g_run = 1;
static void on_signal(int s) { (void)s; g_run = 0; }

/* ---- minimal RGB565 framebuffer drawing ---- */
static int fb_fd;
static uint16_t *fb_mem;
static int fb_stride_px;

static int fb_open(const char *dev)
{
    fb_fd = open(dev, O_RDWR);
    if (fb_fd < 0) { LOGE("cannot open %s (%s)", dev, strerror(errno)); return -1; }
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v;
    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &f) || ioctl(fb_fd, FBIOGET_VSCREENINFO, &v) ||
        v.bits_per_pixel != 16) {
        LOGE("%s is not a usable 16bpp framebuffer", dev);
        close(fb_fd);
        return -1;
    }
    fb_stride_px = (int)(f.line_length / 2);
    fb_mem = mmap(NULL, (size_t)f.line_length * v.yres_virtual, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_mem == MAP_FAILED) { LOGE("mmap failed (%s)", strerror(errno)); close(fb_fd); return -1; }
    return 0;
}

static void fb_pixel(int x, int y, uint16_t c)
{
    if (x < 0 || x >= W || y < 0 || y >= H) return;
    fb_mem[(size_t)y * fb_stride_px + x] = c;
}

static void fb_clear(uint16_t c)
{
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) fb_pixel(x, y, c);
}

static void fb_cross(int cx, int cy, uint16_t color)
{
    for (int i = -CROSS; i <= CROSS; i++) {
        for (int w = -1; w <= 1; w++) {          /* 3px arms */
            fb_pixel(cx + i, cy + w, color);
            fb_pixel(cx + w, cy + i, color);
        }
    }
    for (int i = 2; i <= 6; i++) {               /* hollow ring, r = i */
        fb_pixel(cx + i, cy, color); fb_pixel(cx - i, cy, color);
        fb_pixel(cx, cy + i, color); fb_pixel(cx, cy - i, color);
        int t = i / 2 + 1;
        fb_pixel(cx + t, cy + i - t, color); fb_pixel(cx - t, cy + i - t, color);
        fb_pixel(cx + t, cy - i + t, color); fb_pixel(cx - t, cy - i + t, color);
    }
}

static void fb_dot(int cx, int cy, uint16_t color)
{
    for (int dy = -3; dy <= 3; dy++)
        for (int dx = -3; dx <= 3; dx++)
            if (dx * dx + dy * dy <= 9) fb_pixel(cx + dx, cy + dy, color);
}

static int cmp_int(const void *p, const void *q) { return *(const int *)p - *(const int *)q; }

/* ---- raw sampling: wait for release, press, then median of SAMPLES raw frames ---- */
static int g_raw_x, g_raw_y, g_raw_n;

static void collect_raw(ft_dev *t, int screen_x, int screen_y)
{
    int xs[SAMPLES], ys[SAMPLES];
    int n = 0, x, y;
    printf("  -> touch the cross at (%d,%d) ... ", screen_x, screen_y);
    fflush(stdout);

    while (g_run && ft_poll_raw(t, &x, &y) == 1) usleep(30 * 1000);       /* wait for release */
    while (g_run && ft_poll_raw(t, &x, &y) != 1) usleep(30 * 1000);       /* wait for press */
    while (g_run && n < SAMPLES) {                                        /* collect while down */
        if (ft_poll_raw(t, &x, &y) == 1) { xs[n] = x; ys[n] = y; n++; }
        usleep(30 * 1000);
    }
    while (g_run && ft_poll_raw(t, &x, &y) == 1) usleep(30 * 1000);       /* wait for release */

    if (n == 0) { printf("no touch detected\n"); g_raw_n = 0; return; }
    qsort(xs, n, sizeof(int), cmp_int);
    qsort(ys, n, sizeof(int), cmp_int);
    g_raw_x = xs[n / 2];
    g_raw_y = ys[n / 2];
    g_raw_n = n;
    printf("raw median (%d,%d) over %d samples\n", g_raw_x, g_raw_y, n);
}

/* ---- least squares: solve the 3x3 normal equations of [X Y 1 | s] ---- */
static int solve3(const double m[3][4], double out[3])
{
    double a[3][4];
    memcpy(a, m, sizeof a);
    for (int col = 0; col < 3; col++) {
        int piv = col;
        for (int r = col + 1; r < 3; r++)
            if (fabs(a[r][col]) > fabs(a[piv][col])) piv = r;
        if (fabs(a[piv][col]) < 1e-9) return -1;
        if (piv != col)
            for (int k = 0; k < 4; k++) { double t = a[col][k]; a[col][k] = a[piv][k]; a[piv][k] = t; }
        for (int r = 0; r < 3; r++) {
            if (r == col) continue;
            double f = a[r][col] / a[col][col];
            for (int k = col; k < 4; k++) a[r][k] -= f * a[col][k];
        }
    }
    for (int r = 0; r < 3; r++) out[r] = a[r][3] / a[r][r];
    return 0;
}

/* Fit s = a*X + b*Y + c over N samples, least squares. */
static int fit_affine(const int *X, const int *Y, const int *S, int n, double out[3])
{
    double m[3][4] = {0};
    for (int i = 0; i < n; i++) {
        double x = X[i], y = Y[i], s = S[i];
        m[0][0] += x * x; m[0][1] += x * y; m[0][2] += x; m[0][3] += x * s;
        m[1][0] += x * y; m[1][1] += y * y; m[1][2] += y; m[1][3] += y * s;
        m[2][0] += x;     m[2][1] += y;     m[2][2] += 1; m[2][3] += s;
    }
    return solve3(m, out);
}

int main(int argc, char **argv)
{
    const char *out = DEFAULT_OUT, *fbdev = "/dev/fb0", *spec = "auto";
    int o;
    while ((o = getopt(argc, argv, "o:d:t:h")) != -1) {
        switch (o) {
        case 'o': out = optarg; break;
        case 'd': fbdev = optarg; break;
        case 't': spec = optarg; break;    /* "i2c:2:0x38" or an evdev node ("auto" too) */
        default:
            fprintf(stderr, "usage: %s [-o out.conf] [-d /dev/fb0] [-t touch_spec]\n", argv[0]);
            return 2;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (fb_open(fbdev) != 0) return 1;
    fb_clear(0x0000);

    ft_dev t;
    if (ft_open(&t, spec) != 0) { LOGE("touch open failed"); return 1; }

    static const int pts[5][2] = {
        { W / 2, H / 2 }, { 48, 27 }, { W - 48, 27 }, { 48, H - 27 }, { W - 48, H - 27 },
    };
    static const char *names[5] = { "centre", "top-left", "top-right", "bottom-left", "bottom-right" };
    int X[5], Y[5], SX[5], SY[5];

    for (int i = 0; i < 5 && g_run; i++) {
        fb_clear(0x0000);
        fb_cross(pts[i][0], pts[i][1], 0xFFFF);
        printf("[calibrate] %d/5 %s\n", i + 1, names[i]);
        collect_raw(&t, pts[i][0], pts[i][1]);
        X[i] = g_raw_x;
        Y[i] = g_raw_y;
        SX[i] = pts[i][0];
        SY[i] = pts[i][1];
    }
    fb_clear(0x0000);
    if (!g_run) { LOGE("interrupted"); return 1; }

    double ax[3], ay[3];
    if (fit_affine(X, Y, SX, 5, ax) || fit_affine(X, Y, SY, 5, ay)) {
        LOGE("calibration matrix is singular (were all five points distinct?)");
        return 1;
    }
    printf("\nsolved transform:\n");
    printf("  screen_x = %.6f*raw_x + %.6f*raw_y + %.3f\n", ax[0], ax[1], ax[2]);
    printf("  screen_y = %.6f*raw_x + %.6f*raw_y + %.3f\n", ay[0], ay[1], ay[2]);

    double err = 0;
    for (int i = 0; i < 5; i++) {
        double ex = ax[0] * X[i] + ax[1] * Y[i] + ax[2] - SX[i];
        double ey = ay[0] * X[i] + ay[1] * Y[i] + ay[2] - SY[i];
        err += sqrt(ex * ex + ey * ey);
    }
    printf("  mean reprojection error: %.1f px\n", err / 5);

    FILE *f = fopen(out, "w");
    if (!f) { LOGE("cannot write %s (%s)", out, strerror(errno)); return 1; }
    fprintf(f, "# touch calibration, written by touch-calibrate\n");
    fprintf(f, "cal_x = %.6f %.6f %.3f\n", ax[0], ax[1], ax[2]);
    fprintf(f, "cal_y = %.6f %.6f %.3f\n", ay[0], ay[1], ay[2]);
    fclose(f);
    LOGI("calibration written to %s", out);

    /* live verification: dot follows the calibrated finger until Ctrl-C */
    printf("\nverification: touch the screen, a dot should follow your finger (Ctrl-C to exit)\n");
    ft_set_calibration(&t, (float)ax[0], (float)ax[1], (float)ax[2], (float)ay[0], (float)ay[1], (float)ay[2]);
    fb_clear(0x0000);
    while (g_run) {
        int x, y;
        if (ft_poll(&t, &x, &y) == 1) fb_dot(x, y, 0x07E0);
        else fb_clear(0x0000);
        usleep(30 * 1000);
    }
    fb_clear(0x0000);
    ft_close(&t);
    return 0;
}
