"""Compile/configuration toggles for temporary development and calibration GUI controls.

These mirror the firmware build switches in ``6_SOC_Indicator/bms_features.h``.
Setting any flag to ``False`` omits the corresponding temporary GUI page/controls
completely without affecting normal operation or previously stored NVM values.
"""

ENABLE_DUMMY_FAULT_INJECTION = True
ENABLE_CURRENT_CALIBRATION = True
ENABLE_GUI_TEST_CONTROLS = True
