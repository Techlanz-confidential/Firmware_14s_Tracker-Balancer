#ifndef BMS_USAGE_H
#define BMS_USAGE_H
#include <stdint.h>
#include <stdbool.h>
/* BLE task only, time in RTC 8 us ticks. */
void BmsUsage_Start(uint64_t now);
void BmsUsage_Update(uint64_t now);
uint32_t BmsUsage_Seconds(void);
uint8_t BmsUsage_StorageStatus(void);
bool BmsUsage_SetEpoch(uint64_t value);
uint64_t BmsUsage_Epoch(void);
#endif
