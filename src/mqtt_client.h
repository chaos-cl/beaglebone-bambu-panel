#ifndef MQTT_CLIENT_H
#define MQTT_CLIENT_H
/* A1 mini LAN MQTT: tls://<printer_ip>:8883, user "bblp", password = access code.
 * Runs in a background thread; reports are merged into g_state by the worker. */
#include "state.h"

typedef enum {
    MQTT_CMD_PAUSE,
    MQTT_CMD_RESUME,
    MQTT_CMD_STOP,
    MQTT_CMD_LIGHT_ON,
    MQTT_CMD_LIGHT_OFF,
    MQTT_CMD_PUSHALL,     /* ask the printer for a full state dump */
    MQTT_CMD_SPEED_SILENT,  /* print.speed level 1 */
    MQTT_CMD_SPEED_NORMAL,  /* print.speed level 2 */
    MQTT_CMD_SPEED_SPORT,   /* print.speed level 3 */
} mqtt_cmd_t;

int  mqtt_start(const bp_config *cfg);   /* 0 on success */
void mqtt_stop(void);
/* Publish a command. Safe to call from the LVGL thread: libmosquitto only queues the
 * packet here (non-blocking socket, threaded mode); the worker thread does the I/O. */
int  mqtt_send(mqtt_cmd_t cmd);
/* Bookkeeping for the --mock simulator: returns the last command handed to mqtt_send()
 * (or -1 if none) and clears it, so the simulator can react like a printer would. */
int  mqtt_take_last_cmd(void);

#endif
