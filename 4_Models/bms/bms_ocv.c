/**
 * @file  bms_ocv.c
 * @brief High-resolution OCV-to-SOC lookup tables: 111-pt LiHV (default, resampled from
 *        71-pt 22 Ah LiHV), 111-pt LiPo (temp_VWL_Vtg_1), and 21-pt Custom (PCHIP).
 *
 *   chemistry name (configuration field) -> BmsOcv_SetChemistry() -> the active curve
 *
 *        "LiPo", "SSB"  -> 111 points, 100 % at 4.200 V
 *        "LiHV"         -> 111 points, 100 % at 4.350 V
 *        "Custom"       -> 21 points of the app, every 5 %; without a stored table: LiHV
 *        anything else  -> LiHV
 *
 *   BmsOcv_Percent(volts): find the two points around it, then
 *        111 points: straight line        21 points: smooth curve through all points, never falling
 *        under the curve 0 %, over it 100 %
 */
#include "bms_ocv.h"

#include <stddef.h>
#include <string.h>

/* The built-in tables are 16-bit fixed point: half the flash of float, within 0.03 mV and 0.001 %. */
#define OCV_MV_SCALE  (15.0F)  /* table units per mV    */
#define OCV_SOC_SCALE (500.0F) /* table units per SOC % */

/*============================================================================*/
/*                             LOOKUP TABLES                                  */
/*============================================================================*/

/* Legacy 111-point LiPo OCV-to-SOC curve (temp_VWL_Vtg_1 / Simulink V003, 2.8156..4.200 V). */
static const uint16_t bmsOcv_lipoMv[111] = {
    42234u, 42760u, 43392u, 44102u, 44373u, 44966u, 45483u, 46076u, 46602u, 47037u, 47443u, 47714u, 48126u, 48447u,
    48839u, 49238u, 49565u, 49891u, 50152u, 50368u, 50554u, 50756u, 50897u, 51051u, 51186u, 51344u, 51498u, 51648u,
    51800u, 51945u, 52080u, 52200u, 52324u, 52435u, 52547u, 52658u, 52759u, 52851u, 52949u, 53039u, 53127u, 53223u,
    53311u, 53396u, 53490u, 53567u, 53662u, 53747u, 53850u, 53942u, 54034u, 54122u, 54227u, 54316u, 54436u, 54548u,
    54667u, 54787u, 54922u, 55061u, 55192u, 55326u, 55468u, 55613u, 55752u, 55900u, 56045u, 56176u, 56315u, 56463u,
    56602u, 56758u, 56886u, 57015u, 57143u, 57263u, 57402u, 57533u, 57657u, 57779u, 57907u, 58040u, 58175u, 58305u,
    58444u, 58594u, 58746u, 58902u, 59056u, 59210u, 59367u, 59523u, 59685u, 59825u, 59944u, 60062u, 60152u, 60263u,
    60372u, 60454u, 60541u, 60623u, 60706u, 60800u, 60890u, 60993u, 61132u, 61310u, 61578u, 61743u, 63000u};

static const uint16_t bmsOcv_lipoSoc[111] = {
    112u,   221u,   507u,   720u,   1085u,  1260u,  1632u,  2032u,  2447u,  2829u,  3025u,  3374u,  3711u,  4135u,
    4471u,  4932u,  5420u,  5887u,  6364u,  6842u,  7320u,  7797u,  8275u,  8752u,  9230u,  9708u,  10185u, 10663u,
    11140u, 11618u, 12096u, 12573u, 13051u, 13528u, 14006u, 14484u, 14961u, 15439u, 15916u, 16394u, 16872u, 17349u,
    17827u, 18305u, 18782u, 19260u, 19737u, 20200u, 20693u, 21170u, 21648u, 22125u, 22603u, 23081u, 23558u, 24036u,
    24513u, 24991u, 25469u, 25946u, 26424u, 26901u, 27379u, 27857u, 28334u, 28812u, 29289u, 29767u, 30245u, 30722u,
    31200u, 31677u, 32155u, 32633u, 33110u, 33588u, 34066u, 34543u, 35021u, 35498u, 35976u, 36454u, 36931u, 37409u,
    37886u, 38364u, 38842u, 39319u, 39797u, 40274u, 40752u, 41230u, 41707u, 42185u, 42662u, 43140u, 43618u, 44095u,
    44573u, 45050u, 45528u, 46006u, 46483u, 46961u, 47439u, 47916u, 48394u, 48871u, 49363u, 49831u, 50000u};

/* 22 Ah LiHV pack OCV-to-SOC curve (3.000 V .. 4.350 V, 111 points ascending:
 * all 71 measured temp_VWL_Vtg_1 points preserved verbatim + 40 interpolated midpoints). */
static const uint16_t bmsOcv_lihvMv[111] = {
    45000u, 45360u, 45759u, 46159u, 46666u, 47173u, 47679u, 48186u, 48570u, 48954u, 49338u, 49722u, 50091u, 50461u,
    50676u, 50891u, 51047u, 51202u, 51336u, 51470u, 51707u, 51922u, 52132u, 52299u, 52453u, 52603u, 52748u, 52866u,
    53003u, 53113u, 53227u, 53320u, 53421u, 53523u, 53637u, 53747u, 53831u, 53941u, 54047u, 54148u, 54271u, 54395u,
    54518u, 54650u, 54799u, 54966u, 55133u, 55304u, 55493u, 55695u, 55906u, 56134u, 56362u, 56483u, 56603u, 56737u,
    56871u, 56989u, 57108u, 57235u, 57362u, 57494u, 57625u, 57755u, 57884u, 58018u, 58152u, 58285u, 58419u, 58551u,
    58682u, 58823u, 58963u, 59103u, 59244u, 59382u, 59520u, 59658u, 59796u, 59939u, 60081u, 60219u, 60358u, 60496u,
    60634u, 60774u, 60914u, 61053u, 61191u, 61316u, 61441u, 61577u, 61713u, 61838u, 61963u, 62083u, 62204u, 62331u,
    62458u, 62588u, 62717u, 62862u, 63007u, 63167u, 63327u, 63528u, 63730u, 64027u, 64324u, 64787u, 65250u};

static const uint16_t bmsOcv_lihvSoc[111] = {
    0u,     148u,   190u,   232u,   293u,   353u,   414u,   474u,   642u,   809u,   976u,   1143u,  1436u,  1728u,
    2042u,  2355u,  2690u,  3024u,  3400u,  3776u,  4529u,  5281u,  6033u,  6786u,  7538u,  8290u,  9042u,  9795u,
    10547u, 11299u, 12052u, 12804u, 13556u, 14309u, 15061u, 15813u, 16566u, 17318u, 18070u, 18823u, 19575u, 20327u,
    21080u, 21832u, 22584u, 23336u, 24089u, 24841u, 25593u, 26346u, 27098u, 27850u, 28603u, 28979u, 29355u, 29731u,
    30107u, 30483u, 30860u, 31236u, 31612u, 31988u, 32364u, 32740u, 33117u, 33493u, 33869u, 34245u, 34621u, 34997u,
    35374u, 35750u, 36126u, 36502u, 36878u, 37254u, 37630u, 38007u, 38383u, 38759u, 39135u, 39511u, 39887u, 40264u,
    40640u, 41016u, 41392u, 41768u, 42144u, 42521u, 42897u, 43273u, 43649u, 44025u, 44401u, 44777u, 45154u, 45530u,
    45906u, 46282u, 46658u, 47034u, 47411u, 47787u, 48163u, 48539u, 48915u, 49312u, 49709u, 49855u, 50000u};

/*============================================================================*/
/*                              MODULE STATE                                  */
/*============================================================================*/

static BmsOcv_Curve bmsOcv_requested = BMS_OCV_LIHV;
static uint16_t bmsOcv_customMv[BMS_OCV_CUSTOM_POINTS];
static bool bmsOcv_customValid;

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
    int32_t h; /* the interval next to the knot, mV */
    int32_t g; /* the one after it (an end), or on its other side */

    if ((idx == 0u) || (idx == last))
    {
        h = (idx == 0u) ? (mv[1] - mv[0]) : (mv[last] - mv[last - 1u]);
        g = (idx == 0u) ? (mv[2] - mv[1]) : (mv[last - 1u] - mv[last - 2u]);

        /* Three-point end slope, 0 .. 3 x the interval's own slope (5 % / h). */
        {
            float ratio = (float)((((2 * h) + g) * g) - (h * h)) / (float)((h + g) * g);

            ratio = (ratio < 0.0F) ? 0.0F : ((ratio > 3.0F) ? 3.0F : ratio);
            return (5.0F * ratio) / (float)h;
        }
    }

    h = mv[idx] - mv[idx - 1u];
    g = mv[idx + 1u] - mv[idx];

    /* Weighted harmonic mean of the two slopes 5 % / h and 5 % / g. */
    return (float)(15 * (h + g)) / (float)((((2 * g) + h) * h) + (((2 * h) + g) * g));
}

/**
 * @brief Evaluate 21-point 5%-step OCV curve using monotone cubic Hermite (PCHIP) interpolation.
 */
static float BmsOcv_InterpolateStep5(float voltageMv, const uint16_t mv[BMS_OCV_CUSTOM_POINTS])
{
    unsigned lo = 0u;
    unsigned hi = BMS_OCV_CUSTOM_POINTS - 1u;
    float h;
    float t;
    float t2;
    float d0;
    float d1;
    float soc;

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

    t = (voltageMv - (float)mv[lo]) / h;
    t2 = t * t;
    d0 = BmsOcv_KnotSlope(mv, lo);
    d1 = BmsOcv_KnotSlope(mv, hi);
    soc = (5.0F * (float)lo) + (5.0F * ((3.0F * t2) - (2.0F * t2 * t))) +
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
static float BmsOcv_InterpolateTable(float voltageMv, const uint16_t *mv, const uint16_t *soc, unsigned len)
{
    unsigned lo = 0u;
    unsigned hi = len - 1u;

    voltageMv *= OCV_MV_SCALE;

    if (!(voltageMv >= (float)mv[lo]))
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

    return ((float)soc[lo] + ((float)(soc[hi] - soc[lo]) * ((voltageMv - (float)mv[lo]) / (float)(mv[hi] - mv[lo])))) /
           OCV_SOC_SCALE;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

bool BmsOcv_IsValidCustom(const uint16_t mv[BMS_OCV_CUSTOM_POINTS])
{
    uint8_t i;

    if (mv == NULL)
    {
        return false;
    }

    for (i = 0u; i < BMS_OCV_CUSTOM_POINTS; i++)
    {
        if ((mv[i] < BMS_OCV_CUSTOM_MIN_MV) || (mv[i] > BMS_OCV_CUSTOM_MAX_MV))
        {
            return false;
        }
        if ((i > 0u) && (mv[i] <= mv[i - 1u]))
        {
            return false;
        }
    }

    return true;
}

bool BmsOcv_SetCustom(const uint16_t mv[BMS_OCV_CUSTOM_POINTS])
{
    if (BmsOcv_IsValidCustom(mv) == false)
    {
        return false;
    }

    (void)memcpy(bmsOcv_customMv, mv, sizeof(bmsOcv_customMv));
    bmsOcv_customValid = true;
    return true;
}

bool BmsOcv_GetCustom(uint16_t mv[BMS_OCV_CUSTOM_POINTS])
{
    if ((bmsOcv_customValid == false) || (mv == NULL))
    {
        return false;
    }

    (void)memcpy(mv, bmsOcv_customMv, sizeof(bmsOcv_customMv));
    return true;
}

BmsOcv_Curve BmsOcv_SetChemistry(const char *name)
{
    if ((BmsOcv_EqNoCase(name, "lipo") == true) || (BmsOcv_EqNoCase(name, "ssb") == true)) /* 4.2 V cells */
    {
        bmsOcv_requested = BMS_OCV_LIPO;
    }
    else if (BmsOcv_EqNoCase(name, "custom") == true)
    {
        bmsOcv_requested = BMS_OCV_CUSTOM;
    }
    else
    {
        bmsOcv_requested = BMS_OCV_LIHV;
    }

    return BmsOcv_ActiveCurve();
}

BmsOcv_Curve BmsOcv_ActiveCurve(void)
{
    if ((bmsOcv_requested == BMS_OCV_CUSTOM) && (bmsOcv_customValid == false))
    {
        return BMS_OCV_LIHV;
    }

    return bmsOcv_requested;
}

uint16_t BmsOcv_FullMv(void)
{
    switch (BmsOcv_ActiveCurve())
    {
        case BMS_OCV_LIPO:
            return 4200u;
        case BMS_OCV_CUSTOM:
            return bmsOcv_customMv[BMS_OCV_CUSTOM_POINTS - 1u];
        case BMS_OCV_LIHV:
        default:
            return 4350u;
    }
}

float BmsOcv_Percent(float cellVolts)
{
    const float voltageMv = cellVolts * 1000.0F;

    switch (BmsOcv_ActiveCurve())
    {
        case BMS_OCV_LIPO:
            return BmsOcv_InterpolateTable(voltageMv, bmsOcv_lipoMv, bmsOcv_lipoSoc,
                                           (unsigned)(sizeof(bmsOcv_lipoMv) / sizeof(bmsOcv_lipoMv[0])));

        case BMS_OCV_CUSTOM:
            return BmsOcv_InterpolateStep5(voltageMv, bmsOcv_customMv);

        case BMS_OCV_LIHV:
        default:
            return BmsOcv_InterpolateTable(voltageMv, bmsOcv_lihvMv, bmsOcv_lihvSoc,
                                           (unsigned)(sizeof(bmsOcv_lihvMv) / sizeof(bmsOcv_lihvMv[0])));
    }
}
