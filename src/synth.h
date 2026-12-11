#ifndef SYNTH_H
#define SYNTH_H
#include <stdint.h>
void synth_init(int samplerate);
void synth_set_modern(int modern);
void synth_set_volume(double v);                      /* 0..1 */
void synth_event(int on, int divisor, int kind, uint64_t t_us); /* kind: 0 effect, 1 music */
void synth_render(short *stereo, int frames, uint64_t now_us);
#endif
