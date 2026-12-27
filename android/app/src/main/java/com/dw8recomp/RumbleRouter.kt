package com.dw8recomp

/**
 * Pure Kotlin per-pad dual-motor rumble routing policy (M2.10 / P1-26 / ERR-B19).
 * Uses zero Android framework classes so JVM unit tests run 100% offline.
 */
object RumbleRouter {
    const val MIN_DURATION_MS = 10L
    const val MAX_DURATION_MS = 1500L

    enum class RumbleTarget {
        NONE,
        EXTERNAL_PAD,
        TABLET_MOTOR
    }

    enum class RumbleMode {
        NONE,
        DUAL_PARALLEL,
        SINGLE_COMBINED
    }

    data class RumblePlan(
        val target: RumbleTarget,
        val mode: RumbleMode,
        val padIdx: Int,
        val lowAmp: Int,
        val highAmp: Int,
        val combinedAmp: Int,
        val durationMs: Long
    )

    fun isDualMotorEnabled(envValue: String?): Boolean {
        val v = envValue?.trim()
        return v != "0"
    }

    fun freqToAmplitude(freq: Int): Int {
        val clamped = freq.coerceIn(0, 65535)
        if (clamped <= 0) return 0
        return ((clamped * 255) / 65535).coerceIn(1, 255)
    }

    /**
     * Routes rumble events strictly per padIdx:
     * - External pad with vibrator(s) always receives its own padIdx rumble.
     * - Tablet motor fallback is ONLY allowed for padIdx == 0 (never leak P2 onto tablet).
     * - Dual-motor parallel mode (CombinedVibration.startParallel) is selected when
     *   DW8_RUMBLE_DUAL_MOTOR=1 (default) and the target VibratorManager exposes >= 2 vibrators.
     * - Otherwise falls back cleanly to max(low, high) single-motor amplitude.
     */
    fun plan(
        padIdx: Int,
        lowFreq: Int,
        highFreq: Int,
        durationMs: Int,
        hasExternalVibrator: Boolean,
        externalVibratorCount: Int,
        hasTabletVibrator: Boolean,
        tabletVibratorCount: Int,
        dualMotorEnabled: Boolean
    ): RumblePlan {
        val safeMs = durationMs.coerceIn(MIN_DURATION_MS.toInt(), MAX_DURATION_MS.toInt()).toLong()
        val lowAmp = freqToAmplitude(lowFreq)
        val highAmp = freqToAmplitude(highFreq)
        val combinedAmp = maxOf(lowAmp, highAmp)

        if (combinedAmp <= 0) {
            return RumblePlan(
                target = RumbleTarget.NONE,
                mode = RumbleMode.NONE,
                padIdx = padIdx,
                lowAmp = 0,
                highAmp = 0,
                combinedAmp = 0,
                durationMs = safeMs
            )
        }

        val target: RumbleTarget
        val vibCount: Int
        when {
            hasExternalVibrator && externalVibratorCount > 0 -> {
                target = RumbleTarget.EXTERNAL_PAD
                vibCount = externalVibratorCount
            }
            padIdx == 0 && hasTabletVibrator && tabletVibratorCount > 0 -> {
                target = RumbleTarget.TABLET_MOTOR
                vibCount = tabletVibratorCount
            }
            else -> {
                return RumblePlan(
                    target = RumbleTarget.NONE,
                    mode = RumbleMode.NONE,
                    padIdx = padIdx,
                    lowAmp = lowAmp,
                    highAmp = highAmp,
                    combinedAmp = combinedAmp,
                    durationMs = safeMs
                )
            }
        }

        val mode = if (dualMotorEnabled && vibCount >= 2) {
            RumbleMode.DUAL_PARALLEL
        } else {
            RumbleMode.SINGLE_COMBINED
        }

        return RumblePlan(
            target = target,
            mode = mode,
            padIdx = padIdx,
            lowAmp = lowAmp,
            highAmp = highAmp,
            combinedAmp = combinedAmp,
            durationMs = safeMs
        )
    }
}
