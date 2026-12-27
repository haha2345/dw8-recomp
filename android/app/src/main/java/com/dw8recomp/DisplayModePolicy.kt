package com.dw8recomp

import kotlin.math.abs

/**
 * Pure-Kotlin display mode selector for Lenovo Legion Y700 Gen 5 (TB323FU).
 *
 * Fixes NEW-B01: never calls `maxByOrNull { it.refreshRate }` (which wrongly picks
 * 165 Hz modeId=2 instead of 120 Hz modeId=1).
 *
 * Exact target policy:
 *   - Eco (mode=1)      -> 60 Hz  (Y700 modeId=5)
 *   - Balanced (mode=0) -> 120 Hz (Y700 modeId=1)
 *   - Turbo (mode=2)    -> 120 Hz (Y700 modeId=1)
 *   - 0 selections of 165 Hz (modeId=2) whenever a <=120 Hz target exists.
 */
object DisplayModePolicy {
    const val Y700_NATIVE_W = 3040
    const val Y700_NATIVE_H = 1904
    const val REFRESH_TOLERANCE_HZ = 1.0f

    const val MODE_BALANCED = 0
    const val MODE_ECO = 1
    const val MODE_TURBO = 2

    const val TARGET_HZ_ECO = 60.0f
    const val TARGET_HZ_BALANCED = 120.0f
    const val TARGET_HZ_TURBO = 120.0f

    data class DisplayModeCandidate(
        val modeId: Int,
        val physicalWidth: Int,
        val physicalHeight: Int,
        val refreshRate: Float
    )

    fun targetRefreshHzForPowerMode(powerMode: Int): Float = when (powerMode) {
        MODE_ECO -> TARGET_HZ_ECO
        MODE_BALANCED, MODE_TURBO -> TARGET_HZ_BALANCED
        else -> TARGET_HZ_BALANCED
    }

    fun selectDisplayMode(
        modes: List<DisplayModeCandidate>,
        powerMode: Int,
        nativeW: Int = Y700_NATIVE_W,
        nativeH: Int = Y700_NATIVE_H
    ): DisplayModeCandidate? {
        if (modes.isEmpty()) return null
        val targetHz = targetRefreshHzForPowerMode(powerMode)

        val nativeModes = modes.filter {
            maxOf(it.physicalWidth, it.physicalHeight) == nativeW &&
                minOf(it.physicalWidth, it.physicalHeight) == nativeH
        }
        val pool = if (nativeModes.isNotEmpty()) nativeModes else modes

        // 1. Exact target match within +-1.0 Hz (preferred path; never picks 165 Hz for 60/120 Hz).
        val exact = pool
            .filter { abs(it.refreshRate - targetHz) <= REFRESH_TOLERANCE_HZ }
            .minByOrNull { abs(it.refreshRate - targetHz) }
        if (exact != null) return exact

        // 2. Fallback: highest refresh mode strictly <= targetHz + tolerance (still avoids 165 Hz).
        val capped = pool
            .filter { it.refreshRate <= targetHz + REFRESH_TOLERANCE_HZ }
            .maxByOrNull { it.refreshRate }
        if (capped != null) return capped

        // 3. Last resort (e.g. exotic panel with only >target modes): lowest refresh >= targetHz.
        return pool.minByOrNull { it.refreshRate }
    }
}
