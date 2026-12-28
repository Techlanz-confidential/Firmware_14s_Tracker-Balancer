/*
 * File: asw_batt_soc_vol_based_est_V003.c
 *
 * Code generated for Simulink model 'asw_batt_soc_vol_based_est_V003'.
 *
 * Model version                  : 9.185
 * Simulink Coder version         : 24.1 (R2024a) 19-Nov-2023
 * C/C++ source code generated on : Sat May  9 19:31:33 2026
 *
 * Target selection: ert.tlc
 * Embedded hardware selection: ARM Compatible->ARM Cortex-M
 * Code generation objectives:
 *    1. Execution efficiency
 *    2. RAM efficiency
 * Validation result: Not run
 */

/* IBIS HAND EDIT. Preserve this integration when replacing the Simulink export. */
#include "../../bms/bms_models.h"
/*
 * Both builds: BmsOcv_SetChemistry -> BmsOcv_Percent -> selected table.
 * Voltage only: VoltageSoc_Step -> rtVxx_bsw_batt_voltage -> V003_step -> SocOutput.
 * The input is a filtered single-cell mean. The chart order is in Battery_Process.
 */
/**
 * Shared by both estimators. This part is compiled even in current mode.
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
#include "../../bms/bms_ocv.h"
#define BMS_OCV_LIPO_FULL_MAX_MV (4250u) /* full point, not the live cell voltage */
#define LIPO_FULL_MV (4200u)
#define LIHV_FULL_MV (4350u)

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
            return LIPO_FULL_MV;
        case BMS_OCV_CUSTOM:
            return bmsOcv_customMv[BMS_OCV_CUSTOM_POINTS - 1u];
        case BMS_OCV_LIHV:
        default:
            return LIHV_FULL_MV;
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

#if !BMS_CURRENT_SENSING && !defined(BMS_OCV_TEST_ONLY)
#define VOLTAGE_REST_DELTA_V (0.0012F) /* 1.2 mV, both chemistries */
#define VOLTAGE_REST_TIME_S (1800.0F) /* 30 minutes */
#define SOC_RESTART_TICKS (180000u) /* restart after more than 30 min at 10 ms/tick */
#define LIHV_SLEEP_WAKE_V (0.008F) /* LiHV wake input changes by at least 8 mV */
#define LIHV_SLEEP_DRIFT_TICKS (6000.0F) /* track the slow change over a minute */
static float sleepAnchorV;
#include "asw_batt_soc_vol_based_est_V003.h"
#include "rtwtypes.h"
#include <math.h>

/* Named constants for Chart: '<S1>/cycle_count' */
#define IN_CAPACITY_SUMMATION          ((uint8_T)1U)
#define IN_INITIALIZATION_AND_RESET    ((uint8_T)2U)

/* Named constants for Chart: '<S1>/ocv_based_soc' */
#define IN_ACTIVE_STATE                ((uint8_T)1U)
#define IN_INITIALIZATION              ((uint8_T)2U)
#define IN_REST_STATE                  ((uint8_T)3U)

/*
 * HAND EDITS TO THE GENERATED CODE. Mirror these in Simulink before regenerating.
 *
 * With rtVbx_asw_chem_lipo (4.2 V cells) 1 does not apply: the 1 s difference, as generated and
 * released on VWL_VTG_Prod. 2 and 3 are for every chemistry.
 *
 * 1. Slope ('<S5>'): the 1 s sample difference is replaced by the difference of a
 *    5 s and a 25 s average. LiHV charges at about 0.3 mV/s per cell and discharges
 *    at 0.3..1.2 mV/s, below the noise of a 1 s difference. A load or charger step
 *    still shows at once (a 20 mV step reads 0.2 mV/s after 1 s, 0.7 mV/s after 5 s).
 * 2. SOC output: rate limited by battery state to what the pack can physically do (per 0.1 s;
 *    rtVxx_bsw_soc_steps is the length of this step, so that Sleep's poll counts right),
 *    so the IR drop or rebound of a load or charger cannot make it jump.
 * 4. In Discharge the voltage drop of the load is added back before the OCV curve is read.
 *    The drop is measured, not configured: whatever the voltage moves faster than a cell
 *    can discharge is the load changing, down or up. It fades out towards the bottom
 *    of the curve, where the display must be on the low side.
 * 3. The displayed percent has hysteresis: noise at a rounding boundary used to
 *    toggle it, and every toggle was counted as cycle capacity.
 */
#define SLOPE_FAST_GAIN      (0.2F)    /* 1/5 s                                          */
#define SLOPE_SLOW_GAIN      (0.04F)   /* 1/25 s                                         */
#define SLOPE_PER_DIFF       (0.05F)   /* 1/(25 s - 5 s): average difference to V/s      */
#define SOC_CHG_STEP         (0.006F)  /* Charge: % per 0.1 s = 0.06 %/s, about 2C       */
#define SOC_DSG_STEP         (0.02F)   /* Discharge: 0.2 %/s, about 7C                   */
#define SOC_EMPTY_STEP       (0.1F)    /* Discharge at 0 % voltage: 1 %/s                */
#define SOC_RELAX_STEP       (0.00167F)/* Standby and Sleep: 1 % a minute towards the OCV */
#define SOC_HOLD_STEPS       BMS_SOC_HOLD_STEPS /* grace time after a load or charger goes away */
#define SAG_STEP_V           (0.003F)  /* V in 1 s: faster than 6C of discharge = the load       */
#define SAG_OCV_V            (0.001F)  /* V in 1 s: what the discharge itself may add            */
#define SAG_MAX_V            (0.150F)  /* V: at most this is added back                          */
#define SAG_FULL_V           (3.45F)   /* V, loaded: all of it from here up ...                  */
#define SAG_NONE_V           (3.30F)   /* ... none of it from here down                          */
#define SAG_FORGET           (0.983F)  /* a second outside Discharge: gone in minutes            */
#define SOC_DISPLAY_HYST     (0.55F)   /* % change needed before the display moves       */

/* Exported data definition */

/* Data with Exported storage */
uint8_T rtVnx_asw_soc_est_state;       /* '<Root>/Vnx_asw_soc_est_state' */
uint8_T rtVnx_asw_soc_percent;         /* '<Root>/Vnx_asw_soc_percent' */
real32_T rtVxx_asw_load_sag;           /* HAND EDIT: voltage drop of the present load, V */
real32_T rtVxx_asw_cycle_count;        /* '<Root>/Vxx_asw_cycle_count' */
real32_T rtVxx_asw_filtered_voltage;   /* '<Root>/Vxx_asw_filtered_voltage' */
real32_T rtVxx_asw_filtered_voltage_deri;
                              /* '<Root>/Vxx_asw_filtered_voltage_derivative' */

/* Block signals and states (default storage) */
DW_l5 rtDW_l;

/* Real-time model */
static RT_MODEL_d rtM_j_;
RT_MODEL_d *const rtM_j = &rtM_j_;
#include "../../bms/bms_ocv.h"
static void socfromocv(real32_T rtasw_batt_soc_vol_base_u_Vcell, real32_T
  *rtasw_batt_soc_vol_based__y_soc);
static void rate_scheduler(void);
/*
 *         This function updates active task flag for each subrate.
 *         The function is called at model base rate, hence the
 *         generated code self-manages all its subrates.
 */
static void rate_scheduler(void)
{
  /* Compute which subrates run during the next base time step.  Subrates
   * are an integer multiple of the base rate counter.  Therefore, the subtask
   * counter is reset when it reaches its limit (zero means run).
   */
  (rtM_j->Timing.TaskCounters.TID[1])++;
  if ((rtM_j->Timing.TaskCounters.TID[1]) > 9) {/* Sample time: [1.0s, 0.0s] */
    rtM_j->Timing.TaskCounters.TID[1] = 0;
  }
}

/* Output and update for function-call system: '<S6>/socfromocv' */
static void socfromocv(real32_T rtasw_batt_soc_vol_base_u_Vcell, real32_T
  *rtasw_batt_soc_vol_based__y_soc)
{
  /* Lookup_n-D: '<S15>/ocv_soc' */
  *rtasw_batt_soc_vol_based__y_soc = BmsOcv_Percent(rtasw_batt_soc_vol_base_u_Vcell);
}

/* HAND EDIT 4: the cell voltage without the drop of the load. */
static real32_T volt_unloaded(real32_T volt)
{
  real32_T part = (volt - SAG_NONE_V) / (SAG_FULL_V - SAG_NONE_V);
  if (rtVnx_asw_batt_stt != 2U) {
    return volt;
  }

  return volt + rtVxx_asw_load_sag * fmaxf(0.0F, fminf(part, 1.0F));
}

/* Model step function */
void asw_batt_soc_vol_based_est_V003_step(void)
{
  real32_T rtb_Integrator;
  real32_T rtb_abs_voltage;
  real32_T rtb_soc_fall;
  real32_T rtb_soc_rise;
  boolean_T guard1;
  boolean_T rtb_LogicalOperator = false; /* default until the filter sub-rate runs */
  boolean_T rtb_RelationalOperator;

  /* Outputs for Enabled SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' incorporates:
   *  EnablePort: '<S1>/asw_batt_soc_volt_based_est_enable'
   */
  /* Inport: '<Root>/asw_batt_soc_volt_based_est_enable' */
  if (rtasw_batt_soc_volt_based_est_e > 0.0F) {
    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* Fcn: '<S8>/Avoid Divide by Zero' incorporates:
       *  Constant: '<S8>/Time constant'
       *  MinMax: '<S8>/Max'
       */
      rtDW_l.AvoidDividebyZero = fmaxf(rtDW_l.Probe[0], 1.02F);

      /* Logic: '<S8>/Logical Operator' incorporates:
       *  Constant: '<S12>/Constant'
       *  Constant: '<S8>/Time constant'
       *  RelationalOperator: '<S12>/Compare'
       *  Sum: '<S8>/Sum1'
       */
      rtb_LogicalOperator = ((1.02F - rtDW_l.Probe[0]) <= 0.0F);

      /* DiscreteIntegrator: '<S14>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       */
      if (rtDW_l.Integrator_IC_LOADING != 0) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
        rtDW_l.slope_fast = rtVxx_bsw_batt_voltage;
        rtDW_l.slope_slow = rtVxx_bsw_batt_voltage;
        rtDW_l.UD_DSTATE_i = rtVxx_bsw_batt_voltage;
        rtDW_l.UD_DSTATE = rtVxx_bsw_batt_voltage * 10.0F;
      }

      if (rtb_LogicalOperator || (rtDW_l.Integrator_PrevResetState != 0)) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
      }

      /* Saturate: '<S14>/Saturation' incorporates:
       *  DiscreteIntegrator: '<S14>/Integrator'
       */
      rtDW_l.Saturation = rtDW_l.Integrator_DSTATE;

      /* Lookup_n-D: '<S1>/ocv_soc' incorporates:
       *  Saturate: '<S14>/Saturation'
       */
      rtDW_l.ocv_soc = BmsOcv_Percent(volt_unloaded(rtDW_l.Saturation));
    }

    /* SampleTimeMath: '<S7>/TSamp' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     *
     * About '<S7>/TSamp':
     *  y = u * K where K = 1 / ( w * Ts )
     *   */
    rtb_Integrator = rtVxx_bsw_batt_voltage * 10.0F;

    /* Abs: '<S1>/abs_voltage' incorporates:
     *  Sum: '<S7>/Diff'
     *  UnitDelay: '<S7>/UD'
     *
     * Block description for '<S7>/Diff':
     *
     *  Add in CPU
     *
     * Block description for '<S7>/UD':
     *
     *  Store in Global RAM
     */
    rtb_abs_voltage = fabsf(rtb_Integrator - rtDW_l.UD_DSTATE);

    /* Chart: '<S1>/ocv_based_soc' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     */
    if (rtDW_l.is_active_c3_asw_batt_soc_vol_b == 0U) {
      rtDW_l.is_active_c3_asw_batt_soc_vol_b = 1U;
      rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_INITIALIZATION;

      /* Outport: '<Root>/Vnx_asw_soc_est_state' */
      rtVnx_asw_soc_est_state = 1U;
      rtDW_l.del_v_thr = VOLTAGE_REST_DELTA_V;

      /* Outputs for Function Call SubSystem: '<S6>/socfromocv' */
      socfromocv(rtVxx_bsw_batt_voltage, &rtDW_l.soc);
      rtDW_l.soc_out = rtDW_l.soc;     /* first step or re-initialise: no ramp */
      rtDW_l.soc_hold_cont = 0U;
      rtVnx_asw_soc_percent = MAX_uint8_T;

      /* End of Outputs for SubSystem: '<S6>/socfromocv' */
    } else {
      guard1 = false;
      switch (rtDW_l.is_c3_asw_batt_soc_vol_based_es) {
       case IN_ACTIVE_STATE:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        rtVnx_asw_soc_est_state = 3U;
        if ((rtb_abs_voltage < rtDW_l.del_v_thr) && (rtDW_l.count < VOLTAGE_REST_TIME_S)) {
          rtDW_l.soc = rtDW_l.ocv_soc;
          guard1 = true;
        } else if ((rtb_abs_voltage <= rtDW_l.del_v_thr) && (rtDW_l.count >=
                    VOLTAGE_REST_TIME_S)) {
          rtDW_l.count = 0.0F;
          rtDW_l.soc = rtDW_l.ocv_soc;
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_REST_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 2U;
        } else if (rtb_abs_voltage < rtDW_l.del_v_thr) {
          rtDW_l.count = 0.0F;
          rtDW_l.soc = rtDW_l.ocv_soc;
          guard1 = true;
        } else {
          rtDW_l.soc = rtDW_l.ocv_soc;
        }
        break;

       case IN_INITIALIZATION:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        rtVnx_asw_soc_est_state = 1U;
        if (rtb_abs_voltage <= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_REST_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 2U;
        } else if (rtb_abs_voltage >= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 3U;
          rtDW_l.count = 0.1F;
        }
        break;

       default:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        /* case IN_REST_STATE: */
        rtVnx_asw_soc_est_state = 2U;
        if (rtb_abs_voltage >= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 3U;
          rtDW_l.count = 0.1F;
        } else {
          /* Outputs for Function Call SubSystem: '<S6>/socfromocv' */
          socfromocv(volt_unloaded(rtVxx_bsw_batt_voltage), &rtDW_l.soc);

          /* End of Outputs for SubSystem: '<S6>/socfromocv' */
        }
        break;
      }

      if (guard1)
      {
        rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;
        rtDW_l.count += 0.1F;
      }
    }

    /* End of Chart: '<S1>/ocv_based_soc' */

    /* Saturate: '<S1>/SOC_saturation' */
    if (rtDW_l.soc > 100.0F)
    {
      rtb_abs_voltage = 100.0F;
    } else if (rtDW_l.soc < 0.0F)
    {
      rtb_abs_voltage = 0.0F;
    } else
    {
      rtb_abs_voltage = rtDW_l.soc;
    }

    /* HAND EDIT 2: rate limit by battery state (3 Charge, 2 Discharge, 11/12 Sleep). */
    if ((rtVnx_asw_batt_stt == 2U) || (rtVnx_asw_batt_stt == 3U)) {
      rtDW_l.soc_hold_cont = 0U;
    } else if ((rtDW_l.batt_stt_last == 2U) || (rtDW_l.batt_stt_last == 3U)) {
      rtDW_l.soc_hold_cont = SOC_HOLD_STEPS;
    }

    rtDW_l.batt_stt_last = rtVnx_asw_batt_stt;
    rtb_soc_rise = SOC_RELAX_STEP;
    rtb_soc_fall = SOC_RELAX_STEP;
    if (rtVnx_asw_batt_stt == 3U) {
      rtb_soc_rise = SOC_CHG_STEP;
      rtb_soc_fall = 0.0F;
    } else if (rtVnx_asw_batt_stt == 2U) {
      rtb_soc_rise = 0.0F;
      rtb_soc_fall = (rtb_abs_voltage <= 0.0F) ? SOC_EMPTY_STEP : SOC_DSG_STEP;
    } else if (rtDW_l.soc_hold_cont > 0U) {
      rtDW_l.soc_hold_cont = (uint16_T)fmaxf((real32_T)rtDW_l.soc_hold_cont -
        rtVxx_bsw_soc_steps, 0.0F);
      rtb_soc_rise = 0.0F;
      rtb_soc_fall = 0.0F;
    }

    rtb_soc_rise *= rtVxx_bsw_soc_steps;
    rtb_soc_fall *= rtVxx_bsw_soc_steps;
    rtb_abs_voltage -= rtDW_l.soc_out;
    if (rtb_abs_voltage > rtb_soc_rise) {
      rtb_abs_voltage = rtb_soc_rise;
    } else if (rtb_abs_voltage < -rtb_soc_fall) {
      rtb_abs_voltage = -rtb_soc_fall;
    }

    rtDW_l.soc_out += rtb_abs_voltage;
    if ((rtDW_l.soc >= 99.99F) && (rtDW_l.soc_out >= 99.0F)) {
      rtDW_l.soc_out = 100.0F;         /* full */
    }

    /* Outport: '<Root>/Vnx_asw_soc_percent'. HAND EDIT 3: hysteresis; 99 % is held
     * until genuinely full. */
    if (rtDW_l.soc_out >= 99.99F) {
      rtVnx_asw_soc_percent = 100U;
    } else if (rtDW_l.soc_out <= 0.0F) {
      rtVnx_asw_soc_percent = 0U;
    } else if (fabsf(rtDW_l.soc_out - (real32_T)rtVnx_asw_soc_percent) >
               SOC_DISPLAY_HYST) {
      rtVnx_asw_soc_percent = (rtDW_l.soc_out >= 99.0F) ? 99U : (uint8_T)
        (rtDW_l.soc_out + 0.5F);
    }

    /* RelationalOperator: '<S3>/Relational Operator' incorporates:
     *  Outport: '<Root>/Vnx_asw_soc_percent'
     *  UnitDelay: '<S3>/Unit Delay'
     */
    rtb_RelationalOperator = (rtVnx_asw_soc_percent != rtDW_l.UnitDelay_DSTATE);

    /* Chart: '<S1>/cycle_count' */
    if (rtDW_l.is_active_c1_asw_batt_soc_vol_b == 0U) {
      rtDW_l.is_active_c1_asw_batt_soc_vol_b = 1U;
      rtDW_l.is_c1_asw_batt_soc_vol_based_es = IN_INITIALIZATION_AND_RESET;

      /* Outport: '<Root>/Vxx_asw_cycle_count' */
      rtVxx_asw_cycle_count = 1.0F;
    } else if (rtDW_l.is_c1_asw_batt_soc_vol_based_es == IN_CAPACITY_SUMMATION)
    {
      if (rtb_RelationalOperator) {
        rtDW_l.Ah = 25.0F;
        rtDW_l.Vxx_asw_capacity_sum += 0.25F;
      } else if (rtDW_l.Vxx_asw_capacity_sum >= 2.0F * rtDW_l.Ah) {
        rtDW_l.is_c1_asw_batt_soc_vol_based_es = IN_INITIALIZATION_AND_RESET;

        /* Outport: '<Root>/Vxx_asw_cycle_count' */
        rtVxx_asw_cycle_count = rtVxx_asw_cycle_count + 1.0F;
      }

      /* case IN_INITIALIZATION_AND_RESET: */
    } else if (rtb_RelationalOperator) {
      rtDW_l.is_c1_asw_batt_soc_vol_based_es = IN_CAPACITY_SUMMATION;
      rtDW_l.Ah = 25.0F;
      rtDW_l.Vxx_asw_capacity_sum = 0.25F;
    }

    /* End of Chart: '<S1>/cycle_count' */
    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* Sum: '<S5>/Diff' incorporates:
       *  SampleTimeMath: '<S5>/TSamp'
       *  UnitDelay: '<S5>/UD'
       *
       * About '<S5>/TSamp':
       *  y = u * K where K = 1 / ( w * Ts )
       *  Multiplication by K = weightedTsampQuantized is being
       *  done implicitly by changing the scaling of the input signal.
       *  No work needs to be done here.  Downstream blocks may need
       *  to do work to handle the scaling of the output; this happens
       *  automatically.
       *   *
       * Block description for '<S5>/Diff':
       *
       *  Add in CPU
       *
       * Block description for '<S5>/UD':
       *
       *  Store in Global RAM
       */
      /* HAND EDIT 1: slope from a 5 s and a 25 s average. */
      rtDW_l.slope_fast += SLOPE_FAST_GAIN * (rtDW_l.Saturation -
        rtDW_l.slope_fast);
      rtDW_l.slope_slow += SLOPE_SLOW_GAIN * (rtDW_l.Saturation -
        rtDW_l.slope_slow);
      rtDW_l.Diff = (rtDW_l.slope_fast - rtDW_l.slope_slow) * SLOPE_PER_DIFF;
      if (rtVbx_asw_chem_lipo) {
        rtDW_l.Diff = rtDW_l.Saturation - rtDW_l.UD_DSTATE_i;
      }

      /* HAND EDIT 4: the drop of the load. */
      rtb_soc_fall = rtDW_l.UD_DSTATE_i - rtDW_l.Saturation;
      if (fabsf(rtb_soc_fall) > SAG_STEP_V) {
        rtVxx_asw_load_sag += rtb_soc_fall - SAG_OCV_V;
      }

      if (rtVnx_asw_batt_stt != 2U) {
        rtVxx_asw_load_sag *= SAG_FORGET;
      }

      rtVxx_asw_load_sag = fmaxf(0.0F, fminf(rtVxx_asw_load_sag, SAG_MAX_V));

      rtDW_l.UD_DSTATE_i = rtDW_l.Saturation;

      /* Update for DiscreteIntegrator: '<S14>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       *  Product: '<S2>/1//T'
       *  Sum: '<S2>/Sum1'
       */
      rtDW_l.Integrator_IC_LOADING = 0U;
      rtDW_l.Integrator_DSTATE += 1.0F / rtDW_l.AvoidDividebyZero *
        (rtVxx_bsw_batt_voltage - rtDW_l.Saturation);
      rtDW_l.Integrator_PrevResetState = (int8_T)rtb_LogicalOperator;
    }

    /* Update for UnitDelay: '<S7>/UD'
     *
     * Block description for '<S7>/UD':
     *
     *  Store in Global RAM
     */
    rtDW_l.UD_DSTATE = rtb_Integrator;

    /* Update for UnitDelay: '<S3>/Unit Delay' incorporates:
     *  Outport: '<Root>/Vnx_asw_soc_percent'
     */
    rtDW_l.UnitDelay_DSTATE = rtVnx_asw_soc_percent;
  }

  /* End of Inport: '<Root>/asw_batt_soc_volt_based_est_enable' */
  /* End of Outputs for SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' */
  if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
    /* Outport: '<Root>/Vxx_asw_filtered_voltage_derivative' */
    rtVxx_asw_filtered_voltage_deri = rtDW_l.Diff;

    /* Outport: '<Root>/Vxx_asw_filtered_voltage' */
    rtVxx_asw_filtered_voltage = rtVbx_asw_chem_lipo ? rtDW_l.Saturation :
      rtDW_l.slope_fast;               /* HAND EDIT 1: 5 s average */
  }

  rate_scheduler();
}

/* Model initialize function */
void asw_batt_soc_vol_based_est_V003_initialize(void)
{
  /* SystemInitialize for Enabled SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' */
  /* Start for Probe: '<S8>/Probe' */
  rtDW_l.Probe[0] = 1.0F;
  rtDW_l.Probe[1] = 0.0F;

  /* InitializeConditions for DiscreteIntegrator: '<S14>/Integrator' */
  rtDW_l.Integrator_IC_LOADING = 1U;

  /* SystemInitialize for Chart: '<S1>/ocv_based_soc' */
  rtDW_l.del_v_thr = VOLTAGE_REST_DELTA_V;

  /* End of SystemInitialize for SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' */
}

/*
 * File trailer for generated code.
 *
 * [EOF]
 */

/* IBIS model inputs and BSW interface. */
/* Inputs of the voltage SOC model: the generated code only declares them. */
real32_T rtVxx_bsw_batt_voltage;          /* filtered mean cell voltage, V                           */
real32_T rtVxx_bsw_soc_steps = 1.0F;      /* time since the last reading, in steps of 0.1 s          */
real32_T rtasw_batt_soc_volt_based_est_e; /* estimator enable (1.0 = run)                            */
boolean_T rtVbx_asw_chem_lipo;            /* 4.2 V cells: the original detection (chart input, too)  */

void VoltageSoc_Init(void)
{
    asw_batt_soc_vol_based_est_V003_initialize();
}

/** @brief Choose the detection by chemistry; restart the SOC for a new pack or after a pause over 30 min. */
bool VoltageSoc_Begin(bool newSoc, uint32_t interval)
{
    const bool lipoBased = BmsOcv_FullMv() <= BMS_OCV_LIPO_FULL_MAX_MV;
    rtVbx_asw_chem_lipo = lipoBased;
    if ((newSoc == true) || (interval > SOC_RESTART_TICKS))
    {
        rtDW_l.is_active_c3_asw_batt_soc_vol_b = 0U; /* its chart starts over from the OCV */
    }
    return lipoBased;
}

/** @brief Restart the model's voltage filter and slope, so that a pause does not look like a slope. */
void VoltageSoc_Restart(bool newSoc, float meanV, bool waking)
{
    const bool lipoBased = rtVbx_asw_chem_lipo;
    if (!waking)
    {
        sleepAnchorV = meanV;
    }
    BatteryState_ResetQuietTime();
    if (lipoBased == true) /* its chart comes before the SOC model: seed what it reads, too */
    {
        rtDW_l.UD_DSTATE_i = meanV;
        rtDW_l.UD_DSTATE = meanV * 10.0F;
        rtDW_l.Saturation = meanV;
        rtDW_l.Integrator_DSTATE = meanV;
        rtDW_l.Integrator_IC_LOADING = 0U;
        rtDW_l.Integrator_PrevResetState = 0;
        rtDW_l.Diff = 0.0F;
        rtVxx_asw_filtered_voltage = meanV;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    else
    {
        rtDW_l.Integrator_IC_LOADING = 1U;
    }
    if ((lipoBased == false) || (newSoc == true))
    {
        rtM_j->Timing.TaskCounters.TID[1] = 0U;
    }
}

/** @brief Run the model on the filtered mean cell voltage. */
void VoltageSoc_Step(float filteredMean_V, uint32_t intervalTicks, bool slowPoll, SocOutput *out)
{
    if (slowPoll && !rtVbx_asw_chem_lipo)
    {
        rtDW_l.Integrator_IC_LOADING = 1U;
        rtM_j->Timing.TaskCounters.TID[1] = 0U;
    }

    /* This is the actual Simulink input: volts per connected cell, never PACK or STACK. */
    rtVxx_bsw_batt_voltage = filteredMean_V;
    rtasw_batt_soc_volt_based_est_e = 1.0F;
    rtVxx_bsw_soc_steps = (float)intervalTicks * 0.1F; /* 10 ms ticks to 0.1 s steps */
    asw_batt_soc_vol_based_est_V003_step();

    out->socPercent = rtVnx_asw_soc_percent;
    out->cycleState = rtDW_l.is_c1_asw_batt_soc_vol_based_es;
    out->cycleCount = rtVxx_asw_cycle_count;
    out->capacitySum = rtDW_l.Vxx_asw_capacity_sum;
}

void Soc_Seed(uint8_t socPercent)
{
    rtDW_l.soc_out = (float)socPercent;
    rtDW_l.soc_hold_cont = BMS_SOC_HOLD_STEPS;
    rtDW_l.UnitDelay_DSTATE = socPercent;
    rtVnx_asw_soc_percent = socPercent;
}

/**
 * @brief LiHV: the slope the chart wakes on. In Sleep it is the change since Sleep began.
 *
 * Sleep polls every 2 s, too slow for the model's own slope. The anchor follows a slow recovery of the
 * cells (about a minute), so that only a real load or charger, 8 mV or more, wakes the chart. On the
 * first awake reading the step that ended Sleep counts as the start of that load or charge.
 */
void VoltageSoc_SleepSlope(bool lowPower, bool wakeStep, float meanV, uint32_t intervalTicks)
{
    float moved;

    if (wakeStep == true)
    {
        rtDW_l.slope_slow = sleepAnchorV;
        rtDW_l.UD_DSTATE_i = sleepAnchorV; /* and as the drop of the load */
    }
    if (lowPower == false)
    {
        return;
    }

    moved = meanV - sleepAnchorV;
    rtVxx_asw_filtered_voltage_deri = 0.0F;
    if (fabsf(moved) >= LIHV_SLEEP_WAKE_V)
    {
        rtVxx_asw_filtered_voltage_deri = moved;
    }
    else
    {
        sleepAnchorV += moved * fminf(1.0F, (float)intervalTicks / LIHV_SLEEP_DRIFT_TICKS);
    }
}


void Soc_SetCapacitySum(float sum)
{
    rtDW_l.Vxx_asw_capacity_sum = sum;
}

#ifdef BMS_MODELS_DEBUG
void Soc_ReadDebug(BmsModel_Result *result, float filteredMean_V)
{
    (void)filteredMean_V;
    result->socInputV = rtVxx_bsw_batt_voltage;
    result->chartSlope = rtVxx_asw_filtered_voltage_deri;
    result->chartVoltage100uV = (uint16_t)(rtVxx_asw_filtered_voltage * 10000.0F + 0.5F);
    result->estimatorState = rtVnx_asw_soc_est_state;
}
#endif
#endif /* voltage estimator */
