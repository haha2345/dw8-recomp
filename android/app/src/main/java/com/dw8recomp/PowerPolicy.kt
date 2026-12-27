package com.dw8recomp

/**
 * Pure-Kotlin power & D-13 DRS policy for Lenovo Legion Y700 Gen 5 (TB323FU).
 *
 * Decision D-13:
 *   - Battery / non-bypass default: DRS 2 (3D 2280x1428, UI locked 3040x1904,
 *     v2 calibrated model ~6.73 W < 7.0 W sustained limit).
 *   - Bypass charging (plugged, Not charging / Full): DRS 0 (full 3040x1904).
 *
 * Power modes (aligned with MainActivity.GPU_POWER_LABELS & dw8_power_mode_t):
 *   - 0 (Balanced / Auto ADPF): 120 Hz 2:1, preferPowerEfficiency=false while NORMAL
 *   - 1 (Eco):                  60 Hz,      preferPowerEfficiency=true
 *   - 2 (Turbo):                120 Hz 2:1, preferPowerEfficiency=false while NORMAL
 * Thermal safety (thermalLevel >= 1) always escalates preferPowerEfficiency=true;
 * CRITICAL thermal (thermalLevel >= 3) caps scene to DRS 2 even on bypass charging.
 */
object PowerPolicy {
    const val MODE_BALANCED = DisplayModePolicy.MODE_BALANCED
    const val MODE_ECO = DisplayModePolicy.MODE_ECO
    const val MODE_TURBO = DisplayModePolicy.MODE_TURBO

    const val NATIVE_W = DisplayModePolicy.Y700_NATIVE_W
    const val NATIVE_H = DisplayModePolicy.Y700_NATIVE_H

    const val D13_BATTERY_DRS_LEVEL = 2
    const val D13_BATTERY_SCENE_W = 2280
    const val D13_BATTERY_SCENE_H = 1428
    const val D13_BYPASS_DRS_LEVEL = 0

    const val SUSTAINED_POWER_LIMIT_W = 7.0

    data class PowerDecision(
        val powerMode: Int,
        val targetRefreshHz: Float,
        val preferPowerEfficiency: Boolean,
        val drsLevel: Int,
        val sceneWidth: Int,
        val sceneHeight: Int,
        val isCharging: Boolean,
        val bypassCharging: Boolean
    )

    fun normalizePowerMode(rawMode: Int): Int = when (rawMode) {
        MODE_ECO -> MODE_ECO
        MODE_TURBO -> MODE_TURBO
        else -> MODE_BALANCED
    }

    fun evaluate(
        powerMode: Int,
        isCharging: Boolean,
        isBypassCharging: Boolean,
        thermalLevel: Int = 0
    ): PowerDecision {
        val mode = normalizePowerMode(powerMode)
        val targetHz = DisplayModePolicy.targetRefreshHzForPowerMode(mode)
        val preferPe = (mode == MODE_ECO) || (thermalLevel >= 1)

        // D-13: battery/charging (non-bypass) defaults to DRS 2 (<7.0 W); bypass returns full 3040x1904.
        val drsLevel = if (thermalLevel >= 3) {
            D13_BATTERY_DRS_LEVEL
        } else if (isBypassCharging) {
            D13_BYPASS_DRS_LEVEL
        } else {
            D13_BATTERY_DRS_LEVEL
        }
        val (sw, sh) = if (drsLevel == D13_BATTERY_DRS_LEVEL) {
            D13_BATTERY_SCENE_W to D13_BATTERY_SCENE_H
        } else {
            NATIVE_W to NATIVE_H
        }
        return PowerDecision(
            powerMode = mode,
            targetRefreshHz = targetHz,
            preferPowerEfficiency = preferPe,
            drsLevel = drsLevel,
            sceneWidth = sw,
            sceneHeight = sh,
            isCharging = isCharging,
            bypassCharging = isBypassCharging
        )
    }
}
