/* Platform interface for the Captain Comic port.
 * The engine (comic.c) is platform independent; a frontend implements these. */
#ifndef PLATFORM_H
#define PLATFORM_H
#include <stdint.h>

enum { EV_NONE = 0, EV_SCAN = 1, EV_BIOS = 2, EV_QUIT = 3, EV_PAD = 4 };
/* EV_PAD: scan = gamepad button (XInput bit number 0-15; 10 = LT, 11 = RT), down = 0/1 */
enum { PAD_JUMP, PAD_FIRE, PAD_LEFT, PAD_RIGHT, PAD_DOOR, PAD_TELE, PAD_MENU, PAD_NUM };

typedef struct {
    int type;     /* EV_SCAN: raw make/break; EV_BIOS: key for the BIOS buffer */
    int scan;     /* PC set-1 scancode (without 0xE0 prefix) */
    int down;     /* EV_SCAN: 1 = make, 0 = break */
    int ascii;    /* EV_BIOS: ASCII code or 0 */
} PlatEvent;

uint64_t plat_time_us(void);              /* monotonic microseconds */
void     plat_sleep_ms(int ms);
int      plat_poll_event(PlatEvent *ev);  /* 1 if an event was returned */
void     plat_present(const uint32_t *rgb); /* 320x200 XRGB8888 */
/* PC speaker change at time t_us (exact timer interrupt time).
 * kind: 0 = sound effect, 1 = music; +2 = a new note starts */
void     plat_speaker(int on, int divisor, int kind, uint64_t t_us);
void     plat_set_sound_style(int modern);
void     plat_set_volume(int vol);          /* 0..10 */
void     plat_wait_vblank(void);            /* wait for the next display refresh */
const char *plat_user_dir(void);            /* writable folder for settings/saves */
void     plat_set_fullscreen(int on);
int      plat_get_fullscreen(void);
void     plat_set_crt(int on);              /* CRT look (scanlines etc.) */

/* Engine entry points */
int  comic_init(const char *gamedir, char *err, int errlen);
void comic_run(void);    /* returns when the player quits */

#endif
