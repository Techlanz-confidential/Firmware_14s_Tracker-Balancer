#ifndef SYSTEM_RECOVERY_H
#define SYSTEM_RECOVERY_H

#include <stdbool.h>
#include <stdint.h>

/* Keep the existing build switch for debugging fatal BLE assertions. */
#ifndef BMS_RECOVERY_SPIN_ON_ASSERT
#define BMS_RECOVERY_SPIN_ON_ASSERT 0
#endif

/* Boot: call Init once before starting the board and BLE. */
void SystemRecovery_Init(void);
bool SystemRecovery_CanRetryStartup(void);
bool SystemRecovery_StartWatchdog(void);

/* RTC milliseconds wrap. Use unsigned differences for elapsed time. */
uint32_t SystemRecovery_GetTimeMs(void);

/* Unix seconds. GetSavedClock returns the boot snapshot, or zero if invalid. */
void SystemRecovery_SaveClock(uint64_t epoch);
uint32_t SystemRecovery_GetSavedClock(void);

/* A connected peer must have stalled for 70 seconds and resisted 3 disconnects. */
bool SystemRecovery_LinkWedged(bool connected, uint32_t refusedMs, uint8_t disconnectTries);

/* True marks the one permitted startup retry. False means normal recovery. */
void SystemRecovery_RequestReset(bool startupRetry);
void SystemRecovery_Process(void (*beforeReset)(void));
void SystemRecovery_ResetNow(bool startupRetry);

#endif
