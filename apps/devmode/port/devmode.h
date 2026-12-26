/* Developer Mode: what the port files share. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Python's "/" is this folder on the SD card (like the flash of an ESP32 board);
 * paths that start with /sd reach the whole card. */
#define DM_ROOT "/sd/python"

enum { DM_ACT_RX, DM_ACT_STOP, DM_ACT_RUN, DM_ACT_IDLE };

extern volatile bool dm_quit;
extern volatile int dm_inject;

void dm_hal_start(void);
void dm_hal_stop(void);
bool dm_usb_connected(void);
void dm_feed(const char *s);
void dm_console_write(const char *s, size_t len);
void dm_activity(int what);
void dm_path(const char *py, char *out, size_t n);     /* Python path -> card path */
void dm_os_reset(void);                                 /* cwd back to "/" (soft reset) */
void dm_machine_reset(void);                            /* pins / buses off (soft reset) */

/* p4.ai (port/modp4.c): model + camera; the screen thread draws the live picture */
#include <stdint.h>
bool dm_ai_active(void);
void dm_ai_stop(void);
int  dm_ai_draw(uint16_t *px, int stride, void (*rect)(int, int, int, int, uint16_t),
                void (*text)(int, int, const char *, uint16_t, int));
void dm_cam_on(void);                                   /* live camera without a model (p4.camera / p4.zone) */
void dm_ai_load_name(const char *name);                 /* = p4.ai.load(name), raises the same errors */
int  dm_ai_people(float (*box)[5], int max, uint32_t *seq);   /* x y w h score of a task=pico model, -1 none */

/* p4.camera + p4.zone (port/modzone.c): photos and a guarded zone, in the screen thread */
void dm_zone_frame(const uint16_t *px, int stride);    /* every new camera frame */
void dm_zone_draw(uint16_t *px, int stride, void (*rect)(int, int, int, int, uint16_t),
                  void (*text)(int, int, const char *, uint16_t, int));
void dm_zone_touch(bool down, int x, int y);            /* finger on the picture (drawing the zone) */
bool dm_zone_active(void);
void dm_zone_stop(void);

/* one AI service, several model slots: select + run + read must not mix between threads */
void dm_ai_lock(void);
void dm_ai_unlock(void);

/* p4.sound (port/modsound.c): microphone + sound model (slot 2); the screen thread draws it */
bool dm_sound_active(void);
void dm_sound_stop(void);
void dm_sound_autostart(void);                          /* Sound Python: listen from the start */
int  dm_sound_draw(uint16_t *px, int stride);           /* the 640 x 480 left part */
void dm_sound_overlay(uint16_t *px, int stride);        /* one line over the camera picture */

/* p4.speaker (port/modspeaker.c): WAV files + tones in their own thread */
void dm_speaker_stop(void);

/* p4.mic (port/modmic.c): records the microphone to a WAV file in its own thread */
void dm_mic_stop(void);
