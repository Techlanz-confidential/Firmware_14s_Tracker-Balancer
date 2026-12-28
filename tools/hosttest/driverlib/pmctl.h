/* CC2340 reset status fields for simulated boots. */
#pragma once
#include <stdint.h>
#define PMCTL_RSTSTA_SYSSRC_M 0xF0u
#define PMCTL_RSTSTA_RESETSRC_M 0x07u
#define PMCTL_RSTSTA_RESETSRC_SYSRESET 0x06u
#define PMCTL_RSTSTA_SYSSRC_SWDRSTEV 0x50u
#define PMCTL_RESET_SYSTEM 0x46u
#define PMCTL_RESET_WATCHDOG 0x36u
uint32_t PMCTLGetResetReason(void);
