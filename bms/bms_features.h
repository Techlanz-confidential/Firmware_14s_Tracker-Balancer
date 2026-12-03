/**
 * @file  bms_features.h
 * @brief Build switches for optional features. 0 = compiled out.
 */
#ifndef BMS_FEATURES_H
#define BMS_FEATURES_H

/*
 * SOC display (J12 indicator, STM8) over UART2 TX on DIO20, 9600 8N2,
 * indicator protocol v5 (bms/indicator/protocol_build.h). Needs SysConfig:
 * UART2 instance CONFIG_UART2_SOC, TX only on DIO20, nonblocking, and the
 * display powered from REG2 (command 0x15). Off until the board is wired.
 */
#ifndef BMS_SOC_DISPLAY_UART
#define BMS_SOC_DISPLAY_UART (0)
#endif

#endif /* BMS_FEATURES_H */
