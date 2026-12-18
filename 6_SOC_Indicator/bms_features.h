/**
 * @file  bms_features.h
 * @brief Build switches for optional features. 0 = compiled out.
 */
#ifndef BMS_FEATURES_H
#define BMS_FEATURES_H

/*
 * SOC display (J12 indicator, STM8) over UART2 TX on DIO20, 9600 8N2,
 * indicator protocol v5 (6_SOC_Indicator/indicator/protocol_build.h). Needs SysConfig:
 * UART2 instance CONFIG_UART2_SOC, TX only on DIO20, nonblocking, and the
 * display powered from REG2 during a timed display session.
 */
#ifndef BMS_SOC_DISPLAY_UART
#define BMS_SOC_DISPLAY_UART (1)
#endif

/* DIO10 is EN on the pack harness but BTN-1 on the LaunchPad.
 * Enable only for a qualified pack/active-balancer assembly with active-high EN. */
#ifndef BMS_ACTIVE_BALANCER_FITTED
#define BMS_ACTIVE_BALANCER_FITTED (0)
#endif

/* BQ76952 internal passive cell balancing (0x0083 CB_ACTIVE_CELLS / 0x9335), host
 * controlled, awake only: Standby levelling and Storage draining (bms_core.c).
 * Set to 0 to disable all autonomous and host-controlled passive balancing. */
#ifndef BMS_PASSIVE_BALANCER_ENABLED
#define BMS_PASSIVE_BALANCER_ENABLED (0)
#endif

/* Standby levelling (passive bleed while the chart is in Standby). 0: never bleeds in
 * Standby and never holds the chart there; Storage draining is unaffected. */
#ifndef BMS_STANDBY_LEVELLING_ENABLED
#define BMS_STANDBY_LEVELLING_ENABLED (1)
#endif

/* Telemetry-only 5-sample median cell filter (0xA1/0xA2/0xAF, 3_BLE/bms_tlm_filter.h).
 * Set to 0 to emit raw 100 ms cell samples directly in BLE telemetry. */
#ifndef BMS_TLM_MEDIAN_FILTER_ENABLED
#define BMS_TLM_MEDIAN_FILTER_ENABLED (0)
#endif

/*
 * Temporary development & bench-testing switches (temp_VWL_Vtg_1). Set any to 0
 * to exclude the corresponding test logic while preserving stored NVM settings.
 */
/* 1: Include dummy fault log generator command (0x1E 0x04) for capacity/ring testing. */
#ifndef ENABLE_DUMMY_FAULT_INJECTION
#define ENABLE_DUMMY_FAULT_INJECTION (1)
#endif

/* 1: Allow temporary current/shunt calibration writes to BmsConfig NV slots; 0 keeps
 * calibration writes disabled while still loading and applying saved shuntUohmX10. */
#ifndef ENABLE_CURRENT_CALIBRATION
#define ENABLE_CURRENT_CALIBRATION (1)
#endif

/* 1: Include temporary SW1 config-confirm simulation, SOC display test trigger, and
 * manual Storage Mode enter/exit test commands (0x1E 0x01..0x03). */
#ifndef ENABLE_GUI_TEST_CONTROLS
#define ENABLE_GUI_TEST_CONTROLS (1)
#endif

#endif /* BMS_FEATURES_H */
