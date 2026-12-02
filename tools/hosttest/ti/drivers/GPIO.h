enum { GPIO_CFG_INPUT_INTERNAL=1, GPIO_CFG_IN_NOPULL=2, GPIO_CFG_OUTPUT_INTERNAL=4,
       GPIO_CFG_OUT_OD_NOPULL=8, GPIO_CFG_OUT_HIGH=16, GPIO_CFG_OUT_LOW=32 };
void GPIO_setConfig(unsigned pin, unsigned config);
unsigned GPIO_read(unsigned pin);
void GPIO_write(unsigned pin, unsigned value);
