/* Sound output for the Captain Comic port.
 *
 * The game drives a "PC speaker": on/off + PIT divisor, changed at exact
 * timer interrupt times. Those changes arrive here time-stamped and are
 * played back with a small constant delay, so note lengths stay exact no
 * matter how the game thread is scheduled.
 *
 * Two voices:
 *  - original: a plain square wave, like the PC speaker
 *  - modern:   the same notes with envelopes, pitch glides for effects,
 *              a pulse/triangle mix, vibrato for music and a stereo echo
 */
#include <math.h>
#include <string.h>
#include <stdint.h>
#include "synth.h"

#define QN 1024
typedef struct { int on, div, kind; uint64_t t; } SEv;
static SEv          q[QN];
static volatile int qh, qt;

static double   sr = 44100;
static int      style_modern = 1;
static double   volume = 0.6;
static double   clock_us;          /* time of the next sample to render */
static int      started;
#define DELAY_US 100000.0   /* more than the queued audio (80 ms): exact note timing */

/* voice state */
static int    on, kind;
static double target, freq, env, ph, ph2, vibph, note_age, lp, lp2;
/* stereo echo */
#define ECHO_N 16384
static float  echo[2][ECHO_N];
static int    epos;

void synth_init(int samplerate) { sr = samplerate; }
void synth_set_modern(int m) { style_modern = m; }
/* the volume control follows the ear: 60 % sounds about half as loud as 100 % */
void synth_set_volume(double v) { volume = v * v; }

void synth_event(int o, int div, int k, uint64_t t_us)
{
    int nt = (qt + 1) % QN;
    if (nt == qh) return;          /* full: drop */
    q[qt].on = o; q[qt].div = div; q[qt].kind = k; q[qt].t = t_us;
    __sync_synchronize();
    qt = nt;
}

static void apply(const SEv *e)
{
    double f = e->div > 0 ? 1193182.0 / e->div : 0;
    int was = on;
    if (f < 20 || f > 14000) { on = 0; return; }
    on = e->on;
    kind = e->kind & 1;
    if (!on) return;
    if (!was || env < 0.05) freq = f;      /* new note from silence: no glide */
    if (fabs(f - target) > 0.5) note_age = 0;
    else if ((e->kind & 2) && kind) { env *= 0.35; note_age = 0; }  /* repeated note: re-attack */
    target = f;
}

/* band-limited step correction (polyBLEP) */
static double blep(double t, double dt)
{
    if (t < dt) { t /= dt; return t + t - t * t - 1; }
    if (t > 1 - dt) { t = (t - 1) / dt; return t * t + t + t + 1; }
    return 0;
}

void synth_render(short *out, int frames, uint64_t now_us)
{
    int i;
    double dt_us = 1e6 / sr;
    if (!started || clock_us < (double)now_us - 120000 || clock_us > (double)now_us + 400000) {
        clock_us = (double)now_us;
        started = 1;
    }
    for (i = 0; i < frames; i++) {
        double s = 0, l, r;
        while (qh != qt && (double)q[qh].t + DELAY_US <= clock_us) {
            __sync_synchronize();
            apply(&q[qh]);
            qh = (qh + 1) % QN;
        }
        if (!style_modern) {
            if (on) { ph += target / sr; if (ph >= 1) ph -= 1; s = ph < 0.5 ? 0.55 : -0.55; }
            lp += (s - lp) * 0.35;
            l = r = lp;
        } else {
            double att = 1.0 / (0.004 * sr), rel = 1.0 / (0.030 * sr);
            double glide = kind ? 1.0 / (0.002 * sr) : 1.0 / (0.006 * sr);
            double f, dt, v, tri, pulse, sub, dry;
            if (on) env += (1 - env) * att; else env -= env * rel;
            freq += (target - freq) * glide;
            note_age += 1 / sr;
            f = freq;
            if (kind) {   /* music: gentle vibrato that fades in on long notes */
                double depth = note_age > 0.18 ? 0.005 * (note_age - 0.18 < 0.3 ? (note_age - 0.18) / 0.3 : 1) : 0;
                vibph += 5.5 / sr; if (vibph >= 1) vibph -= 1;
                f *= 1 + depth * sin(6.2831853 * vibph);
            }
            dt = f / sr;
            ph += dt; if (ph >= 1) ph -= 1;
            ph2 += dt * 0.5; if (ph2 >= 1) ph2 -= 1;
            tri = ph < 0.5 ? 4 * ph - 1 : 3 - 4 * ph;
            if (kind) {   /* music: soft triangle + narrow pulse */
                double duty = 0.25;
                pulse = (ph < duty ? 1 : -1) + blep(ph, dt) - blep(fmod(ph + 1 - duty, 1), dt);
                v = 0.62 * tri + 0.30 * pulse;
            } else {      /* effects: band-limited square + sub octave for body */
                pulse = (ph < 0.5 ? 1 : -1) + blep(ph, dt) - blep(fmod(ph + 0.5, 1), dt);
                sub = ph2 < 0.5 ? 0.5 : -0.5;
                v = 0.55 * pulse + 0.18 * tri + 0.20 * sub;
            }
            v *= env * 1.05;
            lp += (v - lp) * 0.45;          /* soften the top end */
            lp2 += (lp - lp2) * 0.6;
            dry = lp2;
            {   /* stereo echo: different taps left/right, light feedback */
                double fb = kind ? 0.30 : 0.18, mix = kind ? 0.32 : 0.20;
                int dl = (int)(0.125 * sr), dr = (int)(0.170 * sr);
                double el = echo[0][(epos - dl + ECHO_N) % ECHO_N], er = echo[1][(epos - dr + ECHO_N) % ECHO_N];
                echo[0][epos] = (float)(dry + er * fb);
                echo[1][epos] = (float)(dry + el * fb);
                epos = (epos + 1) % ECHO_N;
                l = dry + el * mix;
                r = dry + er * mix;
            }
        }
        l *= volume; r *= volume;
        if (l > 1) l = 1;
        if (l < -1) l = -1;
        if (r > 1) r = 1;
        if (r < -1) r = -1;
        out[2 * i] = (short)(l * 26000);
        out[2 * i + 1] = (short)(r * 26000);
        clock_us += dt_us;
    }
}
