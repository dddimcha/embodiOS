/* EMBODIOS EMG DSP chain (SPEC-M0, WS-DSP)
 *
 * Per-sample, per-channel signal chain at fs = 1 kHz (float32; rt_timer
 * preserves the FPU state of the interrupted context around each tick):
 *
 *   raw ADC counts
 *     -> 50 Hz notch biquad (Q = 8, mains hum)
 *     -> 20 Hz high-pass biquad  (2nd-order Butterworth, motion artifact)
 *     -> 450 Hz low-pass biquad  (2nd-order Butterworth, anti-alias)
 *     -> full-wave rectify
 *     -> 1st-order envelope LPF (fc = 5 Hz)
 *
 * Coefficients are computed at init from the RBJ audio EQ cookbook
 * (biquad notch / highpass / lowpass forms) using the kernel lib math
 * (lib/math.c). State is kept per channel (EMG_MAX_CHANNELS array; M0
 * uses EMG_M0_CHANNELS = 2).
 *
 * No allocation, no console output: safe in tick IRQ context.
 */

#include <embodios/emg.h>
#include <embodios/emg_core.h>
#include <embodios/types.h>
#include <stddef.h>

extern float sinf(float x);
extern float cosf(float x);
extern float expf(float x);
extern float fabsf(float x);

#define EMG_FS_HZ       1000.0f
#define EMG_NOTCH_HZ    50.0f
#define EMG_NOTCH_Q     8.0f
#define EMG_HP_HZ       20.0f
#define EMG_LP_HZ       450.0f
#define EMG_BUTTER_Q    0.70710678f   /* 1/sqrt(2): Butterworth 2nd-order */
#define EMG_ENV_HZ      5.0f
#define EMG_TWO_PI      6.28318530f

/* Layouts live in embodios/emg_core.h so a caller can own a private chain. */
typedef struct emg_biquad    biquad_t;
typedef struct emg_dsp_chain emg_dsp_ch_t;

static emg_dsp_ch_t dsp_ch[EMG_MAX_CHANNELS];
static int          dsp_ready;

/* ============================================================================
 * Biquad coefficient builders (RBJ cookbook), fs = 1 kHz
 * ============================================================================ */

static void biquad_reset(biquad_t *b)
{
    b->x1 = b->x2 = b->y1 = b->y2 = 0.0f;
}

static float biquad_step(biquad_t *b, float x)
{
    float y = b->b0 * x + b->b1 * b->x1 + b->b2 * b->x2
                     - b->a1 * b->y1 - b->a2 * b->y2;
    b->x2 = b->x1;
    b->x1 = x;
    b->y2 = b->y1;
    b->y1 = y;
    return y;
}

/* Notch: H(z) with unity gain away from f0 */
static void biquad_set_notch(biquad_t *b, float f0, float q)
{
    float w0    = EMG_TWO_PI * f0 / EMG_FS_HZ;
    float cw0   = cosf(w0);
    float alpha = sinf(w0) / (2.0f * q);
    float a0    = 1.0f + alpha;

    b->b0 = 1.0f / a0;
    b->b1 = -2.0f * cw0 / a0;
    b->b2 = 1.0f / a0;
    b->a1 = -2.0f * cw0 / a0;
    b->a2 = (1.0f - alpha) / a0;
    biquad_reset(b);
}

/* 2nd-order Butterworth high-pass (Q = 1/sqrt(2)) */
static void biquad_set_highpass(biquad_t *b, float f0, float q)
{
    float w0    = EMG_TWO_PI * f0 / EMG_FS_HZ;
    float cw0   = cosf(w0);
    float alpha = sinf(w0) / (2.0f * q);
    float a0    = 1.0f + alpha;

    b->b0 =  (1.0f + cw0) * 0.5f / a0;
    b->b1 = -(1.0f + cw0) / a0;
    b->b2 =  (1.0f + cw0) * 0.5f / a0;
    b->a1 = -2.0f * cw0 / a0;
    b->a2 =  (1.0f - alpha) / a0;
    biquad_reset(b);
}

/* 2nd-order Butterworth low-pass (Q = 1/sqrt(2)) */
static void biquad_set_lowpass(biquad_t *b, float f0, float q)
{
    float w0    = EMG_TWO_PI * f0 / EMG_FS_HZ;
    float cw0   = cosf(w0);
    float alpha = sinf(w0) / (2.0f * q);
    float a0    = 1.0f + alpha;

    b->b0 = (1.0f - cw0) * 0.5f / a0;
    b->b1 = (1.0f - cw0) / a0;
    b->b2 = (1.0f - cw0) * 0.5f / a0;
    b->a1 = -2.0f * cw0 / a0;
    b->a2 = (1.0f - alpha) / a0;
    biquad_reset(b);
}

/* ============================================================================
 * Instance API (embodios/emg_core.h): caller-owned state, no globals
 * ============================================================================ */

void emg_dsp_chain_init(struct emg_dsp_chain *c)
{
    biquad_set_notch(&c->notch, EMG_NOTCH_HZ, EMG_NOTCH_Q);
    biquad_set_highpass(&c->hp, EMG_HP_HZ, EMG_BUTTER_Q);
    biquad_set_lowpass(&c->lp, EMG_LP_HZ, EMG_BUTTER_Q);
    c->env = 0.0f;
    /* 1st-order LPF: alpha = 1 - exp(-2*pi*fc/fs) (exact discrete match) */
    c->env_alpha = 1.0f - expf(-EMG_TWO_PI * EMG_ENV_HZ / EMG_FS_HZ);
}

void emg_dsp_chain_reset(struct emg_dsp_chain *c)
{
    biquad_reset(&c->notch);
    biquad_reset(&c->hp);
    biquad_reset(&c->lp);
    c->env = 0.0f;
}

float emg_dsp_chain_step(struct emg_dsp_chain *c, float raw)
{
    float y = biquad_step(&c->notch, raw);
    y = biquad_step(&c->hp, y);
    y = biquad_step(&c->lp, y);

    /* Full-wave rectify + envelope LPF */
    float r = fabsf(y);
    c->env += c->env_alpha * (r - c->env);
    return c->env;
}

/* ============================================================================
 * Public API (contract: embodios/emg.h)
 * ============================================================================ */

void emg_dsp_init(void)
{
    for (int ch = 0; ch < EMG_MAX_CHANNELS; ch++) {
        emg_dsp_chain_init(&dsp_ch[ch]);
    }
    dsp_ready = 1;
}

void emg_dsp_reset(int ch)
{
    if (ch < 0 || ch >= EMG_MAX_CHANNELS) {
        return;
    }
    emg_dsp_chain_reset(&dsp_ch[ch]);
}

float emg_dsp_process(int ch, float raw)
{
    if (!dsp_ready) {
        emg_dsp_init();
    }
    if (ch < 0 || ch >= EMG_MAX_CHANNELS) {
        return 0.0f;
    }

    return emg_dsp_chain_step(&dsp_ch[ch], raw);
}
