/**
 * @file  bms_find.c
 * @brief Find-my-battery window (see bms_find.h). BLE task only: started from the
 *        GAP connection handler or command 0x1D, serviced by the display task.
 *
 *   a phone connects, or command 0x1D 1 --> BmsFind_Start(): ask for the rail and the buzzer rhythm
 *                                                |
 *   BmsFind_Service() (200 ms) ------------------+--> window over, 0x1D 0, or asleep: BmsFind_Stop()
 */
#include "bms_find.h"

#include "bms_buzzer.h"
#include "bms_features.h"
#include "bms_soc_display.h"
#include "2_AFE_Layer/bq76952_sm.h" /* BmsAfe_RequestReg2, BmsAfe_Reg2State */

#if (BMS_SOC_DISPLAY_UART == 1)
_Static_assert(BMS_FIND_WINDOW_MS == BMS_SOCD_LIVE_MS, "find shares the display's REG2 window");
#endif

static bool find_active;      /* window running                          */
static bool find_buzzing;     /* BmsBuzzer_Start called, Stop not yet    */
static uint32_t find_startMs; /* start of the running window             */
static uint8_t find_source;   /* BmsFind_Source of the last start (0 none) */

/**
 * @brief Ask for REG2 on. With the display compiled in, the display owns REG2 and
 *        keeps it on for BMS_SOCD_LIVE_MS from now; otherwise ask the AFE directly.
 */
static void Find_PowerOn(uint32_t nowMs)
{
#if (BMS_SOC_DISPLAY_UART == 1)
    BmsSocDisplay_RequestPower(true, nowMs);
#else
    (void)nowMs;
    BmsAfe_RequestReg2(true);
#endif
}

void BmsFind_Start(BmsFind_Source source, uint32_t nowMs)
{
    find_source = (uint8_t)source;
    find_startMs = nowMs;
    find_active = true;
    Find_PowerOn(nowMs); /* restarts the REG2 window too */
}

void BmsFind_Stop(uint32_t nowMs)
{
    if (find_buzzing == true)
    {
        BmsBuzzer_StopFind();
    }

    find_buzzing = false;
    find_active = false;

#if (BMS_SOC_DISPLAY_UART == 1)
    (void)nowMs; /* the display session ends REG2 at its own timeout */
#else
    (void)nowMs;
    BmsAfe_RequestReg2(false);
#endif
}

void BmsFind_Service(uint32_t nowMs, bool active)
{
    bool railOn;

    if (find_active == false)
    {
        return;
    }

    if ((uint32_t)(nowMs - find_startMs) >= BMS_FIND_WINDOW_MS) /* window over */
    {
        BmsFind_Stop(nowMs);
        return;
    }

    /* Drive the find tune only while the BMS is ACTIVE and REG2 (+3.3V_LOAD) is confirmed on. */
    railOn = (BmsAfe_Reg2State() == BMS_AFE_REG2_LIVE_ON);

    if ((active == true) && (railOn == true) && (find_buzzing == false))
    {
        BmsBuzzer_Start();
        find_buzzing = true;
    }
    else if ((active == false) && (find_buzzing == true)) /* re-entered Sleep: cancel find */
    {
        BmsFind_Stop(nowMs);
    }
    else if ((railOn == false) && (find_buzzing == true)) /* REG2 dropped (AFE reset, POR) */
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
