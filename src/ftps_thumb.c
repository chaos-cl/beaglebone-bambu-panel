/* bambu-panel: .3mf thumbnail over FTPS (libcurl + libzip + libpng), background thread. */
#include "ftps_thumb.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

#if HAVE_FTP
#include <ctype.h>
#include <curl/curl.h>
#include <png.h>
#include <zip.h>
#endif

#define MAX_DL_BYTES   (400LL * 1024 * 1024)   /* refuse absurd downloads (SD has 13 GB) */
#define MAX_PNG_BYTES  (16u * 1024 * 1024)

#if HAVE_FTP

static int ends_with_3mf(const char *s)
{
    size_t n = strlen(s);
    if (n < 4) return 0;
    const char *e = s + n - 4;
    return tolower((unsigned char)e[0]) == '.' && tolower((unsigned char)e[1]) == '3' &&
           tolower((unsigned char)e[2]) == 'm' && tolower((unsigned char)e[3]) == 'f';
}

/* ---- RGBA8 -> RGB565A8, area-averaged box filter, premultiplied alpha (no dark fringes) ---- */
static int rgba_to_lv(const uint8_t *rgba, int sw, int sh, int max_w, int max_h, bp_img_t *out)
{
    int dw = sw, dh = sh;
    if (dw > max_w || dh > max_h) {
        if ((long)max_w * sh <= (long)max_h * sw) { dh = (int)((long)max_w * sh / sw); dw = max_w; }
        else                                    { dw = (int)((long)max_h * sw / sh); dh = max_h; }
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    uint8_t *dst = malloc((size_t)dw * dh * 3);
    if (!dst) return -1;

    for (int dy = 0; dy < dh; dy++) {
        double sy0 = (double)dy * sh / dh, sy1 = (double)(dy + 1) * sh / dh;
        for (int dx = 0; dx < dw; dx++) {
            double sx0 = (double)dx * sw / dw, sx1 = (double)(dx + 1) * sw / dw;
            double sr = 0, sg = 0, sb = 0, sa = 0, area = 0;
            for (int y = (int)sy0; y < sh && y < sy1; y++) {
                double wy = (y + 1.0 < sy1 ? y + 1.0 : sy1) - (y > sy0 ? y : sy0);
                if (wy <= 0) continue;
                for (int x = (int)sx0; x < sw && x < sx1; x++) {
                    double wx = (x + 1.0 < sx1 ? x + 1.0 : sx1) - (x > sx0 ? x : sx0);
                    if (wx <= 0) continue;
                    const uint8_t *p = rgba + ((size_t)y * sw + x) * 4;
                    double a = p[3] / 255.0, wgt = wx * wy;
                    sr += p[0] * a * wgt;
                    sg += p[1] * a * wgt;
                    sb += p[2] * a * wgt;
                    sa += a * wgt;
                    area += wgt;
                }
            }
            int r = sa > 1e-6 ? (int)(sr / sa + 0.5) : 0;
            int g = sa > 1e-6 ? (int)(sg / sa + 0.5) : 0;
            int b = sa > 1e-6 ? (int)(sb / sa + 0.5) : 0;
            int a = area > 0 ? (int)(sa / area * 255.0 + 0.5) : 0;
            uint16_t c = (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | (b >> 3));
            uint8_t *d = dst + ((size_t)dy * dw + dx) * 3;
            d[0] = (uint8_t)(c & 0xFF);
            d[1] = (uint8_t)(c >> 8);
            d[2] = (uint8_t)a;
        }
    }
    out->data = dst;
    out->w = dw;
    out->h = dh;
    return 0;
}

static int png_load_rgba(const char *path, uint8_t **rgba, int *w, int *h)
{
    png_image image;
    memset(&image, 0, sizeof image);
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&image, path)) return -1;
    image.format = PNG_FORMAT_RGBA;
    uint8_t *buf = malloc(PNG_IMAGE_SIZE(image));
    if (!buf || !png_image_finish_read(&image, NULL, buf, 0, NULL)) {
        LOGW("thumb: png decode: %s", image.message);
        free(buf);
        png_image_free(&image);
        return -1;
    }
    *w = (int)image.width;
    *h = (int)image.height;
    *rgba = buf;
    return 0;
}

/* Find the plate picture that is actually being printed: multi-plate projects keep a
 * cover for every plate (plate_1..N.png) but only the sliced plate has a .gcode
 * (Metadata/plate_<idx>.gcode). Fall back to plate_1.png / any Metadata png. */
static zip_int64_t find_plate_entry(zip_t *z)
{
    zip_int64_t n = zip_get_num_entries(z, 0), pick = -1, alt = -1;
    int gcode_idx = -1;

    /* which plate carries the gcode = the plate being printed.
     * %n requires the whole name to match "Metadata/plate_<n>.gcode": a plain
     * sscanf("...%d.gcode") returns 1 as soon as the number parses, so
     * "Metadata/plate_1.png" would be misdetected as gcode for plate 1. */
    for (zip_int64_t i = 0; i < n; i++) {
        const char *name = zip_get_name(z, (zip_uint64_t)i, ZIP_FL_ENC_RAW);
        if (!name) continue;
        int consumed = -1;
        if (sscanf(name, "Metadata/plate_%d.gcode%n", &gcode_idx, &consumed) == 1 &&
            consumed == (int)strlen(name))
            break;
    }
    if (gcode_idx > 0) {
        char want[48];
        snprintf(want, sizeof want, "Metadata/plate_%d.png", gcode_idx);
        for (zip_int64_t i = 0; i < n; i++) {
            const char *name = zip_get_name(z, (zip_uint64_t)i, ZIP_FL_ENC_RAW);
            if (name && !strcmp(name, want)) return i;
        }
    }

    int best_plate = 0x7fffffff;
    for (zip_int64_t i = 0; i < n; i++) {
        const char *name = zip_get_name(z, (zip_uint64_t)i, ZIP_FL_ENC_RAW);
        if (!name) continue;
        size_t len = strlen(name);
        if (len < 4 || strcasecmp(name + len - 4, ".png")) continue;
        if (!strcmp(name, "Metadata/plate_1.png")) return i;
        int pn;
        if (sscanf(name, "Metadata/plate_%d.png", &pn) == 1 && pn < best_plate) { best_plate = pn; pick = i; }
        else if (alt < 0 && (!strncasecmp(name, "Metadata/cover/", 15) || !strncasecmp(name, "Metadata/", 9))) alt = i;
    }
    return pick >= 0 ? pick : alt;
}

static int extract_plate_png(const char *path3mf, const char *out_png, char *err, int errsz)
{
    int zerr = 0, rc = -1;
    zip_t *z = zip_open(path3mf, ZIP_RDONLY, &zerr);
    if (!z) {
        snprintf(err, errsz, "cannot open .3mf (libzip error %d)", zerr);
        return -1;
    }
    zip_int64_t idx = find_plate_entry(z);
    if (idx < 0) {
        snprintf(err, errsz, "no plate_*.png inside the .3mf");
        goto out;
    }
    zip_stat_t st;
    zip_stat_init(&st);
    if (zip_stat_index(z, (zip_uint64_t)idx, 0, &st) != 0 || st.size == 0 || st.size > MAX_PNG_BYTES) {
        snprintf(err, errsz, "plate png has an unusable size (%llu bytes)", (unsigned long long)st.size);
        goto out;
    }
    zip_file_t *f = zip_fopen_index(z, (zip_uint64_t)idx, 0);
    if (!f) {
        snprintf(err, errsz, "cannot open entry %s", zip_get_name(z, (zip_uint64_t)idx, ZIP_FL_ENC_RAW));
        goto out;
    }
    uint8_t *buf = malloc(st.size);
    zip_int64_t got = 0;
    if (buf) {
        while (got < (zip_int64_t)st.size) {
            zip_int64_t r = zip_fread(f, buf + got, st.size - (zip_uint64_t)got);
            if (r <= 0) break;
            got += r;
        }
    }
    zip_fclose(f);
    if (!buf || got != (zip_int64_t)st.size) {
        snprintf(err, errsz, "short read of plate png");
        free(buf);
        goto out;
    }
    FILE *o = fopen(out_png, "wb");
    if (!o) {
        snprintf(err, errsz, "cannot write %s", out_png);
        free(buf);
        goto out;
    }
    fwrite(buf, 1, st.size, o);
    fclose(o);
    free(buf);
    LOGI("thumb: extracted %s (%llu bytes)", zip_get_name(z, (zip_uint64_t)idx, ZIP_FL_ENC_RAW), (unsigned long long)st.size);
    rc = 0;
out:
    zip_close(z);
    return rc;
}

/* ---- libcurl: implicit FTPS ---- */
static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud)
{
    return fwrite(ptr, size, nmemb, (FILE *)ud);
}

/* in-memory buffer for LIST transfers */
struct membuf {
    char *data;
    size_t len;
};
static size_t mem_write_cb(char *ptr, size_t size, size_t nmemb, void *ud)
{
    struct membuf *b = ud;
    size_t n = size * nmemb;
    char *grown = realloc(b->data, b->len + n + 1);
    if (!grown) return 0;
    b->data = grown;
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = 0;
    return n;
}

static int progress_cb(void *ud, curl_off_t dl, curl_off_t total, curl_off_t ul, curl_off_t ut)
{
    (void)ud; (void)total; (void)ul; (void)ut;
    return dl > MAX_DL_BYTES ? 1 : 0;
}

/* LIST /cache/ and return the raw bytes of the newest .3mf entry. This dodges every
 * filename-encoding pitfall (CJK names arrive percent-encoded from the report and the
 * printer's FTP path handling is picky): the name we get back is exactly what the
 * server listed, byte for byte. */
static int list_cache_latest_3mf(const bp_config *cfg, char *name, size_t cap, char *err, int errsz)
{
    struct membuf b = {0};
    char url[128];
    snprintf(url, sizeof url, "ftps://%s:%d/cache/", cfg->printer_ip, cfg->ftp_port);

    CURL *c = curl_easy_init();
    if (!c) { snprintf(err, errsz, "curl init failed"); return -1; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERNAME, "bblp");
    curl_easy_setopt(c, CURLOPT_PASSWORD, cfg->access_code);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(c, CURLOPT_FTP_SKIP_PASV_IP, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        snprintf(err, errsz, "listing failed: %s", curl_easy_strerror(rc));
        free(b.data);
        return -1;
    }

    static const char *months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    long best_key = -1;
    char *line = b.data, *best_name = NULL;
    while (line && *line) {
        char *eol = strstr(line, "\r\n");
        if (eol) *eol = 0;
        else { size_t l = strlen(line); if (l && line[l - 1] == '\n') line[l - 1] = 0; }
        if (line[0] == '-') {                          /* regular file */
            int m = -1, d = 0, hh = 0, mm = 0;
            char mon[8] = "";
            size_t flen = strlen(line);
            const char *fn = line + flen;              /* name = after last space */
            while (fn > line && fn[-1] != ' ') fn--;
            if (ends_with_3mf(fn)) {
                char lo[512];
                size_t i = 0;
                for (; i + 1 < sizeof lo && line + i < fn; i++) lo[i] = tolower((unsigned char)line[i]);
                lo[i] = 0;
                if (sscanf(lo, "-rw%*s %*d %*s %*s %*s %*s %7s %d %d:%d", mon, &d, &hh, &mm) >= 2) {
                    for (int k = 0; k < 12; k++)
                        if (!strncmp(mon, months[k], 3)) { m = k; break; }
                }
            }
            if (m >= 0) {
                long key = m * 100000000L + d * 1000000L + hh * 10000L + mm * 100L;
                if (key > best_key) { best_key = key; best_name = fn; }
            }
            (void)flen;
        }
        line = eol ? eol + 2 : NULL;
    }
    if (best_name && best_key >= 0) {
        snprintf(name, cap, "%s", best_name);
        free(b.data);
        return 0;
    }
    free(b.data);
    snprintf(err, errsz, "no .3mf job files in cache/");
    return -1;
}

static int ftps_download(const char *url, const char *user, const char *pass, const char *dest,
                         char *err, int errsz)
{
    FILE *f = fopen(dest, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot create %s", dest);
        return -1;
    }
    CURL *c = curl_easy_init();
    CURLcode rc = CURLE_FAILED_INIT;
    if (c) {
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_USERNAME, user);
        curl_easy_setopt(c, CURLOPT_PASSWORD, pass);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);        /* printer certificate is self-signed */
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
        /* ftps:// is implicit TLS (control + data). Do NOT set CURLOPT_USE_SSL here:
         * it would switch curl to explicit AUTH TLS, which the printer does not speak. */
        curl_easy_setopt(c, CURLOPT_FTP_SKIP_PASV_IP, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);    /* give up below 1 KB/s ... */
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);       /* ... for 20 s */
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progress_cb);
        rc = curl_easy_perform(c);
        curl_easy_cleanup(c);
    }
    fclose(f);
    if (rc != CURLE_OK) {
        snprintf(err, errsz, "download failed: %s", curl_easy_strerror(rc));
        unlink(dest);   /* partial file: caller may keep a copy for post-mortem */
        return -1;
    }
    return 0;
}

static void build_url(char *out, size_t n, const bp_config *cfg, const char *dir, const char *gcode_file)
{
    if (cfg->thumb_url[0]) {                                /* testing override */
        snprintf(out, n, "%s", cfg->thumb_url);
        return;
    }
    while (*gcode_file == '/') gcode_file++;
    char *esc = curl_easy_escape(NULL, gcode_file, 0);
    if (!esc) { out[0] = 0; return; }
    for (char *p = esc; (p = strstr(p, "%2F")) != NULL; p += 3) *p = '/';   /* keep path separators */
    snprintf(out, n, "ftps://%s:%d/%s%s", cfg->printer_ip, cfg->ftp_port, dir, esc);
    curl_free(esc);
}

/* Job files live in one of the printer storage subfolders depending on how the job
 * was started (SD card print / Studio send / mobile app). Try them in turn. */
static const char *const JOB_DIRS[] = { "", "cache/", "model/", "logger/" };

static void cache_save(const char *file);
static int cache_load(const char *file);

static void deliver_clear(void)
{
    pthread_mutex_lock(&g_state_mtx);
    g_state.thumb_clear = 1;
    pthread_mutex_unlock(&g_state_mtx);
}

static void fetch_job(const bp_config *cfg, const char *file)
{
    if (!ends_with_3mf(file)) {
        LOGI("thumb: '%s' is not a .3mf job, no thumbnail", file);
        deliver_clear();
        return;
    }
    char url[1024], err[256];
    bp_img_t img = {0};
    for (int i = 0; i < 4; i++) {
        build_url(url, sizeof url, cfg, JOB_DIRS[i], file);
        LOGI("thumb: fetching %s", url);
        if (ftps_download(url, "bblp", cfg->access_code, THUMB_DL_PATH, err, sizeof err) == 0 &&
            ftps_thumb_from_file(THUMB_DL_PATH, THUMB_PNG_PATH, THUMB_MAX_W, THUMB_MAX_H, &img, err, sizeof err) == 0) {
            unlink(THUMB_DL_PATH);
            LOGI("thumb: new %dx%d image (%s)", img.w, img.h, THUMB_PNG_PATH);
            pthread_mutex_lock(&g_state_mtx);
            free(g_state.thumb_pending);
            g_state.thumb_pending = img.data;
            g_state.thumb_w = img.w;
            g_state.thumb_h = img.h;
            g_state.thumb_clear = 0;
            pthread_mutex_unlock(&g_state_mtx);
            cache_save(file);
            return;
        }
        LOGW("thumb: %s", err);
    }
    /* Filename encodings can get lost in translation: CJK names arrive percent-encoded
     * in the report and the printer's FTP path handling is picky. Fall back to "the
     * newest .3mf in cache/" — that is the job that just started, and the name comes
     * back byte-for-byte from the server's own LIST. */
    char latest[512];
    if (list_cache_latest_3mf(cfg, latest, sizeof latest, err, sizeof err) == 0) {
        build_url(url, sizeof url, cfg, "cache/", latest);
        LOGI("thumb: fetching newest cache job by name (%d bytes)", (int)strlen(latest));
        if (ftps_download(url, "bblp", cfg->access_code, THUMB_DL_PATH, err, sizeof err) == 0 &&
            ftps_thumb_from_file(THUMB_DL_PATH, THUMB_PNG_PATH, THUMB_MAX_W, THUMB_MAX_H, &img, err, sizeof err) == 0) {
            unlink(THUMB_DL_PATH);
            LOGI("thumb: new %dx%d image (%s)", img.w, img.h, THUMB_PNG_PATH);
            pthread_mutex_lock(&g_state_mtx);
            free(g_state.thumb_pending);
            g_state.thumb_pending = img.data;
            g_state.thumb_w = img.w;
            g_state.thumb_h = img.h;
            g_state.thumb_clear = 0;
            pthread_mutex_unlock(&g_state_mtx);
            cache_save(latest);
            return;
        }
        LOGW("thumb: %s", err);
    }
    char keep[64];
    snprintf(keep, sizeof keep, "/tmp/thumb-failed-%d.3mf", (int)time(NULL) % 10000);
    rename(THUMB_DL_PATH, keep);
    LOGW("thumb: all candidate paths failed for '%s' (kept %s)", file, keep);
    deliver_clear();
}

static bp_config s_cfg;

/* Extracted plate pictures are cached here so a panel restart does not re-download
 * the (potentially many-MB) job file for the same running task. */
#define THUMB_CACHE_DIR  "/var/lib/bambu-panel"
#define THUMB_CACHE_PNG  THUMB_CACHE_DIR "/last_plate.png"
#define THUMB_CACHE_META THUMB_CACHE_DIR "/last_plate.meta"

static void cache_save(const char *file)
{
    mkdir(THUMB_CACHE_DIR, 0755);
    FILE *s = fopen(THUMB_PNG_PATH, "rb");
    if (!s) return;
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", THUMB_CACHE_PNG);
    FILE *d = fopen(tmp, "wb");
    if (!d) { fclose(s); return; }
    char buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, s)) > 0) fwrite(buf, 1, n, d);
    fclose(s);
    fclose(d);
    rename(tmp, THUMB_CACHE_PNG);
    snprintf(tmp, sizeof tmp, "%s.tmp", THUMB_CACHE_META);
    d = fopen(tmp, "w");
    if (d) { fprintf(d, "%s\n", file); fclose(d); rename(tmp, THUMB_CACHE_META); }
}

/* If the cached plate belongs to `file`, decode + deliver it. Returns 1 on hit. */
static int cache_load(const char *file)
{
    char meta[300] = "";
    FILE *f = fopen(THUMB_CACHE_META, "r");
    if (!f) return 0;
    if (!fgets(meta, sizeof meta, f)) { fclose(f); return 0; }
    fclose(f);
    meta[strcspn(meta, "\r\n")] = 0;
    if (strcmp(meta, file) != 0) return 0;

    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (png_load_rgba(THUMB_CACHE_PNG, &rgba, &w, &h) != 0) return 0;
    bp_img_t img = {0};
    if (rgba_to_lv(rgba, w, h, THUMB_MAX_W, THUMB_MAX_H, &img) != 0) {
        free(rgba);
        return 0;
    }
    free(rgba);
    pthread_mutex_lock(&g_state_mtx);
    free(g_state.thumb_pending);
    g_state.thumb_pending = img.data;
    g_state.thumb_w = img.w;
    g_state.thumb_h = img.h;
    pthread_mutex_unlock(&g_state_mtx);
    LOGI("thumb: served cached image for '%s'", file);
    return 1;
}

static void *thumb_thread(void *arg)
{
    (void)arg;
    const bp_config *cfg = &s_cfg;
    char last_file[256] = "";

    /* instant thumbnail on restart: the previous job's cached plate */
    char want0[256] = "";
    pthread_mutex_lock(&g_state_mtx);
    snprintf(want0, sizeof want0, "%s", g_state.gcode_file);
    pthread_mutex_unlock(&g_state_mtx);
    if (want0[0] && ends_with_3mf(want0) && cache_load(want0))
        snprintf(last_file, sizeof last_file, "%s", want0);

    while (g_running) {
        char want[256] = "";
        pthread_mutex_lock(&g_state_mtx);
        if (g_state.gcode_file[0] && strcmp(g_state.gcode_file, last_file)) {
            snprintf(want, sizeof want, "%s", g_state.gcode_file);
            snprintf(last_file, sizeof last_file, "%s", g_state.gcode_file);
        }
        pthread_mutex_unlock(&g_state_mtx);
        if (want[0]) {
            /* a matching cached plate serves instantly; only a new job downloads */
            if (!cache_load(want))
                fetch_job(cfg, want);
        }
        for (int i = 0; i < 20 && g_running; i++) usleep(50 * 1000);   /* poll once per second */
    }
    return NULL;
}

int ftps_thumb_from_file(const char *path3mf, const char *out_png, int max_w, int max_h,
                         bp_img_t *img, char *err, int errsz)
{
    char perr[256] = "";
    if (extract_plate_png(path3mf, out_png, perr, sizeof perr)) {
        snprintf(err, errsz, "%s", perr);
        return -1;
    }
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (png_load_rgba(out_png, &rgba, &w, &h)) {
        snprintf(err, errsz, "cannot decode %s", out_png);
        return -1;
    }
    int rc = rgba_to_lv(rgba, w, h, max_w, max_h, img);
    free(rgba);
    if (rc) snprintf(err, errsz, "out of memory scaling the thumbnail");
    return rc;
}

int ftps_thumb_start(const bp_config *cfg)
{
    s_cfg = *cfg;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    pthread_t t;
    if (pthread_create(&t, NULL, thumb_thread, NULL) != 0) {
        LOGE("thumb: cannot start worker thread");
        return -1;
    }
    pthread_detach(t);
    return 0;
}

void ftps_thumb_stop(void) {}

#else /* !HAVE_FTP */

int ftps_thumb_from_file(const char *path3mf, const char *out_png, int max_w, int max_h,
                         bp_img_t *img, char *err, int errsz)
{
    (void)path3mf; (void)out_png; (void)max_w; (void)max_h; (void)img;
    snprintf(err, errsz, "built without libcurl/libzip/libpng");
    return -1;
}

int ftps_thumb_start(const bp_config *cfg)
{
    (void)cfg;
    LOGI("mock: built without libcurl/libzip/libpng, thumbnails are disabled");
    return 0;
}

void ftps_thumb_stop(void) {}

#endif /* HAVE_FTP */
