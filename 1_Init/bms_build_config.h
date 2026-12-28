/**
 * @file  bms_build_config.h
 * @brief Chooses the firmware variant: voltage based or current based. Start here for a new build.
 *
 *                    BMS_BUILD_MODE
 *                          |
 *            +-------------+--------------+
 *            |                            |
 *   BMS_BUILD_VOLTAGE (1)        BMS_BUILD_CURRENT (2)
 *            |                            |
 *   State and SOC from the       State from the pack current (CC3), SOC by
 *   cell voltages.               coulomb counting with OCV correction.
 *   No shunt needed: the         Needs the shunt. Adds overcurrent (AFE and
 *   current reads 0 A.           MCU) and the current sensor check.
 *            |                            |
 *            +-------------+--------------+
 *                          |
 *      Cell and pack voltage, temperature, open wire and AFE
 *      protection, fault log, BLE frames, balancing, storage: the same.
 *
 * To build the other variant change the one line below (or define BMS_BUILD_MODE in the CCS project's
 * predefined symbols), then rebuild. The algorithm of the other variant is not in the image.
 *
 * The board (12 or 14 cells) is chosen in bms_board.h, optional features in 6_SOC_Indicator/bms_features.h.
 */
#ifndef BMS_BUILD_CONFIG_H
#define BMS_BUILD_CONFIG_H

/* These two numbers are also on the air (advertising byte [16]) and in the stored configuration
 * (field 39, buildMode). Never change them. */
#define BMS_BUILD_VOLTAGE (1u)
#define BMS_BUILD_CURRENT (2u)

#ifndef BMS_BUILD_MODE
#define BMS_BUILD_MODE BMS_BUILD_CURRENT /* <-- the variant */
#endif

#if (BMS_BUILD_MODE != BMS_BUILD_VOLTAGE) && (BMS_BUILD_MODE != BMS_BUILD_CURRENT)
#error "BMS_BUILD_MODE must be BMS_BUILD_VOLTAGE or BMS_BUILD_CURRENT"
#endif

/* 1: the pack current is measured and used. As a constant in if (...) it lets the compiler drop the unused
 * branch but still check that it compiles; #if only where a symbol of the other variant does not exist. */
#if BMS_BUILD_MODE == BMS_BUILD_CURRENT
#define BMS_CURRENT_SENSING (1)
#else
#define BMS_CURRENT_SENSING (0)
#endif

#endif /* BMS_BUILD_CONFIG_H */
