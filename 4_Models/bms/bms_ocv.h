#ifndef BMS_OCV_H
#define BMS_OCV_H
#include <stdint.h>

/* Production 21-point LiPo default, five percent per interval. */
static inline float BmsOcv_Percent(float cellVolts)
{
    static const uint16_t mv[] = {3000, 3170, 3220, 3280, 3340, 3400, 3450, 3490, 3530, 3570, 3610,
                                  3650, 3690, 3730, 3770, 3810, 3850, 3900, 3970, 4050, 4200};
    /* Convert model volts to the table units (millivolts per cell). */
    const float voltage = cellVolts * 1000.0F;
    unsigned lo = 0, hi = sizeof(mv) / sizeof(mv[0]) - 1u;
    /* Clamp at the low endpoint; this comparison also handles an unordered input. */
    if (!(voltage > mv[lo]))
    {
        return 0.0F;
    }
    /* The last knot represents 100 percent SOC. */
    if (voltage >= mv[hi])
    {
        return 100.0F;
    }
    /* Keep the adjacent knots bracketing the measurement; no table copy is needed. */
    while (hi - lo > 1u)
    {
        unsigned mid = (lo + hi) / 2u;
        if (voltage < mv[mid])
        {
            hi = mid;
        }
        else
        {
            lo = mid;
        }
    }
    /* Interpolate the fractional position within one five-percentage-point interval. */
    return 5.0F * (lo + (voltage - mv[lo]) / (mv[hi] - mv[lo]));
}

/*
 * 22 Ah LiHV pack curve (from V-Sense_SOC_Curve.pdf, "22000 mAh curve"):
 * 71 breakpoints converted to individual cell millivolts (packV * 1000 / 6.0, 3000..4350 mV).
 * To enable for 22 Ah LiHV testing, comment out BmsOcv_Percent() above and uncomment below.
 *
 * static inline float BmsOcv_Percent(float cellVolts)
 * {
 *     static const uint16_t mv[] = {
 *         3000, 3024, 3077, 3212, 3315, 3364, 3393, 3413, 3431, 3447, 3461, 3475,
 *         3487, 3497, 3507, 3517, 3524, 3534, 3541, 3548, 3555, 3561, 3568, 3576,
 *         3583, 3589, 3596, 3603, 3610, 3618, 3626, 3635, 3643, 3653, 3664, 3676,
 *         3687, 3700, 3713, 3727, 3742, 3757, 3774, 3791, 3807, 3824, 3842, 3859,
 *         3877, 3895, 3912, 3931, 3950, 3968, 3986, 4005, 4024, 4042, 4061, 4079,
 *         4096, 4114, 4131, 4147, 4164, 4181, 4200, 4222, 4249, 4288, 4350
 *     };
 *     static const float socPct[] = {
 *         0.0F, 0.29682295F, 0.46400433F, 0.94883034F, 2.2862814F, 3.4565511F,
 *         4.7104114F, 6.0478625F, 7.552495F, 9.0571274F, 10.56176F, 12.066392F,
 *         13.571025F, 15.075657F, 16.58029F, 18.084922F, 19.589555F, 21.094187F,
 *         22.598819F, 24.103452F, 25.608084F, 27.112717F, 28.617349F, 30.121982F,
 *         31.626614F, 33.131247F, 34.635879F, 36.140511F, 37.645144F, 39.149776F,
 *         40.654409F, 42.159041F, 43.663674F, 45.168306F, 46.672939F, 48.177571F,
 *         49.682203F, 51.186836F, 52.691468F, 54.196101F, 55.700733F, 57.205366F,
 *         58.709998F, 60.21463F, 61.719263F, 63.223895F, 64.728528F, 66.23316F,
 *         67.737793F, 69.242425F, 70.747058F, 72.25169F, 73.756322F, 75.260955F,
 *         76.765587F, 78.27022F, 79.774852F, 81.279485F, 82.784117F, 84.28875F,
 *         85.793382F, 87.298014F, 88.802647F, 90.307279F, 91.811912F, 93.316544F,
 *         94.821177F, 96.325809F, 97.830442F, 99.418665F, 100.0F
 *     };
 *     const float voltage = cellVolts * 1000.0F;
 *     unsigned lo = 0, hi = (unsigned)(sizeof(mv) / sizeof(mv[0]) - 1u);
 *     if (!(voltage > mv[lo]))
 *     {
 *         return 0.0F;
 *     }
 *     if (voltage >= mv[hi])
 *     {
 *         return 100.0F;
 *     }
 *     while (hi - lo > 1u)
 *     {
 *         unsigned mid = (lo + hi) / 2u;
 *         if (voltage < mv[mid])
 *         {
 *             hi = mid;
 *         }
 *         else
 *         {
 *             lo = mid;
 *         }
 *     }
 *     return socPct[lo] + ((voltage - mv[lo]) / (float)(mv[hi] - mv[lo])) * (socPct[hi] - socPct[lo]);
 * }
 */
#endif
