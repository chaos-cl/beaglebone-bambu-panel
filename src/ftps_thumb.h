#ifndef FTPS_THUMB_H
#define FTPS_THUMB_H
/* Thumbnail worker: when print.gcode_file changes, fetch the .3mf over FTPS (implicit
 * TLS, port 990, user "bblp" / access code), pull Metadata/plate_1.png out of it and
 * hand a scaled image to the UI thread through g_state.thumb_pending. */
#include <stdint.h>

#include "state.h"

typedef struct {
    uint8_t *data;   /* RGB565A8, 3 bytes per pixel, malloc'd (caller frees) */
    int w, h;
} bp_img_t;

#define THUMB_MAX_W      180
#define THUMB_MAX_H      180
#define THUMB_PNG_PATH   "/tmp/bambu_plate.png"
#define THUMB_DL_PATH    "/tmp/bambu-panel-download.3mf"

int  ftps_thumb_start(const bp_config *cfg);   /* starts the worker; 0 on success */
void ftps_thumb_stop(void);
/* Offline half of the pipeline: extract the plate PNG from a .3mf on disk, save it to
 * out_png and return a scaled image fitting max_w x max_h. Returns 0 on success. */
int  ftps_thumb_from_file(const char *path3mf, const char *out_png, int max_w, int max_h,
                          bp_img_t *img, char *err, int errsz);

#endif
