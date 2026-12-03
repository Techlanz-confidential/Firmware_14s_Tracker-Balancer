/* Host stub: the subset of TI UART2 the SOC display uses. */
#ifndef TEST_UART2_H
#define TEST_UART2_H
#include <stddef.h>
#include <stdint.h>
typedef struct UART2_Config_ *UART2_Handle;
typedef enum { UART2_StopBits_1 = 0, UART2_StopBits_2 = 1 } UART2_StopBits;
typedef enum { UART2_Mode_BLOCKING = 0, UART2_Mode_CALLBACK, UART2_Mode_NONBLOCKING } UART2_Mode;
typedef struct { uint32_t baudRate; UART2_StopBits stopBits; UART2_Mode writeMode; UART2_Mode readMode; } UART2_Params;
void UART2_Params_init(UART2_Params *params);
UART2_Handle UART2_open(unsigned index, UART2_Params *params);
void UART2_close(UART2_Handle handle);
int_fast16_t UART2_write(UART2_Handle handle, const void *buffer, size_t size, size_t *bytesWritten);
#endif
