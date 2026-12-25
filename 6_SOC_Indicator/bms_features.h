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
#define BMS_ACTIVE_BALANCER_FITTED (1)
#endif

/* BQ76952 internal passive cell balancing (0x0083 CB_ACTIVE_CELLS / 0x9335), host
 * controlled, awake only: Standby levelling and Storage draining (bms_core.c).
 * Set to 0 to disable all autonomous and host-controlled passive balancing. */
#ifndef BMS_PASSIVE_BALANCER_ENABLED
#define BMS_PASSIVE_BALANCER_ENABLED (1)
#endif

/* Standby levelling (passive bleed while the chart is in Standby). 0: never bleeds in
 * Standby and never holds the chart there; Storage draining is unaffected. */
#ifndef BMS_STANDBY_LEVELLING_ENABLED
#define BMS_STANDBY_LEVELLING_ENABLED (1)
#endif

/* Telemetry-only 3-sample median cell filter (0xA1/0xA2/0xAF, 3_BLE/bms_tlm_filter.h).
 * Rejects isolated 1-scan COV/CUV check transients during passive balancing per TI SLUAA81A. */
#ifndef BMS_TLM_MEDIAN_FILTER_ENABLED
#define BMS_TLM_MEDIAN_FILTER_ENABLED (1)
#endif

/* 1: Keep software SW1 3 s confirm (0x1E 0x01) and SOC indicator test (0x1E 0x02) commands. */
#ifndef BMS_SW1_TEST_CMD_ENABLED
#define BMS_SW1_TEST_CMD_ENABLED (1)
#endif

/* PACK pin gain calibration (command 0x22, AFE Pack Gain 0x91A0). 0: compiled out, the AFE keeps
 * its factory trim and 0x22 is an unknown command. Set the same value in tools/bms_dashboard/features.py. */
#ifndef BMS_PACK_GAIN_CAL_ENABLED
#define BMS_PACK_GAIN_CAL_ENABLED (0)
#endif

#endif /* BMS_FEATURES_H */
