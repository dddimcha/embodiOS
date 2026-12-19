#ifndef EMBODIOS_EMG_CORE_H
#define EMBODIOS_EMG_CORE_H
/* Instance API of the EMG signal chain and classifier.
 *
 * The functions below hold no global state and never reach the actuator
 * or the hardware source. The legacy per-channel API in embodios/emg.h is
 * a thin wrapper around them (dsp.c, classify.c), so the kernel rt loop,
 * the release-replay probe and the Linux harness run the same arithmetic.
 */
#include <embodios/emg.h>

struct emg_biquad {
    float b0, b1, b2;   /* feed-forward coeffs (normalized by a0) */
    float a1, a2;       /* feedback coeffs (normalized by a0) */
    float x1, x2;       /* input history */
    float y1, y2;       /* output history */
};

struct emg_dsp_chain {
    struct emg_biquad notch;    /* 50 Hz notch, Q = 8 */
    struct emg_biquad hp;       /* 20 Hz high-pass */
    struct emg_biquad lp;       /* 450 Hz low-pass */
    float env;                  /* envelope LPF state */
    float env_alpha;            /* envelope LPF coefficient */
};

/* Compute the coefficients for fs = 1 kHz and clear the history. */
void  emg_dsp_chain_init(struct emg_dsp_chain *c);
/* Clear the history, keep the coefficients. */
void  emg_dsp_chain_reset(struct emg_dsp_chain *c);
/* One raw sample in, envelope out. */
float emg_dsp_chain_step(struct emg_dsp_chain *c, float raw);

/* One hysteresis step for one channel. Pure: no globals, no actuator.
 * Sets *fault to 1 on a non-finite, negative or absurd envelope and then
 * returns EMG_REST with level 0; *fault is left untouched otherwise. */
emg_class_t emg_classify_step(emg_class_t prev, float env, float baseline,
                              float mvc, float *level, int *fault);

#endif /* EMBODIOS_EMG_CORE_H */
