/**
 * @file  bms_ocv.c
 * @brief 21-point OCV-to-SOC lookup tables and monotone cubic Hermite (PCHIP) interpolation.
 */
#include "bms_ocv.h"

#include <stddef.h>
#include <string.h>

/*============================================================================*/
/*                             LOOKUP TABLES                                  */
/*============================================================================*/

/* Production 21-point LiPo default (3.00 V .. 4.20 V, 5% SOC per interval). */
static const uint16_t bmsOcv_lipoMv[BMS_OCV_CUSTOM_POINTS] = {
    3000u, 3170u, 3220u, 3280u, 3340u, 3400u, 3450u, 3490u, 3530u, 3570u, 3610u,
    3650u, 3690u, 3730u, 3770u, 3810u, 3850u, 3900u, 3970u, 4050u, 4200u
};

/* Production 21-point 22 Ah LiHV curve (3.000 V .. 4.350 V, 5% SOC per interval). */
static const uint16_t bmsOcv_lihvMv[BMS_OCV_CUSTOM_POINTS] = {
    3000u, 3397u, 3456u, 3496u, 3527u, 3552u, 3575u, 3598u, 3623u, 3652u, 3690u,
    3735u, 3789u, 3845u, 3903u, 3965u, 4027u, 4087u, 4144u, 4203u, 4350u
};

/*============================================================================*/
/*                              MODULE STATE                                  */
/*============================================================================*/

static BmsOcv_Curve bmsOcv_requested = BMS_OCV_LIPO;
static uint16_t     bmsOcv_customMv[BMS_OCV_CUSTOM_POINTS];
static bool         bmsOcv_customValid;

/*============================================================================*/
/*                              LOCAL HELPERS                                 */
/*============================================================================*/

static char BmsOcv_ToLower(char c)
{
    return ((c >= 'A') && (c <= 'Z')) ? (char)(c + ('a' - 'A')) : c;
}

static bool BmsOcv_EqNoCase(const char *a, const char *b)
{
    size_t i = 0u;

    if ((a == NULL) || (b == NULL))
    {
        return false;
    }

    while ((a[i] != '\0') && (b[i] != '\0'))
    {
        if (BmsOcv_ToLower(a[i]) != BmsOcv_ToLower(b[i]))
        {
            return false;
        }
        i++;
    }

    return a[i] == b[i];
}

/**
 * @brief Compute Fritsch-Carlson monotone cubic slope d(SOC)/d(mV) at knot @p idx.
 */
static float BmsOcv_KnotSlope(const uint16_t mv[BMS_OCV_CUSTOM_POINTS], unsigned idx)
{
    const unsigned last = BMS_OCV_CUSTOM_POINTS - 1u;

    if (idx == 0u)
    {
        float h0     = (float)(mv[1u] - mv[0u]);
        float h1     = (float)(mv[2u] - mv[1u]);
        float delta0 = 5.0F / h0;
        float delta1 = 5.0F / h1;
        float d      = (((2.0F * h0) + h1) * delta0 - (h0 * delta1)) / (h0 + h1);

        if (d <= 0.0F)
        {
            return 0.0F;
        }
        return (d > (3.0F * delta0)) ? (3.0F * delta0) : d;
    }

    if (idx == last)
    {
        float hPrev = (float)(mv[last] - mv[last - 1u]);
        float hPrev2 = (float)(mv[last - 1u] - mv[last - 2u]);
        float dPrev  = 5.0F / hPrev;
        float dPrev2 = 5.0F / hPrev2;
        float d      = (((2.0F * hPrev) + hPrev2) * dPrev - (hPrev * dPrev2)) / (hPrev + hPrev2);

        if (d <= 0.0F)
        {
            return 0.0F;
        }
        return (d > (3.0F * dPrev)) ? (3.0F * dPrev) : d;
    }

    {
        float hPrev  = (float)(mv[idx] - mv[idx - 1u]);
        float hNext  = (float)(mv[idx + 1u] - mv[idx]);
        float dPrev  = 5.0F / hPrev;
        float dNext  = 5.0F / hNext;
        float w1     = (2.0F * hNext) + hPrev;
        float w2     = hNext + (2.0F * hPrev);

        if ((hPrev <= 0.0F) || (hNext <= 0.0F))
        {
            return 0.0F;
        }
        return (w1 + w2) / ((w1 / dPrev) + (w2 / dNext));
    }
}

/**
 * @brief Evaluate 21-point 5%-step OCV curve using monotone cubic Hermite (PCHIP) interpolation.
 */
static float BmsOcv_InterpolateStep5(float voltageMv, const uint16_t mv[BMS_OCV_CUSTOM_POINTS])
{
    unsigned lo = 0u;
    unsigned hi = BMS_OCV_CUSTOM_POINTS - 1u;
    float    h;
    float    t;
    float    t2;
    float    d0;
    float    d1;
    float    soc;

    if (!(voltageMv > (float)mv[lo]))
    {
        return 0.0F;
    }
    if (voltageMv >= (float)mv[hi])
    {
        return 100.0F;
    }

    while ((hi - lo) > 1u)
    {
        unsigned mid = (lo + hi) / 2u;
        if (voltageMv < (float)mv[mid])
        {
            hi = mid;
        }
        else
        {
            lo = mid;
        }
    }

    h = (float)(mv[hi] - mv[lo]);
    if (h <= 0.0F)
    {
        return 5.0F * (float)lo;
    }

    t   = (voltageMv - (float)mv[lo]) / h;
    t2  = t * t;
    d0  = BmsOcv_KnotSlope(mv, lo);
    d1  = BmsOcv_KnotSlope(mv, hi);
    soc = (5.0F * (float)lo) +
          (5.0F * ((3.0F * t2) - (2.0F * t2 * t))) +
          (h * (((d0 * ((t2 * t) - (2.0F * t2) + t)) + (d1 * ((t2 * t) - t2)))));

    if (soc < 0.0F)
    {
        return 0.0F;
    }
    if (soc > 100.0F)
    {
        return 100.0F;
    }
    return soc;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

bool BmsOcv_IsValidCustom(const uint16_t pu16Mv[BMS_OCV_CUSTOM_POINTS])
{
    uint8_t i;

    if (pu16Mv == NULL)
    {
        return false;
    }

    for (i = 0u; i < BMS_OCV_CUSTOM_POINTS; i++)
    {
        if ((pu16Mv[i] < BMS_OCV_CUSTOM_MIN_MV) || (pu16Mv[i] > BMS_OCV_CUSTOM_MAX_MV))
        {
            return false;
        }
        if ((i > 0u) && (pu16Mv[i] <= pu16Mv[i - 1u]))
        {
            return false;
        }
    }

    return true;
}

bool BmsOcv_SetCustom(const uint16_t pu16Mv[BMS_OCV_CUSTOM_POINTS])
{
    if (BmsOcv_IsValidCustom(pu16Mv) == false)
    {
        return false;
    }

    (void)memcpy(bmsOcv_customMv, pu16Mv, sizeof(bmsOcv_customMv));
    bmsOcv_customValid = true;
    return true;
}

bool BmsOcv_GetCustom(uint16_t pu16Mv[BMS_OCV_CUSTOM_POINTS])
{
    if ((bmsOcv_customValid == false) || (pu16Mv == NULL))
    {
        return false;
    }

    (void)memcpy(pu16Mv, bmsOcv_customMv, sizeof(bmsOcv_customMv));
    return true;
}

BmsOcv_Curve BmsOcv_SetChemistry(const char *pcszName)
{
    if (BmsOcv_EqNoCase(pcszName, "lihv") == true)
    {
        bmsOcv_requested = BMS_OCV_LIHV;
    }
    else if (BmsOcv_EqNoCase(pcszName, "custom") == true)
    {
        bmsOcv_requested = BMS_OCV_CUSTOM;
    }
    else
    {
        bmsOcv_requested = BMS_OCV_LIPO;
    }

    return BmsOcv_ActiveCurve();
}

BmsOcv_Curve BmsOcv_ActiveCurve(void)
{
    if ((bmsOcv_requested == BMS_OCV_CUSTOM) && (bmsOcv_customValid == false))
    {
        return BMS_OCV_LIPO;
    }

    return bmsOcv_requested;
}

float BmsOcv_Percent(float cellVolts)
{
    const float voltageMv = cellVolts * 1000.0F;

    switch (BmsOcv_ActiveCurve())
    {
        case BMS_OCV_LIHV:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_lihvMv);

        case BMS_OCV_CUSTOM:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_customMv);

        case BMS_OCV_LIPO:
        default:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_lipoMv);
    }
}
