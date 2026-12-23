/**
 * @file  bms_ocv.c
 * @brief High-resolution OCV-to-SOC lookup tables: 111-pt LiPo (from temp_VWL_Vtg_1),
 *        71-pt 22 Ah LiHV (from temp_VWL_Vtg_1), and 21-pt Custom (PCHIP, wire-compatible).
 */
#include "bms_ocv.h"

#include <stddef.h>
#include <string.h>

/*============================================================================*/
/*                             LOOKUP TABLES                                  */
/*============================================================================*/

/* Legacy 111-point LiPo OCV-to-SOC curve (temp_VWL_Vtg_1 / Simulink V003, 2.8156..4.200 V). */
static const float bmsOcv_lipoMv[111] = {
    2815.60707F, 2850.68000F, 2892.81487F, 2940.11712F, 2958.20093F, 2997.71547F,
    3032.21798F, 3071.71106F, 3106.81319F, 3135.82683F, 3162.88543F, 3180.91345F,
    3208.42195F, 3229.78854F, 3255.91874F, 3282.56321F, 3304.35467F, 3326.07484F,
    3343.47939F, 3357.88798F, 3370.29958F, 3383.70967F, 3393.12530F, 3403.39684F,
    3412.38427F, 3422.94121F, 3433.21276F, 3443.19892F, 3453.32789F, 3463.02891F,
    3472.01633F, 3480.00550F, 3488.27982F, 3495.69798F, 3503.11637F, 3510.53476F,
    3517.23981F, 3523.37432F, 3529.93655F, 3535.92825F, 3541.77737F, 3548.19703F,
    3554.04615F, 3559.75270F, 3566.02979F, 3571.16556F, 3577.44241F, 3583.12821F,
    3589.99658F, 3596.13109F, 3602.26536F, 3608.11448F, 3615.10491F, 3621.09661F,
    3629.08554F, 3636.50393F, 3644.49286F, 3652.48203F, 3661.46946F, 3670.74251F,
    3679.44479F, 3688.43246F, 3697.84808F, 3707.54886F, 3716.82191F, 3726.66550F,
    3736.36627F, 3745.06855F, 3754.34160F, 3764.18519F, 3773.45800F, 3783.87213F,
    3792.43183F, 3800.99154F, 3809.55100F, 3817.54017F, 3826.81298F, 3835.51526F,
    3843.78958F, 3851.92132F, 3860.48102F, 3869.32588F, 3878.31354F, 3887.01582F,
    3896.28863F, 3906.27503F, 3916.40377F, 3926.81813F, 3937.08968F, 3947.36123F,
    3957.77535F, 3968.18948F, 3979.03180F, 3988.30462F, 3996.29378F, 4004.14000F,
    4010.13184F, 4017.55000F, 4024.82557F, 4030.24673F, 4036.09610F, 4041.51726F,
    4047.08099F, 4053.35808F, 4059.34954F, 4066.19740F, 4075.47045F, 4087.31127F,
    4105.20315F, 4116.17899F, 4200.00000F
};

static const float bmsOcv_lipoSoc[111] = {
    0.224041075F, 0.441135138F, 1.01347399F,  1.43976784F,  2.169204F,    2.51903558F,
    3.26335788F,  4.06317806F,  4.8949914F,   5.65759563F,  6.05084562F,  6.74707937F,
    7.42134809F,  8.27099419F,  8.94120312F,  9.86301804F,  10.839941F,   11.7734451F,
    12.7286596F,  13.6838732F,  14.6390867F,  15.5943012F,  16.5495148F,  17.5047283F,
    18.4599419F,  19.4151573F,  20.3703709F,  21.3255844F,  22.280798F,   23.2360115F,
    24.1912251F,  25.1464405F,  26.1016541F,  27.0568676F,  28.0120811F,  28.9672947F,
    29.9225101F,  30.8777237F,  31.8329372F,  32.7881508F,  33.7433662F,  34.6985779F,
    35.6537933F,  36.609005F,   37.5642204F,  38.5194359F,  39.4746475F,  40.4009171F,
    41.3850746F,  42.3402901F,  43.2955055F,  44.2507172F,  45.2059326F,  46.1611443F,
    47.1163597F,  48.0715714F,  49.0267868F,  49.9820023F,  50.9372139F,  51.8924294F,
    52.847641F,   53.8028564F,  54.7580719F,  55.7132835F,  56.6685F,     57.6237106F,
    58.5789261F,  59.5341415F,  60.4893532F,  61.4445686F,  62.3997803F,  63.3549957F,
    64.3102112F,  65.2654266F,  66.2206345F,  67.1758499F,  68.1310654F,  69.0862808F,
    70.0415F,     70.9967041F,  71.9519196F,  72.907135F,   73.8623505F,  74.8175583F,
    75.7727737F,  76.7279892F,  77.6832047F,  78.6384201F,  79.5936279F,  80.5488434F,
    81.5040588F,  82.4592743F,  83.4144897F,  84.3697F,     85.324913F,   86.2801285F,
    87.2353439F,  88.1905594F,  89.1457672F,  90.1009827F,  91.0562F,     92.0114136F,
    92.966629F,   93.9218369F,  94.8770523F,  95.8322678F,  96.7874832F,  97.7427F,
    98.7268524F,  99.6627731F,  100.0F
};

/* 22 Ah LiHV pack OCV-to-SOC curve (temp_VWL_Vtg_1, 3.000 V .. 4.350 V, 71 points ascending). */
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

/**
 * @brief Evaluate a dense float OCV-to-SOC table using monotone piecewise-linear interpolation.
 */
static float BmsOcv_InterpolateTable(float voltageMv, const float *pfMv, const float *pfSoc, unsigned uLen)
{
    unsigned lo = 0u;
    unsigned hi = uLen - 1u;

    if (!(voltageMv >= pfMv[lo]))
    {
        return 0.0F;
    }
    if (voltageMv >= pfMv[hi])
    {
        return 100.0F;
    }

    while ((hi - lo) > 1u)
    {
        unsigned mid = (lo + hi) / 2u;
        if (voltageMv < pfMv[mid])
        {
            hi = mid;
        }
        else
        {
            lo = mid;
        }
    }

    return pfSoc[lo] +
           ((pfSoc[hi] - pfSoc[lo]) * ((voltageMv - pfMv[lo]) / (pfMv[hi] - pfMv[lo])));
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
            return BmsOcv_InterpolateTable(voltageMv, bmsOcv_lihvMv, bmsOcv_lihvSoc,
                                           (unsigned)(sizeof(bmsOcv_lihvMv) / sizeof(bmsOcv_lihvMv[0])));

        case BMS_OCV_CUSTOM:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_customMv);

        case BMS_OCV_LIPO:
        default:
            return BmsOcv_InterpolateTable(voltageMv, bmsOcv_lipoMv, bmsOcv_lipoSoc,
                                           (unsigned)(sizeof(bmsOcv_lipoMv) / sizeof(bmsOcv_lipoMv[0])));
    }
}
