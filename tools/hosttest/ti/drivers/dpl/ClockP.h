#ifndef TEST_CLOCKP_H
#define TEST_CLOCKP_H
#include <stdint.h>
#include <stdbool.h>
typedef struct { int unused; } ClockP_Struct;
typedef struct { bool startFlag; uint32_t period; } ClockP_Params;
void ClockP_Params_init(ClockP_Params *params);
uint32_t ClockP_getSystemTickPeriod(void);
ClockP_Struct *ClockP_construct(ClockP_Struct *clock, void (*callback)(uintptr_t),
                                uint32_t timeout, ClockP_Params *params);
#endif
