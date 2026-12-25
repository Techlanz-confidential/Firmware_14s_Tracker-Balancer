#ifndef BMS_USAGE_H
#define BMS_USAGE_H
#include <stdint.h>
#include <stdbool.h>
/* BLE task only, time in RTC 8 us ticks. */
/* Load the last valid whole-second usage checkpoint and anchor the RTC for this boot. */
void BmsUsage_Start(uint64_t now);
/* Accumulate elapsed whole seconds from the wrapping RTC and service the 2 min checkpoint. */
uint32_t BmsUsage_SavedCycles(void);
/* Progress towards the next cycle at the last checkpoint, 0..19999 (BMS_CYCLE_PROGRESS_FULL - 1). */
uint16_t BmsUsage_SavedProgress(void);

/** @brief No SOC was saved. */
#define BMS_USAGE_NO_SOC (0xFFu)
/** @brief The SOC displayed before the last power cut, %, or BMS_USAGE_NO_SOC. */
uint8_t BmsUsage_SavedSoc(void);
/** @brief The SOC displayed now (over 100: not known). Saved with the checkpoint, and when it moved by 1 %. */
void BmsUsage_NoteSoc(uint8_t soc);

/** @brief Save at the next BmsUsage_Update (the app disconnected: the power often goes next). */
void BmsUsage_SaveSoon(void);
/* BLE task only. Maintenance changes the persisted whole count independent of model state. */
uint32_t BmsUsage_Cycles(uint32_t modelCount);
bool BmsUsage_ResetCycles(uint32_t modelCount);
void BmsUsage_Update(uint64_t now, uint32_t cycles, uint16_t progress);
/* Total accumulated uptime in seconds, saturated at UINT32_MAX. */
uint32_t BmsUsage_Seconds(void);
/* Telemetry storage status: 0 healthy, 1 unreadable record, 2 checkpoint failure. */
uint8_t BmsUsage_StorageStatus(void);
/* Accept civil UTC seconds through year 9999; synchronization lasts for this boot. */
bool BmsUsage_SetEpoch(uint64_t value);
/* Current synchronized Unix seconds, or zero before a host sync. */
uint64_t BmsUsage_Epoch(void);
#endif
