#ifndef BMS_MODELS_H
#define BMS_MODELS_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t socPercent;
    uint8_t estimatorState;
    uint8_t batteryState;
    uint8_t ready;
} BmsModel_Result;

void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick,
                    bool connected, uint16_t buttonSeconds, BmsModel_Result *result);
#endif
