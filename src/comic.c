/*
 * Native engine for "The Adventures of Captain Comic" (Revision 5).
 *
 * This is a re-implementation of the game logic of COMIC.EXE (1991, Michael
 * A. Denio) in portable C. It contains no game assets: graphics, sounds,
 * music, level layouts and text are all read at runtime from the original
 * game files (COMIC.EXE, *.TT2, *.PT, *.SHP, SYS00x.EGA).
 *
 * Memory model: the original data segment is mirrored in DS[] at the same
 * offsets, and EGA video memory is emulated as four 64 KiB bit planes, so
 * game state and rendering behave exactly like the DOS program.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <ctype.h>
#include "platform.h"
#include "font8x8_basic.h"
#include "font8x8_ext_latin.h"
#include "font8x8_extra.h"
#include "lang.h"
#include <time.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* Memory                                                              */
/* ------------------------------------------------------------------ */
#define IMG_MAX   0x30000
#define DS_BASE   0x2740          /* data segment 0x274 in the load image */
#define LVL_BASE  0xd6b0          /* segment 0xfdf as DS offset            */

static uint8_t  IMG[IMG_MAX];     /* unpacked load image */
static uint32_t IMGLEN;
static uint8_t  DS[0x10000];
static uint8_t  VR[4][0x10000];   /* EGA planes */
static uint8_t  PAL[16];
static uint16_t vstart;
static char     gamedir[1024];

static uint16_t W(uint16_t a) { return (uint16_t)(DS[a] | (DS[(uint16_t)(a + 1)] << 8)); }
static void     SW(uint16_t a, uint16_t v) { DS[a] = (uint8_t)v; DS[(uint16_t)(a + 1)] = (uint8_t)(v >> 8); }

/* Game variables (data segment offsets of the original) */
#define V_SRCLEVEL  DS[0x3e]
#define V_SRCSTAGE  DS[0x3f]
#define V_LEVEL     DS[0x40]
#define V_STAGE     DS[0x41]
#define V_Y         DS[0x42]
#define V_X         DS[0x43]
#define A_CAM       0x44
#define V_LIVES     DS[0x46]
#define V_HP        DS[0x47]
#define V_FBCOUNT   DS[0x48]
#define V_FBMETER   DS[0x49]
#define V_JUMPPOW   DS[0x4a]
#define V_CORK      DS[0x4b]
#define V_DOORKEY   DS[0x4c]
#define V_LANTERN   DS[0x4d]
#define V_WAND      DS[0x4e]
#define V_TREASURE  DS[0x4f]
#define A_SCORE     0x50
#define V_LIFECTR   DS[0x53]
#define A_COLLECTED 0x54
#define A_TILEHDR   0x0c40
#define A_TILES     0x0c44
#define A_MAPPTR    0x4c44
#define A_STAGEPTR  0x5b52
#define A_ENEMIES   0x5b54
#define A_SHPFRAMES 0x5b84
#define A_SHPTABLES 0x7488
#define A_LEVELBUF  0x74d8
#define A_DOORTILES 0x7510
#define A_STARTPOS  0x75b3
#define A_COMICSPR  0x75c0
#define A_DOORPOS   0xd2d0
#define A_TELE      0xd2d2
#define A_PAGE      0xd3f0
#define V_WALK      DS[0xd3f2]
#define V_AIR       DS[0xd3f3]
#define V_TELE      DS[0xd3f4]
#define V_MOM       DS[0xd3f5]
#define V_VY        DS[0xd3f6]
#define V_PUSH      DS[0xd3f7]
#define V_JCNT      DS[0xd3f8]
#define V_FACING    DS[0xd3fa]
#define V_ANIM      DS[0xd3fb]
#define V_RECHARGE  DS[0xd3fc]
#define V_WINTIMER  DS[0xd3fd]
#define V_FIRERATE  DS[0xd3fe]
#define V_SPAWNDLY  DS[0xd440]
#define V_SPAWNOFS  DS[0xd441]
#define V_SPAWNED   DS[0xd442]
#define V_DYING     DS[0xd443]
#define A_FIREBALLS 0xd450
#define V_ITEMBLINK DS[0xd490]

/* Sounds (data segment pointers) */
#define S_TITLE   0x0084
#define S_DOOR    0xd2e9
#define S_DEATH   0xd311
#define S_TELE    0xd339
#define S_TALLY   0xd359
#define S_BEAM    0xd365
#define S_GAMEOVER 0xd3c5
#define S_STAGE   0xd3ff
#define S_FALL    0xd41f
#define S_FIRE    0xd46e
#define S_HIT     0xd47a
#define S_HURT    0xd491
#define S_ITEM    0xd4a1
#define S_LIFE    0xd4b5

/* ------------------------------------------------------------------ */
/* "Code segment" state: timer, keyboard, sound                        */
/* ------------------------------------------------------------------ */
static uint8_t  tick_flag, tick_div;
static uint8_t  snd_playing, snd_on = 1, snd_prio;
static uint16_t snd_ptr, snd_cnt;
static int      spk_state, spk_div = 0x1000, spk_sent_state = -1, spk_sent_div = -1;
static int      snd_kind, spk_newnote;
static uint64_t isr_time_us;
static void     spk_flush(uint64_t t);
static uint8_t  k_pause, k_fkey[4], k_door, k_jump, k_tele, k_left, k_right, k_fire;
static uint8_t  keymap[6] = { 0x39, 0x52, 0x4b, 0x4d, 0x38, 0x3a }; /* jump fire left right door teleport */
static uint8_t  lastkey;

#define BIOSQ 32
static struct { int scan, ascii; } biosq[BIOSQ];
static int bq_head, bq_tail;

static uint64_t next_tick_us, last_present_us;
static uint16_t last_vstart = 0xffff;
static int      frame_dirty = 1;
static jmp_buf  quit_jmp;
static uint32_t rgbbuf[320 * 200];

static void timer_isr(void);
static void present(void);

/* ---- smooth rendering: display lists of what was drawn into each page ---- */
typedef struct { uint16_t si, bp; uint8_t rows; int y, xw, id; } SprOp;
typedef struct { int valid, cam, n; unsigned gen; SprOp op[64]; } DList;
static unsigned map_gen;   /* bumped whenever the off-screen map is redrawn */
/* parallax (port addition): which map pixels are open sky, per page what it was drawn with */
static uint8_t  sky[160][2048];
static uint8_t  fgstar[160][2048];   /* original star pixels (colour+1) that move to the back */
static uint8_t  bgstar[160][1024];   /* the same stars, re-spread on the slow layer (colour+1) */
#define STAR_F 0.30                  /* star / cloud layer speed relative to the world */
static uint8_t  smallobj[160][2048]; /* moon / base: pixels of the small stars (go to the dot layer) */
static uint8_t  dotlayer[160][512];  /* moon / base: the small stars, slowest layer (colour+1) */
#define DOT_F 0.15
/* castle: landscape windows. Each window's picture becomes its own layer that
 * drifts slower than the walls and repeats mirrored, so it never ends. */
#define WIN_F 0.40
#define WIN_MAX 16
static int      nwin, win[WIN_MAX][4];          /* x0, y0, w, h */
static uint8_t  winpic[WIN_MAX][120][320];      /* far part: sky, clouds, mountains */
static uint8_t  winnear[WIN_MAX][120][320];     /* near part: trees, shore, water (colour+1, 0 = see-through) */
#define WIN_NEAR_F 0.70
static int opt_moonhills = 0;        /* moon hills on their own layer (switched off) */
#define HILL_F 0.75                 /* moon hills */
static int      hseg[64][2], nhseg;  /* moon: the hills (column ranges) */
static uint8_t  hilltex[16][16];
static uint8_t  htop[2048];          /* moon: highest hill pixel per column (160 = none) */
#define FAR_F  0.50                  /* lake: mountains, trees and shore */
static uint8_t  farmask[160][2048];  /* lake: map pixels that belong to the far scenery */
static uint8_t  farlayer[160][1184]; /* the far scenery, column by column (colour+1, 0 = sky) */
static int      far_rows, far_water;  /* far_water: first pixel row of the water line */
static int      sky_color = -1, sky_bottom;
static unsigned sky_gen = ~0u;
static int      page_cam[2], page_overlay[2] = { 1, 1 };
static unsigned page_gen[2];
static int      page_menu[2];    /* the pause menu box is drawn on this page */
static int      render_campx, smooth_used;
static int      opt_parallax = 1;
static DList    dl[2], shown, prevshown, prev2shown;
static uint64_t shown_t, tick_time_us;
static int      draw_id;
static int      opt_smooth = 1, opt_volume = 5, opt_modern = 1, opt_crt = 0, opt_full = 0, opt_modsnd = 1;
static int      jump_edge, jump_buf, coyote;  /* modern jump state (port addition) */

static int page_index(uint16_t pg) { return pg == 0 ? 0 : (pg == 0x2000 ? 1 : -1); }
static void dl_invalidate_page(uint16_t pg) { int i = page_index(pg); if (i >= 0) dl[i].valid = 0; }
static int game_paused_menu(void) { int pi = page_index(vstart); return pi >= 0 && page_menu[pi]; }
static void dl_invalidate_all(void) { dl[0].valid = dl[1].valid = 0; }

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */
static FILE *open_game_file(const char *name, const char *mode)
{
    char path[1200], n[64];
    size_t i, l = strlen(name);
    FILE *f;
    if (l >= sizeof n) return NULL;
    snprintf(path, sizeof path, "%s/%s", gamedir, name);
    if ((f = fopen(path, mode))) return f;
    for (i = 0; i <= l; i++) n[i] = (char)toupper((unsigned char)name[i]);
    snprintf(path, sizeof path, "%s/%s", gamedir, n);
    if ((f = fopen(path, mode))) return f;
    for (i = 0; i <= l; i++) n[i] = (char)tolower((unsigned char)name[i]);
    snprintf(path, sizeof path, "%s/%s", gamedir, n);
    if ((f = fopen(path, mode))) return f;
    if (mode[0] == 'w') { /* create in canonical case */
        snprintf(path, sizeof path, "%s/%s", gamedir, name);
        return fopen(path, mode);
    }
    return NULL;
}

static void fatal_exit(void) { longjmp(quit_jmp, 2); }

/* read a file into DS at addr (DOS read: up to max bytes) */
static int read_into_ds(const char *name, uint16_t addr, uint16_t max)
{
    FILE *f = open_game_file(name, "rb");
    uint8_t tmp[0x8000];
    size_t n, i;
    if (!f) return 0;
    n = fread(tmp, 1, max > sizeof tmp ? sizeof tmp : max, f);
    fclose(f);
    for (i = 0; i < n; i++) DS[(uint16_t)(addr + i)] = tmp[i];
    return 1;
}

static void ds_string(uint16_t addr, char *out, int max)
{
    int i;
    for (i = 0; i < max - 1 && DS[(uint16_t)(addr + i)]; i++) out[i] = (char)DS[(uint16_t)(addr + i)];
    out[i] = 0;
    /* level file names are space padded */
    while (i > 0 && out[i - 1] == ' ') out[--i] = 0;
}

/* ------------------------------------------------------------------ */
/* EXEPACK unpacker                                                    */
/* ------------------------------------------------------------------ */
static int unpack_exe(const uint8_t *d, uint32_t len, char *err, int errlen)
{
    uint32_t hdr, eh, src, dst, destlen, skip, pk_end;
    uint16_t cs, f[9];
    int i;
    if (len < 0x40 || d[0] != 'M' || d[1] != 'Z') { snprintf(err, errlen, "COMIC.EXE is not a DOS executable."); return 0; }
    hdr = (uint32_t)(d[8] | d[9] << 8) * 16;
    cs  = (uint16_t)(d[0x16] | d[0x17] << 8);
    eh  = hdr + (uint32_t)cs * 16;
    if (eh + 18 > len) { snprintf(err, errlen, "COMIC.EXE: unexpected layout."); return 0; }
    for (i = 0; i < 9; i++) f[i] = (uint16_t)(d[eh + 2 * i] | d[eh + 2 * i + 1] << 8);
    if (f[8] == 0x4252) { destlen = f[6]; skip = f[7]; }
    else if (f[7] == 0x4252) { destlen = f[6]; skip = 1; }
    else { snprintf(err, errlen, "COMIC.EXE is not EXEPACK compressed (unknown revision?)."); return 0; }
    if (destlen * 16 > IMG_MAX) { snprintf(err, errlen, "COMIC.EXE: image too large."); return 0; }
    memset(IMG, 0, sizeof IMG);
    pk_end = (uint32_t)cs * 16 - (skip - 1) * 16;
    if (pk_end > destlen * 16) { snprintf(err, errlen, "COMIC.EXE: bad EXEPACK header."); return 0; }
    memcpy(IMG, d + hdr, pk_end);
    src = pk_end - 1;
    dst = destlen * 16 - 1;
    while (src > 0 && IMG[src] == 0xff) src--;
    for (;;) {
        uint8_t cmd;
        uint16_t n;
        if (src < 3) { snprintf(err, errlen, "COMIC.EXE: corrupt packed data."); return 0; }
        cmd = IMG[src--];
        n = (uint16_t)(IMG[src] << 8 | IMG[src - 1]);
        src -= 2;
        if ((cmd & 0xfe) == 0xb0) {
            uint8_t v = IMG[src--];
            while (n--) { if (dst == 0xffffffffu) goto bad; IMG[dst--] = v; }
        } else if ((cmd & 0xfe) == 0xb2) {
            while (n--) { if (dst == 0xffffffffu) goto bad; IMG[dst--] = IMG[src--]; }
        } else goto bad;
        if (cmd & 1) break;
    }
    IMGLEN = destlen * 16;
    return 1;
bad:
    snprintf(err, errlen, "COMIC.EXE: corrupt packed data.");
    return 0;
}

int comic_init(const char *dir, char *err, int errlen)
{
    FILE *f;
    static uint8_t buf[0x20000];
    size_t n;
    snprintf(gamedir, sizeof gamedir, "%s", dir && *dir ? dir : ".");
    f = open_game_file("COMIC.EXE", "rb");
    if (!f) {
        snprintf(err, errlen, "COMIC.EXE was not found in:\n%s\n\nPlease copy the original game files "
                 "(COMIC.EXE, *.TT2, *.PT, *.SHP, SYS00*.EGA) into this folder.", gamedir);
        return 0;
    }
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (!unpack_exe(buf, (uint32_t)n, err, errlen)) return 0;
    if (IMGLEN < DS_BASE + 0xd800 || memcmp(IMG + DS_BASE + LVL_BASE, "lake.tt2", 8) != 0 ||
        memcmp(IMG + DS_BASE + 0xbda, "sys000.ega", 10) != 0) {
        snprintf(err, errlen, "This COMIC.EXE is not Revision 5 of Captain Comic.\n"
                 "The port currently supports Revision 5 (7/10/1991) only.");
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Sound (int 3 handler) and timer (int 8 handler)                     */
/* ------------------------------------------------------------------ */
static int snd_cmd(int al, uint16_t bx, int cl)
{
    switch (al) {
    case 0: snd_on = 1; spk_state = 0; break;
    case 1:
        if ((int8_t)snd_prio > (int8_t)cl) break;
        snd_prio = (uint8_t)cl; snd_playing = 1; snd_ptr = bx; snd_cnt = 1;
        snd_kind = bx == S_TITLE;
        break;
    case 2: snd_on = 0; spk_state = 0; break;
    case 3: snd_playing = 0; snd_prio = 0; spk_state = 0; break;
    case 4: return snd_playing;
    }
    spk_flush(0);
    return 0;
}
static void play(uint16_t snd, int prio) { snd_cmd(1, snd, prio); }

static void timer_isr(void)
{
    uint8_t al = (uint8_t)(tick_div + 1);
    if (al >= 2) {
        tick_flag = 1;
        tick_time_us = next_tick_us;
        if (k_fkey[0] == 1) snd_cmd(0, 0, 0);
        if (k_fkey[1] == 1) snd_cmd(2, 0, 0);
        al = 0;
    }
    tick_div = al;
    if (snd_playing == 1) {
        uint16_t fr;
        snd_cnt--;
        if ((int16_t)snd_cnt > 0) return;
        fr = W(snd_ptr); snd_ptr += 2;
        if (fr == 0) { snd_playing = 0; snd_prio = 0; spk_state = 0; return; }
        spk_state = 0;
        spk_div = fr;
        snd_cnt = W(snd_ptr); snd_ptr += 2;
        if (snd_on == 1) spk_state = 1;
        spk_newnote = 1;
    } else {
        spk_state = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Keyboard (int 9 handler) and BIOS buffer                            */
/* ------------------------------------------------------------------ */
/* keyboard and gamepad are combined: an action is held if either holds it */
static uint8_t kb_act[PAD_NUM], pad_act[PAD_NUM];
/* gamepad: bit masks of buttons per action (XInput bit numbers) */
#define PB(n) (1u << (n))
enum { PB_UP = 0, PB_DOWN = 1, PB_LEFT = 2, PB_RIGHT = 3, PB_START = 4, PB_BACK = 5, PB_LS = 6, PB_RS = 7,
       PB_LB = 8, PB_RB = 9, PB_LT = 10, PB_RT = 11, PB_A = 12, PB_B = 13, PB_X = 14, PB_Y = 15 };
/* order: jump fire left right door teleport */
static const unsigned default_padmap[6] = { PB(PB_X) | PB(PB_B), PB(PB_A) | PB(PB_RT), PB(PB_LEFT), PB(PB_RIGHT),
                                            PB(PB_UP), PB(PB_Y) | PB(PB_DOWN) };
static unsigned padmap[6] = { PB(PB_X) | PB(PB_B), PB(PB_A) | PB(PB_RT), PB(PB_LEFT), PB(PB_RIGHT),
                              PB(PB_UP), PB(PB_Y) | PB(PB_DOWN) };
static unsigned pad_buttons;
static int last_padbtn = -1;

static void refresh_actions(void);
static void pad_event(int btn, int down)
{
    int i;
    if (btn < 0 || btn > 15) return;
    if (down) { pad_buttons |= PB(btn); last_padbtn = btn; } else pad_buttons &= ~PB(btn);
    for (i = 0; i < 6; i++) pad_act[i] = (pad_buttons & padmap[i]) != 0;
    pad_act[PAD_MENU] = (pad_buttons & (PB(PB_START) | PB(PB_BACK))) != 0;
    refresh_actions();
}

static void refresh_actions(void)
{
    uint8_t *k[PAD_NUM] = { &k_jump, &k_fire, &k_left, &k_right, &k_door, &k_tele, &k_pause };
    int i;
    for (i = 0; i < PAD_NUM; i++) {
        uint8_t v = (uint8_t)(kb_act[i] | pad_act[i]);
        if (i == PAD_JUMP && v && !k_jump) jump_edge = 1;
        *k[i] = v;
    }
}

static int opt_lang = LANG_EN, lang_chosen;   /* menu language; chosen once at the first start */
#define T(x) (tr_tab[opt_lang][T_##x])
#define MBX 16                       /* menu box: left edge, width, centre, right text edge */
#define MBW 248
#define MCX (MBX + MBW / 2)
#define MRX (MBX + MBW - 8)

/* texts are UTF-8: next code point */
static unsigned u8next(const char **sp)
{
    const unsigned char *s = (const unsigned char *)*sp;
    unsigned c = *s++;
    if (c >= 0xc0 && c < 0xe0 && (*s & 0xc0) == 0x80) { c = (c & 0x1f) << 6 | (*s++ & 0x3f); }
    else if (c >= 0xe0 && c < 0xf0 && (s[0] & 0xc0) == 0x80 && (s[1] & 0xc0) == 0x80) {
        c = (c & 0x0f) << 12 | (s[0] & 0x3f) << 6 | (s[1] & 0x3f); s += 2;
    }
    *sp = (const char *)s;
    return c;
}
static int u8len(const char *s) { int n = 0; while (*s) { u8next(&s); n++; } return n; }
/* the 8x8 picture of a character: ASCII, Latin-1, Polish, Cyrillic */
static const char *glyph(unsigned cp)
{
    static const unsigned short cyr_as_latin[32] = {   /* А..Я: capitals that look like Latin ones */
        'A', 0, 'B', 0, 0, 'E', 0, 0, 0, 0, 'K', 0, 'M', 'H', 'O', 0,
        'P', 'C', 'T', 0, 0, 'X', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    size_t i;
    if (cp < 128) return font8x8_basic[cp];
    if (cp >= 0xa0 && cp <= 0xff) return font8x8_ext_latin[cp - 0xa0];
    if (cp >= 0x0430 && cp <= 0x044f) cp -= 0x20;      /* Cyrillic: small letters drawn as capitals */
    if (cp == 0x0451) cp = 0x0401;
    if (cp >= 0x0410 && cp <= 0x042f && cyr_as_latin[cp - 0x0410]) return font8x8_basic[cyr_as_latin[cp - 0x0410]];
    for (i = 0; i < sizeof font8x8_extra / sizeof font8x8_extra[0]; i++)
        if (font8x8_extra[i].cp == cp) return font8x8_extra[i].g;
    return font8x8_basic['?'];
}
static int dbg_hide;
static uint64_t dbg_show_until;
static int pause_req, game_paused;
static int opt_inflives, opt_iframes, opt_invuln;   /* cheats, all off by default */
static int comic_sx = -1000, comic_sy;
static SprOp comic_op;  /* where Comic was put in the last composed frame */
static int iframe_ticks;               /* game steps of protection left after a hit */   /* P: pause without covering the game */
#define SHOW(n) (!(dbg_hide & (1 << ((n) - 1))))

static void key_event(int code, int down)
{
    uint8_t d = (uint8_t)(down ? 1 : 0);
    int a = -1;
    code &= 0x7f;
    if (down) lastkey = (uint8_t)code;
    if (down && code >= 0x02 && code <= 0x05 && opt_parallax) {   /* keys 1-4: layer check */
        dbg_hide ^= 1 << (code - 0x02);
        dbg_show_until = plat_time_us() + 3000000;
        frame_dirty = 1;
    }
    if (down && code == 0x0b && opt_parallax) {                    /* key 0: all layers on */
        dbg_hide = 0;
        dbg_show_until = plat_time_us() + 3000000;
        frame_dirty = 1;
    }
    if (down && code == 0x19) {                                     /* P: pause */
        int k2, bound = 0;
        for (k2 = 0; k2 < 6; k2++) if (keymap[k2] == 0x19) bound = 1;
        if (!bound) pause_req = 1;
    }
    if (down && code == 0x01 && game_paused) pause_req = 1;       /* Esc also ends the pause */
    if (code == keymap[0]) a = PAD_JUMP;
    else if (code == keymap[1]) a = PAD_FIRE;
    else if (code == keymap[2]) a = PAD_LEFT;
    else if (code == keymap[3]) a = PAD_RIGHT;
    else if (code == keymap[4]) a = PAD_DOOR;
    else if (code == keymap[5]) a = PAD_TELE;
    /* additional default bindings of this port (only if not redefined) */
    else if (code == 0x1d) a = PAD_FIRE;        /* Ctrl        */
    else if (code == 0x48) a = PAD_DOOR;        /* Up arrow    */
    else if (code == 0x50) a = PAD_TELE;        /* Down arrow  */
    else if (code == 0x01) a = PAD_MENU;        /* Esc         */
    else if (code >= 0x3b && code < 0x3f) k_fkey[code - 0x3b] = d;
    if (a >= 0) { kb_act[a] = d; refresh_actions(); }
}

static void bios_flush(void) { bq_head = bq_tail = 0; }

static void process_events(void)
{
    PlatEvent ev;
    while (plat_poll_event(&ev)) {
        if (ev.type == EV_QUIT) longjmp(quit_jmp, 1);
        if (ev.type == EV_SCAN) key_event(ev.scan, ev.down);
        else if (ev.type == EV_PAD) pad_event(ev.scan, ev.down);
        else if (ev.type == EV_BIOS) {
            int nt = (bq_tail + 1) % BIOSQ;
            if (nt != bq_head) { biosq[bq_tail].scan = ev.scan; biosq[bq_tail].ascii = ev.ascii; bq_tail = nt; }
        }
    }
}

/* The idle loop: everything that would happen "in the background" on DOS */
static void idle(void)
{
    uint64_t now;
    process_events();
    now = plat_time_us();
    if (next_tick_us == 0 || now > next_tick_us + 500000) next_tick_us = now;
    while (now >= next_tick_us) {
        isr_time_us = next_tick_us;
        timer_isr();
        spk_flush(isr_time_us);
        next_tick_us += 54925; /* 1193182 / 65536 Hz */
    }
    if (opt_smooth && shown.valid) {
        /* a game step is due right now: let it run first and show its frame,
         * instead of drawing one more stale frame (that caused a small hitch) */
        static uint64_t skipped;
        if (tick_flag && now - tick_time_us < 20000 && skipped != tick_time_us) { skipped = tick_time_us; return; }
        present();
        last_present_us = now;
        plat_wait_vblank();
        return;
    }
    if (vstart != last_vstart || now - last_present_us > 15000) {
        present();
        last_present_us = now;
    }
    plat_sleep_ms(1);
}

#ifdef COMIC_TEST
void (*comic_test_tick)(void);
int comic_test_autokey;
uint8_t *comic_test_ds(void) { return DS; }
uint8_t *comic_test_vram(int p) { return VR[p]; }
uint16_t comic_test_vstart(void) { return vstart; }
uint8_t *comic_test_keys[6] = { &k_jump, &k_fire, &k_left, &k_right, &k_door, &k_tele };
#endif

static int bios_getkey(int *ascii)
{
    int s;
#ifdef COMIC_TEST
    if (comic_test_autokey) { if (ascii) *ascii = 13; return 0x1c; }
#endif
    while (bq_head == bq_tail) idle();
    s = biosq[bq_head].scan;
    if (ascii) *ascii = biosq[bq_head].ascii;
    bq_head = (bq_head + 1) % BIOSQ;
    return s;
}

/* hand speaker changes to the platform, time-stamped (t = 0: now) */
static void spk_flush(uint64_t t)
{
    if (spk_state != spk_sent_state || (spk_state && spk_div != spk_sent_div) || (spk_state && spk_newnote)) {
        plat_speaker(spk_state, spk_div, snd_kind | (spk_newnote ? 2 : 0), t ? t : plat_time_us());
        spk_sent_state = spk_state; spk_sent_div = spk_div;
    }
    spk_newnote = 0;
}

static int bios_trykey(int *scan, int *ascii)
{
    if (bq_head == bq_tail) return 0;
    *scan = biosq[bq_head].scan; *ascii = biosq[bq_head].ascii;
    bq_head = (bq_head + 1) % BIOSQ;
    return 1;
}

/* 0x5ca: wait n game ticks */
static void wait_ticks(int n)
{
    do {
        while (tick_flag != 1) idle();
        tick_flag = 0;
    } while (--n);
}

/* ------------------------------------------------------------------ */
/* EGA emulation                                                       */
/* ------------------------------------------------------------------ */
static const uint8_t default_pal[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17 };

static uint32_t ega_rgb(uint8_t c)
{
    /* 200-line mode: bits 0-2 = B,G,R, bit 4 = intensity */
    int b = (c & 1) ? 0xaa : 0, g = (c & 2) ? 0xaa : 0, r = (c & 4) ? 0xaa : 0;
    if (c & 0x10) { r += 0x55; g += 0x55; b += 0x55; }
    else if ((c & 7) == 6) g = 0x55; /* brown */
    return (uint32_t)(r << 16 | g << 8 | b);
}

static uint8_t idxbuf[320 * 200];
static int apply_parallax(void);
static int game_paused_menu(void);

static int parallax_shown;   /* the last presented frame had the parallax layers */

static int vram_px(uint16_t a, int bit)
{
    return ((VR[0][a] >> bit) & 1) | (((VR[1][a] >> bit) & 1) << 1) |
           (((VR[2][a] >> bit) & 1) << 2) | (((VR[3][a] >> bit) & 1) << 3);
}

/* Draw the viewport again from the display list, with positions interpolated
 * between the previous and the current game tick. Presentation only: the game
 * state and the emulated video memory are not touched. */
/* Position between two game steps.
 * Horizontal: straight line between the steps (direct response).
 * Vertical with "modern jump": a quadratic B-spline over the last three
 * steps. The jump arc in the original changes speed abruptly from step to
 * step; averaging over one step turns it into a round curve (about 4-5x
 * smaller speed jumps) at the cost of ~55 ms visual delay on vertical moves.
 * It is a weighted average, so it never shows a position outside the steps. */
static double interp(double p0, double p1, double p2, int have_p0, double a, int vertical)
{
    if (!vertical || !opt_modern || !have_p0) return p1 + (p2 - p1) * a;
    return 0.5 * (1 - a) * (1 - a) * p0 + (0.5 + a - a * a) * p1 + 0.5 * a * a * p2;
}

static void render_smooth(void)
{
    double a = (double)(plat_time_us() - shown_t) / 109863.0, cam;
    int usep, usepp, campx, r, c, i, j, k, p;
    if (a < 0) a = 0;
    if (a > 1) a = 1;
    usep = prevshown.valid && prevshown.gen == shown.gen && abs(prevshown.cam - shown.cam) <= 3;
    usepp = usep && prev2shown.valid && prev2shown.gen == shown.gen && abs(prev2shown.cam - prevshown.cam) <= 3;
    cam = usep ? interp(prev2shown.cam, prevshown.cam, shown.cam, usepp, a, 0) : shown.cam;
    campx = (int)(cam * 8 + 0.5);
    render_campx = campx;
    for (r = 0; r < 160; r++) {
        uint8_t *o = idxbuf + (8 + r) * 320 + 8;
        for (c = 0; c < 192; c++) {
            int X = campx + c;
            *o++ = (uint8_t)vram_px((uint16_t)(0x4000 + r * 256 + (X >> 3)), 7 - (X & 7));
        }
    }
    comic_sx = -1000;                     /* (only if Comic is drawn in this frame) */
    for (i = 0; i < shown.n; i++) {
        const SprOp *o = &shown.op[i];
        double xf = o->xw, yf = o->y;
        int sx, sy;
        if (usep && o->id) {
            for (j = 0; j < prevshown.n; j++) {
                const SprOp *q = &prevshown.op[j];
                if (q->id == o->id && abs(q->xw - o->xw) <= 4 && abs(q->y - o->y) <= 4) {
                    const SprOp *pp = NULL;
                    if (usepp)
                        for (k = 0; k < prev2shown.n; k++)
                            if (prev2shown.op[k].id == o->id && abs(prev2shown.op[k].xw - q->xw) <= 4 &&
                                abs(prev2shown.op[k].y - q->y) <= 4) { pp = &prev2shown.op[k]; break; }
                    xf = interp(pp ? pp->xw : 0, q->xw, o->xw, pp != NULL, a, 0);
                    yf = interp(pp ? pp->y : 0, q->y, o->y, pp != NULL, a, 1);
                    break;
                }
            }
        }
        /* exact original placement, plus the interpolation offset */
        sx = (uint8_t)(o->xw - shown.cam) * 8 + 8 + (int)((xf - o->xw - (cam - shown.cam)) * 8 + (xf >= o->xw ? 0.5 : -0.5));
        sy = o->y * 8 + 8 + (int)((yf - o->y) * 8 + (yf >= o->y ? 0.5 : -0.5));
        if (o->id == 1) { comic_sx = sx; comic_sy = sy; comic_op = *o; }
        for (r = 0; r < o->rows; r++) {
            int Y = sy + r;
            if (Y < 8 || Y >= 168) continue;
            for (c = 0; c < 16; c++) {
                int X = sx + c, bit = 7 - (c & 7), res = 0, bg;
                int mb = (DS[(uint16_t)(o->bp + r * 2 + (c >> 3))] >> bit) & 1;
                if (X < 8 || X >= 200) continue;
                bg = idxbuf[Y * 320 + X];
                for (p = 0; p < 4; p++) {
                    int db = (DS[(uint16_t)(o->si + p * o->rows * 2 + r * 2 + (c >> 3))] >> bit) & 1;
                    res |= ((((bg >> p) & 1) & mb) | db) << p;
                }
                idxbuf[Y * 320 + X] = (uint8_t)res;
            }
        }
    }
}

static void present(void)
{
    uint32_t lut[16];
    int x, y, i;
    for (i = 0; i < 16; i++) lut[i] = ega_rgb(PAL[i]);
    for (y = 0; y < 200; y++) {
        uint16_t a = (uint16_t)(vstart + y * 40);
        for (x = 0; x < 40; x++, a++) {
            uint8_t *o = idxbuf + y * 320 + x * 8;
            int bit;
            for (bit = 7; bit >= 0; bit--) *o++ = (uint8_t)vram_px(a, bit);
        }
    }
    smooth_used = 0;
    {   /* Section change with parallax: until the game has drawn the first picture of
         * the new section, the page still holds the old one without the parallax
         * layers. Keep showing the last frame instead (at most 0.3 s). */
        static uint64_t freeze_t;
        int pi = page_index(vstart);
        uint64_t now = plat_time_us();
        if (opt_parallax && parallax_shown && pi >= 0 && !page_overlay[pi] && page_gen[pi] != map_gen) {
            if (!freeze_t) freeze_t = now;
            if (now - freeze_t < 300000) { last_vstart = vstart; frame_dirty = 0; return; }
        } else freeze_t = 0;
    }
    if (opt_smooth && shown.valid && shown.gen == map_gen && page_index(vstart) >= 0) { render_smooth(); smooth_used = 1; }
    if (!smooth_used) {      /* Comic's place on the page as the game drew it */
        int pi2 = page_index(vstart), k;
        comic_sx = -1000;
        if (pi2 >= 0 && dl[pi2].valid)
            for (k = 0; k < dl[pi2].n; k++)
                if (dl[pi2].op[k].id == 1) {
                    comic_op = dl[pi2].op[k];
                    comic_sx = (uint8_t)(comic_op.xw - dl[pi2].cam) * 8 + 8; comic_sy = comic_op.y * 8 + 8;
                }
    }
    parallax_shown = apply_parallax();
    if (opt_iframes && iframe_ticks > 0 && !V_DYING && comic_sx > -1000 && !game_paused_menu()) {
        /* protection after a hit: an outline around Comic, blinking red / yellow */
        static uint8_t m[36][20];          /* the sprite's shape, 2 pixels of margin */
        int r, c;
        memset(m, 0, sizeof m);
        for (r = 0; r < comic_op.rows && r < 32; r++)
            for (c = 0; c < 16; c++)
                m[r + 2][c + 2] = !((DS[(uint16_t)(comic_op.bp + r * 2 + (c >> 3))] >> (7 - (c & 7))) & 1);
        for (r = -1; r <= 32; r++)
            for (c = -1; c <= 16; c++) {
                int X = comic_sx + c, Y = comic_sy + r;
                if (X < 8 || X >= 200 || Y < 8 || Y >= 168) continue;
                if (!m[r + 2][c + 2] && (m[r + 2][c + 1] || m[r + 2][c + 3] || m[r + 1][c + 2] || m[r + 3][c + 2]))
                    idxbuf[Y * 320 + X] = (uint8_t)((plat_time_us() / 150000) & 1 ? 12 : 14);   /* red / yellow */
            }
    }
    if (parallax_shown && (dbg_hide || plat_time_us() < dbg_show_until)) {
        /* layer check: which layers are shown (number) or hidden (-) */
        static const signed char nm[8][4] = {
            { T_L_FRONT, T_L_MOUNTAINS, T_L_CLOUDS, -1 }, { T_L_FRONT, -1, T_L_STARS, -1 }, { T_L_FRONT, -1, T_L_PLANETS, T_L_STARS },
            { T_L_FRONT, -1, T_L_PLANETS, T_L_STARS }, { -1, -1, -1, -1 }, { T_L_FRONT, T_L_WINDOW, -1, -1 }, { T_L_FRONT, -1, -1, T_L_STARS } };
        char line[5][48];
        int k, x, y, b, row;
        for (k = 0; k < 4; k++) {
            const char *n = V_LEVEL < 7 && nm[V_LEVEL][k] >= 0 ? tr_tab[opt_lang][nm[V_LEVEL][k]] : "";
            if (!*n) { line[k][0] = 0; continue; }
            snprintf(line[k], sizeof line[k], "%c %s", SHOW(k + 1) ? '1' + k : '-', n);
        }
        snprintf(line[4], sizeof line[4], "%s %d", tr_tab[opt_lang][T_LV0 + (V_LEVEL & 7)], V_STAGE + 1);
        for (k = 0, row = 0; k < 5; k++) {
            const char *t = line[(k + 4) % 5];
            if (!*t) continue;
            for (y = 0; y < 9; y++) for (x = 0; x < 8 * u8len(t) + 2; x++) idxbuf[(9 + row * 9 + y) * 320 + 9 + x] = 0;
            for (x = 0; *t; x++) {
                const char *g = glyph(u8next(&t));
                for (y = 0; y < 8; y++)
                    for (b = 0; b < 8; b++)
                        if (g[y] & (1 << b))
                            idxbuf[(10 + row * 9 + y) * 320 + 10 + x * 8 + b] = (uint8_t)(k == 0 ? 14 : SHOW(k) ? 15 : 8);
            }
            row++;
        }
    }
    if (game_paused) {   /* "PAUSE" in the top frame border, the playfield stays visible */
        const char *t = T(PAUSED);
        int x, y, b;
        for (y = 0; y < 8; y++) for (x = 0; x < u8len(t) * 7 + 4; x++) idxbuf[y * 320 + 8 + x] = 0;
        for (x = 0; *t; x++) {
            const char *g = glyph(u8next(&t));
            for (y = 0; y < 8; y++)
                for (b = 0; b < 7; b++)
                    if (g[y] & (1 << b)) idxbuf[y * 320 + 10 + x * 7 + b] = 14;
        }
    }
    for (i = 0; i < 64000; i++) rgbbuf[i] = lut[idxbuf[i]];
    plat_present(rgbbuf);
    last_vstart = vstart;
    frame_dirty = 0;
}

static void set_mode_d(void)
{
    dl_invalidate_all();
    page_overlay[0] = page_overlay[1] = 1;
    memset(VR, 0, sizeof VR);
    memcpy(PAL, default_pal, 16);
    vstart = 0;
    frame_dirty = 1;
}
static void set_pal(int idx, int val) { PAL[idx & 15] = (uint8_t)val; frame_dirty = 1; }
static void set_start(uint16_t s)
{
    int i = page_index(s);
    vstart = s;
    prev2shown = prevshown;
    prevshown = shown;
    if (i >= 0 && dl[i].valid) shown = dl[i]; else shown.valid = 0;
    {   /* interpolate on the regular game clock, not on when we got to draw */
        uint64_t now = plat_time_us();
        shown_t = (tick_time_us && now >= tick_time_us && now - tick_time_us < 60000) ? tick_time_us : now;
        frame_dirty = 1;
        present();
        last_present_us = now;
    }
}

/* 0xa52: load an RLE .EGA picture to offset di of all four planes */
static void load_ega(uint16_t name_addr, uint16_t di)
{
    char name[32];
    static uint8_t buf[0x8000];
    FILE *f;
    size_t n;
    uint16_t si, size;
    int p;
    dl_invalidate_all();
    page_overlay[0] = page_overlay[1] = 1;
    ds_string(name_addr, name, sizeof name);
    f = open_game_file(name, "rb");
    if (!f) fatal_exit();
    n = fread(buf, 1, 0x7fff, f);
    fclose(f);
    memset(buf + n, 0, sizeof buf - n);
    size = (uint16_t)(buf[0] | buf[1] << 8);
    si = 2;
    for (p = 0; p < 4; p++) {
        uint16_t d = di;
        do {
            uint8_t b = buf[si++ & 0x7fff];
            if (b & 0x80) {
                uint8_t v = buf[si++ & 0x7fff];
                b &= 0x7f;
                while (b--) VR[p][d++] = v;
            } else {
                while (b--) VR[p][d++] = buf[si++ & 0x7fff];
            }
        } while ((int16_t)(uint16_t)(d - di) < (int16_t)size);
    }
    frame_dirty = 1;
}

/* 0x52a / 0x543: palette fade used on title screens */
static void pal_black(void) { set_pal(2, 0); set_pal(10, 0); set_pal(12, 0); }
static void pal_fadein(void)
{
    set_pal(2, 0x18); set_pal(10, 0x18); set_pal(12, 0x18); wait_ticks(1);
    set_pal(2, 0x07); set_pal(10, 0x07); set_pal(12, 0x07); wait_ticks(1);
    set_pal(2, 0x07); set_pal(10, 0x1f); set_pal(12, 0x1f); wait_ticks(1);
    set_pal(2, 0x02); set_pal(10, 0x1a); set_pal(12, 0x1f); wait_ticks(1);
    set_pal(12, 0x1c); wait_ticks(1);
}

/* ------------------------------------------------------------------ */
/* Drawing primitives (all operate on emulated EGA memory)             */
/* ------------------------------------------------------------------ */
static uint16_t screen_addr(uint8_t y, uint8_t xs)
{
    return (uint16_t)(W(A_PAGE) + 0x141 + (uint16_t)y * 320 + xs);
}

/* 0xf8f per plane, 0xf0b: masked sprite, 16 px wide, `rows` high */
static void draw_sprite(uint16_t si, uint16_t bp, int rows, uint8_t y, uint8_t xs)
{
    uint16_t di = screen_addr(y, xs);
    int p, r, pi = page_index(W(A_PAGE));
    if (pi >= 0 && dl[pi].valid && dl[pi].n < 64) {
        SprOp *o = &dl[pi].op[dl[pi].n++];
        o->si = si; o->bp = bp; o->rows = (uint8_t)rows; o->y = y;
        o->xw = (uint8_t)(xs + DS[A_CAM]); o->id = draw_id;
    }
    draw_id = 0;
    for (p = 0; p < 4; p++) {
        uint16_t d = di, m = bp;
        for (r = 0; r < rows; r++) {
            VR[p][d] &= DS[m];
            VR[p][(uint16_t)(d + 1)] &= DS[(uint16_t)(m + 1)];
            VR[p][d] |= DS[si];
            VR[p][(uint16_t)(d + 1)] |= DS[(uint16_t)(si + 1)];
            si += 2; m += 2; d += 40;
        }
    }
}

/* 0xe94: copy the visible part of the pre-rendered map to the draw page */
static void draw_map(void)
{
    uint16_t si0 = (uint16_t)(0x4000 + W(A_CAM)), di0 = (uint16_t)(W(A_PAGE) + 0x141);
    int p, r, c, pi = page_index(W(A_PAGE));
    if (pi >= 0) { dl[pi].valid = 1; dl[pi].cam = W(A_CAM); dl[pi].n = 0; dl[pi].gen = map_gen;
                   page_cam[pi] = W(A_CAM); page_gen[pi] = map_gen; page_overlay[pi] = 0; page_menu[pi] = 0; }
    for (p = 0; p < 4; p++) {
        uint16_t si = si0, di = di0;
        for (r = 0; r < 160; r++) {
            for (c = 0; c < 24; c++) VR[p][(uint16_t)(di + c)] = VR[p][(uint16_t)(si + c)];
            si += 256; di += 40;
        }
    }
    frame_dirty = 1;
}

/* ---- parallax: find open sky (flood fill from the top edge) ---- */
static int map_px(int x, int y)
{
    uint16_t a = (uint16_t)(0x4000 + y * 256 + (x >> 3));
    int bit = 7 - (x & 7);
    return ((VR[0][a] >> bit) & 1) | (((VR[1][a] >> bit) & 1) << 1) |
           (((VR[2][a] >> bit) & 1) << 2) | (((VR[3][a] >> bit) & 1) << 3);
}
static void compute_sky(void)
{
    static int queue[160 * 2048];
    static uint8_t col[160][2048], ok[160][2048];
    int qh = 0, qt = 0, x, y, cnt;
    uint16_t map = W(A_MAPPTR);
    memset(sky, 0, sizeof sky);
    sky_gen = map_gen;
    /* only the outdoor levels have a sky: lake (light blue), forest and space (black);
     * in the moon base the space behind the windows */
    sky_color = V_LEVEL == 0 ? 11 : (V_LEVEL >= 1 && V_LEVEL <= 3) || (V_LEVEL == 6 && V_LANTERN == 1) ? 0 : -1;   /* castle: night sky in the windows (without the lantern it is all dark) */
    nwin = 0;
    if (sky_color < 0) {
        /* castle windows: a run of light blue sky; the window reaches from the top
         * of the sky down to the frame (a row that is nearly all grey) */
        static uint8_t seenw[160][2048];
        memset(seenw, 0, sizeof seenw);
        for (y = 0; y < 160 && nwin < WIN_MAX; y++)
            for (x = 0; x < 2048 && nwin < WIN_MAX; x++) {
                int x0, x1, y0 = y, y1, yy, xx, w, h, k, n2 = 0, sy1 = y;
                if (seenw[y][x] || map_px(x, y) != 11) continue;
                /* the whole sky of this window (around clouds and mountain tops) */
                x0 = x1 = x;
                seenw[y][x] = 1; queue[n2++] = y * 2048 + x;
                for (k = 0; k < n2; k++) {
                    int cy = queue[k] / 2048, cx = queue[k] % 2048, d;
                    if (cx < x0) x0 = cx;
                    if (cx > x1) x1 = cx;
                    if (cy > sy1) sy1 = cy;
                    for (d = 0; d < 4; d++) {
                        int ny = cy + (d == 0) - (d == 1), nx = cx + (d == 2) - (d == 3);
                        if (ny < 0 || ny >= 160 || nx < 0 || nx >= 2048 || seenw[ny][nx] || map_px(nx, ny) != 11) continue;
                        seenw[ny][nx] = 1; queue[n2++] = ny * 2048 + nx;
                    }
                }
                if (x1 - x0 < 24 || n2 < 200) continue;
                /* mountains may reach the top edge: go sideways to the frame
                 * (black line / light grey), then join with a window already found */
                while (x0 > 0 && map_px(x0 - 1, y0) != 0 && map_px(x0 - 1, y0) != 7 && map_px(x0 - 1, y0) != 15) x0--;
                while (x1 < 2047 && map_px(x1 + 1, y0) != 0 && map_px(x1 + 1, y0) != 7 && map_px(x1 + 1, y0) != 15) x1++;
                {
                    int dup = 0;
                    for (k = 0; k < nwin; k++) if (win[k][1] == y0 && x0 <= win[k][0] + win[k][2] && x1 >= win[k][0]) dup = 1;
                    if (dup) continue;
                }
                for (y1 = sy1 + 1; y1 < 160; y1++) {
                    int grey = 0;
                    for (xx = x0; xx <= x1; xx++) { int c = map_px(xx, y1); grey += c == 7 || c == 8 || c == 15; }
                    if (grey * 10 >= (x1 - x0 + 1) * 9) break;
                }
                w = x1 - x0 + 1; h = y1 - y0;
                if (h < 12 || w > 320 || h > 120) continue;
                k = nwin++;
                win[k][0] = x0; win[k][1] = y0; win[k][2] = w; win[k][3] = h;
                for (yy = 0; yy < h; yy++)
                    for (xx = 0; xx < w; xx++) winpic[k][yy][xx] = (uint8_t)map_px(x0 + xx, y0 + yy);
                /* the trees (green) and everything below them go on a nearer layer;
                 * behind them the mountain simply goes on downwards */
                memset(winnear[k], 0, sizeof winnear[k]);
                {
                    int gtop = -1, gbot = -1;
                    for (yy = 0; yy < h; yy++)
                        for (xx = 0; xx < w; xx++) {
                            int c = winpic[k][yy][xx];
                            if (c == 2 || c == 10) { if (gtop < 0) gtop = yy; gbot = yy; }
                        }
                    if (gtop >= 0) {
                        for (yy = gtop; yy < h; yy++)
                            for (xx = 0; xx < w; xx++) {
                                int c = winpic[k][yy][xx];
                                if (yy > gbot || c == 2 || c == 10 || (c == 6 && yy > gtop)) {   /* (trunks: brown) */
                                    winnear[k][yy][xx] = (uint8_t)(c + 1);
                                    winpic[k][yy][xx] = yy > 0 ? winpic[k][yy - 1][xx] : (uint8_t)c;
                                }
                            }
                    }
                }
            }
        return;
    }
    for (y = 0; y < 160; y++)
        for (x = 0; x < 2048; x++)
            /* at the lake, sky pixels inside walkable tiles (above and below the
             * stone walkways) are sky too; elsewhere only passable tiles count */
            col[y][x] = (uint8_t)(map_px(x, y) == sky_color && (sky_color == 11 ||
                (int8_t)DS[(uint16_t)(map + (y >> 4) * 128 + (x >> 4))] <= (int8_t)DS[A_TILEHDR]));
    /* "open" sky: the pixel is part of at least one 2x2 block of sky. One pixel wide
     * lines (mortar, outlines) are not, so the fill cannot leak into buildings. */
    memset(ok, 0, sizeof ok);
    for (y = 0; y < 159; y++)
        for (x = 0; x < 2047; x++)
            if (col[y][x] && col[y][x + 1] && col[y + 1][x] && col[y + 1][x + 1])
                ok[y][x] = ok[y][x + 1] = ok[y + 1][x] = ok[y + 1][x + 1] = 1;
    for (x = 0; x < 2048; x++) if (ok[0][x]) { sky[0][x] = 1; queue[qt++] = x; }
    while (qh < qt) {
        int v = queue[qh++], px = v & 2047, py = v >> 11, k;
        static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
        for (k = 0; k < 4; k++) {
            int nx = px + dx[k], ny = py + dy[k];
            if (nx < 0 || nx >= 2048 || ny < 0 || ny >= 160) continue;
            if (ok[ny][nx] && !sky[ny][nx]) { sky[ny][nx] = 1; queue[qt++] = ny << 11 | nx; }
        }
    }
    /* Enclosed pockets of open sky (e.g. between tree trunks under the crowns)
     * are sky too, if they are large; small ones like window openings are not. */
    {
        static int comp2[160 * 2048];
        for (y = 0; y < 160; y++)
            for (x = 0; x < 2048; x++) {
                int n = 0, i, k;
                if (!ok[y][x] || sky[y][x] || ok[y][x] == 2) continue;
                ok[y][x] = 2; comp2[n++] = y << 11 | x;
                for (i = 0; i < n; i++) {
                    int px = comp2[i] & 2047, py = comp2[i] >> 11;
                    static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
                    for (k = 0; k < 4; k++) {
                        int nx = px + dx[k], ny = py + dy[k];
                        if (nx < 0 || nx >= 2048 || ny < 0 || ny >= 160) continue;
                        if (ok[ny][nx] == 1 && !sky[ny][nx]) { ok[ny][nx] = 2; comp2[n++] = ny << 11 | nx; }
                    }
                }
                if (V_LEVEL == 6 && n >= 20) {
                    /* castle: a window pane is framed by grey stone; dark gaps in
                     * the bookshelves (books around them) are no windows */
                    int other = 0;
                    for (i = 0; i < n && other < 4; i++) {
                        int px = comp2[i] & 2047, py = comp2[i] >> 11, d;
                        for (d = 0; d < 4; d++) {
                            int nx = px + (d == 0) - (d == 1), ny = py + (d == 2) - (d == 3), cc;
                            if (nx < 0 || nx >= 2048 || ny < 0 || ny >= 160 || ok[ny][nx] == 2) continue;
                            cc = map_px(nx, ny);
                            if (cc != 0 && cc != 7 && cc != 8 && cc != 15) other++;
                        }
                    }
                    if (other >= 4) continue;
                }
                if (n >= (sky_color == 11 ? 8 : V_LEVEL == 3 ? 150 : V_LEVEL == 6 ? 20 : 600)) for (i = 0; i < n; i++)   /* lake: also under the rope bridges */ sky[comp2[i] >> 11][comp2[i] & 2047] = 1;
            }
    }
    /* Objects floating in the sky (stars; clouds at the lake) are taken out of
     * the foreground and spread over the slow layer. An object is a group of
     * non-sky pixels (gaps up to R-1 pixels allowed, so dithered clouds stay in
     * one piece) whose surrounding frame is open sky, and that is small. */
    memset(fgstar, 0, sizeof fgstar);
    memset(bgstar, 0, sizeof bgstar);
    memset(smallobj, 0, sizeof smallobj);
    memset(dotlayer, 0, sizeof dotlayer);
    {
        static uint8_t seen[160][2048];
        static int comp[6000];
        /* lake: clouds; space: also the big glowing stars and the planets; forest: stars */
        /* space: the planets and the galaxy too (dithered, so gaps up to 2 pixels) */
        int R = (sky_color == 11 || V_LEVEL == 2 || V_LEVEL == 3) ? 2 : 1;   /* (castle: 1, the panes are narrow) */
        int maxw = sky_color == 11 ? 48 : (V_LEVEL >= 2 ? 72 : 7), maxh = sky_color == 11 ? 24 : (V_LEVEL >= 2 ? 68 : 7);
        double bigarea = 0;
        int nobj = 0, layerw = (int)(232 * 8 * STAR_F) + 192;
        int keep = sky_color == 11 ? 2 : (V_LEVEL == 3 || V_LEVEL == 6) ? 1 : (2048 + layerw - 1) / layerw;   /* base: few windows, keep all */   /* clouds: thin out less */
        memset(seen, 0, sizeof seen);
        for (y = 1; y < 159; y++)
            for (x = 1; x < 2047; x++) {
                int n = 0, ok2 = 1, x0 = x, x1 = x, y0 = y, y1 = y, i, ddx, ddy;
                if (seen[y][x] || col[y][x] || !sky[y][x - 1]) continue;   /* start at a left edge next to sky */
                if ((int8_t)DS[(uint16_t)(map + (y >> 4) * 128 + (x >> 4))] > (int8_t)DS[A_TILEHDR]) continue;
                comp[n++] = y << 11 | x; seen[y][x] = 1;
                for (i = 0; i < n && ok2; i++) {
                    int cx = comp[i] & 2047, cy = comp[i] >> 11;
                    for (ddy = -R; ddy <= R && ok2; ddy++)
                        for (ddx = -R; ddx <= R; ddx++) {
                            int nx = cx + ddx, ny = cy + ddy;
                            if (nx < 0 || nx >= 2048 || ny < 0 || ny >= 160) continue;   /* edge of the map: open */
                            if (col[ny][nx] || seen[ny][nx]) continue;
                            if ((int8_t)DS[(uint16_t)(map + (ny >> 4) * 128 + (nx >> 4))] > (int8_t)DS[A_TILEHDR]) {
                                /* touching something solid: not floating. Merely near it
                                 * (a planet next to a block): ignore the block. */
                                if (ddx >= -1 && ddx <= 1 && ddy >= -1 && ddy <= 1) { ok2 = 0; break; }
                                continue;
                            }
                            if (n >= 6000) { ok2 = 0; break; }
                            seen[ny][nx] = 1; comp[n++] = ny << 11 | nx;
                            if (nx < x0) x0 = nx;
                            if (nx > x1) x1 = nx;
                            if (ny < y0) y0 = ny;
                            if (ny > y1) y1 = ny;
                            if (x1 - x0 >= maxw || y1 - y0 >= maxh) { ok2 = 0; break; }
                        }
                }
                if (!ok2) continue;
                if (V_LEVEL == 1) {   /* forest: only the grey/white stars, not stray leaf pixels */
                    int bad2 = 0;
                    for (i = 0; i < n && !bad2; i++) {
                        int cc = map_px(comp[i] & 2047, comp[i] >> 11);
                        if (cc != sky_color && cc != 7 && cc != 8 && cc != 15) bad2 = 1;
                    }
                    if (bad2) continue;
                }
                /* the frame around it must be open sky: it really floats */
                {   /* a few other pixels in the frame are fine (the tiny dots of the
                     * star field often sit right next to a planet) */
                    int bad = 0, ring = 2 * (x1 - x0 + 3) + 2 * (y1 - y0 + 1);
#define SKYAT(yy_, xx_) ((yy_) < 0 || (yy_) >= 160 || (xx_) < 0 || (xx_) >= 2048 || sky[yy_][xx_])
                    for (i = x0 - 1; i <= x1 + 1; i++) bad += !SKYAT(y0 - 1, i) + !SKYAT(y1 + 1, i);
                    for (i = y0; i <= y1; i++) bad += !SKYAT(i, x0 - 1) + !SKYAT(i, x1 + 1);
#undef SKYAT
                    if (bad > (ring / 8 > 2 ? ring / 8 : 2)) continue;
                }
                /* take it out of the foreground, gaps inside included */
                {
                    int yy, xx;
                    for (yy = y0; yy <= y1; yy++)
                        for (xx = x0; xx <= x1; xx++)
                            if (!sky[yy][xx]) fgstar[yy][xx] = (uint8_t)(map_px(xx, yy) + 1);
                    /* and put it on the slow layer (thinned, so the density stays the same) */
                    int big = x1 - x0 > 6 || y1 - y0 > 6, put;
                    if (V_LEVEL >= 2 && !big) {   /* coloured (glowing stars): thinned like planets */
                        for (yy = y0; yy <= y1 && !big; yy++)
                            for (xx = x0; xx <= x1; xx++) {
                                int c3 = map_px(xx, yy);
                                if (!sky[yy][xx] && c3 != sky_color && c3 != 7 && c3 != 8 && c3 != 15) { big = 1; break; }
                            }
                    }
                    if (V_LEVEL >= 2) {
                        /* moon and base: small stars go to their own (slowest) layer, built
                         * below; planets and big stars are thinned like the map is squeezed
                         * into the shorter layer, so there are as many on screen as in the
                         * original. The galaxy (largest object) is always kept. */
                        if (!big) {
                            for (yy = y0; yy <= y1; yy++)
                                for (xx = x0; xx <= x1; xx++) if (!sky[yy][xx]) smallobj[yy][xx] = 1;
                            put = 0;
                        } else {
                            /* small stars that happen to lie next to a planet or in the
                             * galaxy's box: grey/white groups of up to 24 pixels with no
                             * contact (8-neighbourhood) to the rest go to the star layer */
                            static uint8_t lab[80][80];
                            static int st2[6400][2];
                            int w = x1 - x0 + 1, hh = y1 - y0 + 1, a2, b2;
                            memset(lab, 0, sizeof lab);
                            for (a2 = 0; a2 < hh && w <= 80 && hh <= 80; a2++)
                                for (b2 = 0; b2 < w; b2++) {
                                    int n2 = 0, h2 = 0, grey = 1, k2;
                                    if (lab[a2][b2] || map_px(x0 + b2, y0 + a2) == sky_color) continue;
                                    lab[a2][b2] = 1; st2[n2][0] = a2; st2[n2][1] = b2; n2++;
                                    while (h2 < n2) {
                                        int cy = st2[h2][0], cx = st2[h2][1], dy, dx, cc = map_px(x0 + cx, y0 + cy);
                                        h2++;
                                        if (cc != 7 && cc != 8 && cc != 15) grey = 0;
                                        for (dy = -1; dy <= 1; dy++)
                                            for (dx = -1; dx <= 1; dx++) {
                                                int ny = cy + dy, nx = cx + dx;
                                                if (ny < 0 || ny >= hh || nx < 0 || nx >= w || lab[ny][nx]) continue;
                                                if (map_px(x0 + nx, y0 + ny) == sky_color) continue;
                                                lab[ny][nx] = 1; st2[n2][0] = ny; st2[n2][1] = nx; n2++;
                                            }
                                    }
                                    if (grey && n2 <= 24)
                                        for (k2 = 0; k2 < n2; k2++) smallobj[y0 + st2[k2][0]][x0 + st2[k2][1]] = 1;
                                }
                            if (x1 - x0 > 40) put = 1;
                            else {   /* by area, so big planets do not pile up */
                                double area = 0;
                                for (yy = y0; yy <= y1; yy++)
                                    for (xx = x0; xx <= x1; xx++) area += !sky[yy][xx] && !smallobj[yy][xx];
                                bigarea += area * layerw / 2048.0;
                                put = bigarea >= area * 0.5;
                                if (put) bigarea -= area;
                            }
                        }
                    } else put = big || nobj++ % keep == 0;
                    if (put) {
                        int nx0 = x0 * layerw / 2048;
                        for (yy = y0; yy <= y1; yy++)
                            for (xx = x0; xx <= x1; xx++) {
                                int c2 = map_px(xx, yy), lx = nx0 + xx - x0;
                                if (c2 != sky_color && lx >= 0 && lx < 1024 && !smallobj[yy][xx]) bgstar[yy][lx] = (uint8_t)(c2 + 1);
                            }
                    }
                }
            }
    }
    if (V_LEVEL >= 2) {
        /* Tiles that float freely almost everywhere (planets) go back also where one
         * happens to touch a block or the ground: same tile, same layer. */
        static int tot[256], done[256], sz[256];
        int tr, tx, yy, xx;
        memset(tot, 0, sizeof tot); memset(done, 0, sizeof done); memset(sz, 0, sizeof sz);
        for (tr = 0; tr < 10; tr++)
            for (tx = 0; tx < 128; tx++) {
                int t = DS[(uint16_t)(map + tr * 128 + tx)], n = 0, m = 0;
                for (yy = tr * 16; yy < tr * 16 + 16; yy++)
                    for (xx = tx * 16; xx < tx * 16 + 16; xx++)
                        if (!sky[yy][xx]) { n++; m += fgstar[yy][xx] != 0; }
                if (n < 3) continue;                 /* (empty sky) */
                tot[t]++; done[t] += m * 10 >= n * 9; sz[t] = n;
            }
        for (tr = 0; tr < 10; tr++)
            for (tx = 0; tx < 128; tx++) {
                int t = DS[(uint16_t)(map + tr * 128 + tx)];
                int n_small_tile;
                if ((int8_t)t > (int8_t)DS[A_TILEHDR] || tot[t] < 2 || done[t] * 2 <= tot[t]) continue;
                n_small_tile = sz[t] < 40;          /* star tile: its stars go to the star layer */
                for (yy = tr * 16; yy < tr * 16 + 16; yy++)
                    for (xx = tx * 16; xx < tx * 16 + 16; xx++)
                        if (!sky[yy][xx] && !fgstar[yy][xx]) {      /* black specks inside too */
                            fgstar[yy][xx] = (uint8_t)(map_px(xx, yy) + 1);
                            if (n_small_tile && map_px(xx, yy) != sky_color) smallobj[yy][xx] = 1;
                        }
            }
    }
    if (V_LEVEL >= 2) {
        /* single dots the first pass missed (within 2 pixels of something else,
         * e.g. just above a hill): every group of at most 24 grey/white pixels that
         * touches nothing else (8-neighbourhood) is a star */
        int yy, xx, tr, tx, by, bx;
        for (yy = 0; yy < 160; yy++)
            for (xx = 0; xx < 2048; xx++) {
                int q[25][2], nq = 0, h = 0, okd = 1, i;
                if (sky[yy][xx] || fgstar[yy][xx] || map_px(xx, yy) == sky_color) continue;
                if (V_LEVEL == 3 || V_LEVEL == 6) {   /* base, castle: only right inside a window (sky beside it) */
                    int k3, near = 0;
                    for (k3 = 0; k3 < 9; k3++) {
                        int y3 = yy + k3 / 3 - 1, x3 = xx + k3 % 3 - 1;
                        if (y3 >= 0 && y3 < 160 && x3 >= 0 && x3 < 2048 && sky[y3][x3]) near = 1;
                    }
                    if (!near) continue;
                }
                q[nq][0] = yy; q[nq][1] = xx; nq++;
                while (h < nq && okd) {
                    int cy = q[h][0], cx = q[h][1], dy, dx, cc = map_px(cx, cy);
                    h++;
                    if ((cc != 7 && cc != 8 && cc != 15) ||
                        (int8_t)DS[(uint16_t)(map + (cy >> 4) * 128 + (cx >> 4))] > (int8_t)DS[A_TILEHDR]) { okd = 0; break; }
                    for (dy = -1; dy <= 1 && okd; dy++)
                        for (dx = -1; dx <= 1; dx++) {
                            int ny = cy + dy, nx = cx + dx, k, dup = 0;
                            if (ny < 0 || ny >= 160 || nx < 0 || nx >= 2048 || sky[ny][nx] ||
                                (V_LEVEL == 2 && map_px(nx, ny) == sky_color)) continue;   /* black next to it: open
                                                     (not in the base: its walls have black details) */
                            if ((int8_t)DS[(uint16_t)(map + (ny >> 4) * 128 + (nx >> 4))] > (int8_t)DS[A_TILEHDR])
                                continue;                                   /* the ground just below */
                            for (k = 0; k < nq; k++) if (q[k][0] == ny && q[k][1] == nx) dup = 1;
                            if (dup) continue;
                            if (fgstar[ny][nx]) continue;            /* part of a star already moved */
                            if (nq >= 24) { okd = 0; break; }   /* up to a sparkle */
                            q[nq][0] = ny; q[nq][1] = nx; nq++;
                        }
                }
                if (!okd) continue;
                for (i = 0; i < nq; i++) {
                    int cy = q[i][0], cx = q[i][1];
                    fgstar[cy][cx] = (uint8_t)(map_px(cx, cy) + 1); smallobj[cy][cx] = 1;
                }
            }
        if (V_LEVEL == 3 || V_LEVEL == 6) {
            /* base, castle: single star pixels right at the window frame. A pixel
             * with mostly sky around it and no neighbour of its own colour (frame
             * lines always have one) is a star. */
            for (yy = 1; yy < 159; yy++)
                for (xx = 1; xx < 2047; xx++) {
                    int c5 = map_px(xx, yy), ns = 0, same = 0, a5;
                    if (sky[yy][xx] || fgstar[yy][xx] || c5 == sky_color || (c5 != 7 && c5 != 8 && c5 != 15)) continue;
                    if (V_LEVEL == 6 && c5 != 15) continue;   /* castle: the grey edges of the arches are no stars */
                    if ((int8_t)DS[(uint16_t)(map + (yy >> 4) * 128 + (xx >> 4))] > (int8_t)DS[A_TILEHDR]) continue;
                    for (a5 = 0; a5 < 9; a5++) {
                        int ny = yy + a5 / 3 - 1, nx = xx + a5 % 3 - 1;
                        if (a5 == 4) continue;
                        if (sky[ny][nx]) ns++;
                        else if (map_px(nx, ny) == c5 && (a5 & 1)) same = 1;   /* (4-neighbours) */
                    }
                    if (ns >= 4 && !same) { fgstar[yy][xx] = (uint8_t)(c5 + 1); smallobj[yy][xx] = 1; }
                }
        }
        if (V_LEVEL == 6) {
            /* castle: some stars sit right at a window bar. They look exactly like
             * the stars found above, so find those shapes again everywhere. */
            static uint8_t shp[8][7][7]; int nshp = 0, k5, sx, sy2;
            static uint8_t seen5[160][2048];
            memset(seen5, 0, sizeof seen5);
            for (yy = 1; yy < 159 && nshp < 8; yy++)
                for (xx = 1; xx < 2047 && nshp < 8; xx++) {
                    int x0 = xx, y0 = yy, x1 = xx, y1 = yy, a5, b5, dup = 0;
                    if (!smallobj[yy][xx] || seen5[yy][xx]) continue;
                    /* bounding box of this little star (its 7x7 neighbourhood) */
                    for (a5 = yy; a5 < yy + 7 && a5 < 160; a5++)
                        for (b5 = xx - 3; b5 < xx + 4; b5++)
                            if (b5 >= 0 && b5 < 2048 && smallobj[a5][b5]) {
                                seen5[a5][b5] = 1;
                                if (b5 < x0) x0 = b5;
                                if (b5 > x1) x1 = b5;
                                if (a5 > y1) y1 = a5;
                            }
                    if (x1 - x0 > 6 || y1 - y0 > 6 || (x1 - x0) * (y1 - y0) < 4) continue;
                    memset(shp[nshp], 0, sizeof shp[nshp]);
                    for (a5 = y0; a5 <= y1; a5++)
                        for (b5 = x0; b5 <= x1; b5++)
                            if (smallobj[a5][b5]) shp[nshp][a5 - y0][b5 - x0] = (uint8_t)(map_px(b5, a5) + 1);
                    for (k5 = 0; k5 < nshp && !dup; k5++) dup = !memcmp(shp[k5], shp[nshp], sizeof shp[0]);
                    if (!dup) nshp++;
                }
            for (k5 = 0; k5 < nshp; k5++)
                for (sy2 = 0; sy2 < 154; sy2++)
                    for (sx = 0; sx < 2042; sx++) {
                        int a5, b5, match = 1, nearsky = 0;
                        for (a5 = 0; a5 < 7 && match; a5++)
                            for (b5 = 0; b5 < 7; b5++)
                                if (shp[k5][a5][b5] && map_px(sx + b5, sy2 + a5) != shp[k5][a5][b5] - 1) { match = 0; break; }
                        if (!match) continue;
                        for (a5 = 0; a5 < 7; a5++)
                            for (b5 = 0; b5 < 7; b5++) nearsky += sky[sy2 + a5][sx + b5];
                        if (nearsky < 6) continue;
                        for (a5 = 0; a5 < 7; a5++)
                            for (b5 = 0; b5 < 7; b5++)
                                if (shp[k5][a5][b5]) {
                                    fgstar[sy2 + a5][sx + b5] = shp[k5][a5][b5];
                                    smallobj[sy2 + a5][sx + b5] = 1;
                                }
                    }
        }
        /* the dot layer: made of 16x16 pieces of the original star field (tiles that
         * hold nothing but sky and small stars), so it is evenly filled everywhere,
         * also where the map has hills or walls */
        {
            static uint16_t src[10][128];
            int nsrc[10];
            for (tr = 0; tr < 10; tr++) {
                nsrc[tr] = 0;
                for (tx = 0; tx < 128; tx++) {
                    int open = 0;     /* mostly star field (window frames, hill edges are fine) */
                    for (yy = tr * 16; yy < tr * 16 + 16; yy++)
                        for (xx = tx * 16; xx < tx * 16 + 16; xx++)
                            open += sky[yy][xx] || smallobj[yy][xx];
                    if (open >= 230) src[tr][nsrc[tr]++] = (uint16_t)tx;
                }
            }
            if (V_LEVEL == 3 || V_LEVEL == 6) {
                /* base, castle: the windows are too small to take pieces from. The star field
                 * behind them is made anew: the same density and colours as the stars
                 * seen through the windows, spread evenly over the whole layer. */
                static uint8_t cols[4096], vis6[160][2048], shp6[8][7][7];
                int nsky = 0, nst = 0, ncol = 0, nshp6 = 0;
                memset(vis6, 0, sizeof vis6);
                for (yy = 0; yy < 160; yy++)
                    for (xx = 0; xx < 2048; xx++) {
                        nsky += sky[yy][xx] || smallobj[yy][xx];
                        /* count stars, not pixels: a star = a small-star pixel with
                         * no small-star pixel left of or above it */
                        if (smallobj[yy][xx] && !vis6[yy][xx]) {
                            /* one star = one connected group (8-neighbourhood) */
                            int q6[64][2], n6 = 1, h6 = 0, x0 = xx, y0 = yy, x1 = xx, y1 = yy;
                            q6[0][0] = yy; q6[0][1] = xx; vis6[yy][xx] = 1;
                            while (h6 < n6) {
                                int cy = q6[h6][0], cx = q6[h6][1], d1, d2;
                                h6++;
                                for (d1 = -1; d1 <= 1; d1++)
                                    for (d2 = -1; d2 <= 1; d2++) {
                                        int ny = cy + d1, nx = cx + d2;
                                        if (ny < 0 || ny >= 160 || nx < 0 || nx >= 2048 || vis6[ny][nx] || !smallobj[ny][nx] || n6 >= 64) continue;
                                        vis6[ny][nx] = 1; q6[n6][0] = ny; q6[n6][1] = nx; n6++;
                                        if (nx < x0) x0 = nx;
                                        if (nx > x1) x1 = nx;
                                        if (ny > y1) y1 = ny;
                                    }
                            }
                            nst++;
                            if (ncol < 4096) cols[ncol++] = (uint8_t)map_px(xx, yy);
                            /* castle: keep the star's shape to stamp it again */
                            int white6 = 0, k7;
                            for (k7 = 0; k7 < n6; k7++) white6 |= map_px(q6[k7][1], q6[k7][0]) == 15;
                            if (nshp6 < 8 && x1 - x0 <= 6 && y1 - y0 <= 6 && n6 > 1 && white6) {
                                int k6, dup = 0;
                                memset(shp6[nshp6], 0, sizeof shp6[0]);
                                for (k6 = 0; k6 < n6; k6++) {
                                    int ry = q6[k6][0] - y0, rx = q6[k6][1] - x0;
                                    shp6[nshp6][ry][rx] = (uint8_t)(map_px(q6[k6][1], q6[k6][0]) + 1);
                                }
                                for (k6 = 0; k6 < nshp6 && !dup; k6++) dup = !memcmp(shp6[k6], shp6[nshp6], sizeof shp6[0]);
                                if (!dup) nshp6++;
                            }
                        }
                    }
                if (nsky > 0 && ncol > 0) {
                    uint32_t thr = (uint32_t)((double)nst / nsky * 4294967295.0);
                    for (yy = 0; yy < 160; yy++)
                        for (xx = 0; xx < 512; xx++) {
                            uint32_t h = (uint32_t)(yy * 7919 + xx * 104729 + 12345);
                            h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15; h *= 0x27d4eb2du; h ^= h >> 16;
                            if (h >= thr) continue;
                            if (V_LEVEL == 6 && nshp6) {
                                /* castle: whole stars, with room around them */
                                int k6 = (int)((h >> 5) % (uint32_t)nshp6), a6, b6, free6 = 1;
                                for (a6 = -1; a6 <= 7 && free6; a6++)
                                    for (b6 = -1; b6 <= 7; b6++) {
                                        int ty = yy + a6, tx = xx + b6;
                                        if (ty < 0 || ty >= 160 || tx < 0 || tx >= 512) { if (a6 >= 0 && a6 < 7 && b6 >= 0 && b6 < 7 && shp6[k6][a6][b6]) free6 = 0; continue; }
                                        if (dotlayer[ty][tx]) { free6 = 0; break; }
                                    }
                                if (!free6) continue;
                                for (a6 = 0; a6 < 7; a6++)
                                    for (b6 = 0; b6 < 7; b6++)
                                        if (shp6[k6][a6][b6] && yy + a6 < 160 && xx + b6 < 512) dotlayer[yy + a6][xx + b6] = shp6[k6][a6][b6];
                                continue;
                            }
                            /* single dots, never touching each other */
                            if (!(xx > 0 && dotlayer[yy][xx - 1]) && !(yy > 0 && dotlayer[yy - 1][xx]) &&
                                !(yy > 0 && xx > 0 && dotlayer[yy - 1][xx - 1]) && !(yy > 0 && xx < 511 && dotlayer[yy - 1][xx + 1]))
                                dotlayer[yy][xx] = (uint8_t)(cols[(h >> 3) % (uint32_t)ncol] + 1);
                        }
                }
            } else
            for (by = 0; by < 10; by++) {
                int sr = by, d;
                for (d = 1; d < 10 && !nsrc[sr]; d++) {           /* nearest row that has star field */
                    if (by - d >= 0 && nsrc[by - d]) { sr = by - d; break; }
                    if (by + d < 10 && nsrc[by + d]) { sr = by + d; break; }
                }
                if (!nsrc[sr]) continue;
                for (bx = 0; bx < 32; bx++) {
                    int stx = src[sr][(bx * 7 + by * 3 + (bx * bx) % 5) % nsrc[sr]];
                    for (yy = 0; yy < 16; yy++)
                        for (xx = 0; xx < 16; xx++)
                            if (smallobj[sr * 16 + yy][stx * 16 + xx])
                                dotlayer[by * 16 + yy][bx * 16 + xx] = (uint8_t)(map_px(stx * 16 + xx, sr * 16 + yy) + 1);
                }
            }
        }
    }
    /* lake: far scenery = tiles above the water line that never appear below it
     * and only use sky, cloud, mountain, tree and water colours. Houses, walls, bridge
     * posts, signs and the rocket fail that test and stay in front. */
    memset(farmask, 0, sizeof farmask);
    memset(farlayer, 0, sizeof farlayer);
    far_rows = 0;
    if (V_LEVEL == 0) {
        static uint8_t scen[256], below[256], colok[256], brick[256];
        int tr, tx, hrow = -1, xx, yy, t;
        for (tr = 1; tr < 10 && hrow < 0; tr++) {          /* first row that is mostly open water */
            int nw = 0;
            for (tx = 0; tx < 128; tx++) {
                int water = 1;
                for (yy = tr * 16; yy < tr * 16 + 16 && water; yy++)
                    for (xx = tx * 16; xx < tx * 16 + 16; xx++) if (map_px(xx, yy) != 3) { water = 0; break; }
                nw += water;
            }
            if (nw >= 30) hrow = tr;
        }
        if (hrow > 0) {
            /* the water line row itself belongs to the band too: the island strips
             * under the trees sit there. Plain water tiles also occur further down
             * and therefore stay in front. */
            far_rows = (hrow + 1) * 16;
            far_water = hrow * 16;
            memset(below, 0, sizeof below);
            for (tr = hrow + 1; tr < 10; tr++)
                for (tx = 0; tx < 128; tx++) below[DS[(uint16_t)(map + tr * 128 + tx)]] = 1;
            for (t = 0; t < 256; t++) {                     /* colour test on the tile graphics */
                int p2, r2, has15 = 0, has11 = 0, okc = 1;
                uint16_t src = (uint16_t)(A_TILES + (t << 7));
                for (r2 = 0; r2 < 16; r2++)
                    for (xx = 0; xx < 16; xx++) {
                        int cc = 0, bit = 7 - (xx & 7);
                        for (p2 = 0; p2 < 4; p2++)
                            cc |= ((DS[(uint16_t)(src + p2 * 32 + r2 * 2 + (xx >> 3))] >> bit) & 1) << p2;
                        if (cc == 15) has15 = 1;
                        if (cc == 11) has11 = 1;
                        if (!(cc == 11 || cc == 15 || cc == 7 || cc == 8 || cc == 2 || cc == 10 || cc == 6 || cc == 0 || cc == 3)) okc = 0;
                    }
                /* "building-like": other colours, white without any sky (brick walls),
                 * or a tile that is also used below the water line */
                scen[t] = (uint8_t)(okc && !(has15 && !has11) && !below[t]);
                colok[t] = (uint8_t)(okc && !(has15 && !has11));
                brick[t] = (uint8_t)has15;
            }
            {   /* front = everything below the water line, plus building-like tiles in the
                 * band that touch the front (walls, roofs, doors, posts, the rocket).
                 * A building-like tile standing on far scenery (the little castle on its
                 * island) is not connected to the front and moves back with it. */
                static uint8_t front[10][128];
                int changed = 1;
                memset(front, 0, sizeof front);
                for (tr = hrow + 1; tr < 10; tr++) for (tx = 0; tx < 128; tx++) front[tr][tx] = 1;
                /* anything Comic can stand on or bump into always stays in front */
                for (tr = 0; tr <= hrow; tr++)
                    for (tx = 0; tx < 128; tx++)
                        if ((int8_t)DS[(uint16_t)(map + tr * 128 + tx)] > (int8_t)DS[A_TILEHDR]) front[tr][tx] = 1;
                while (changed) {
                    changed = 0;
                    for (tr = hrow; tr >= 0; tr--)
                        for (tx = 0; tx < 128; tx++) {
                            uint8_t tl = DS[(uint16_t)(map + tr * 128 + tx)];
                            /* in the water line row only the colours count: the island strips
                             * reuse shore tiles from further down but belong to the trees */
                            if (front[tr][tx] || (tr == hrow ? colok[tl] : scen[tl])) continue;
                            if ((tr < 9 && front[tr + 1][tx]) || (tr > 0 && front[tr - 1][tx]) ||
                                (tx > 0 && front[tr][tx - 1]) || (tx < 127 && front[tr][tx + 1])) {
                                front[tr][tx] = 1; changed = 1;
                            }
                        }
                }
                for (tx = 0; tx < 128; tx++)
                    for (tr = 0; tr <= hrow; tr++)
                        if (!front[tr][tx])
                            for (yy = tr * 16; yy < tr * 16 + 16; yy++)
                                for (xx = tx * 16; xx < tx * 16 + 16; xx++) farmask[yy][xx] = 1;
                /* Objects that stand on a front structure (the rocket's upper part)
                 * come to the front completely: every connected non-sky region of far
                 * pixels touching front pixels is pulled forward, unless it is as large
                 * as a mountain range (a house in front of mountains). */
                {
                    static int q3[160 * 2048];
                    static uint8_t vis[160][2048];
                    int sy2, sx3;
                    memset(vis, 0, sizeof vis);
                    for (sy2 = 0; sy2 < far_rows; sy2++)
                        for (sx3 = 0; sx3 < 2048; sx3++) {
                            int n = 0, i, k, touches = 0;
                            if (!farmask[sy2][sx3] || vis[sy2][sx3] || map_px(sx3, sy2) == sky_color) continue;
                            vis[sy2][sx3] = 1; q3[n++] = sy2 << 11 | sx3;
                            for (i = 0; i < n; i++) {
                                int px = q3[i] & 2047, py = q3[i] >> 11;
                                static const int ddx[4] = { 1, -1, 0, 0 }, ddy[4] = { 0, 0, 1, -1 };
                                for (k = 0; k < 4; k++) {
                                    int nx = px + ddx[k], ny = py + ddy[k];
                                    if (nx < 0 || nx >= 2048 || ny < 0 || ny >= 160) continue;
                                    if (map_px(nx, ny) == sky_color) continue;
                                    if (ny >= far_rows || !farmask[ny][nx]) {
                                        /* a front pixel: count it only if it belongs to a building */
                                        uint8_t tl = DS[(uint16_t)(map + (ny >> 4) * 128 + (nx >> 4))];
                                        if (ny < far_rows && !colok[tl]) touches = 1;
                                        continue;
                                    }
                                    if (vis[ny][nx]) continue;
                                    vis[ny][nx] = 1; q3[n++] = ny << 11 | nx;
                                }
                            }
                            if (touches && n <= 5000)
                                for (i = 0; i < n; i++) farmask[q3[i] >> 11][q3[i] & 2047] = 0;
                        }
                }
                /* Mountain and tree pixels inside front tiles (around bridge posts and
                 * ropes) belong to the scenery as well: follow same-coloured pixels from
                 * the scenery into such tiles. Walls (white bricks) and anything solid
                 * are left alone. */
                {
                    static int q[96 * 2048];
                    int qh2 = 0, qt2 = 0;
                    for (yy = 0; yy < far_rows; yy++)
                        for (xx = 0; xx < 2048; xx++)
                            if (farmask[yy][xx]) {
                                int c2 = map_px(xx, yy);
                                if (c2 == 7 || c2 == 8 || c2 == 2 || c2 == 10) q[qt2++] = yy << 11 | xx;
                            }
                    while (qh2 < qt2) {
                        int v = q[qh2++], px = v & 2047, py = v >> 11, k, c2 = map_px(px, py);
                        static const int ddx[4] = { 1, -1, 0, 0 }, ddy[4] = { 0, 0, 1, -1 };
                        for (k = 0; k < 4; k++) {
                            int nx = px + ddx[k], ny = py + ddy[k];
                            uint8_t tl;
                            if (nx < 0 || nx >= 2048 || ny < 0 || ny >= far_rows || farmask[ny][nx]) continue;
                            if (map_px(nx, ny) != c2) continue;
                            tl = DS[(uint16_t)(map + (ny >> 4) * 128 + (nx >> 4))];
                            if (brick[tl] || (int8_t)tl > (int8_t)DS[A_TILEHDR]) continue;
                            farmask[ny][nx] = 1;
                            if (qt2 < 96 * 2048) q[qt2++] = ny << 11 | nx;
                        }
                    }
                }
            }
            /* the layer: the far scenery of the map in order (clouds have their own layer;
             * where a house stands, the layer just shows sky) */
            {   /* columns whose shore line is scenery, side by side: no gaps at houses */
                int lx = 0, sx2, guard = 0;
                for (sx2 = 0; lx < 1184 && guard < 8192; sx2 = (sx2 + 1) % 2048, guard++) {
                    if (!farmask[hrow * 16 - 1][sx2]) continue;   /* shore line above the water row */
                    for (yy = 0; yy < far_rows; yy++)
                        if (farmask[yy][sx2] && !fgstar[yy][sx2]) {
                            int c2 = map_px(sx2, yy);
                            if (c2 != sky_color) farlayer[yy][lx] = (uint8_t)(c2 + 1);
                        }
                    lx++;
                }
            }
        }
    }
    /* space: the moon hills (with the plants growing on them) form the far layer;
     * the walkable ground, the blocks and the rocket stay in front. Hill tiles are
     * the passable tiles that only use black and the two greys and touch the ground,
     * plus the plant tiles sitting on them. */
    if (V_LEVEL == 2 && opt_moonhills) {   /* (off: the hills stay in front, as wished) */
        static uint8_t hill[256];     /* 1 = dithered hill rock, 2 = plant */
        int tr, tx, yy, xx, t;
        memset(hill, 0, sizeof hill);
        for (tr = 0; tr < 10; tr++)
            for (tx = 0; tx < 128; tx++) {
                int grey = 0, other = 0, green = 0, trans = 0, cyan = 0;
                t = DS[(uint16_t)(map + tr * 128 + tx)];
                if ((int8_t)t > (int8_t)DS[A_TILEHDR]) continue;
                for (yy = tr * 16; yy < tr * 16 + 16; yy++)
                    for (xx = tx * 16; xx < tx * 16 + 16; xx++) {
                        int c = map_px(xx, yy);
                        if (c == 7 || c == 8) {
                            grey++;
                            if (xx < tx * 16 + 15 && map_px(xx + 1, yy) == 15 - c) trans++;
                        }
                        else if (c == 2 || c == 10 || c == 5 || c == 13) green++;
                        else if (c == 11) cyan++;          /* plant flowers (or a planet) */
                        else if (c != 0) other++;          /* white: rocket, stars; red: doors */
                    }
                if (other || (cyan && green <= 8)) continue;
                if (green > 8) hill[t] = 2;
                else if (grey > 24 && trans >= 20) hill[t] = 1;   /* rocket/house walls are not dithered */
            }
        /* hill rock standing on the ground and everything connected to it;
         * plants only where they grow on the rock (they do not link further) */
        {
            static uint8_t reach[10][128];
            int changed = 1;
            memset(reach, 0, sizeof reach);
            for (tr = 0; tr < 9; tr++)
                for (tx = 0; tx < 128; tx++) {
                    int tb = DS[(uint16_t)(map + (tr + 1) * 128 + tx)];
                    t = DS[(uint16_t)(map + tr * 128 + tx)];
                    if (hill[t] == 1 && (int8_t)tb > (int8_t)DS[A_TILEHDR]) reach[tr][tx] = 1;
                }
            while (changed) {
                changed = 0;
                for (tr = 0; tr < 9; tr++)
                    for (tx = 0; tx < 128; tx++) {
                        int l = tx > 0 && reach[tr][tx - 1] == 1, r = tx < 127 && reach[tr][tx + 1] == 1;
                        int d = reach[tr + 1][tx] == 1, u = tr > 0 && reach[tr - 1][tx] == 1;
                        t = DS[(uint16_t)(map + tr * 128 + tx)];
                        if (reach[tr][tx] || !hill[t]) continue;
                        if (hill[t] == 1 && (l || r || d || u)) { reach[tr][tx] = 1; changed = 1; }
                        else if (hill[t] == 2 && (d || l || r)) { reach[tr][tx] = 2; changed = 1; }
                    }
            }
            /* hill seen through gaps of the ground row (between the pits) */
            for (tx = 0; tx < 128; tx++)
                if (hill[DS[(uint16_t)(map + 9 * 128 + tx)]] == 1) reach[9][tx] = 1;
            for (tr = 0; tr < 10; tr++)
                for (tx = 0; tx < 128; tx++)
                    if (reach[tr][tx])
                        for (yy = tr * 16; yy < tr * 16 + 16; yy++)
                            for (xx = tx * 16; xx < tx * 16 + 16; xx++)
                                if (!sky[yy][xx] && !fgstar[yy][xx] &&
                                    /* plants stay in front, only the rock around them goes back */
                                    (reach[tr][tx] == 1 || map_px(xx, yy) == 7 || map_px(xx, yy) == 8))
                                    farmask[yy][xx] = 1;
        }
        /* the layer: all columns that have hill at the bottom, side by side */
        {
            /* Each hill (run of columns with hill) stays where it is on the map and
             * only drifts a little against the world (3/4 speed), so hills appear
             * exactly where the original has them, none are added elsewhere. */
            int base = -1, run = -1, t2;
            nhseg = 0;
            for (yy = 143; yy > 0 && base < 0; yy--)     /* (the ground row is not copied) */
                for (xx = 0; xx < 2048; xx++) if (farmask[yy][xx]) { base = yy; break; }
            if (base > 0) {
                far_rows = base + 1; far_water = 160;
                for (xx = 0; xx <= 2048; xx++) {
                    int has = 0;
                    if (xx < 2048) for (yy = 0; yy < 144 && !has; yy++) has = farmask[yy][xx];
                    if (has && run < 0) run = xx;
                    if (!has && run >= 0) {
                        if (nhseg && run - hseg[nhseg - 1][1] < 8) hseg[nhseg - 1][1] = xx - 1;  /* tiny gap: same hill */
                        else if (nhseg < 64) { hseg[nhseg][0] = run; hseg[nhseg][1] = xx - 1; nhseg++; }
                        run = -1;
                    }
                }
                for (xx = 0; xx < 2048; xx++) {
                    htop[xx] = 160;
                    for (yy = 0; yy < 144; yy++) if (farmask[yy][xx]) { htop[xx] = (uint8_t)yy; break; }
                }
                /* rock texture for the gaps in the ground row (pits show the hill behind) */
                memset(hilltex, 8, sizeof hilltex);
                {   /* the most speckled full rock tile (like the hill body) */
                    int best = -1;
                    for (t2 = 0; t2 < 128 * 9; t2++) {
                        int tr2 = t2 / 128, tx2 = t2 % 128, full = 1, tr3 = 0;
                        if (hill[DS[(uint16_t)(map + tr2 * 128 + tx2)]] != 1) continue;
                        for (yy = 0; yy < 16 && full; yy++)
                            for (xx = 0; xx < 16; xx++) {
                                int c = map_px(tx2 * 16 + xx, tr2 * 16 + yy);
                                if (c != 7 && c != 8) { full = 0; break; }
                                if (xx < 15 && map_px(tx2 * 16 + xx + 1, tr2 * 16 + yy) != c) tr3++;
                            }
                        if (!full || tr3 <= best) continue;
                        best = tr3;
                        for (yy = 0; yy < 16; yy++)
                            for (xx = 0; xx < 16; xx++) hilltex[yy][xx] = (uint8_t)map_px(tx2 * 16 + xx, tr2 * 16 + yy);
                    }
                }
            }
            if (!far_rows) memset(farmask, 0, sizeof farmask);
        }
    }
    /* lowest row that is still mostly sky: used to place the far hills */
    sky_bottom = 0;
    for (y = 0; y < 160; y++) {
        cnt = 0;
        for (x = 0; x < 2048; x += 4) cnt += sky[y][x];
        if (cnt > 512 / 4) sky_bottom = y;
    }
}


/* the backdrop behind the sky, drawn from scratch; cpx = camera in pixels */
/* layer check: keys 1-4 hide a layer (1 front, 2 hills, 3 clouds/planets, 4 small stars) */

static int backdrop(int cpx, int c, int r)
{
    if (V_LEVEL == 0) {                                   /* lake: mountains (1/2), clouds (0.3) */
        int fx = (int)(cpx * FAR_F) + c, lx = (int)(cpx * STAR_F) + c;
        if (SHOW(2) && r < far_rows && fx < 1184 && farlayer[r][fx]) return farlayer[r][fx] - 1;
        if (SHOW(2) && far_rows && r >= far_water) return 3;          /* open water behind, not sky */
        if (SHOW(3) && lx < 1024 && bgstar[r][lx]) return bgstar[r][lx] - 1;
        return sky_color;
    }
    {                                                     /* forest, space: the original stars */
        int lx = (int)(cpx * STAR_F) + c;
        if (far_rows && SHOW(2)) {                        /* space: the moon hills, drifting */
            static int hc_cpx = -1; static unsigned hc_gen; static int hsrc[192], hlim[192];
            int mx = cpx + c;
            if (cpx != hc_cpx || hc_gen != map_gen) {
                int cc, k;
                hc_cpx = cpx; hc_gen = map_gen;
                for (cc = 0; cc < 192; cc++) {
                    hsrc[cc] = -1;
                    for (k = 0; k < nhseg; k++) {
                        int ctr = (hseg[k][0] + hseg[k][1]) / 2;
                        int m = cpx + cc - (int)((cpx + 96 - ctr) * (1.0 - HILL_F));
                        /* only inside the hill's own stretch of the map: it never
                         * reaches over a pit or into flat land */
                        if (cpx + cc < hseg[k][0] || cpx + cc > hseg[k][1]) continue;
                        if (m < hseg[k][0]) m = hseg[k][0];
                        if (m > hseg[k][1]) m = hseg[k][1];
                        hsrc[cc] = m;
                        {   /* near the ends the hill slopes down to the ground at its
                             * original end, so it never ends in a cliff */
                            int d = cpx + cc - hseg[k][0], d2 = hseg[k][1] - (cpx + cc);
                            hlim[cc] = 143 - (d < d2 ? d : d2);
                        }
                        break;
                    }
                }
            }
            if (r >= 144) {                               /* below a hill (gap, pit): more rock */
                if ((mx < 2048 && farmask[r][mx]) || (hsrc[c] >= 0 && htop[hsrc[c]] < 144)) {
                    /* the hill simply goes on downwards: its own lowest rows, so the
                     * rock seen through the gap moves exactly like the hill above */
                    if (hsrc[c] >= 0) {
                        int rr = r - 16, cc2 = map_px(hsrc[c], rr);
                        if (farmask[rr][hsrc[c]] && (cc2 == 7 || cc2 == 8)) return cc2;
                        return hilltex[r & 15][hsrc[c] & 15];
                    }
                    /* no hill behind this gap right now: open sky */
                }
            } else if (hsrc[c] >= 0 && r >= htop[hsrc[c]] && r >= hlim[c]) {
                /* inside the hill: its own pixels, or plain rock where something
                 * in front (a plant) covered it on the map */
                if (farmask[r][hsrc[c]]) return map_px(hsrc[c], r);
                return hilltex[r & 15][hsrc[c] & 15];
            }
        }
        if (SHOW(3) && lx < 1024 && bgstar[r][lx]) return bgstar[r][lx] - 1;
        if (V_LEVEL >= 2 && SHOW(4)) {                               /* moon, base: the small stars */
            int dx = (int)(cpx * DOT_F) + c;
            if (dx < 512 && dotlayer[r][dx]) return dotlayer[r][dx] - 1;
        }
        return 0;
    }
}

static int apply_parallax(void)
{
    int pi = page_index(vstart), cpx, r, c;
    if (!opt_parallax || (sky_color < 0 && !nwin) || sky_gen != map_gen || pi < 0) return 0;
    if (page_gen[pi] != map_gen || page_overlay[pi]) return 0;
    cpx = smooth_used ? render_campx : page_cam[pi] * 8;
    if (nwin) {
        int k;
        for (k = 0; k < nwin; k++) {
            int x0 = win[k][0], y0 = win[k][1], w = win[k][2], h = win[k][3];
            int shift = (int)(cpx * (1.0 - WIN_F)), nshift = (int)(cpx * (1.0 - WIN_NEAR_F));
            if (x0 + w <= cpx || x0 >= cpx + 192) continue;
            for (r = y0; r < y0 + h; r++) {
                uint8_t *o = idxbuf + (8 + r) * 320 + 8;
                for (c = (x0 > cpx ? x0 - cpx : 0); c < 192 && cpx + c < x0 + w; c++) {
                    int mx = cpx + c, t;
                    if (page_menu[pi] && r >= 2 && r < 158 && c >= MBX - 8) continue;
                    if (o[c] != map_px(mx, r)) continue;          /* a sprite on it */
                    if (!SHOW(1) && !SHOW(2)) { o[c] = 0; continue; }
                    if (!SHOW(2)) { o[c] = 0; continue; }
                    t = (mx - x0 - nshift) % (2 * w);           /* trees: nearer, faster */
                    if (t < 0) t += 2 * w;
                    if (t >= w) t = 2 * w - 1 - t;                 /* mirrored: seamless */
                    if (winnear[k][r - y0][t]) { o[c] = winnear[k][r - y0][t] - 1; continue; }
                    t = (mx - x0 - shift) % (2 * w);
                    if (t < 0) t += 2 * w;
                    if (t >= w) t = 2 * w - 1 - t;
                    o[c] = winpic[k][r - y0][t];
                }
            }
        }
        if (!SHOW(1)) {      /* layer check: walls hidden */
            for (r = 0; r < 160; r++) {
                uint8_t *o = idxbuf + (8 + r) * 320 + 8;
                for (c = 0; c < 192; c++) {
                    int mx = cpx + c, inw = 0;
                    for (k = 0; k < nwin; k++)
                        if (mx >= win[k][0] && mx < win[k][0] + win[k][2] && r >= win[k][1] && r < win[k][1] + win[k][3]) inw = 1;
                    if (!inw && mx < 2048 && o[c] == map_px(mx, r)) o[c] = 0;
                }
            }
        }
        if (sky_color < 0) return 1;
    }
    for (r = 0; r < 160; r++) {
        uint8_t *o = idxbuf + (8 + r) * 320 + 8;
        for (c = 0; c < 192; c++) {
            int mx = cpx + c;
            if (mx >= 2048) continue;
            if (page_menu[pi] && r >= 2 && r < 158 && c >= MBX - 8) continue;   /* menu box */
            if ((sky[r][mx] && o[c] == sky_color) || (fgstar[r][mx] && o[c] == fgstar[r][mx] - 1) ||
                (farmask[r][mx] && o[c] == map_px(mx, r)) ||    /* unchanged far scenery (no sprite on it) */
                (!SHOW(1) && o[c] == map_px(mx, r)) ||           /* layer check: front hidden */
                /* lake: water seen through bridge railings etc. at the shore line is
                 * see-through, so the far shore and trees show behind them */
                (V_LEVEL == 0 && far_rows && r >= far_water && r < far_rows && o[c] == 3 && map_px(mx, r) == 3))
                o[c] = (uint8_t)backdrop(cpx, c, r);
        }
    }
    return 1;
}

/* 0xe2e: render the whole 128x10 tile map to VRAM offset 0x4000 (pitch 256) */
static void prerender_map(void)
{
    uint16_t di = 0x4000, si = W(A_MAPPTR);
    int row, col, p, r;
    map_gen++;
    for (row = 0; row < 10; row++) {
        for (col = 0; col < 128; col++) {
            uint16_t src = (uint16_t)(A_TILES + ((uint16_t)DS[si++] << 7));
            for (p = 0; p < 4; p++) {
                uint16_t d = di;
                for (r = 0; r < 16; r++) {
                    VR[p][d] = DS[src]; VR[p][(uint16_t)(d + 1)] = DS[(uint16_t)(src + 1)];
                    src += 2; d += 256;
                }
            }
            di += 2;
        }
        di += 0xf00;
    }
    compute_sky();
}

/* 0xec6: draw Comic */
static void draw_comic(void)
{
    draw_id = 1;
    uint16_t si = (uint16_t)(A_COMICSPR + (uint16_t)(uint8_t)(V_FACING + V_ANIM) * 0x140);
    draw_sprite(si, (uint16_t)(si + 0x100), 32, V_Y, (uint8_t)(V_X - DS[A_CAM]));
}

/* 0xffe: draw the top `rows` lines of Comic (falling into a pit) */
static void draw_comic_partial(int rows)
{
    uint16_t si = (uint16_t)(A_COMICSPR + (uint16_t)(uint8_t)(V_FACING + V_ANIM) * 0x140);
    uint16_t bp = (uint16_t)(si + 0x100);
    uint16_t di = screen_addr(V_Y, (uint8_t)(V_X - DS[A_CAM]));
    int p, r, skip = 0x20 - rows;
    dl_invalidate_page(W(A_PAGE));
    for (p = 0; p < 4; p++) {
        uint16_t d = di, m = bp;
        for (r = 0; r < rows; r++) {
            VR[p][d] &= DS[m]; VR[p][(uint16_t)(d + 1)] &= DS[(uint16_t)(m + 1)];
            VR[p][d] |= DS[si]; VR[p][(uint16_t)(d + 1)] |= DS[(uint16_t)(si + 1)];
            si += 2; m += 2; d += 40;
        }
        si = (uint16_t)(si + skip * 2);
    }
    frame_dirty = 1;
}

/* 0x17c9: show the draw page and switch to the other one */
static void flip(void)
{
    uint16_t cx = W(A_PAGE);
    set_start(cx);
    cx = (uint16_t)(cx == 0x2000 ? 0 : 0x2000);
    SW(A_PAGE, cx);
}
static void wait_flip(void) { wait_ticks(1); flip(); } /* 0x123e */

/* 0x144e: unmasked planar block, w bytes x h rows */
static void draw_block(uint16_t si, uint16_t di, int w, int h)
{
    int p, r, c;
    dl_invalidate_page(W(A_PAGE));
    if (page_index(W(A_PAGE)) >= 0) page_overlay[page_index(W(A_PAGE))] = 1;
    for (p = 0; p < 4; p++) {
        uint16_t d = di;
        for (r = 0; r < h; r++) {
            for (c = 0; c < w; c++) VR[p][(uint16_t)(d + c)] = DS[si++];
            d += 40;
        }
    }
    frame_dirty = 1;
}

/* HUD blitters: write to both pages */
static void hud8(uint16_t si, uint16_t di)   /* 0x2283: 8x16 */
{
    int p, r;
    for (p = 0; p < 4; p++) {
        for (r = 0; r < 16; r++) {
            VR[p][(uint16_t)(di + r * 40)] = DS[(uint16_t)(si + r)];
            VR[p][(uint16_t)(di + 0x2000 + r * 40)] = DS[(uint16_t)(si + r)];
        }
        si += 16;
    }
    frame_dirty = 1;
}
static void hud16(uint16_t si, uint16_t di, int alt) /* 0x21ae (alt=0) / 0x2312 (alt=1) */
{
    int p, r;
    for (p = 0; p < 4; p++) {
        uint16_t s2 = (uint16_t)(si + (alt ? 0xa00 : 0));
        for (r = 0; r < 16; r++) {
            VR[p][(uint16_t)(di + r * 40)] = DS[(uint16_t)(si + 2 * r)];
            VR[p][(uint16_t)(di + r * 40 + 1)] = DS[(uint16_t)(si + 2 * r + 1)];
            VR[p][(uint16_t)(di + 0x2000 + r * 40)] = DS[(uint16_t)(s2 + 2 * r)];
            VR[p][(uint16_t)(di + 0x2000 + r * 40 + 1)] = DS[(uint16_t)(s2 + 2 * r + 1)];
        }
        si += 32;
    }
    frame_dirty = 1;
}

/* door graphics (0x1179 / 0x11d9 / 0x120a) */
static void door_halftile(uint16_t si, uint16_t di)
{
    int p, r;
    dl_invalidate_page(W(A_PAGE));
    di = (uint16_t)(di + W(A_PAGE));
    for (p = 0; p < 4; p++)
        for (r = 0; r < 16; r++) { VR[p][(uint16_t)(di + r * 40)] = DS[si]; si += 2; }
}
static void door_tiles(void)
{
    uint16_t di = W(A_DOORPOS);
    door_halftile((uint16_t)(A_TILES + ((uint16_t)DS[A_DOORTILES + 0] << 7) + 1), di);
    door_halftile((uint16_t)(A_TILES + ((uint16_t)DS[A_DOORTILES + 1] << 7)), (uint16_t)(di + 3));
    door_halftile((uint16_t)(A_TILES + ((uint16_t)DS[A_DOORTILES + 2] << 7) + 1), (uint16_t)(di + 0x280));
    door_halftile((uint16_t)(A_TILES + ((uint16_t)DS[A_DOORTILES + 3] << 7)), (uint16_t)(di + 0x283));
    frame_dirty = 1;
}
static void door_black(void)
{
    int p, r, c;
    uint16_t di = (uint16_t)(W(A_DOORPOS) + W(A_PAGE));
    dl_invalidate_page(W(A_PAGE));
    for (p = 0; p < 4; p++)
        for (r = 0; r < 32; r++)
            for (c = 0; c < 4; c++) VR[p][(uint16_t)(di + r * 40 + c)] = 0;
    frame_dirty = 1;
}

/* ------------------------------------------------------------------ */
/* Map collision                                                       */
/* ------------------------------------------------------------------ */
static uint16_t tile_addr(uint8_t y, uint8_t x)
{
    return (uint16_t)(W(A_MAPPTR) + ((uint16_t)(y >> 1) << 7) + (x >> 1));
}
static int solid_at(uint16_t a) { return (int8_t)DS[a] > (int8_t)DS[A_TILEHDR]; }
/* 0xdba: 2 units wide */
static int solid_w(uint8_t y, uint8_t x)
{
    uint16_t a = tile_addr(y, x);
    if (solid_at(a)) return 1;
    if ((x & 1) && solid_at((uint16_t)(a + 1))) return 1;
    return 0;
}
/* 0xdf4: 2 units high */
static int solid_h(uint8_t y, uint8_t x)
{
    uint16_t a = tile_addr(y, x);
    if (solid_at(a)) return 1;
    if ((y & 1) && solid_at((uint16_t)(a + 0x80))) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* HUD / scoring                                                       */
/* ------------------------------------------------------------------ */
static void award_life(void);

static void add_score(uint8_t al) /* 0x2343 */
{
    uint16_t bx = A_SCORE, di = 0x3e1;
    uint8_t carry;
    do {
        uint8_t ah = (uint8_t)(DS[bx] + al);
        carry = 0;
        if (ah >= 100) { carry = 1; ah -= 100; }
        DS[bx] = ah;
        { /* 0x238b: draw two digits */
            uint8_t tens = (uint8_t)(ah / 10), units = (uint8_t)(ah % 10);
            hud8((uint16_t)(0xb784 + units * 64), (uint16_t)(di + 1));
            hud8((uint16_t)(0xb784 + tens * 64), di);
        }
        bx++; di -= 2;
        al = carry;
    } while (carry);
    if ((int16_t)(bx - (A_SCORE + 1)) > 0) {
        V_LIFECTR++;
        if ((int8_t)V_LIFECTR >= 5) { V_LIFECTR = 0; award_life(); }
    }
}

static void award_life(void) /* 0x212f */
{
    play(S_LIFE, 4);
    if (V_LIVES == 5) {
        V_RECHARGE = 6;
        add_score(75); add_score(75); add_score(75);
        return;
    }
    V_LIVES++;
    hud16(0xace4, (uint16_t)(0x1c23 + V_LIVES * 3), 0);
}

static void lose_life(void) /* 0x2172 */
{
    uint8_t al = V_LIVES;
    if (al == 0) return;
    V_LIVES--;
    hud16(0xace4 + 0xa00, (uint16_t)(0x1c23 + al * 3), 0);
}

static void hp_up(void) /* 0x21d7 */
{
    if (V_HP == 6) { add_score(18); return; }
    V_HP++;
    hud8(0xba84, (uint16_t)(0xcee + V_HP));
}

static void hurt(void) /* 0x21fc */
{
    play(S_HURT, 2);
    if (V_HP == 0) return;
    hud8(0xba04, (uint16_t)(0xcee + V_HP));
    V_HP--;
}

static void meter_up(void) /* 0x2226 */
{
    uint8_t al = V_FBMETER;
    if (al == 12) return;
    al++;
    V_FBMETER = al;
    hud8((al & 1) ? 0xba44 : 0xba84, (uint16_t)(0x88e + ((al + 1) >> 1)));
}

static void meter_down(void) /* 0x2255 */
{
    uint8_t al = V_FBMETER;
    if (al == 0) return;
    V_FBMETER--;
    hud8((al & 1) ? 0xba04 : 0xba44, (uint16_t)(0x88e + ((al + 1) >> 1)));
}

static void inv_icon(int item, uint16_t di) { hud16((uint16_t)(0xa384 + item * 0xa0), di, 1); }

static void treasure(int item, uint16_t di)
{
    award_life();
    V_TREASURE++;
    inv_icon(item, di);
    if (V_TREASURE == 3) V_WINTIMER = 20;
}

static void collect_item(uint8_t type) /* 0x24fc */
{
    play(S_ITEM, 3);
    add_score(20);
    DS[(uint16_t)(A_COLLECTED + (uint8_t)(V_STAGE * 16 + V_LEVEL))] = 1;
    switch (type) {
    case 0xe: if (V_HP == 6) award_life(); else V_RECHARGE = 6; break;
    case 0: V_CORK = 1; inv_icon(0, 0x11a0); break;
    case 1: V_DOORKEY = 1; inv_icon(1, 0x11a3); break;
    case 2: V_JUMPPOW = 5; inv_icon(2, 0x155d); break;
    case 3: V_LANTERN = 1; inv_icon(3, 0x1560); break;
    case 4: V_WAND = 1; inv_icon(4, 0x1563); break;
    case 5: treasure(5, 0x191d); break;
    case 6: treasure(6, 0x1920); break;
    case 7: treasure(7, 0x1923); break;
    default: /* 0x22c1: Blastola Cola */
        if (V_FBCOUNT == 5) break;
        V_FBCOUNT++;
        hud16((uint16_t)(0xa884 + V_FBCOUNT * 0xa0), 0x119d, 1);
        break;
    }
}

/* 0x17de: the stage's item */
static void do_item(void)
{
    uint16_t di = W(A_STAGEPTR);
    uint8_t y, x, xs, type;
    uint16_t si;
    if (DS[di] == 0xff) return;
    if (DS[(uint16_t)(A_COLLECTED + (uint8_t)(V_STAGE * 16 + V_LEVEL))] == 1) return;
    y = DS[(uint16_t)(di + 1)]; x = DS[(uint16_t)(di + 2)];
    xs = (uint8_t)(x - DS[A_CAM]);
    if ((int8_t)xs < 0 || (int8_t)xs > 0x16) return;
    type = DS[di];
    {   /* 0x2491: touching Comic? */
        uint8_t ix = (uint8_t)(xs + DS[A_CAM]);
        uint8_t bh = (uint8_t)(ix - V_X);
        if (ix < V_X) bh = (uint8_t)-bh;
        if (bh < 2 && y >= V_Y && (uint8_t)(y - V_Y) < 4) { collect_item(type); return; }
    }
    si = (uint16_t)(0xa384 + type * 0xa0);
    V_ITEMBLINK++;
    if (V_ITEMBLINK == 2) { V_ITEMBLINK = 0; si += 0xa00; }
    draw_id = 40;
    draw_sprite(si, (uint16_t)(si + 0x80), 16, y, xs);
}

/* ------------------------------------------------------------------ */
/* Fireballs                                                           */
/* ------------------------------------------------------------------ */
static void fire(uint8_t y, uint8_t x) /* 0x2004 */
{
    int n = V_FBCOUNT;
    uint16_t si = A_FIREBALLS;
    while (n--) {
        if (W(si) == 0xffff) {
            DS[si] = y; DS[(uint16_t)(si + 1)] = x;
            DS[(uint16_t)(si + 2)] = (uint8_t)(V_FACING ? 0xfe : 2);
            DS[(uint16_t)(si + 3)] = 2;
            play(S_FIRE, 0);
            return;
        }
        si += 6;
    }
}

static void fireballs(void) /* 0x203d */
{
    int n = V_FBCOUNT, k;
    uint16_t si;
    if (!n) return;
    for (si = A_FIREBALLS, k = 0; k < n; k++, si += 6) {
        uint8_t y = DS[si], x = DS[(uint16_t)(si + 1)];
        int8_t dl;
        if (W(si) == 0xffff) continue;
        dl = (int8_t)DS[(uint16_t)(si + 2)];
        if (dl > 0) x = (uint8_t)(x + dl);
        else {
            uint8_t m = (uint8_t)(-dl);
            if (x < m) { SW(si, 0xffff); continue; }
            x = (uint8_t)(x - m);
        }
        {
            uint8_t cam = DS[A_CAM];
            if (x < cam || (int8_t)(uint8_t)(x - cam) > 0x16) { SW(si, 0xffff); continue; }
        }
        if (V_CORK == 1) {
            if (--DS[(uint16_t)(si + 3)] != 0) y++;
            else { y--; DS[(uint16_t)(si + 3)] = 2; }
        }
        DS[si] = y; DS[(uint16_t)(si + 1)] = x;
        {
            uint8_t f = (uint8_t)(DS[(uint16_t)(si + 4)] + 1);
            if (f == DS[(uint16_t)(si + 5)]) f = 0;
            DS[(uint16_t)(si + 4)] = f;
            {
                uint16_t spr = W((uint16_t)(0xa360 + f * 2));
                draw_id = 30 + k;
                draw_sprite(spr, (uint16_t)(spr + 0x40), 8, y, (uint8_t)(x - DS[A_CAM]));
            }
        }
    }
    /* collisions with enemies (all 5 slots) */
    for (si = A_FIREBALLS, k = 0; k < 5; k++, si += 6) {
        uint16_t di;
        int e;
        if (W(si) == 0xffff) continue;
        for (di = A_ENEMIES, e = 0; e < 4; e++, di += 12) {
            uint8_t bl, bh;
            if (DS[(uint16_t)(di + 9)] != 1) continue;
            if (DS[si] < DS[di]) continue;
            bl = (uint8_t)(DS[si] - DS[di]);
            if ((int8_t)bl > 1) continue;
            bh = (uint8_t)(DS[(uint16_t)(si + 1)] - DS[(uint16_t)(di + 1)]);
            if (DS[(uint16_t)(si + 1)] < DS[(uint16_t)(di + 1)]) bh = (uint8_t)-bh;
            if ((int8_t)bh > 1) continue;
            DS[(uint16_t)(di + 9)] = 2;
            SW(si, 0xffff);
            add_score(3);
            play(S_HIT, 1);
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Enemies                                                             */
/* ------------------------------------------------------------------ */
static void enemies_init(void) /* 0xd07 */
{
    uint16_t si = (uint16_t)(W(A_STAGEPTR) + 0x11), di = A_ENEMIES;
    int i;
    for (i = 0; i < 4; i++, di += 12, si += 2) {
        uint8_t shp = DS[si], beh;
        if (shp == 0xff) { DS[(uint16_t)(di + 0xb)] = 0xff; continue; }
        DS[(uint16_t)(di + 5)] = DS[(uint16_t)(A_SHPFRAMES + shp)];
        SW((uint16_t)(di + 7), (uint16_t)(A_SHPTABLES + shp * 0x14));
        beh = DS[(uint16_t)(si + 1)];
        DS[(uint16_t)(di + 6)] = beh;
        DS[(uint16_t)(di + 9)] = 0;
        DS[(uint16_t)(di + 0xa)] = 0;
        DS[(uint16_t)(di + 4)] = 0x14;
        DS[(uint16_t)(di + 0xb)] = 0;
        if (beh >= 0x80) { DS[(uint16_t)(di + 6)] = (uint8_t)(beh - 0x80); DS[(uint16_t)(di + 0xb)] = 2; }
    }
}

static void comic_death_anim(void);

/* horizontal bounce used by behaviours 1, 2 and 5 (returns new x) */
static uint8_t bounce_x(uint16_t si, uint8_t al, uint8_t ah, int set_face)
{
    uint8_t cam = DS[A_CAM];
    if (DS[(uint16_t)(si + 2)] == 1) {
        if (set_face) DS[(uint16_t)(si + 0xa)] = 5;
        ah = (uint8_t)(ah + 2);
        if (solid_h(al, ah)) { ah = (uint8_t)(ah - 2); DS[(uint16_t)(si + 2)] = 0xff; }
        else {
            uint8_t bh;
            ah--;
            if (ah < cam) return ah;
            bh = (uint8_t)(ah - cam);
            if (bh < 0x16) return ah;
            DS[(uint16_t)(si + 2)] = 0xff;
        }
    } else {
        if (set_face) DS[(uint16_t)(si + 0xa)] = 0;
        if (ah == 0) { DS[(uint16_t)(si + 2)] = 1; return ah; }
        ah--;
        if (solid_h(al, ah)) { ah++; DS[(uint16_t)(si + 2)] = 1; }
        else if (!(ah > cam)) DS[(uint16_t)(si + 2)] = 1;
    }
    return ah;
}

/* vertical bounce used by behaviours 1 and 5 */
static uint8_t bounce_y(uint16_t si, uint8_t al, uint8_t ah)
{
    if (DS[(uint16_t)(si + 3)] == 1) {
        if ((int8_t)al >= 0x12) { DS[(uint16_t)(si + 3)] = 0xff; return al; }
        al = (uint8_t)(al + 2);
        if (solid_w(al, ah)) { al = (uint8_t)(al - 2); DS[(uint16_t)(si + 3)] = 0xff; }
        else { al--; if ((int8_t)al >= 0x12) DS[(uint16_t)(si + 3)] = 0xff; }
    } else {
        if (al == 0) { DS[(uint16_t)(si + 3)] = 1; return al; }
        al--;
        if (solid_w(al, ah)) { al++; DS[(uint16_t)(si + 3)] = 1; }
        else if (al == 0) DS[(uint16_t)(si + 3)] = 1;
    }
    return al;
}

/* slow-down toggle; returns 1 if the enemy skips this tick */
static int slow_skip(uint16_t si, int sticky_fast)
{
    uint8_t b = DS[(uint16_t)(si + 0xb)];
    if (sticky_fast && (int8_t)b > 1) return 0;
    if (b == 1) { DS[(uint16_t)(si + 0xb)] = 0; return 1; }
    DS[(uint16_t)(si + 0xb)] = (uint8_t)(b + 1);
    return 0;
}

static void enemy_despawn(uint16_t si) /* 0x1c19 */
{
    uint8_t al;
    DS[(uint16_t)(si + 9)] = 0;
    al = V_SPAWNDLY;
    DS[(uint16_t)(si + 4)] = al;
    al = (uint8_t)(al + 0x14);
    if ((int8_t)al >= 0x78) al = 0x14;
    V_SPAWNDLY = al;
}

static void enemy_spawn(uint16_t si) /* 0x1f5f */
{
    uint8_t al, ah, cl;
    uint16_t bx;
    DS[(uint16_t)(si + 4)] = 0;
    if (V_SPAWNED != 0) return;
    al = DS[A_CAM];
    ah = (uint8_t)(V_SPAWNOFS + 2);
    if (ah >= 0x1f) ah = 0x18;
    V_SPAWNOFS = ah;
    if (V_FACING != 0) {
        ah = (uint8_t)(ah - 0x16);
        if (al < ah) return;
        al = (uint8_t)(al - ah);
    } else {
        int s = (int8_t)al + (int8_t)ah;
        if (s > 127 || s < -128) return;
        al = (uint8_t)(al + ah);
    }
    ah = al;
    al = (uint8_t)((V_Y & 0xfe) + 4);
    cl = DS[A_TILEHDR];
    bx = tile_addr(al, ah);
    for (;;) {
        if ((int8_t)DS[bx] > (int8_t)cl) break;
        bx -= 0x80; al = (uint8_t)(al - 2);
        if (al == 0) return;
    }
    for (;;) {
        bx -= 0x80;
        if (al < 2) return;
        al = (uint8_t)(al - 2);
        if (!((int8_t)DS[bx] > (int8_t)cl)) break;
    }
    V_SPAWNED = 1;
    DS[si] = al; DS[(uint16_t)(si + 1)] = ah;
    DS[(uint16_t)(si + 9)] = 1;
    {
        uint8_t b = DS[(uint16_t)(si + 6)];
        if (b == 1 || b == 5) { DS[(uint16_t)(si + 2)] = 0xff; DS[(uint16_t)(si + 3)] = 0xff; }
        else if (b == 0x7f) { V_SPAWNED = 0; DS[(uint16_t)(si + 9)] = 0; DS[(uint16_t)(si + 4)] = 0x64; }
        else { DS[(uint16_t)(si + 2)] = 0; DS[(uint16_t)(si + 3)] = 0; }
    }
}

static void enemy_draw_alive(uint16_t si, uint8_t al, uint8_t xs)
{
    uint16_t tbl = W((uint16_t)(si + 7));
    uint16_t spr = W((uint16_t)(tbl + (uint8_t)(DS[(uint16_t)(si + 4)] + DS[(uint16_t)(si + 0xa)]) * 2));
    draw_id = 10 + (si - A_ENEMIES) / 12;
    draw_sprite(spr, (uint16_t)(spr + 0x80), 16, al, xs);
}

/* 0x1ba5: explosion animation; returns nothing */
static void enemy_dying(uint16_t si)
{
    uint8_t bl = DS[(uint16_t)(si + 9)], xs, al;
    if (bl == 7) { enemy_despawn(si); return; }
    if (bl > 7) { bl = (uint8_t)(bl - 6); if (bl == 7) { enemy_despawn(si); return; } }
    al = DS[si];
    xs = (uint8_t)(DS[(uint16_t)(si + 1)] - DS[A_CAM]);
    if ((int8_t)xs < 0 || (int8_t)xs > 0x16) { enemy_despawn(si); return; }
    if (bl <= 4) enemy_draw_alive(si, al, xs);
    {
        uint16_t spr = W((uint16_t)(0xa364 + (uint8_t)(DS[(uint16_t)(si + 9)] - 2) * 2));
        draw_id = 20 + (si - A_ENEMIES) / 12;
        draw_sprite(spr, (uint16_t)(spr + 0x80), 16, al, xs);
    }
    DS[(uint16_t)(si + 9)]++;
}

/* 0x1b1c: after movement: distance, collision with Comic, draw.
 * returns 1 if Comic died */
static int enemy_post(uint16_t si)
{
    uint8_t al = DS[si], ah = DS[(uint16_t)(si + 1)], bh, bl, xs;
    bh = (uint8_t)(ah - V_X);
    if (ah < V_X) bh = (uint8_t)-bh;
    if (bh >= 0x1e) { enemy_despawn(si); return 0; }
    if (bh < 2 && al >= V_Y) {
        bl = (uint8_t)(al - V_Y);
        if (bl < 4 && !(opt_iframes && iframe_ticks > 0) && !opt_invuln) {   /* protected: passes through */
            DS[(uint16_t)(si + 9)] = 8;
            if (opt_iframes) iframe_ticks = 18;   /* about 2 s after this hit */
            if (V_HP == 0 && V_DYING == 0) {
                iframe_ticks = 0;                     /* (no outline while dying) */
                V_DYING = 1;
                comic_death_anim();
                V_DYING = 0;
                return 1;
            }
            hurt();
            enemy_dying(si);
            return 0;
        }
    }
    xs = (uint8_t)(ah - DS[A_CAM]);
    if ((int8_t)xs < 0 || (int8_t)xs > 0x16) return 0;
    enemy_draw_alive(si, al, xs);
    return 0;
}

static void beh_bounce(uint16_t si) /* 1: 0x1d1b */
{
    uint8_t al = DS[si], ah = DS[(uint16_t)(si + 1)];
    if (!slow_skip(si, 1)) {
        ah = bounce_x(si, al, ah, 1);
        al = bounce_y(si, al, ah);
    }
    DS[si] = al; DS[(uint16_t)(si + 1)] = ah;
}

static int beh_leap(uint16_t si) /* 2: 0x1c31, returns 1 if fell off (handled) */
{
    uint8_t al = DS[si], ah = DS[(uint16_t)(si + 1)], oal = al;
    int8_t bl = (int8_t)DS[(uint16_t)(si + 3)];
    int8_t dl;
    if (bl < 0) {
        uint8_t up;
        dl = bl;
        up = (uint8_t)(-(bl >> 3));
        if (al < up) { al = oal; goto gravity; }
        al = (uint8_t)(al - up);
        if (solid_w(al, ah)) al = oal;
        goto gravity;
    } else if (bl > 0) {
        dl = bl;
        al = (uint8_t)(al + (bl >> 3));
        if ((int8_t)al >= 0x12) {
            DS[(uint16_t)(si + 9)] = 7;
            DS[si] = 0x12; DS[(uint16_t)(si + 1)] = ah;
            return 1;
        }
        if (!solid_w((uint8_t)(al + 1), ah)) goto gravity;
        dl = (int8_t)DS[(uint16_t)(si + 3)];
        al = oal;
        goto gravity;
    } else {
        if (solid_w((uint8_t)(al + 2), ah)) {
            /* on the ground: leap towards Comic */
            DS[(uint16_t)(si + 2)] = (uint8_t)(V_X >= ah ? 1 : 0xff);
            DS[(uint16_t)(si + 3)] = 0xf9;
            return 0;
        }
        dl = 0;
        al = oal;
    }
gravity:
    dl = (int8_t)(dl + 2);
    if (dl >= 0x18) dl = 0x17;
    DS[(uint16_t)(si + 3)] = (uint8_t)dl;
    if (DS[(uint16_t)(si + 0xb)] == 1) DS[(uint16_t)(si + 0xb)] = 0;
    else {
        DS[(uint16_t)(si + 0xb)]++;
        ah = bounce_x(si, al, ah, 0);
    }
    {
        uint8_t ny = al;
        if ((int8_t)DS[(uint16_t)(si + 3)] > 0 && solid_w((uint8_t)(al + 3), ah)) {
            ny = (uint8_t)((al + 1) & 0xfe);
            DS[(uint16_t)(si + 3)] = 0;
        }
        DS[si] = ny; DS[(uint16_t)(si + 1)] = ah;
    }
    return 0;
}

static int beh_roll(uint16_t si) /* 3: 0x1db8 */
{
    uint8_t al = DS[si], ah = DS[(uint16_t)(si + 1)];
    if ((int8_t)DS[(uint16_t)(si + 3)] > 0) {
        al++;
        if ((int8_t)al >= 0x11) {
            DS[(uint16_t)(si + 9)] = 7;
            DS[si] = 0x12; DS[(uint16_t)(si + 1)] = ah;
            return 1;
        }
    } else {
        uint8_t ch = 1;
        if (V_X == ah) ch = 0;
        else if (!(V_X >= ah)) ch = 0xff;
        DS[(uint16_t)(si + 2)] = ch;
    }
    if (DS[(uint16_t)(si + 0xb)] == 1) DS[(uint16_t)(si + 0xb)] = 0;
    else {
        DS[(uint16_t)(si + 0xb)]++;
        if (DS[(uint16_t)(si + 2)] == 0) DS[(uint16_t)(si + 0xb)] = 0;
        else if ((int8_t)DS[(uint16_t)(si + 2)] > 0) {
            if (solid_h(al, (uint8_t)(ah + 2))) { /* blocked */ }
            else ah++;
        } else {
            ah--;
            if (solid_h(al, ah)) ah++;
        }
    }
    if (!solid_w((uint8_t)(al + 3), ah)) {
        DS[(uint16_t)(si + 3)] = 1;
    } else if (DS[(uint16_t)(si + 3)] != 0) {
        al = (uint8_t)((al + 1) & 0xfe);
        DS[(uint16_t)(si + 3)] = 0;
    }
    DS[si] = al; DS[(uint16_t)(si + 1)] = ah;
    return 0;
}

static void beh_seek(uint16_t si) /* 4: 0x1e45 */
{
    uint8_t al = DS[si], ah = DS[(uint16_t)(si + 1)];
    uint8_t cy = V_Y, cx = V_X;
    if (DS[(uint16_t)(si + 0xb)] == 1) { DS[(uint16_t)(si + 0xb)] = 0; goto store; }
    DS[(uint16_t)(si + 0xb)]++;
    if (ah != cx) {
        if (ah < cx) {
            DS[(uint16_t)(si + 0xa)] = 5;
            if (!solid_h(al, (uint8_t)(ah + 2))) { ah++; goto store; }
        } else {
            DS[(uint16_t)(si + 0xa)] = 0;
            if (!solid_h(al, (uint8_t)(ah - 1))) { ah--; goto store; }
        }
    }
    /* vertical */
    if (al == cy) { DS[(uint16_t)(si + 0xb)] = 0; goto store; }
    if (al < cy) {
        if (!solid_w((uint8_t)(al + 2), ah)) { al++; goto store; }
        DS[(uint16_t)(si + 0xb)] = 0;
    } else {
        if (!solid_w((uint8_t)(al - 1), ah)) { al--; goto store; }
        DS[(uint16_t)(si + 0xb)] = 0;
    }
store:
    DS[si] = al; DS[(uint16_t)(si + 1)] = ah;
}

static void beh_shy(uint16_t si) /* 5: 0x1ea6 */
{
    uint8_t al = DS[si], ah = DS[(uint16_t)(si + 1)];
    int up = 0;
    if (slow_skip(si, 1)) goto store;
    ah = bounce_x(si, al, ah, 1);
    if (V_X != ah) {
        if (V_X < ah) { if (V_FACING == 0) up = 1; }
        else { if (V_FACING == 5) up = 1; }
    }
    if (!up) {
        if (V_Y == al) goto store;
        if (V_Y < al) up = 1;
    }
    if (!up) {
        if ((int8_t)al >= 0x12) { DS[(uint16_t)(si + 3)] = 0xff; goto store; }
        if (solid_w((uint8_t)(al + 2), ah)) { DS[(uint16_t)(si + 3)] = 0xff; goto store; }
        al++;
        if ((int8_t)al >= 0x12) DS[(uint16_t)(si + 3)] = 0xff;
        goto store;
    }
    if (al == 0) { DS[(uint16_t)(si + 3)] = 1; goto store; }
    al--;
    if (solid_w(al, ah)) { al++; DS[(uint16_t)(si + 3)] = 1; }
    else if (al == 0) DS[(uint16_t)(si + 3)] = 1;
store:
    DS[si] = al; DS[(uint16_t)(si + 1)] = ah;
}

/* 0x1ac0: update and draw all enemies. Returns 1 if Comic died. */
static int enemies(void)
{
    uint16_t si = A_ENEMIES;
    int i;
    V_SPAWNED = 0;
    for (i = 0; i < 4; i++, si += 12) {
        uint8_t st = DS[(uint16_t)(si + 9)];
        if (st == 0) {
            uint8_t t = DS[(uint16_t)(si + 4)];
            DS[(uint16_t)(si + 4)] = (uint8_t)(t - 1);
            if (t == 0) enemy_spawn(si);
            continue;
        }
        if (st != 1) { enemy_dying(si); continue; }
        {
            uint8_t f = (uint8_t)(DS[(uint16_t)(si + 4)] + 1);
            if (f == DS[(uint16_t)(si + 5)]) f = 0;
            DS[(uint16_t)(si + 4)] = f;
        }
        switch (DS[(uint16_t)(si + 6)]) {
        case 1: beh_bounce(si); break;
        case 2: beh_leap(si); break;
        case 3: beh_roll(si); break;
        case 4: beh_seek(si); break;
        case 5: beh_shy(si); break;
        default: continue;
        }
        if (enemy_post(si)) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Comic animations                                                    */
/* ------------------------------------------------------------------ */
static void comic_death_anim(void) /* 0x1248 */
{
    uint16_t si = 0x86a0;
    int cx;
    play(S_DEATH, 4);
    for (cx = 8; cx > 0; cx--, si += 0x140) {
        draw_map();
        if (cx > 4) draw_comic();
        enemies();
        draw_id = 2;
        draw_sprite(si, (uint16_t)(si + 0x100), 32, V_Y, (uint8_t)(V_X - DS[A_CAM]));
        do_item();
        flip();
        wait_ticks(1);
    }
}

static void beam_in(void) /* 0x159d */
{
    uint16_t si;
    int cx;
    for (cx = 15; cx > 0; cx--) {
        draw_map(); do_item(); flip(); wait_ticks(1);
        if (cx == 1 && snd_cmd(4, 0, 0)) cx = 2;
    }
    play(S_BEAM, 4);
    for (cx = 12, si = 0x9460; cx > 0; cx--, si += 0x140) {
        draw_map();
        if (cx <= 6) draw_comic();
        draw_id = 3;
        draw_sprite(si, (uint16_t)(si + 0x100), 32, V_Y, (uint8_t)(V_X - DS[A_CAM]));
        do_item(); flip(); wait_ticks(1);
    }
    draw_map(); draw_comic(); do_item(); flip(); wait_ticks(1);
}

static void beam_out(void) /* 0x1538 */
{
    uint16_t si;
    int cx;
    play(S_BEAM, 4);
    draw_map(); draw_comic(); flip(); wait_ticks(1);
    for (cx = 12, si = 0x9460; cx > 0; cx--, si += 0x140) {
        draw_map();
        if (cx > 6) draw_comic();
        draw_id = 3;
        draw_sprite(si, (uint16_t)(si + 0x100), 32, V_Y, (uint8_t)(V_X - DS[A_CAM]));
        flip(); wait_ticks(1);
    }
    draw_map(); flip(); wait_ticks(6);
}

static void door_exit_anim(void) /* 0x1094 */
{
    uint8_t xs = (uint8_t)(V_X - DS[A_CAM] - 1);
    SW(A_DOORPOS, (uint16_t)(0x141 + (uint16_t)V_Y * 320 + xs));
    wait_ticks(3);
    play(S_DOOR, 4);
    draw_map(); wait_flip();
    draw_map(); door_black(); draw_comic(); door_tiles(); wait_flip();
    draw_map(); door_black(); draw_comic(); wait_flip();
    draw_map(); door_tiles(); door_black(); door_tiles(); draw_comic(); wait_flip();
    draw_map(); draw_comic(); wait_flip();
}

static void door_enter_anim(uint8_t dy, uint8_t dx) /* 0x1111 */
{
    uint8_t xs = (uint8_t)(dx - DS[A_CAM]);
    SW(A_DOORPOS, (uint16_t)(0x141 + (uint16_t)dy * 320 + xs));
    play(S_DOOR, 4);
    draw_map(); door_black(); door_tiles(); draw_comic(); wait_flip();
    draw_map(); door_black(); draw_comic(); wait_flip();
    draw_map(); door_tiles(); door_black(); draw_comic(); door_tiles(); wait_flip();
    draw_map(); wait_flip();
}

/* 0x1298: start teleport */
static void teleport_start(void)
{
    uint8_t al = V_Y, ah = V_X, cam = DS[A_CAM], bl, dl = cam, cl;
    uint16_t bx;
    int dx;
    DS[0xd2d7] = 0;
    bl = (uint8_t)(ah - cam);
    if (V_FACING != 0) {
        SW(0xd2d8, 0xffff);
        if (bl < 6) goto fail;
        bl = (uint8_t)(bl - 6);
        ah = (uint8_t)(ah - 6);
        if (bl >= 10) goto search;
        bl = (uint8_t)(10 - bl);
        if (dl < bl) bl = (uint8_t)(bl + (uint8_t)(dl - bl));
        DS[0xd2d7] = bl;
    } else {
        SW(0xd2d8, 1);
        if (bl >= 0x11) goto fail;
        ah = (uint8_t)(ah + 6);
        bl = (uint8_t)(bl + 6);
        if ((int)(int8_t)bl - 12 <= 0) goto search;   /* sub bl,0Ch / jle */
        bl = (uint8_t)(bl - 12);
        dl = (uint8_t)(dl + bl);
        /* cmp dl,0E8h / jle is a signed compare in the original */
        if (!((int8_t)dl <= (int8_t)(uint8_t)0xe8)) { dl = (uint8_t)(dl - 0xe8); bl = (uint8_t)(bl - dl); }
        DS[0xd2d7] = bl;
    }
search:
    cl = DS[A_TILEHDR];
    al = 0x12;
    ah &= 0xfe;
    bx = tile_addr(al, ah);
    for (;;) {
        if ((int8_t)DS[bx] > (int8_t)cl) break;
        bx -= 0x80; al = (uint8_t)(al - 2);
        if (al == 0) goto fail;
    }
    dx = 2;
    for (;;) {
        bx -= 0x80;
        if (al < 2) goto fail;
        al = (uint8_t)(al - 2);
        if ((int8_t)DS[bx] > (int8_t)cl) { dx = 2; continue; }
        if (--dx == 0) break;
    }
    goto found;
fail:
    al = V_Y; ah = V_X;
found:
    DS[A_TELE] = 0;
    DS[0xd2d3] = al; DS[0xd2d4] = ah;
    DS[0xd2d5] = V_Y; DS[0xd2d6] = V_X;
    V_TELE = 1;
    play(S_TELE, 2);
}

/* 0x1348: one teleport animation step */
static void teleport_step(void)
{
    uint8_t st;
    if (DS[0xd2d7]) {
        SW(A_CAM, (uint16_t)(W(A_CAM) + W(0xd2d8)));
        DS[0xd2d7]--;
    }
    draw_map();
    if (DS[A_TELE] == 3) { V_Y = DS[0xd2d3]; V_X = DS[0xd2d4]; }
    draw_comic();
    st = DS[A_TELE];
    if (st != 5) {
        uint16_t s = W((uint16_t)(0xa37a + st * 2));
        draw_id = 50;
        draw_sprite(s, (uint16_t)(s + 0x100), 32, DS[0xd2d5], (uint8_t)(DS[0xd2d6] - DS[A_CAM]));
    }
    if (st >= 1) {
        uint16_t s = W((uint16_t)(0xa37a + (st - 1) * 2));
        draw_id = 51;
        draw_sprite(s, (uint16_t)(s + 0x100), 32, DS[0xd2d3], (uint8_t)(DS[0xd2d4] - DS[A_CAM]));
    }
    DS[A_TELE]++;
    if (DS[A_TELE] == 6) V_TELE = 0;
}

/* ------------------------------------------------------------------ */
/* Text output (BIOS teletype in mode 0Dh) and high scores             */
/* ------------------------------------------------------------------ */
static int cur_row, cur_col;

static void tty_char(int ch, int color)
{
    int r, c, p;
    const uint8_t *g = (const uint8_t *)font8x8_basic[ch & 0x7f];
    if (ch == 8) { if (cur_col > 0) cur_col--; return; }
    if (ch == 13) { cur_col = 0; return; }
    if (ch == 10) { cur_row++; return; }
    for (r = 0; r < 8; r++) {
        uint16_t a = (uint16_t)((cur_row * 8 + r) * 40 + cur_col);
        uint8_t bits = 0;
        for (c = 0; c < 8; c++) if (g[r] & (1 << c)) bits |= (uint8_t)(0x80 >> c);
        for (p = 0; p < 4; p++) {
            if (color & 0x80) { if (color & (1 << p)) VR[p][a] ^= bits; }
            else VR[p][a] = (color & (1 << p)) ? bits : 0;
        }
    }
    frame_dirty = 1;
    if (++cur_col >= 40) { cur_col = 0; cur_row++; }
}

static void tty_str(uint16_t addr, int color) /* 0x272e: '$'-terminated */
{
    while (DS[addr] != '$') tty_char(DS[addr++], color);
}

static void tty_2digits(uint8_t v) /* 0x270a */
{
    uint8_t t = 0;
    int8_t c = (int8_t)v;
    while ((c = (int8_t)(c - 10)) >= 0) t++;
    tty_char('0' + t, 0xc);
    tty_char('0' + (uint8_t)(c + 10), 0xc);
}

static void high_scores(void) /* 0x2580 */
{
    FILE *f;
    uint16_t si;
    int i, j, ins = -1;
    set_mode_d();
    load_ega(0xd4da, 0);
    f = open_game_file("COMIC.HGH", "rb");
    if (f) {
        uint8_t t[0xb4];
        size_t n = fread(t, 1, sizeof t, f);
        fclose(f);
        for (i = 0; i < (int)n; i++) DS[0xd4e5 + i] = t[i];
    } else {
        for (i = 0; i < 10; i++) memcpy(DS + 0xd4e5 + i * 18, DS + 0xd69d, 18);
    }
    for (i = 0; i < 10 && ins < 0; i++) {
        si = (uint16_t)(0xd4e5 + i * 18 + 0x10);
        for (j = 0; j < 3; j++) {
            int8_t e = (int8_t)DS[si - j], p = (int8_t)DS[0x52 - j];
            if (e < p) { ins = i; break; }
            if (e > p) break;
        }
    }
    if (ins >= 0) {
        uint16_t entry = (uint16_t)(0xd4e5 + ins * 18);
        int n = 0, ascii;
        memmove(DS + entry + 18, DS + entry, (size_t)(10 - ins - 1) * 18);
        memcpy(DS + entry + 0xe, DS + A_SCORE, 3);
        cur_row = 10; cur_col = 14; tty_str(0xd65c, 9);
        cur_row = 11; cur_col = 5;  tty_str(0xd669, 10);
        bios_flush();
        for (;;) { /* DOS function 0Ah, 13 byte buffer */
            bios_getkey(&ascii);
            if (ascii == 13) break;
            if (ascii == 8) {
                if (n > 0) { n--; tty_char(8, 15); tty_char(' ', 15); tty_char(8, 15); }
                continue;
            }
            if (ascii >= 32 && ascii < 127 && n < 12) { DS[0xd64f + n] = (uint8_t)ascii; n++; tty_char(ascii, 15); }
        }
        for (i = 0; i < n; i++) DS[entry + i] = DS[0xd64f + i];
        DS[entry + n] = '$';
        cur_row = 10; cur_col = 5; tty_str(0xd67e, 1);
        cur_row = 11; cur_col = 5; tty_str(0xd67e, 2);
        f = open_game_file("COMIC.HGH", "wb");
        if (f) { fwrite(DS + 0xd4e5, 1, 0xb4, f); fclose(f); }
    }
    {
        int row = 7;
        for (i = 0; i < 10; i++) {
            uint16_t e = (uint16_t)(0xd4e5 + i * 18);
            cur_row = row; cur_col = 8; tty_str(e, 0xb);
            cur_row = row; cur_col = 0x18;
            tty_2digits(DS[e + 0x10]); tty_2digits(DS[e + 0xf]); tty_2digits(DS[e + 0xe]);
            tty_str(0xd67b, 0xc);
            row++;
            if (i == 0) row++;
        }
    }
    bios_getkey(NULL);
}

/* ------------------------------------------------------------------ */
/* Level loading                                                       */
/* ------------------------------------------------------------------ */
static void load_shp(uint16_t si, uint16_t di, uint16_t table)
{
    char name[32];
    uint8_t frames = DS[si];
    uint16_t ax = frames, bx, dx;
    int cl;
    FILE *f;
    if (DS[(uint16_t)(si + 1)] != 1) ax = (uint16_t)(ax * 2);
    ds_string((uint16_t)(si + 3), name, sizeof name);
    f = open_game_file(name, "rb");
    if (!f) fatal_exit();
    {
        uint16_t size = (uint16_t)(ax * 160), i;
        static uint8_t t[0x2000];
        size_t n = fread(t, 1, size > sizeof t ? sizeof t : size, f);
        fclose(f);
        for (i = 0; i < n; i++) DS[(uint16_t)(di + i)] = t[i];
    }
    bx = table; dx = di;
    for (cl = frames; cl > 0; cl--) { SW(bx, dx); bx += 2; dx += 0xa0; }
    if (DS[(uint16_t)(si + 2)]) { SW(bx, (uint16_t)(dx - 0x140)); }
    if (DS[(uint16_t)(si + 1)] != 2) dx = di;
    bx = (uint16_t)(table + 10);
    for (cl = frames; cl > 0; cl--) { SW(bx, dx); bx += 2; dx += 0xa0; }
    if (DS[(uint16_t)(si + 2)]) { SW(bx, (uint16_t)(dx - 0x140)); }
}

static void load_level(void) /* 0xacc */
{
    char name[32];
    uint16_t src = (uint16_t)(LVL_BASE + W((uint16_t)(0x75a3 + V_LEVEL * 2)));
    static const uint16_t shp_dst[4] = { 0x5b88, 0x61c8, 0x6808, 0x6e48 };
    static const uint16_t shp_tab[4] = { 0x7488, 0x749c, 0x74b0, 0x74c4 };
    int i;
    for (i = 0; i < 0xcb; i++) DS[A_LEVELBUF + i] = DS[(uint16_t)(src + i)];
    ds_string(A_LEVELBUF, name, sizeof name);
    if (!read_into_ds(name, A_TILEHDR, 0x4000)) fatal_exit();
    if (V_LEVEL == 6 && V_LANTERN != 1) memset(DS + A_TILES, 0, 0x4000);
    for (i = 0; i < 3; i++) {
        static const uint16_t dst[3] = { 0x4c46, 0x514a, 0x564e };
        ds_string((uint16_t)(0x74e6 + i * 14), name, sizeof name);
        if (!read_into_ds(name, dst[i], 0x504)) fatal_exit();
    }
    for (i = 0; i < 4; i++) {
        uint16_t si = (uint16_t)(0x7514 + i * 0x11);
        if (DS[si] == 0) break;
        DS[A_SHPFRAMES + i] = (uint8_t)(DS[si] + DS[(uint16_t)(si + 2)]);
        load_shp(si, shp_dst[i], shp_tab[i]);
    }
}

/* ------------------------------------------------------------------ */
/* The game                                                            */
/* ------------------------------------------------------------------ */
enum { GO_LOOP, GO_LOAD_LEVEL, GO_LOAD_STAGE, GO_DEATH, GO_FALL, GO_END };

static int stage_exit(uint8_t newx, uint8_t stage) /* 0x1a76 */
{
    DS[A_STARTPOS] = V_Y; DS[A_STARTPOS + 1] = newx;
    V_VY = 0;
    V_SRCLEVEL = 0xff;
    V_STAGE = stage;
    play(S_STAGE, 4);
    return GO_LOAD_STAGE;
}

/* 0x19ca: move left one unit */
static int move_left(void)
{
    uint8_t al = V_Y, ah = V_X;
    if (ah == 0) {
        uint16_t di = W(A_STAGEPTR);
        if (DS[(uint16_t)(di + 3)] == 0xff) { V_MOM = 0; return GO_LOOP; }
        return stage_exit(0xfe, DS[(uint16_t)(di + 3)]);
    }
    ah--;
    if (solid_at(tile_addr((uint8_t)(al + 3), ah))) { V_MOM = 0; return GO_LOOP; }
    V_X = ah;
    V_ANIM = V_WALK;
    if (W(A_CAM) != 0 && (uint8_t)(ah - DS[A_CAM]) < 10) SW(A_CAM, (uint16_t)(W(A_CAM) - 1));
    return GO_LOOP;
}
static int move_right(void) /* 0x1a26 */
{
    uint8_t al = V_Y, ah = V_X;
    if (ah == 0xfe) {
        uint16_t di = W(A_STAGEPTR);
        if (DS[(uint16_t)(di + 4)] == 0xff) { V_MOM = 0; return GO_LOOP; }
        return stage_exit(0, DS[(uint16_t)(di + 4)]);
    }
    if (solid_at(tile_addr((uint8_t)(al + 3), (uint8_t)(ah + 2)))) { V_MOM = 0; return GO_LOOP; }
    ah++;
    V_X = ah;
    V_ANIM = V_WALK;
    if ((int16_t)W(A_CAM) < 0xe8 && (int8_t)(uint8_t)(ah - DS[A_CAM]) > 0xc) SW(A_CAM, (uint16_t)(W(A_CAM) + 1));
    return GO_LOOP;
}

/* ------------------------------------------------------------------ */
/* Port additions: settings, save games, Esc menu                      */
/* ------------------------------------------------------------------ */
static void user_path(char *out, size_t n, const char *file)
{
    snprintf(out, n, "%s/%s", plat_user_dir(), file);
}

static void cfg_load(void)
{
    char path[1200], line[128];
    FILE *f;
    user_path(path, sizeof path, "comicport.cfg");
    if (!(f = fopen(path, "r"))) return;
    while (fgets(line, sizeof line, f)) {
        int v;
        if (sscanf(line, "volume=%d", &v) == 1 && v >= 0 && v <= 10) opt_volume = v;
        if (sscanf(line, "smooth=%d", &v) == 1) opt_smooth = v != 0;
        if (sscanf(line, "modernjump=%d", &v) == 1) opt_modern = v != 0;
        if (sscanf(line, "crt=%d", &v) == 1) opt_crt = v != 0;
        if (sscanf(line, "parallax=%d", &v) == 1) opt_parallax = v != 0;
        if (sscanf(line, "inflives=%d", &v) == 1) opt_inflives = v != 0;
        if (sscanf(line, "lang=%d", &v) == 1 && v >= 0 && v < LANG_N) { opt_lang = v; lang_chosen = 1; }
        if (sscanf(line, "iframes=%d", &v) == 1) opt_iframes = v != 0;
        if (sscanf(line, "invuln=%d", &v) == 1) opt_invuln = v != 0;
        if (sscanf(line, "modernsound=%d", &v) == 1) opt_modsnd = v != 0;
        if (sscanf(line, "fullscreen=%d", &v) == 1) opt_full = v != 0;
        {
            unsigned k[6];
            int i;
            if (sscanf(line, "pad=%x,%x,%x,%x,%x,%x", &k[0], &k[1], &k[2], &k[3], &k[4], &k[5]) == 6)
                for (i = 0; i < 6; i++) if (k[i] && k[i] < 0x10000) padmap[i] = k[i];
            if (sscanf(line, "keys=%x,%x,%x,%x,%x,%x", &k[0], &k[1], &k[2], &k[3], &k[4], &k[5]) == 6)
                for (i = 0; i < 6; i++) if (k[i] > 1 && k[i] < 0x80) keymap[i] = (uint8_t)k[i];
        }
    }
    fclose(f);
}

static void cfg_save(void)
{
    char path[1200];
    FILE *f;
    user_path(path, sizeof path, "comicport.cfg");
    if (!(f = fopen(path, "w"))) return;
    opt_full = plat_get_fullscreen();
    fprintf(f, "volume=%d\nsmooth=%d\nmodernjump=%d\nmodernsound=%d\nparallax=%d\ncrt=%d\nfullscreen=%d\nkeys=%02x,%02x,%02x,%02x,%02x,%02x\n", opt_volume, opt_smooth, opt_modern, opt_modsnd, opt_parallax, opt_crt, opt_full,
            keymap[0], keymap[1], keymap[2], keymap[3], keymap[4], keymap[5]);
    fprintf(f, "pad=%x,%x,%x,%x,%x,%x\n", padmap[0], padmap[1], padmap[2], padmap[3], padmap[4], padmap[5]);
    fprintf(f, "inflives=%d\niframes=%d\ninvuln=%d\n", opt_inflives, opt_iframes, opt_invuln);
    if (lang_chosen) fprintf(f, "lang=%d\n", opt_lang);
    fclose(f);
}

#define SAVE_MAGIC "CCPORTS1"
static void slot_path(char *out, size_t n, int slot)
{
    char f[32];
    snprintf(f, sizeof f, "comic_slot%d.sav", slot);
    user_path(out, n, f);
}

/* reads the header of a save slot; returns 1 if it exists */
static int slot_info(int slot, time_t *t, int *level, int *stage)
{
    char path[1200], magic[8];
    uint8_t h[8 + 8 + 2];
    FILE *f;
    int64_t tt = 0;
    slot_path(path, sizeof path, slot);
    if (!(f = fopen(path, "rb"))) return 0;
    if (fread(h, 1, sizeof h, f) != sizeof h) { fclose(f); return 0; }
    fclose(f);
    memcpy(magic, h, 8);
    if (memcmp(magic, SAVE_MAGIC, 8) != 0) return 0;
    memcpy(&tt, h + 8, 8);
    *t = (time_t)tt; *level = h[16]; *stage = h[17];
    return 1;
}

static int save_game(int slot)
{
    char path[1200];
    FILE *f;
    int64_t tt = (int64_t)time(NULL);
    uint8_t ls[2];
    int p, ok;
    slot_path(path, sizeof path, slot);
    if (!(f = fopen(path, "wb"))) return 0;
    ls[0] = V_LEVEL; ls[1] = V_STAGE;
    ok = fwrite(SAVE_MAGIC, 1, 8, f) == 8 && fwrite(&tt, 8, 1, f) == 1 && fwrite(ls, 1, 2, f) == 2 &&
         fwrite(DS, 1, 0x10000, f) == 0x10000;
    for (p = 0; p < 4 && ok; p++) ok = fwrite(VR[p], 1, 0x10000, f) == 0x10000;
    ok = ok && fwrite(PAL, 1, 16, f) == 16 && fwrite(&vstart, 2, 1, f) == 1;
    if (fclose(f) != 0) ok = 0;
    return ok;
}

static int load_game(int slot)
{
    char path[1200], magic[8];
    static uint8_t ds[0x10000], vr[4][0x10000];
    uint8_t pal[16], ls[2];
    uint16_t vs;
    int64_t tt;
    FILE *f;
    int p, ok;
    slot_path(path, sizeof path, slot);
    if (!(f = fopen(path, "rb"))) return 0;
    ok = fread(magic, 1, 8, f) == 8 && memcmp(magic, SAVE_MAGIC, 8) == 0 &&
         fread(&tt, 8, 1, f) == 1 && fread(ls, 1, 2, f) == 2 && fread(ds, 1, 0x10000, f) == 0x10000;
    for (p = 0; p < 4 && ok; p++) ok = fread(vr[p], 1, 0x10000, f) == 0x10000;
    ok = ok && fread(pal, 1, 16, f) == 16 && fread(&vs, 2, 1, f) == 1;
    fclose(f);
    if (!ok) return 0;
    memcpy(DS, ds, sizeof ds);
    memcpy(VR, vr, sizeof vr);
    memcpy(PAL, pal, 16);
    snd_cmd(3, 0, 0);
    k_door = k_jump = k_tele = k_left = k_right = k_fire = 0;
    tick_flag = 0;
    dl_invalidate_all();
    shown.valid = prevshown.valid = prev2shown.valid = 0;
    vstart = vs;
    map_gen++;
    page_gen[0] = page_gen[1] = map_gen;
    page_cam[0] = page_cam[1] = W(A_CAM);
    page_overlay[0] = page_overlay[1] = 0;
    compute_sky();
    present();
    return 1;
}

static void vput(uint16_t base, int x, int y, int c)
{
    uint16_t a = (uint16_t)(base + y * 40 + (x >> 3));
    uint8_t m = (uint8_t)(0x80 >> (x & 7));
    int p;
    for (p = 0; p < 4; p++) { if ((c >> p) & 1) VR[p][a] |= m; else VR[p][a] &= (uint8_t)~m; }
}
static void vfill(uint16_t base, int x, int y, int w, int h, int c)
{
    int i, j;
    for (j = 0; j < h; j++) for (i = 0; i < w; i++) vput(base, x + i, y + j, c);
}
static void vtext(uint16_t base, int x, int y, const char *s, int c)
{
    while (*s) {
        const char *g = glyph(u8next(&s));
        int r, b;
        for (r = 0; r < 8; r++) for (b = 0; b < 8; b++) if (g[r] & (1 << b)) vput(base, x + b, y + r, c);
        x += 8;
    }
}



#define PORT_VERSION "1.0"
enum { M_VOLUME, M_FULL, M_CRT, M_LANG, M_MODFEAT, M_CHEATS, M_SAVE, M_LOAD, M_KEYS, M_RESTART, M_TITLE, M_INFO, M_QUIT, M_COUNT };
static int menu_ingame;   /* 0 = opened on a title screen */

static void menu_draw(int sel, int slot, const char *msg)
{
    const char *const items[M_COUNT] = { T(M_VOLUME), T(M_FULL), T(M_CRT), T(M_LANG), T(M_MODFEAT), T(MF_CHEATS),
        T(M_SAVE), T(M_LOAD), T(M_KEYS), T(M_RESTART), T(M_TITLE), T(M_INFO), T(M_QUIT) };
    uint16_t pg = vstart;
    char buf[64];
    int i, y;
    dl_invalidate_page(pg);
    shown.valid = 0;
    if (page_index(pg) >= 0) page_menu[page_index(pg)] = 1;
    vfill(pg, MBX, 10, MBW, 156, 7);
    vfill(pg, MBX + 1, 11, MBW - 2, 154, 0);
    vtext(pg, MCX - u8len(menu_ingame ? T(PAUSE) : T(MENU)) * 4, 13, menu_ingame ? T(PAUSE) : T(MENU), 14);
    for (i = 0; i < M_COUNT; i++) {
        int col = i == sel ? 15 : 7, on = -1;
        if (!menu_ingame && (i == M_SAVE || i == M_TITLE)) col = 8;
        y = 24 + i * 9;
        if (i == sel) vtext(pg, 22, y, ">", 14);
        vtext(pg, 32, y, items[i], col);
        if (i == M_VOLUME) {
            int k;
            for (k = 0; k < 10; k++) vfill(pg, MRX - 70 + k * 7, y, 5, 8, k < opt_volume ? 10 : 8);
        }
        if (i == M_FULL) on = plat_get_fullscreen();
        if (i == M_CRT) on = opt_crt;
        if (on >= 0) vtext(pg, MRX - u8len(on ? T(ON) : T(OFF)) * 8, y, on ? T(ON) : T(OFF), col);
        if (i == M_LANG) vtext(pg, MRX - u8len(T(LANGNAME)) * 8, y, T(LANGNAME), col);
        if (i == M_SAVE || i == M_LOAD) {
            snprintf(buf, sizeof buf, "< %d >", slot);
            vtext(pg, MRX - 40, y, buf, col);
        }
    }
    if (msg && *msg) {
        vtext(pg, MCX - u8len(msg) * 4, 147, msg, 14);
    } else if (sel == M_SAVE || sel == M_LOAD) {
        time_t t; int lv, st;
        if (slot_info(slot, &t, &lv, &st)) {
            struct tm *tm = localtime(&t);
            snprintf(buf, sizeof buf, "%s %d", tr_tab[opt_lang][T_LV0 + (lv & 7)], st + 1);
            vtext(pg, MCX - u8len(buf) * 4, 143, buf, 11);
            if (tm) {
                strftime(buf, sizeof buf, "%d.%m.%y %H:%M", tm);
                vtext(pg, MCX - u8len(buf) * 4, 153, buf, 11);
            }
        } else vtext(pg, MCX - u8len(T(EMPTY)) * 4, 147, T(EMPTY), 8);
    } else {
        vtext(pg, MCX - u8len(T(ESC_RESUME)) * 4, 147, T(ESC_RESUME), 8);
    }
    frame_dirty = 1;
    present();
}

/* ---- key configuration ---- */
static const uint8_t default_keymap[6] = { 0x39, 0x52, 0x4b, 0x4d, 0x38, 0x3a };

static const char *key_name(int sc)
{
    static const char *const n[0x59] = {
        "?", "Esc", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "ß", "´", "Backsp", "Tab",
        "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", "Ü", "+", "Enter", "Ctrl", "A", "S",
        "D", "F", "G", "H", "J", "K", "L", "Ö", "Ä", "^", "Shift L", "#", "Y", "X", "C", "V",
        "B", "N", "M", ",", ".", "-", "Shift R", "Num *", "Alt", "Space", "Caps", "F1", "F2", "F3",
        "F4", "F5", "F6", "F7", "F8", "F9", "F10", "Num", "Scroll", "Home", "Up", "PgUp",
        "Num -", "Left", "Num 5", "Right", "Num +", "End", "Down", "PgDn", "Ins", "Del",
        "?", "?", "<", "F11", "F12" };
    static char buf[8];
    if (sc > 0 && sc < 0x59) return n[sc];
    snprintf(buf, sizeof buf, "#%02X", sc & 0xff);
    return buf;
}

/* display order: left, right, jump, fire, door, teleport */
static const int key_order[6] = { 2, 3, 0, 1, 4, 5 };

static const char *pad_name(unsigned mask)
{
    static const char *const n[16] = { "D-Up", "D-Down", "D-Left", "D-Right", "Start", "Back", "L-Stick",
                                       "R-Stick", "LB", "RB", "LT", "RT", "A", "B", "X", "Y" };
    static char buf[24];
    int i, k = 0;
    buf[0] = 0;
    for (i = 12; i < 28 && k < 2; i++) {   /* face buttons first */
        int b = i & 15;
        if (mask & PB(b)) {
            if (k) strcat(buf, "/");
            strcat(buf, n[b]);
            k++;
        }
    }
    if (strlen(buf) > 8) { buf[7] = '+'; buf[8] = 0; }
    return buf;
}

/* sel: 0 = device, 1..6 = actions, 7 = defaults, 8 = back */
static void keys_draw(int sel, int pad, int capturing, const char *msg)
{
    if (page_index(vstart) >= 0) page_menu[page_index(vstart)] = 1;
    const char *const labels[9] = { T(K_DEVICE), T(K_LEFT), T(K_RIGHT), T(K_JUMP), T(K_FIRE),
                                    T(K_DOOR), T(K_TELE), T(K_DEFAULTS), T(BACK) };
    uint16_t pg = vstart;
    int i;
    dl_invalidate_page(pg);
    shown.valid = 0;
    vfill(pg, MBX, 12, MBW, 150, 7);
    vfill(pg, MBX + 1, 13, MBW - 2, 148, 0);
    vtext(pg, MCX - u8len(T(K_TITLE)) * 4, 18, T(K_TITLE), 14);
    for (i = 0; i < 9; i++) {
        int y = 32 + i * 11, col = i == sel ? 15 : 7;
        if (i == sel) vtext(pg, 22, y, ">", 14);
        vtext(pg, 32, y, labels[i], col);
        if (i == 0) {
            char dv[40];
            snprintf(dv, sizeof dv, "<%s>", pad ? T(K_GAMEPAD) : T(K_KEYBOARD));
            vtext(pg, MRX + 4 - u8len(dv) * 8, y, dv, i == sel ? 11 : 3);
        }
        if (i >= 1 && i <= 6) {
            int a = key_order[i - 1];
            const char *nm = (capturing && i == sel) ? "..." : (pad ? pad_name(padmap[a]) : key_name(keymap[a]));
            vtext(pg, MRX - 64, y, nm, (capturing && i == sel) ? 14 : (i == sel ? 11 : 3));
        }
    }
    if (capturing) {
        const char *t = pad ? T(K_PRESSBTN) : T(K_PRESSKEY);
        vtext(pg, MCX - u8len(t) * 4, 141, t, 14);
    } else if (msg && *msg) vtext(pg, MCX - u8len(msg) * 4, 141, msg, 14);
    else vtext(pg, MCX - u8len(T(K_CHANGE)) * 4, 141, T(K_CHANGE), 8);
    frame_dirty = 1;
    present();
}

/* ---- accessibility ---- */
static void access_draw(int sel)
{
    const char *const it[4] = { T(CH_LIVES), T(CH_IFRAMES), T(CH_INVULN), T(BACK) };
    const int hl[3][3] = { { T_CH_A1, T_CH_A2, -1 }, { T_CH_B1, T_CH_B2, T_CH_B3 }, { T_CH_C1, T_CH_C2, -1 } };
    uint16_t pg = vstart;
    int i;
    dl_invalidate_page(pg);
    shown.valid = 0;
    if (page_index(pg) >= 0) page_menu[page_index(pg)] = 1;
    vfill(pg, MBX, 10, MBW, 156, 7);
    vfill(pg, MBX + 1, 11, MBW - 2, 154, 0);
    vtext(pg, MCX - u8len(T(CH_TITLE)) * 4, 13, T(CH_TITLE), 14);
    for (i = 0; i < 4; i++) {
        int y = 31 + i * 12, col = i == sel ? 15 : 7;
        if (i == sel) vtext(pg, 22, y, ">", 14);
        vtext(pg, 32, y, it[i], col);
        if (i < 3) {
            int on = i == 0 ? opt_inflives : i == 1 ? opt_iframes : opt_invuln;
            vtext(pg, MRX - u8len(on ? T(ON) : T(OFF)) * 8, y, on ? T(ON) : T(OFF), col);
        }
    }
    if (sel < 3)
        for (i = 0; i < 3; i++)
            if (hl[sel][i] >= 0) vtext(pg, 24, 92 + i * 10, tr_tab[opt_lang][hl[sel][i]], 7);
    vtext(pg, MCX - u8len(T(ESC_BACK)) * 4, 147, T(ESC_BACK), 8);
}

static void access_menu(void)
{
    int sel = 0, scan, ascii, redraw = 1;
    bios_flush();
    for (;;) {
        if (redraw) { access_draw(sel); redraw = 0; }
        idle();
        if (!bios_trykey(&scan, &ascii)) continue;
        redraw = 1;
        if (scan == 0x01) break;
        if (scan == 0x48) sel = (sel + 3) % 4;
        else if (scan == 0x50) sel = (sel + 1) % 4;
        else if (scan == 0x4b || scan == 0x4d || scan == 0x1c || scan == 0x39) {
            if (sel == 0) opt_inflives = !opt_inflives;
            else if (sel == 1) { opt_iframes = !opt_iframes; iframe_ticks = 0; }
            else if (sel == 2) opt_invuln = !opt_invuln;
            else if (scan == 0x1c || scan == 0x39) break;
        }
    }
    bios_flush();
}

/* ---- info ---- */
static void info_screen(void)
{
    uint16_t pg = vstart;
    char v[48];
    int scan, ascii;
    dl_invalidate_page(pg);
    shown.valid = 0;
    if (page_index(pg) >= 0) page_menu[page_index(pg)] = 1;
    vfill(pg, MBX, 10, MBW, 156, 7);
    vfill(pg, MBX + 1, 11, MBW - 2, 154, 0);
    vtext(pg, MCX - u8len(T(M_INFO)) * 4, 13, T(M_INFO), 14);
    vtext(pg, MCX - 13 * 4, 36, "Captain Comic", 15);
    vtext(pg, MCX - 21 * 4, 48, "1988 by Michael Denio", 7);
    vtext(pg, MCX - 18 * 4, 76, "Port by PixelWambo", 15);
    vtext(pg, MCX - 16 * 4, 88, "made with Claude", 7);
    snprintf(v, sizeof v, "%s %s", T(VERSION), PORT_VERSION);
    vtext(pg, MCX - u8len(v) * 4, 116, v, 11);
    vtext(pg, MCX - u8len(T(ESC_BACK)) * 4, 147, T(ESC_BACK), 8);
    bios_flush();
    for (;;) {
        idle();
        if (!bios_trykey(&scan, &ascii)) continue;
        if (scan == 0x01 || scan == 0x1c || scan == 0x39) break;
    }
    bios_flush();
}

/* ---- language: the list, like at the first start ---- */
static void lang_menu(void)
{
    int sel = opt_lang, scan, ascii, redraw = 1, i;
    bios_flush();
    for (;;) {
        if (redraw) {
            uint16_t pg = vstart;
            const char *h = tr_tab[sel][T_S_LANG];
            dl_invalidate_page(pg);
            shown.valid = 0;
            if (page_index(pg) >= 0) page_menu[page_index(pg)] = 1;
            vfill(pg, MBX, 10, MBW, 156, 7);
            vfill(pg, MBX + 1, 11, MBW - 2, 154, 0);
            vtext(pg, MCX - u8len(h) * 4, 13, h, 14);
            for (i = 0; i < LANG_N; i++) {
                const char *n = tr_tab[i][T_LANGNAME];
                int y = 33 + i * 14;
                if (i == sel) vtext(pg, MCX - u8len(n) * 4 - 16, y, ">", 14);
                vtext(pg, MCX - u8len(n) * 4, y, n, i == sel ? 15 : (i == opt_lang ? 11 : 7));
            }
            vtext(pg, MCX - u8len(tr_tab[sel][T_ESC_BACK]) * 4, 147, tr_tab[sel][T_ESC_BACK], 8);
            redraw = 0;
        }
        idle();
        if (!bios_trykey(&scan, &ascii)) continue;
        redraw = 1;
        if (scan == 0x01) break;
        if (scan == 0x48) sel = (sel + LANG_N - 1) % LANG_N;
        else if (scan == 0x50) sel = (sel + 1) % LANG_N;
        else if (scan == 0x1c || scan == 0x39) { opt_lang = sel; break; }
    }
    bios_flush();
}

/* ---- modern features ---- */
static void modern_draw(int sel)
{
    const char *const it[5] = { T(MF_SOUND), T(MF_SMOOTH), T(MF_PARALLAX), T(MF_JUMP), T(BACK) };
    uint16_t pg = vstart;
    int i;
    dl_invalidate_page(pg);
    shown.valid = 0;
    if (page_index(pg) >= 0) page_menu[page_index(pg)] = 1;
    vfill(pg, MBX, 10, MBW, 156, 7);
    vfill(pg, MBX + 1, 11, MBW - 2, 154, 0);
    vtext(pg, MCX - u8len(T(MF_TITLE)) * 4, 13, T(MF_TITLE), 14);
    for (i = 0; i < 5; i++) {
        int y = 31 + i * 12, col = i == sel ? 15 : 7, on = -1;
        if (i == sel) vtext(pg, 22, y, ">", 14);
        vtext(pg, 32, y, it[i], col);
        if (i == 0) on = opt_modsnd;
        if (i == 1) on = opt_smooth;
        if (i == 2) on = opt_parallax;
        if (i == 3) on = opt_modern;
        if (on >= 0) vtext(pg, MRX - u8len(on ? T(ON) : T(OFF)) * 8, y, on ? T(ON) : T(OFF), col);
    }
    vtext(pg, MCX - u8len(T(ESC_BACK)) * 4, 147, T(ESC_BACK), 8);
}

static void modern_menu(int ingame)
{
    int sel = 0, scan, ascii, redraw = 1;
    bios_flush();
    for (;;) {
        if (redraw) { modern_draw(sel); redraw = 0; }
        idle();
        if (!bios_trykey(&scan, &ascii)) continue;
        redraw = 1;
        if (scan == 0x01) break;
        if (scan == 0x48) sel = (sel + 4) % 5;
        else if (scan == 0x50) sel = (sel + 1) % 5;
        else if (scan == 0x4b || scan == 0x4d || scan == 0x1c || scan == 0x39) {
            int enter = scan == 0x1c || scan == 0x39;
            switch (sel) {
            case 0:
                opt_modsnd = !opt_modsnd; plat_set_sound_style(opt_modsnd);
                if (ingame || !snd_cmd(4, 0, 0)) play(S_ITEM, 4);
                break;
            case 1: opt_smooth = !opt_smooth; break;
            case 2: opt_parallax = !opt_parallax; break;
            case 3: opt_modern = !opt_modern; break;
            default: if (enter) goto out;
            }
        }
    }
out:
    bios_flush();
}

static void keys_menu(void)
{
    static int pad = 0;
    int sel = 1, scan, ascii, redraw = 1;
    const char *msg = "";
    bios_flush();
    for (;;) {
        if (redraw) { keys_draw(sel, pad, 0, msg); redraw = 0; }
        idle();
        if (!bios_trykey(&scan, &ascii)) continue;
        redraw = 1;
        msg = "";
        if (scan == 0x01) break;
        if (scan == 0x48) sel = (sel + 8) % 9;
        else if (scan == 0x50) sel = (sel + 1) % 9;
        else if (sel == 0 && (scan == 0x4b || scan == 0x4d || scan == 0x1c || scan == 0x39)) pad = !pad;
        else if (scan == 0x1c || scan == 0x39) {
            if (sel == 8) break;
            if (sel == 7) {
                if (pad) memcpy(padmap, default_padmap, sizeof padmap);
                else memcpy(keymap, default_keymap, 6);
                msg = T(MSG_DEFAULTS);
                continue;
            }
            if (sel == 0) continue;
            keys_draw(sel, pad, 1, "");
            if (!pad) {
                lastkey = 0;
                while (lastkey == 0) idle();       /* next key press (make code) */
                {
                    int code = lastkey, a = key_order[sel - 1], i;
                    if (code == 0x01) msg = T(MSG_CANCEL);
                    else if (code >= 0x3b && code <= 0x3e) msg = T(MSG_FKEYS);
                    else {
                        for (i = 0; i < 6; i++)          /* already used: swap */
                            if (i != a && keymap[i] == code) keymap[i] = keymap[a];
                        keymap[a] = (uint8_t)code;
                        if (sel < 6) sel++;
                    }
                }
            } else {
                last_padbtn = -1;
                lastkey = 0;
                while (last_padbtn < 0 && lastkey != 0x01) idle();   /* next button (Esc cancels) */
                {
                    int b = last_padbtn, a = key_order[sel - 1], i;
                    if (lastkey == 0x01 || b == PB_START || b == PB_BACK) msg = T(MSG_CANCEL);
                    else {
                        unsigned old = padmap[a];
                        for (i = 0; i < 6; i++)          /* already used: take it away there */
                            if (i != a && (padmap[i] & PB(b))) {
                                padmap[i] &= ~PB(b);
                                if (!padmap[i]) padmap[i] = old & ~PB(b) ? old & ~PB(b) : old;
                            }
                        padmap[a] = PB(b);
                        if (sel < 6) sel++;
                    }
                }
                { int t; for (t = 0; t < 4; t++) idle(); }
            }
            k_door = k_jump = k_tele = k_left = k_right = k_fire = 0;
            bios_flush();
        }
    }
    bios_flush();
}

/* returns 1 if a game was loaded */
static int pause_menu(int ingame)
{
    static int slot = 1;
    static uint8_t bg[4][8000];
    int sel = 0, armed = 0, scan, ascii, redraw = 1, loaded = 0, p;
    uint16_t bgpage = vstart;
    char msg[80] = "";
    int confirm = -1, confirms = 0;
    menu_ingame = ingame;
    for (p = 0; p < 4; p++) for (scan = 0; scan < 8000; scan++) bg[p][scan] = VR[p][(uint16_t)(bgpage + scan)];
    if (!ingame) armed = 1;
    bios_flush();
    for (;;) {
        if (redraw) { menu_draw(sel, slot, msg); redraw = 0; }
        idle();
        if (k_pause == 0) armed = 1;
        if (!bios_trykey(&scan, &ascii)) continue;
        msg[0] = 0;
        redraw = 1;
        if (!((scan == 0x1c || scan == 0x39) && sel == confirm)) { confirm = -1; confirms = 0; }
        if (ascii == 'q' || ascii == 'Q') { cfg_save(); longjmp(quit_jmp, 1); }
        if (scan == 0x01) { if (armed) break; continue; }
        if (scan == 0x48) sel = (sel + M_COUNT - 1) % M_COUNT;
        else if (scan == 0x50) sel = (sel + 1) % M_COUNT;
        else if (scan == 0x4b || scan == 0x4d || scan == 0x1c || scan == 0x39) {
            int d = scan == 0x4b ? -1 : 1, enter = scan == 0x1c || scan == 0x39;
            switch (sel) {
            case M_VOLUME:
                if (enter) break;
                opt_volume += d;
                if (opt_volume < 0) opt_volume = 0;
                if (opt_volume > 10) opt_volume = 10;
                plat_set_volume(opt_volume);
                if (ingame || !snd_cmd(4, 0, 0)) play(S_FIRE, 4);   /* don't cut the title music */
                break;
            case M_FULL:
                plat_set_fullscreen(!plat_get_fullscreen());
                { int t; for (t = 0; t < 30; t++) idle(); }  /* let the window switch */
                break;
            case M_CRT: opt_crt = !opt_crt; plat_set_crt(opt_crt); break;
            case M_MODFEAT: if (enter) modern_menu(ingame); break;
            case M_INFO: if (enter) info_screen(); break;
            case M_CHEATS: if (enter) access_menu(); break;
            case M_LANG:
                if (enter) lang_menu();
                else opt_lang = (opt_lang + (d < 0 ? LANG_N - 1 : 1)) % LANG_N;
                lang_chosen = 1;
                break;
            case M_SAVE:
            case M_LOAD:
                if (!enter) { slot = (slot + 4 + d) % 5 + 1; break; }
                if (sel == M_SAVE && !ingame) { snprintf(msg, sizeof msg, "%s", T(MSG_ONLYGAME)); break; }
                if (sel == M_SAVE) snprintf(msg, sizeof msg, "%s", save_game(slot) ? T(MSG_SAVED) : T(MSG_SAVEERR));
                else {
                    if (load_game(slot)) {
                        loaded = 1;
                        if (!ingame) { cfg_save(); longjmp(quit_jmp, 5); }   /* start the loaded game */
                        goto done;
                    }
                    snprintf(msg, sizeof msg, T(MSG_SLOTEMPTY), slot);
                }
                break;
            case M_KEYS: if (enter) keys_menu(); break;
            case M_RESTART:
                if (!enter) break;
                /* asks twice: the current game would be lost */
                if (confirm != sel) { confirm = sel; confirms = 1; snprintf(msg, sizeof msg, "%s", T(MSG_RESTART)); continue; }
                if (confirms == 1) { confirms = 2; snprintf(msg, sizeof msg, "%s", T(MSG_REALLY)); continue; }
                cfg_save();
                longjmp(quit_jmp, 4);
            case M_TITLE:
            case M_QUIT:
                if (!enter) break;
                if (sel == M_TITLE && !ingame) { snprintf(msg, sizeof msg, "%s", T(MSG_ALREADY)); break; }
                if (confirm != sel) {    /* ask once more */
                    confirm = sel;
                    snprintf(msg, sizeof msg, "%s", T(MSG_AGAIN));
                    continue;
                }
                cfg_save();
                longjmp(quit_jmp, sel == M_TITLE ? 3 : 1);
            }
        }
    }
done:
    cfg_save();
    pause_req = 0;                        /* (a P typed in the menu) */
    if (!loaded) {   /* put back what was under the menu */
        for (p = 0; p < 4; p++) for (scan = 0; scan < 8000; scan++) VR[p][(uint16_t)(bgpage + scan)] = bg[p][scan];
        if (page_index(bgpage) >= 0) page_menu[page_index(bgpage)] = 0;
        present();
    }
    return loaded;
}

static void game_over(void) /* 0x140a */
{
    draw_map();
    draw_block(0xc6c4, (uint16_t)(W(A_PAGE) + 0xa05), 16, 48);
    wait_flip();
    play(S_GAMEOVER, 2);
    bios_flush();
    bios_getkey(NULL);
    high_scores();
}

static void victory(void) /* 0x1489 */
{
    int i;
    beam_out();
    for (i = 0; i < 20; i++) { play(S_TALLY, 3); add_score(10); wait_ticks(1); }
    while (V_LIVES != 0) {
        for (i = 0; i < 10; i++) { play(S_TALLY, 3); add_score(10); wait_ticks(1); }
        lose_life();
        wait_ticks(3);
    }
    play(S_TITLE, 4);
    load_ega(0xd2de, W(A_PAGE));
    pal_black();
    flip();
    pal_fadein();
    wait_ticks(20);
    bios_flush();
    bios_getkey(NULL);
    draw_map();
    draw_block(0xc6c4, (uint16_t)(W(A_PAGE) + 0xa05), 16, 48);
    flip();
    bios_flush();
    bios_getkey(NULL);
    high_scores();
}

/* 0x181b + 0x184a.  Returns GO_END for game over, else GO_LOAD_STAGE-like respawn */
static int fell_or_died(int fell)
{
    iframe_ticks = 0;                     /* no outline while dying */
    if (fell) {
        uint8_t al = V_Y;
        if (!((int8_t)al > 0x13)) {
            V_ANIM = 4;
            draw_map();
            draw_comic_partial((0x14 - al) * 8);
            flip();
            wait_ticks(1);
        }
    }
    draw_map(); flip(); wait_ticks(2);
    play(S_FALL, 4);
    wait_ticks(15);
    if (!opt_inflives) {               /* accessibility: unlimited lives */
        if (V_LIVES == 0) { game_over(); return GO_END; }
        lose_life();
    }
    iframe_ticks = 0;
    V_WALK = 0; V_AIR = 0; V_MOM = 0; V_VY = 0; V_JCNT = 4; V_ANIM = 0;
    V_HP = 0; V_RECHARGE = 6; V_FIRERATE = 2;
    return GO_LOOP;
}

/* 0xc75 part 1: select stage and render the map */
static void select_stage(void)
{
    static const uint16_t maps[3] = { 0x4c4a, 0x514e, 0x5652 };
    static const uint16_t stg[3] = { 0x7558, 0x7571, 0x758a };
    uint8_t al = V_STAGE;
    int i = al == 0 ? 0 : (al == 1 ? 1 : 2);
    SW(A_MAPPTR, maps[i]);
    SW(A_STAGEPTR, stg[i]);
    prerender_map();
}

static void respawn_setup(void) /* 0xcd5 */
{
    int i;
    uint16_t ax;
    jump_edge = jump_buf = coyote = 0;
    V_TELE = 0;
    for (i = 0; i < 5; i++) SW((uint16_t)(A_FIREBALLS + i * 6), 0xffff);
    V_Y = DS[A_STARTPOS]; V_X = DS[A_STARTPOS + 1];
    ax = (uint16_t)V_X;
    ax = (ax < 0xb) ? 0 : (uint16_t)(ax - 0xb);
    if (ax >= 0xe8) ax = 0xe8;
    SW(A_CAM, ax);
    enemies_init();
}

static void run_game(int go)
{
    int i;
    uint8_t sy, sx;

    for (;;) {
        if (go == GO_END) return;
        if (go == GO_LOAD_LEVEL) { load_level(); go = GO_LOAD_STAGE; }
        if (go == GO_LOAD_STAGE) {
            select_stage();
            if ((int8_t)V_SRCLEVEL >= 0) {
                uint16_t si = (uint16_t)(W(A_STAGEPTR) + 5);
                int found = 0;
                for (i = 0; i < 3; i++, si += 4) {
                    if (V_SRCLEVEL == DS[(uint16_t)(si + 2)] && V_SRCSTAGE == DS[(uint16_t)(si + 3)]) {
                        DS[A_STARTPOS] = DS[si];
                        DS[A_STARTPOS + 1] = (uint8_t)(DS[(uint16_t)(si + 1)] + 1);
                        found = 1; break;
                    }
                }
                if (!found) fatal_exit();
            }
            respawn_setup();
            if (V_SRCLEVEL == 0xfe) beam_in();
            else if (V_SRCLEVEL != 0xff) door_exit_anim();
            V_SRCLEVEL = 0xff;
            go = GO_LOOP;
        }
        if (go == GO_DEATH || go == GO_FALL) {
            go = fell_or_died(go == GO_FALL);
            if (go == GO_END) return;
            respawn_setup();
            continue;
        }

        /* ---- main loop: 0x161f ---- */
        pause_req = 0;                    /* (a P pressed on the title screens) */
        for (;;) {
            bios_flush();
            if (pause_req) {
                /* pause: the picture stays as it is, only a small note in the frame */
                pause_req = 0; game_paused = 1; frame_dirty = 1;
                plat_speaker(0, 0, 0, plat_time_us());
                spk_sent_state = 0;
                {
                int start_was = k_pause;
                while (!pause_req) {          /* (closing the window still quits) */
                    process_events();
                    if (k_pause && !start_was) pause_req = 1;   /* gamepad Start ends it too */
                    start_was = k_pause;
                    if (frame_dirty) { present(); frame_dirty = 0; }
                    plat_sleep_ms(10);
                }
                while (k_pause) { process_events(); plat_sleep_ms(10); }   /* (no menu right after) */
                }
                pause_req = 0; game_paused = 0; frame_dirty = 1;
                next_tick_us = 0;                         /* the clock restarts from now */
                bq_head = bq_tail = 0;
            }
            while (tick_flag != 1) {
                if (V_AIR != 1 && k_jump != 1) V_JCNT = V_JUMPPOW;
                idle();
                bios_flush();
                /* modern jump: a jump press on the ground starts the next game step
                 * right away instead of waiting up to 110 ms for the regular one.
                 * The step grid restarts from here, so the game speed is unchanged. */
                if (opt_modern && jump_edge && V_AIR == 0 && V_TELE == 0 && V_JCNT != 1 && tick_flag != 1) {
                    uint64_t now = plat_time_us();
                    if (now - tick_time_us >= 40000) {
                        tick_flag = 1; tick_div = 0;
                        tick_time_us = now;
                        next_tick_us = now + 54925;
                    }
                }
            }
            tick_flag = 0;
#ifdef COMIC_TEST
            if (comic_test_tick) comic_test_tick();
#endif
            if (iframe_ticks > 0) iframe_ticks--;

            if (V_WINTIMER != 0) {
                V_WINTIMER--;
                if (V_WINTIMER == 1) { victory(); return; }
            }
            {
                uint8_t ch = (uint8_t)(V_WALK + 1);
                if (ch == 4) ch = 1;
                V_WALK = ch;
            }
            V_ANIM = 0;
            if (V_RECHARGE != 0) { V_RECHARGE--; hp_up(); }
            if (opt_modern) {   /* jump pressed shortly before landing still counts */
                if (jump_edge) { jump_buf = 3; jump_edge = 0; }
                else if (jump_buf) jump_buf--;
            } else jump_edge = jump_buf = 0;

        teleport_check:
            if (V_TELE != 0) { teleport_step(); goto after_comic; }

            sy = V_Y; sx = V_X;
            if (V_AIR == 0) {
                /* ---- on the ground ---- */
                coyote = 0;
                if (k_jump == 1) {
                    if (V_JCNT != 1) { V_AIR = 1; jump_buf = 0; goto airborne; }
                    if (opt_modern && jump_buf) { V_JCNT = V_JUMPPOW; jump_buf = 0; V_AIR = 1; goto airborne; }
                } else V_JCNT = V_JUMPPOW;

                if (k_door == 1) {
                    uint16_t bx = (uint16_t)(W(A_STAGEPTR) + 5);
                    for (i = 0; i < 3; i++, bx += 4) {
                        if (sy == DS[bx] && (uint8_t)(sx - DS[(uint16_t)(bx + 1)]) < 3 && V_DOORKEY == 1) {
                            uint8_t lv = DS[(uint16_t)(bx + 2)], st = DS[(uint16_t)(bx + 3)];
                            door_enter_anim(DS[bx], DS[(uint16_t)(bx + 1)]);
                            V_SRCLEVEL = V_LEVEL; V_SRCSTAGE = V_STAGE;
                            V_STAGE = st; V_LEVEL = lv;
                            go = (V_LEVEL != V_SRCLEVEL) ? GO_LOAD_LEVEL : GO_LOAD_STAGE;
                            goto restart;
                        }
                    }
                }
                if (k_tele == 1 && V_WAND == 1) { teleport_start(); goto teleport_check; }

                V_MOM = 0;
                if (k_left == 1) {
                    V_MOM = 0xfb;
                    if (V_FACING != 5 && !opt_modern) V_FACING = 5;   /* original: turning costs a step */
                    else {
                        V_FACING = 5;
                        if ((go = move_left()) != GO_LOOP) goto restart;
                    }
                }
                if (k_right == 1) {
                    V_MOM = 5;
                    if (V_FACING != 0 && !opt_modern) V_FACING = 0;   /* original: turning costs a step */
                    else {
                        V_FACING = 0;
                        if ((go = move_right()) != GO_LOOP) goto restart;
                    }
                }
                sy = V_Y; sx = V_X;
                {
                    uint16_t a = tile_addr((uint8_t)(sy + 4), sx);
                    if (!solid_at(a) && !((sx & 1) && solid_at((uint16_t)(a + 1)))) {
                        V_VY = 8;
                        if ((int8_t)V_MOM < 0) V_MOM = 0xfe;
                        else if (V_MOM != 0) V_MOM = 2;
                        V_AIR = 1;
                        V_JCNT = 1;
                        if (opt_modern) { V_MOM = 0; coyote = 2; }  /* short grace period to still jump */
                    }
                }
                goto store_pos;
            }

        airborne: /* 0x18a4 */
            {
                uint8_t cl, bl;
                int8_t vy;
                if (opt_modern) {
                    if (coyote && jump_buf && k_jump == 1 && (int8_t)V_VY > 0) {
                        V_VY = 0; V_JCNT = V_JUMPPOW; jump_buf = 0;
                    }
                    if (coyote) coyote--;
                }
                V_JCNT--;
                if (V_JCNT == 0) { V_JCNT++; V_PUSH = 0; }
                else if (k_jump == 1) V_VY = (uint8_t)(V_VY - 7);
                else V_PUSH = 0;
                vy = (int8_t)V_VY;
                cl = (uint8_t)vy;
                bl = (uint8_t)(sy + (vy >> 3));
                if ((int8_t)bl < 0) bl = 0;
                bl = (uint8_t)(bl + V_PUSH);
                V_PUSH = 0;
                sy = bl;
                if (bl >= 0x11) { V_Y = sy; V_X = sx; go = GO_FALL; goto restart; }
                if (V_LEVEL == 2) cl = (uint8_t)(cl - 2);
                cl = (uint8_t)(cl + 5);
                if ((int8_t)cl >= 0x18) cl = 0x17;
                V_VY = cl;
                cl = V_MOM;
                if (opt_modern) {
                    /* direct air control: move exactly as the stick says, no drift */
                    cl = 0;
                    if (k_left == 1) { V_FACING = 5; cl = 0xff; }
                    if (k_right == 1) { V_FACING = 0; cl = (uint8_t)(cl + 1); }
                } else {
                    if (k_left == 1) { V_FACING = 5; cl--; if ((int8_t)cl < -5) cl = 0xfb; }
                    if (k_right == 1) { V_FACING = 0; cl++; if ((int8_t)cl > 5) cl = 5; }
                }
                V_MOM = cl;
                V_Y = sy; V_X = sx;
                if ((int8_t)cl < 0) {
                    V_MOM++;
                    if ((go = move_left()) != GO_LOOP) goto restart;
                }
                if ((int8_t)V_MOM > 0) {
                    V_MOM--;
                    if ((go = move_right()) != GO_LOOP) goto restart;
                }
                sy = V_Y; sx = V_X;
                {
                    uint16_t a = tile_addr(sy, sx);
                    int head = solid_at(a) || ((sx & 1) && solid_at((uint16_t)(a + 1)));
                    if (head && (int8_t)V_VY <= 0) {
                        V_PUSH = 1; V_VY = 0;
                        V_ANIM = 4;
                        goto store_pos;
                    }
                    if ((int8_t)V_VY > 0) {
                        uint16_t b = tile_addr((uint8_t)(sy + 5), sx);
                        if (solid_at(b) || ((sx & 1) && solid_at((uint16_t)(b + 1)))) {
                            if (sy < 0xf) {
                                sy = (uint8_t)((sy + 1) & 0xfe);
                                V_AIR = 0; V_VY = 0;
                                goto store_pos;
                            }
                        }
                    }
                    V_ANIM = 4;
                }
            }
        store_pos: /* 0x176b */
            V_Y = sy; V_X = sx;
            if (k_pause == 1) {
                int loaded = pause_menu(1);
                while (k_pause == 1) idle();
                if (loaded) { go = GO_LOOP; goto restart; }
            }
            if (k_fire == 1) {
                if (V_FBMETER == 0) goto render;
                fire((uint8_t)(V_Y + 1), V_X);
                if (V_FIRERATE == 1) { V_FIRERATE = 2; goto render; }
                meter_down();
            }
            if (--V_FIRERATE == 0) { meter_up(); V_FIRERATE = 2; }
        render:
            draw_map();
            draw_comic();
        after_comic: /* 0x17ba */
            if (enemies()) { go = GO_DEATH; goto restart; }
            fireballs();
            do_item();
            flip();
        }
    restart:;
    }
}

static void new_game_state(void)
{
    memcpy(DS, IMG + DS_BASE, 0x10000);
    tick_flag = tick_div = 0;
    snd_playing = 0; snd_prio = 0;
    k_pause = k_door = k_jump = k_tele = k_left = k_right = k_fire = 0;
    memset(k_fkey, 0, sizeof k_fkey);
}

/* Esc (or gamepad Start) on a title screen opens the menu (port addition) */
static int title_esc_pending(void)
{
    int i;
    for (i = bq_head; i != bq_tail; i = (i + 1) % BIOSQ)
        if (biosq[i].scan == 0x01) { bq_head = bq_tail = 0; return 1; }
    return 0;
}
static void title_wait_ticks(int n)
{
    while (n--) {
        wait_ticks(1);
        if (title_esc_pending()) pause_menu(0);
    }
}
static void title_getkey(void)
{
    for (;;) {
        if (bios_getkey(NULL) != 0x01) return;
        pause_menu(0);
    }
}

static void run_game(int go);

static void title_and_game(int skip_title) /* 0x42a and 0x4f0 */
{
    uint8_t saved;
    int i;
    new_game_state();
    set_mode_d();
    if (!skip_title) {
        load_ega(0xbda, 0x8000);
        play(S_TITLE, 4);
        pal_black();
        set_start(0x8000);
        pal_fadein();
        title_wait_ticks(14);
        load_ega(0xbf0, 0xa000);
        pal_black();
        set_start(0xa000);
        pal_fadein();
    }
    load_ega(0xbe5, 0);
    for (i = 0; i < 4; i++) memcpy(&VR[i][0x2000], &VR[i][0], 8000);
    if (!skip_title) {
        load_ega(0xbfb, 0x8000);
        title_getkey();
        set_start(0x8000);
        title_getkey();
    }
    set_start(0x2000);

    saved = snd_on;
    snd_cmd(2, 0, 0);
    for (i = 0; i < 5; i++) { wait_ticks(1); award_life(); }
    snd_cmd(3, 0, 0);
    snd_on = saved;
    wait_ticks(3);
    lose_life();
    run_game(GO_LOAD_LEVEL);
}

/* First start: choose the language, then whether the modern features are on.
 * Both can be changed later in the menu. */
static void first_start(void)
{
    static const uint8_t defpal[16] = { 0, 1, 2, 3, 4, 5, 20, 7, 56, 57, 58, 59, 60, 61, 62, 63 };
    uint8_t oldpal[16];
    uint16_t pg = vstart;
    int step = 0, sel = opt_lang, yes = 1, scan, ascii, redraw = 1, i;
    memcpy(oldpal, PAL, 16);
    memcpy(PAL, defpal, 16);
    bios_flush();
    for (;;) {
        if (redraw) {
            int pi = page_index(pg);
            if (pi >= 0) { page_overlay[pi] = 1; dl[pi].valid = 0; }
            shown.valid = 0;
            vfill(pg, 0, 0, 320, 200, 0);
            vfill(pg, 40, 20, 240, 160, 8);
            vfill(pg, 41, 21, 238, 158, 0);
            vtext(pg, 160 - 13 * 4, 6, "CAPTAIN COMIC", 14);
            if (step == 0) {
                const char *h = tr_tab[sel][T_S_LANG];
                vtext(pg, 160 - u8len(h) * 4, 32, h, 11);
                for (i = 0; i < LANG_N; i++) {
                    const char *n = tr_tab[i][T_LANGNAME];
                    int y = 54 + i * 14;
                    if (i == sel) vtext(pg, 160 - u8len(n) * 4 - 16, y, ">", 14);
                    vtext(pg, 160 - u8len(n) * 4, y, n, i == sel ? 15 : 7);
                }
            } else {
                vtext(pg, 160 - u8len(T(S_MODEHEAD)) * 4, 40, T(S_MODEHEAD), 11);
                for (i = 0; i < 2; i++) {
                    const char *n = i == 0 ? T(S_MODERN) : T(S_CLASSIC);
                    int y = 76 + i * 18, on = (i == 0) == (yes != 0);
                    if (on) vtext(pg, 160 - u8len(n) * 4 - 16, y, ">", 14);
                    vtext(pg, 160 - u8len(n) * 4, y, n, on ? 15 : 7);
                }
                {   /* what the chosen mode means */
                    const char *d1 = yes ? T(S_MOD_D1) : T(S_CLA_D1), *d2 = yes ? T(S_MOD_D2) : "";
                    vtext(pg, 160 - u8len(d1) * 4, 122, d1, 7);
                    if (*d2) vtext(pg, 160 - u8len(d2) * 4, 132, d2, 7);
                }
                vtext(pg, 160 - u8len(T(S_HINT)) * 4, 150, T(S_HINT), 8);
            }
            vtext(pg, 160 - u8len(T(S_CONFIRM)) * 4, 166, T(S_CONFIRM), 8);
            frame_dirty = 1;
            redraw = 0;
        }
        idle();
        if (!bios_trykey(&scan, &ascii)) continue;
        redraw = 1;
        if (step == 0) {
            if (scan == 0x48) sel = (sel + LANG_N - 1) % LANG_N;
            else if (scan == 0x50) sel = (sel + 1) % LANG_N;
            else if (scan == 0x1c || scan == 0x39) { opt_lang = sel; step = 1; }
        } else {
            if (scan == 0x48 || scan == 0x50 || scan == 0x4b || scan == 0x4d) yes = !yes;
            else if (scan == 0x01) step = 0;
            else if (scan == 0x1c || scan == 0x39) break;
        }
    }
    lang_chosen = 1;
    opt_modsnd = opt_smooth = opt_parallax = opt_modern = yes;
    plat_set_sound_style(opt_modsnd);
    cfg_save();
    vfill(pg, 0, 0, 320, 200, 0);
    memcpy(PAL, oldpal, 16);
    bios_flush();
}

void comic_run(void)
{
    FILE *f;
    int r;
    f = open_game_file("KEYS.DEF", "rb");
    if (f) { uint8_t k[6]; if (fread(k, 1, 6, f) == 6) memcpy(keymap, k, 6); fclose(f); }
    cfg_load();
    plat_set_volume(opt_volume);
    plat_set_crt(opt_crt);
    plat_set_sound_style(opt_modsnd);
    if (opt_full) plat_set_fullscreen(1);
    r = setjmp(quit_jmp);
    if (r == 0 && !lang_chosen) first_start();     /* (closing the window here quits) */
    else if (r == 1 || r == 2) { plat_speaker(0, 0, 0, plat_time_us()); return; }
    for (;;) {
        r = setjmp(quit_jmp);
        if (r == 1 || r == 2) break;   /* quit / fatal */
        snd_cmd(3, 0, 0);
        /* 3 = back to title, 4 = restart (straight into a new game), 5 = loaded from the title menu */
        if (r == 4) title_and_game(1);
        else if (r == 5) run_game(GO_LOOP);
        for (;;) title_and_game(0);
    }
    plat_speaker(0, 0, 0, plat_time_us());
}
