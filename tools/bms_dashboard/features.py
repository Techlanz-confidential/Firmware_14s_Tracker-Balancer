"""Compile/configuration toggles for optional bench test commands.

Mirrors ``6_SOC_Indicator/bms_features.h`` (`BMS_SW1_TEST_CMD_ENABLED`):
keeps ONLY software SW1 3 s confirm and SOC indicator test triggers.
"""

BMS_SW1_TEST_CMD_ENABLED = True

# The board this copy of the tools belongs to: 12 or 14 cells, as BMS_BOARD_CELLS in 1_Init/bms_board.h.
BOARD_CELLS = 14

# Pack voltage calibration (command 0x22, AFE Pack Gain); same value as in bms_features.h.
BMS_PACK_GAIN_CAL_ENABLED = False
