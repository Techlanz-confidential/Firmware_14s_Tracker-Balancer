#ifndef BMS_MODELS_H
#define BMS_MODELS_H
#include <stdbool.h>
#include <stdint.h>

typedef struct
{
    /* Voltage-based SOC in percent. Check ready before displaying it. */
    uint8_t socPercent;
    /* V003 estimator state code, included in the model telemetry page. */
    uint8_t estimatorState;
    /* V002 battery chart output. Sleep and Storage are 11 and 12. */
    uint8_t batteryState;
    /* Set after the estimator warm-up following a gap or cell-map change. */
    uint8_t ready;
} BmsModel_Result;

/** @brief Any task: the state chart's app configuration request input
 *  (a submitted configuration waits for SW1; bms_config.c). */
void BmsChart_SetConfigRequest(bool request);

/** @brief Any task: true while the state chart is in Sleep or Storage (its
 *  battery state output 11 or 12). Reads the generated chart's output only. */
bool BmsChart_InSleep(void);

/** @param periodTicks 10 ms ticks between readings (10 awake, 500 in low power). */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result);
#endif
