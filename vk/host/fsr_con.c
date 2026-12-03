/* CPU side of FSR 1: constants for EASU / RCAS (AMD FidelityFX ffx_fsr1.h, MIT) */
#include <stdint.h>
#include <math.h>
#include <stdlib.h>
#define A_CPU 1
#include "ffx_a.h"
#include "ffx_fsr1.h"
void hta_fsr_easu_con(uint32_t c[16], float in_w, float in_h, float out_w, float out_h)
{
    FsrEasuCon(c, c + 4, c + 8, c + 12, in_w, in_h, in_w, in_h, out_w, out_h);
}
void hta_fsr_rcas_con(uint32_t c[4], float sharpness_stops)
{
    FsrRcasCon(c, sharpness_stops);
}
