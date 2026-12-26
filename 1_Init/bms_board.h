/**
 * @file  bms_board.h
 * @brief Everything that differs between the 12S and the 14S board. The rest of the code is shared.
 *
 * BMS_BOARD_CELLS is the one line that differs between the 12S and the 14S branches (next to the
 * device selected in the CCS project and in IBIS_Trkr_Main.syscfg).
 */
#ifndef BMS_BOARD_H
#define BMS_BOARD_H

#ifndef BMS_BOARD_CELLS
#define BMS_BOARD_CELLS (12u)
#endif

#if BMS_BOARD_CELLS == 12u
/* Cells 1..10 on VC1..VC10, 11..12 on VC15..VC16. VC11..VC14 are shorted: only this map is accepted. */
#define BMS_BOARD_CELL_MAP       (0xC3FFu)
#define BMS_BOARD_CELL_MAP_FIXED (1)
#define BMS_BOARD_CELLS_MIN      (12)
#define BMS_BOARD_CELLS_MAX      (12)
/* Factory pack: 22 Ah LiHV (SSB: 30000). */
#define BMS_BOARD_CHEMISTRY      "LiHV"
#define BMS_BOARD_CAPACITY_MAH   (22000u)
/* NTC2 is on DDSG, TS2 is not used. */
#define BMS_BOARD_PIN_TS2        (0x00u)
#define BMS_BOARD_AFE_SHUTDOWN   (1) /* the AFE can switch the board off (shutdown voltage) */
#define BMS_BOARD_PIN_DDSG       (0x0Bu)
#define BMS_BOARD_NTC2_OFFSET    (18u) /* DDSG 0x7A */
#elif BMS_BOARD_CELLS == 14u
/* Cells 1..12 on VC1..VC12, 13..14 on VC15..VC16. Other maps and counts can be configured. */
#define BMS_BOARD_CELL_MAP       (0xCFFFu)
#define BMS_BOARD_CELL_MAP_FIXED (0)
#define BMS_BOARD_CELLS_MIN      (1)
#define BMS_BOARD_CELLS_MAX      (16)
/* Factory pack: 30 Ah, 4.2 V cells. */
#define BMS_BOARD_CHEMISTRY      "LiPo"
#define BMS_BOARD_CAPACITY_MAH   (30000u)
/* NTC2 is on TS2, DDSG is not a thermistor. */
#define BMS_BOARD_PIN_TS2        (0x0Bu)
/* TRM 7.5: a thermistor on TS2 prevents the AFE from ever fully entering SHUTDOWN. */
#define BMS_BOARD_AFE_SHUTDOWN   (0)
#define BMS_BOARD_PIN_DDSG       (0x00u)
#define BMS_BOARD_NTC2_OFFSET    (10u) /* TS2 0x72 */
#else
#error "BMS_BOARD_CELLS must be 12u or 14u"
#endif

/* Never two neighbours at once: half the cells. */
#define BMS_BOARD_BALANCE_MAX (BMS_BOARD_CELLS / 2u)

/* Where the AFE's direct temperature block (from Int Temperature 0x68) holds NTC1..NTC6 of the board
 * connector: TS1 0x70, NTC2 above, TS3 0x74, CFETOFF 0x6A, DFETOFF 0x6C, DCHG 0x78. */
#define BMS_BOARD_NTC_OFFSETS {8u, BMS_BOARD_NTC2_OFFSET, 12u, 2u, 4u, 16u}

#endif /* BMS_BOARD_H */
