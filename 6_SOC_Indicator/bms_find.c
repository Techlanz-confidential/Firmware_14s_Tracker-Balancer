/**
 * @file  bms_find.c
 * @brief Find-my-battery window (see bms_find.h). BLE task only: started from the
 *        GAP connection handler or command 0x1D, serviced by the display task.
 */
#include "bms_find.h"

#include "bms_buzzer.h"
#include "bms_features.h"
#include "bms_soc_display.h"
#include "2_AFE_Layer/bq76952_sm.h" /* BmsAfe_RequestReg2, BmsAfe_Reg2State */

#if (BMS_SOC_DISPLAY_UART == 1)
_Static_assert(BMS_FIND_WINDOW_MS == BMS_SOCD_LIVE_MS, "find shares the display's REG2 window");
#endif

static bool find_active;     /* window running                          */
static bool find_buzzing;    /* BmsBuzzer_Start called, Stop not yet    */
static uint32_t find_startMs; /* start of the running window             */
static uint8_t find_source;  /* BmsFind_Source of the last start (0 none) */

/**
 * @brief Ask for REG2 on. With the display compiled in, the display owns REG2 and
 *        keeps it on for BMS_SOCD_LIVE_MS from now; otherwise ask the AFE directly.
 */
static void Find_PowerOn(uint32_t u32NowMs)
{
#if (BMS_SOC_DISPLAY_UART == 1)
    BmsSocDisplay_RequestPower(true, u32NowMs);
#else
    (void)u32NowMs;
    BmsAfe_RequestReg2(true);
#endif
}

void BmsFind_Start(BmsFind_Source eSource, uint32_t u32NowMs)
{
    find_source  = (uint8_t)eSource;
    find_startMs = u32NowMs;
    find_active  = true;
    Find_PowerOn(u32NowMs); /* restarts the REG2 window too */
}

void BmsFind_Stop(uint32_t u32NowMs)
{
    if (find_buzzing == true)
    {
        BmsBuzzer_StopFind();
    }

    find_buzzing = false;
    find_active  = false;

#if (BMS_SOC_DISPLAY_UART == 1)
    (void)u32NowMs; /* the display session ends REG2 at its own timeout */
#else
    (void)u32NowMs;
    BmsAfe_RequestReg2(false);
#endif
}

void BmsFind_Service(uint32_t u32NowMs, bool bActive)
{
    bool bRailOn;

    if (find_active == false)
    {
        return;
    }

    if ((uint32_t)(u32NowMs - find_startMs) >= BMS_FIND_WINDOW_MS) /* window over */
    {
        BmsFind_Stop(u32NowMs);
        return;
    }

    /* Drive the find tune only while the BMS is ACTIVE and REG2 (+3.3V_LOAD) is confirmed on. */
    bRailOn = (BmsAfe_Reg2State() == BMS_AFE_REG2_LIVE_ON);

    if ((bActive == true) && (bRailOn == true) && (find_buzzing == false))
    {
        BmsBuzzer_Start();
        find_buzzing = true;
    }
    else if ((bActive == false) && (find_buzzing == true)) /* re-entered Sleep: cancel find */
    {
        BmsFind_Stop(u32NowMs);
    }
    else if ((bRailOn == false) && (find_buzzing == true)) /* REG2 dropped (AFE reset, POR) */
    {
        BmsBuzzer_StopFind();
        find_buzzing = false;
    }
    else
    {
        /* waiting for REG2, or already sounding */
    }
}

bool BmsFind_Active(void)
{
    return find_active;
}

uint8_t BmsFind_LastSource(void)
{
    return find_source;
}
