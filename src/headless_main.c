/* Headless test frontend: virtual clock, scripted input, PPM screenshots.
 * Script lines:  <ms> key <scancode-hex> <0|1>
 *                <ms> press <scancode-hex> [ascii]   (make+bios+break)
 *                <ms> shot <file.ppm>
 *                <ms> quit                                              */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"

static uint64_t vt;   /* virtual time in us */
typedef struct { uint64_t t; int kind; int a, b; char f[256]; } Cmd;
static Cmd cmds[4096];
static int ncmd, ci;
static PlatEvent q[64];
static int qh, qt;
static uint32_t last[320 * 200];
static FILE *sndlog;

uint64_t plat_time_us(void) { return vt; }
void plat_sleep_ms(int ms) { vt += (uint64_t)ms * 1000; }
static void push(PlatEvent e) { q[qt] = e; qt = (qt + 1) % 64; }
static void save(const char *fn)
{
    FILE *f = fopen(fn, "wb");
    int i;
    fprintf(f, "P6 320 200 255\n");
    for (i = 0; i < 64000; i++) { fputc(last[i] >> 16 & 255, f); fputc(last[i] >> 8 & 255, f); fputc(last[i] & 255, f); }
    fclose(f);
}
int plat_poll_event(PlatEvent *ev)
{
    while (ci < ncmd && cmds[ci].t <= vt / 1000) {
        Cmd *c = &cmds[ci++];
        PlatEvent e = { 0, 0, 0, 0 };
        if (c->kind == 0) { e.type = EV_SCAN; e.scan = c->a; e.down = c->b; push(e); }
        else if (c->kind == 1) {
            e.type = EV_SCAN; e.scan = c->a; e.down = 1; push(e);
            e.type = EV_BIOS; e.ascii = c->b; push(e);
            e.type = EV_SCAN; e.down = 0; push(e);
        } else if (c->kind == 2) save(c->f);
        else if (c->kind == 4) { e.type = EV_PAD; e.scan = c->a; e.down = c->b; push(e); }
        else { e.type = EV_QUIT; push(e); }
    }
    if (qh == qt) return 0;
    *ev = q[qh]; qh = (qh + 1) % 64;
    return 1;
}
void plat_set_volume(int v) { (void)v; }
void plat_wait_vblank(void) { vt += 16667; }
const char *plat_user_dir(void) { return "."; }
void plat_set_fullscreen(int on) { (void)on; }
int plat_get_fullscreen(void) { return 0; }
void plat_set_crt(int on) { (void)on; }
void plat_present(const uint32_t *rgb) { memcpy(last, rgb, sizeof last); }
void plat_speaker(int on, int div, int kind, uint64_t t) { if (sndlog) fprintf(sndlog, "%llu %d %d %d\n", (unsigned long long)t, on, div, kind); }
void plat_set_sound_style(int m) { (void)m; }

int main(int argc, char **argv)
{
    char err[512], line[512];
    FILE *s;
    if (argc < 3) { fprintf(stderr, "usage: %s gamedir script [soundlog]\n", argv[0]); return 1; }
    if (!comic_init(argv[1], err, sizeof err)) { fprintf(stderr, "%s\n", err); return 1; }
    s = fopen(argv[2], "r");
    while (s && fgets(line, sizeof line, s)) {
        unsigned long long t; char k[32], a1[256]; int x = 0, y = 0;
        if (line[0] == '#' || sscanf(line, "%llu %31s", &t, k) < 2) continue;
        cmds[ncmd].t = t;
        if (!strcmp(k, "key")) { sscanf(line, "%*u %*s %x %d", &x, &y); cmds[ncmd].kind = 0; }
        else if (!strcmp(k, "press")) { sscanf(line, "%*u %*s %x %d", &x, &y); cmds[ncmd].kind = 1; }
        else if (!strcmp(k, "pad")) { sscanf(line, "%*u %*s %d %d", &x, &y); cmds[ncmd].kind = 4; }
        else if (!strcmp(k, "shot")) { sscanf(line, "%*u %*s %255s", a1); strcpy(cmds[ncmd].f, a1); cmds[ncmd].kind = 2; }
        else cmds[ncmd].kind = 3;
        cmds[ncmd].a = x; cmds[ncmd].b = y;
        ncmd++;
    }
    if (argc > 3) sndlog = fopen(argv[3], "w");
    comic_run();
    if (sndlog) fclose(sndlog);
    return 0;
}
