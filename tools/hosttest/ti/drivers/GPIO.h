enum { GPIO_CFG_INPUT_INTERNAL=1, GPIO_CFG_IN_NOPULL=2, GPIO_CFG_OUTPUT_INTERNAL=4,
       GPIO_CFG_OUT_OD_NOPULL=8, GPIO_CFG_OUT_HIGH=16, GPIO_CFG_OUT_LOW=32, GPIO_CFG_NO_DIR=64, GPIO_CFG_IN_PD=128 };
#define GPIO_CFG_OUTPUT (GPIO_CFG_OUTPUT_INTERNAL)
void GPIO_setConfig(unsigned pin, unsigned config);
unsigned GPIO_read(unsigned pin);
void GPIO_write(unsigned pin, unsigned value);
typedef unsigned GPIO_PinConfig;
void GPIO_getConfig(unsigned pin, GPIO_PinConfig *config);
unsigned GPIO_getMux(unsigned pin);
void GPIO_setConfigAndMux(unsigned pin, GPIO_PinConfig config, unsigned mux);
#include <stdint.h>
typedef void (*GPIO_CallbackFxn)(uint_least8_t index);
void GPIO_setCallback(unsigned pin, GPIO_CallbackFxn fxn);
void GPIO_clearInt(unsigned pin);
void GPIO_enableInt(unsigned pin);
void GPIO_disableInt(unsigned pin);
