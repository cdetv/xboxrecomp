/* The voice filters must not keep denormals alive on the APU's frame thread,
 * and switching them off must not change a sample. See README.md.
 *
 * Run with: ctest --test-dir <build> */
#include "apu_state.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

#define FRAMES      3000    /* 2 s of sound: the fade needs about 1 s */
#define LIVE_TAPS   8       /* per ear; the other 23 fade to 0 */

static int16_t s_out[2][FRAMES * NUM_SAMPLES_PER_FRAME][2];

static int is_denormal(float f)
{
    uint32_t u;     /* by its bits: DAZ makes a float compare read it as 0 */
    memcpy(&u, &f, 4);
    return (u & 0x7F800000u) == 0 && (u & 0x007FFFFFu) != 0;
}

/* One voice through the filter; returns its denormal coefficients at the end
 * and the time of the last quarter, per frame. */
static int run(int16_t (*out16)[2], double *us)
{
    static HrtfFilter f;
    float hrir[2][HRTF_NUM_TAPS];
    unsigned rng = 1;
    int64_t t0 = 0;
    int n = 0;

    hrtf_filter_init(&f);
    for (int ch = 0; ch < 2; ch++)
        for (int k = 0; k < HRTF_NUM_TAPS; k++) {
            f.ch[ch].hrir_coeff_cur[k] = 0.03f;
            hrir[ch][k] = k < LIVE_TAPS ? 0.1f : 0.0f;
        }
    hrtf_filter_set_target_params(&f, hrir, 3.5f);
    for (int i = 0; i < FRAMES; i++) {
        float in[NUM_SAMPLES_PER_FRAME][2], out[NUM_SAMPLES_PER_FRAME][2];
        if (i == FRAMES * 3 / 4) t0 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) {
            rng = rng * 1103515245u + 12345u;
            in[s][0] = in[s][1] = (float)((int)(rng >> 16 & 0xFFFF) - 32768) / 32768.0f;
        }
        hrtf_filter_process(&f, in, out);
        src_float_to_short_array(&out[0][0], &out16[i * NUM_SAMPLES_PER_FRAME][0],
                                 NUM_SAMPLES_PER_FRAME * 2);
    }
    *us = (double)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) - t0) / (FRAMES / 4);
    for (int ch = 0; ch < 2; ch++)
        for (int k = 0; k < HRTF_NUM_TAPS; k++)
            n += is_denormal(f.ch[ch].hrir_coeff_cur[k]);
    return n;
}

static int fails;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}

int main(void)
{
    volatile float tiny = FLT_MIN, half = 0.5f;
    double us_old, us_new;
    int n_old, n_new, flushed;
    unsigned mode;

    n_old = run(s_out[0], &us_old);
    mode = apu_fp_begin();
    flushed = (tiny * half) == 0.0f;
    n_new = run(s_out[1], &us_new);
    apu_fp_end(mode);

    printf("one voice and frame: %.2f us with denormals, %.2f us without\n",
           us_old, us_new);
    /* The negative control: without the mode the defect must show. */
    check(n_old == 2 * (HRTF_NUM_TAPS - LIVE_TAPS),
          "the old mode leaves every faded coefficient denormal");
    check(flushed, "apu_fp_begin flushes to zero");
    check(n_new == 0, "no denormal coefficient after apu_fp_begin");
    check(memcmp(s_out[0], s_out[1], sizeof(s_out[0])) == 0,
          "the same samples either way");
    check((tiny * half) != 0.0f, "apu_fp_end gives the old mode back");
    return fails ? 1 : 0;
}
