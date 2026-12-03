#ifndef TEST_SWIP_H
#define TEST_SWIP_H
#include <stdint.h>
typedef struct { int unused; } SwiP_Struct;
typedef struct { uint32_t priority; } SwiP_Params;
typedef void (*SwiP_Fxn)(uintptr_t arg0, uintptr_t arg1);
void SwiP_Params_init(SwiP_Params *params);
SwiP_Struct *SwiP_construct(SwiP_Struct *swi, SwiP_Fxn fxn, SwiP_Params *params);
void SwiP_destruct(SwiP_Struct *swi);
void SwiP_post(SwiP_Struct *swi);
#endif
