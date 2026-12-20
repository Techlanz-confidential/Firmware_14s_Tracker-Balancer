/**
 * @file  bms_ocv.c
 * @brief Multi-chemistry OCV-to-SOC lookup tables and piecewise-linear interpolation.
 */
#include "bms_ocv.h"

#include <stddef.h>
#include <string.h>

/*============================================================================*/
/*                             LOOKUP TABLES                                  */
/*============================================================================*/

/* Production 21-point LiPo default (3.00 V .. 4.20 V, 5% per interval). */
static const uint16_t bmsOcv_lipoMv[BMS_OCV_CUSTOM_POINTS] = {
    3000u, 3170u, 3220u, 3280u, 3340u, 3400u, 3450u, 3490u, 3530u, 3570u, 3610u,
    3650u, 3690u, 3730u, 3770u, 3810u, 3850u, 3900u, 3970u, 4050u, 4200u
};

/* Standard 21-point LiFePO4 (3.65 V max, 5% per interval). */
static const uint16_t bmsOcv_lfpMv[BMS_OCV_CUSTOM_POINTS] = {
    2500u, 2900u, 3050u, 3150u, 3200u, 3220u, 3240u, 3255u, 3270u, 3285u, 3295u,
    3305u, 3315u, 3325u, 3330u, 3335u, 3340u, 3350u, 3370u, 3420u, 3650u
};

/* 22 Ah LiHV pack OCV-to-SOC curve (3.000 V .. 4.350 V, 71 points ascending). */
static const float bmsOcv_lihvMv[71] = {
    3000.0F,     3023.9879F, 3077.2621F, 3212.4180F, 3314.8013F, 3364.0416F,
    3392.7294F,  3413.4749F, 3431.3103F, 3447.1048F, 3461.4414F, 3475.4865F,
    3486.6160F,  3496.8707F, 3506.8339F, 3516.5056F, 3524.4278F, 3533.5163F,
    3540.8554F,  3548.4861F, 3554.6590F, 3561.4150F, 3568.1710F, 3575.8017F,
    3583.1408F,  3588.7306F, 3596.0697F, 3603.1172F, 3609.8732F, 3618.0871F,
    3626.3009F,  3634.5147F, 3643.3116F, 3653.2748F, 3664.4043F, 3675.5337F,
    3686.9548F,  3699.5420F, 3713.0040F, 3727.0491F, 3742.2604F, 3757.4718F,
    3773.5578F,  3791.3932F, 3807.1877F, 3824.1484F, 3841.6923F, 3858.9446F,
    3876.7800F,  3894.6154F, 3912.1592F, 3930.8694F, 3949.5795F, 3967.9980F,
    3986.4165F,  4005.4182F, 4023.8368F, 4042.2553F, 4060.9654F, 4079.3840F,
    4096.0531F,  4114.1801F, 4130.8493F, 4146.9353F, 4163.8960F, 4181.1483F,
    4200.4415F,  4221.7757F, 4248.6496F, 4288.2822F, 4350.0F
};

static const float bmsOcv_lihvSoc[71] = {
    0.0F,       0.29682295F, 0.46400433F, 0.94883034F, 2.2862814F, 3.4565511F,
    4.7104114F, 6.0478625F,  7.552495F,   9.0571274F,  10.56176F,  12.066392F,
    13.571025F, 15.075657F,  16.58029F,   18.084922F,  19.589555F, 21.094187F,
    22.598819F, 24.103452F,  25.608084F,  27.112717F,  28.617349F, 30.121982F,
    31.626614F, 33.131247F,  34.635879F,  36.140511F,  37.645144F, 39.149776F,
    40.654409F, 42.159041F,  43.663674F,  45.168306F,  46.672939F, 48.177571F,
    49.682203F, 51.186836F,  52.691468F,  54.196101F,  55.700733F, 57.205366F,
    58.709998F, 60.21463F,   61.719263F,  63.223895F,  64.728528F, 66.23316F,
    67.737793F, 69.242425F,  70.747058F,  72.25169F,   73.756322F, 75.260955F,
    76.765587F, 78.27022F,   79.774852F,  81.279485F,  82.784117F, 84.28875F,
    85.793382F, 87.298014F,  88.802647F,  90.307279F,  91.811912F, 93.316544F,
    94.821177F, 96.325809F,  97.830442F,  99.418665F,  100.0F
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

static float BmsOcv_InterpolateStep5(float voltageMv, const uint16_t mv[BMS_OCV_CUSTOM_POINTS])
{
    unsigned lo = 0u;
    unsigned hi = BMS_OCV_CUSTOM_POINTS - 1u;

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

    return 5.0F * ((float)lo + ((voltageMv - (float)mv[lo]) / (float)(mv[hi] - mv[lo])));
}

static float BmsOcv_InterpolateLihv(float voltageMv)
{
    unsigned lo = 0u;
    unsigned hi = (unsigned)(sizeof(bmsOcv_lihvMv) / sizeof(bmsOcv_lihvMv[0])) - 1u;

    if (!(voltageMv > bmsOcv_lihvMv[lo]))
    {
        return 0.0F;
    }
    if (voltageMv >= bmsOcv_lihvMv[hi])
    {
        return 100.0F;
    }

    while ((hi - lo) > 1u)
    {
        unsigned mid = (lo + hi) / 2u;
        if (voltageMv < bmsOcv_lihvMv[mid])
        {
            hi = mid;
        }
        else
        {
            lo = mid;
        }
    }

    return bmsOcv_lihvSoc[lo] +
           ((bmsOcv_lihvSoc[hi] - bmsOcv_lihvSoc[lo]) *
            ((voltageMv - bmsOcv_lihvMv[lo]) / (bmsOcv_lihvMv[hi] - bmsOcv_lihvMv[lo])));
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
    else if ((BmsOcv_EqNoCase(pcszName, "lifepo4") == true) ||
             (BmsOcv_EqNoCase(pcszName, "lfp") == true))
    {
        bmsOcv_requested = BMS_OCV_LIFEPO4;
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
            return BmsOcv_InterpolateLihv(voltageMv);

        case BMS_OCV_LIFEPO4:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_lfpMv);

        case BMS_OCV_CUSTOM:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_customMv);

        case BMS_OCV_LIPO:
        default:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_lipoMv);
    }
}
