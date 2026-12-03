#ifndef BMS_OCV_H
#define BMS_OCV_H
#include <stdint.h>

/* Production 21-point LiPo default, five percent per interval. */
static inline float BmsOcv_Percent(float cellVolts)
{
    static const uint16_t mv[] = {3000, 3170, 3220, 3280, 3340, 3400, 3450, 3490, 3530, 3570, 3610,
                                  3650, 3690, 3730, 3770, 3810, 3850, 3900, 3970, 4050, 4200};
    const float voltage = cellVolts * 1000.0F;
    unsigned lo = 0, hi = sizeof(mv) / sizeof(mv[0]) - 1u;
    if (!(voltage > mv[lo]))
    {
        return 0.0F;
    }
    if (voltage >= mv[hi])
    {
        return 100.0F;
    }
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
    return 5.0F * (lo + (voltage - mv[lo]) / (mv[hi] - mv[lo]));
}
#endif
