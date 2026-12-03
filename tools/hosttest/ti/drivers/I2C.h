#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef void *I2C_Handle;
typedef struct {
    int status;
    unsigned targetAddress;
    void *writeBuf, *readBuf;
    size_t writeCount, readCount;
} I2C_Transaction;
typedef struct {
    int bitRate, transferMode;
    void (*transferCallbackFxn)(I2C_Handle, I2C_Transaction *, bool);
} I2C_Params;
enum { I2C_STATUS_SUCCESS, I2C_STATUS_ADDR_NACK, I2C_STATUS_DATA_NACK,
       I2C_100kHz, I2C_MODE_CALLBACK, I2C_STATUS_ARB_LOST, I2C_STATUS_BUS_BUSY };
void I2C_init(void);
void I2C_Params_init(I2C_Params *params);
I2C_Handle I2C_open(unsigned index, I2C_Params *params);
void I2C_close(I2C_Handle handle);
void I2C_cancel(I2C_Handle handle);
int I2C_transferTimeout(I2C_Handle handle, I2C_Transaction *txn, unsigned timeout);
