#ifndef TEST_CLOCKP_H
#define TEST_CLOCKP_H
#include <stdint.h>
#include <stdbool.h>
typedef struct { int unused; } ClockP_Struct;
typedef ClockP_Struct *ClockP_Handle;
#define ClockP_handle(x) ((ClockP_Handle)(x))
typedef struct { bool startFlag; uint32_t period; } ClockP_Params;
void ClockP_Params_init(ClockP_Params *params);
uint32_t ClockP_getSystemTickPeriod(void);
uint64_t ClockP_getSystemTicks64(void);
ClockP_Struct *ClockP_construct(ClockP_Struct *clock, void (*callback)(uintptr_t),
                                uint32_t timeout, ClockP_Params *params);
void ClockP_start(ClockP_Handle handle);
void ClockP_stop(ClockP_Handle handle);
void ClockP_setPeriod(ClockP_Handle handle, uint32_t period);
void ClockP_setTimeout(ClockP_Handle handle, uint32_t timeout);
bool ClockP_isActive(ClockP_Handle handle);
#endif
