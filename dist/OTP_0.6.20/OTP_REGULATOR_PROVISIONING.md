# Regulator OTP provisioning (new boards)

The BQ76952 powers the MCU through **REG1**, and REG1 runs from the **REG0** preregulator. A blank BQ76952 has REG0, REG1 and REG2 all off. So a new board's OTP must turn REG0 on and REG1 on at 3.3 V before the board can run from its cells.

**REG2 stays off in OTP.** The firmware switches REG2 on in RAM, with REG12_CONTROL, only while the J12 SOC indicator needs power, and off again afterwards. Any AFE reset therefore leaves REG2 off.

| Setting | Address | OTP value | Meaning |
|---|---|---|---|
| REG0 Config | 0x9237 | `0x01` (other bits kept) | REG0_EN: preregulator on |
| REG12 Config | 0x9236 | **`0xCD`** | REG1 on at 3.3 V (low nibble `D`); REG2 voltage code 3.3 V, **disabled** (high nibble `C`) |

The REG2 voltage code is still 3.3 V, so REG2 can never come up at another voltage. The firmware only ever sends `0xDD` (REG2 on) or `0xCD` (REG2 off) at runtime.

## The images

The normal firmware contains no OTP code at all; a host test checks that the compiled object has no OTP symbols. Provisioning uses two separate images, chosen by `BMS_AFE_OTP_PROVISION` in `2_AFE_Layer/bq76952_sm.h`:

| `BMS_AFE_OTP_PROVISION` | Image | What it does, once per boot |
|---|---|---|
| 0 (default) | normal | nothing; no OTP code is compiled |
| 1 | TRIAL | writes REG0 = 0x01 and REG12 = 0xCD to **RAM**, runs OTP_WR_CHECK, leaves CONFIG_UPDATE, then switches REG1 on live (REG12_CONTROL 0xCD). **Burns nothing.** |
| 2 | BURN | the same, plus OTP_WRITE once OTP_WR_CHECK passes |

A provisioning image **never writes thresholds** or any other AFE setting, because OTP_WRITE burns every RAM setting that differs from OTP. It ignores threshold commands from the GUI and only measures cells after the run.

It writes nothing, and reports why, if any of these is true:

| Condition | Reported as |
|---|---|
| Battery Status **POR = 0**, or CONFIG_UPDATE already open: RAM may not be pure OTP + defaults | *refused: power-cycle the AFE first* |
| REG0 is already on and REG12 is already `0xCD` | *ALREADY PROVISIONED*. This is what makes re-running a burned board safe. |
| The AFE is not in FULLACCESS | *refused: AFE not in FULLACCESS* |
| REG1 is on at another setting, or REG2 is on (we never switch off or re-voltage an enabled output) | *refused: a regulator is already on at another setting* |

OTP_WRITE is sent only after the RAM read-back matches and OTP_WR_CHECK returns `0x80`. That check needs FULLACCESS, BAT 10–12 V and ≤ 45 °C. OTP_WRITE is sent **at most once per boot**. If the AFE stops answering while it programs, the firmware polls for the answer again and never resends the command. Any failure after entering CONFIG_UPDATE still leaves CONFIG_UPDATE.

The result goes out in telemetry frame **0xB2**. The dashboard shows it under **Faults and recovery → Board configuration → Regulator OTP**, writes a line in the event log, and records it in the CSV (`otp_*` columns).

## Procedure

1. **Set up power.** No cells fitted. Put **10–12 V (about 11 V)** from a bench supply across the pack terminals (top cell + / BAT+ and BAT−). The debugger supplies the MCU's 3.3 V. Keep a common ground.
2. **Power the AFE fresh.** Switch the bench supply off and on, so POR = 1.
3. **Trial.** Flash the TRIAL hex and connect the dashboard. The Regulator OTP row should read `TRIAL image: TRIAL OK … REG0 0x00→0x01 · REG12 0x00→0xCD · check 0x80 · REG1 on now`.
   * Measure REG1 = 3.3 V and REG2 = 0 V.
   * Switch the debugger's target power off. The board must keep running and advertising on REG1 alone, which proves the REG0/BREG power path before anything is burned.
4. **Burn.** Power-cycle the bench supply, flash the BURN hex and connect. Expect `BURN image: BURNED … write 0x80`.
5. **Verify.** Power-cycle the bench supply again with the debugger's 3.3 V off. The board must start by itself, and the row now reads `ALREADY PROVISIONED`.
6. **Flash the normal firmware.** After that, on every power-up REG2 should be 0 V until the J12 indicator is called.

If a step reports `I2C error` with "OTP_WRITE was sent", power-cycle and run the BURN image again. *ALREADY PROVISIONED* means it burned.

## Building the images

The two provisioning hex files are built from the same sources with the option set to 1 or 2, then the option goes back to 0 for the normal image. `tools/hosttest/run.py` covers trial, burn, already-provisioned, every refusal, a failed check, an I2C failure inside CONFIG_UPDATE, and NACKs while OTP programs. In every case it checks that OTP_WRITE is sent at most once, only with REG12 `0xCD` and REG0 on.

Ported from the 6S tracker's `BQ76952_otpProvisionRegulators` (`basic_ble_oad_onchip`, `MCAL/BQ76952/bq76952.c`). The targets changed from `0xDD` to `0xCD` (REG2 off), and the steps are rewritten for this firmware's non-blocking AFE engine.
