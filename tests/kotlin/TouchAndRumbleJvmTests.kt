package com.dw8recomp

import kotlin.math.abs
import kotlin.math.hypot

/**
 * Pure JVM unit tests for TouchLayoutMath & RumbleRouter (M2.10 / P1-24 / P1-26).
 * Zero Android framework dependencies; runs 100% offline via run_kotlin_jvm_tests.sh.
 */
object TouchAndRumbleJvmTests {
    private var passed = 0

    private fun check(cond: Boolean, msg: String) {
        if (!cond) {
            throw AssertionError("FAIL: $msg")
        }
        passed++
    }

    private fun testFourCornerSafeInsets() {
        val floor = TouchLayoutMath.computeFourCornerSafeInsets(0, 10, 18, 22)
        check(floor.left == 22 && floor.top == 22 && floor.right == 22 && floor.bottom == 22,
            "minimum 22px floor enforced on all four edges")

        val asym = TouchLayoutMath.computeFourCornerSafeInsets(40, 28, 36, 12)
        check(asym.left == 40, "left inset = max(22, 40, 12) == 40")
        check(asym.top == 40, "top inset = max(22, 40, 28) == 40")
        check(asym.right == 36, "right inset = max(22, 28, 36) == 36")
        check(asym.bottom == 36, "bottom inset = max(22, 12, 36) == 36")

        val (cx, cy) = TouchLayoutMath.computeButtonCenter(0.0f, 1.0f, 3040f, 1904f, 40f, 40f, asym)
        check(cx >= 80f, "button left edge respects left inset 40 + halfW 40")
        check(cy <= 1904f - 76f, "button bottom edge respects bottom inset 36 + halfH 40")

        val (px, py) = TouchLayoutMath.clampPointToSafeArea(5f, 1900f, 3040f, 1904f, asym)
        check(px == 40f && py == 1904f - 36f, "point clamp enforces four-corner inset")
    }

    private fun testSingleDeadzoneLinearity() {
        val inside = TouchLayoutMath.shapeStickInput(3f, 0f, 100f, 0.04f)
        check(inside.preShaped && inside.x == 0f && inside.y == 0f, "inside 0.04 deadzone -> 0 with preShaped=true")

        // Sweep >0.04 to 1.0 along cardinal & diagonal axes; verify strictly linear <= ±1%
        val samples = floatArrayOf(0.05f, 0.10f, 0.25f, 0.50f, 0.75f, 0.90f, 1.00f)
        for (r in samples) {
            val expected = (r - 0.04f) / 0.96f
            val card = TouchLayoutMath.shapeStickInput(r * 100f, 0f, 100f, 0.04f)
            check(card.preShaped, "cardinal preShaped=true")
            check(abs(card.x - expected) <= 0.01f, "cardinal linear r=$r got=${card.x} exp=$expected")
            check(abs(card.y) <= 1e-4f, "cardinal y==0")

            val d = (r * 100f) * 0.70710677f
            val diag = TouchLayoutMath.shapeStickInput(d, d, 100f, 0.04f)
            val gotMag = hypot(diag.x.toDouble(), diag.y.toDouble()).toFloat()
            check(diag.preShaped, "diagonal preShaped=true")
            check(abs(gotMag - expected) <= 0.01f, "diagonal linear r=$r got=$gotMag exp=$expected")
        }

        check(TouchLayoutMath.singleDeadzoneEnabled(null), "DW8_TOUCH_SINGLE_DEADZONE default enabled")
        check(TouchLayoutMath.singleDeadzoneEnabled("1"), "DW8_TOUCH_SINGLE_DEADZONE=1 enabled")
        check(!TouchLayoutMath.singleDeadzoneEnabled("0"), "DW8_TOUCH_SINGLE_DEADZONE=0 disabled")
    }

    private fun testRumbleRouter() {
        val dualExt = RumbleRouter.plan(
            padIdx = 1,
            lowFreq = 40000,
            highFreq = 16000,
            durationMs = 120,
            hasExternalVibrator = true,
            externalVibratorCount = 2,
            hasTabletVibrator = true,
            tabletVibratorCount = 1,
            dualMotorEnabled = true
        )
        check(dualExt.target == RumbleRouter.RumbleTarget.EXTERNAL_PAD, "P2 routes to external pad")
        check(dualExt.mode == RumbleRouter.RumbleMode.DUAL_PARALLEL, "2 vibrators + env=1 -> DUAL_PARALLEL")
        check(dualExt.padIdx == 1 && dualExt.lowAmp > dualExt.highAmp, "preserves independent low/high amps")

        val fallbackSingle = RumbleRouter.plan(
            padIdx = 0,
            lowFreq = 20000,
            highFreq = 50000,
            durationMs = 80,
            hasExternalVibrator = true,
            externalVibratorCount = 2,
            hasTabletVibrator = true,
            tabletVibratorCount = 1,
            dualMotorEnabled = false
        )
        check(fallbackSingle.mode == RumbleRouter.RumbleMode.SINGLE_COMBINED, "env=0 -> SINGLE_COMBINED")
        check(fallbackSingle.combinedAmp == maxOf(fallbackSingle.lowAmp, fallbackSingle.highAmp),
            "SINGLE_COMBINED uses max(low, high)")

        val p2NoExt = RumbleRouter.plan(
            padIdx = 1,
            lowFreq = 32768,
            highFreq = 32768,
            durationMs = 100,
            hasExternalVibrator = false,
            externalVibratorCount = 0,
            hasTabletVibrator = true,
            tabletVibratorCount = 2,
            dualMotorEnabled = true
        )
        check(p2NoExt.target == RumbleRouter.RumbleTarget.NONE, "P2 without external vibrator never leaks to tablet")

        val p1Tablet = RumbleRouter.plan(
            padIdx = 0,
            lowFreq = 32768,
            highFreq = 0,
            durationMs = 5,
            hasExternalVibrator = false,
            externalVibratorCount = 0,
            hasTabletVibrator = true,
            tabletVibratorCount = 1,
            dualMotorEnabled = true
        )
        check(p1Tablet.target == RumbleRouter.RumbleTarget.TABLET_MOTOR, "P1 falls back to tablet motor")
        check(p1Tablet.durationMs == RumbleRouter.MIN_DURATION_MS, "duration clamped to MIN_DURATION_MS")

        val zero = RumbleRouter.plan(0, 0, 0, 100, true, 2, true, 2, true)
        check(zero.target == RumbleRouter.RumbleTarget.NONE && zero.mode == RumbleRouter.RumbleMode.NONE,
            "zero intensity emits NONE")

        check(RumbleRouter.isDualMotorEnabled(null), "DW8_RUMBLE_DUAL_MOTOR default enabled")
        check(!RumbleRouter.isDualMotorEnabled("0"), "DW8_RUMBLE_DUAL_MOTOR=0 disables dual motor")
    }

    fun runAll(): Int {
        testFourCornerSafeInsets()
        testSingleDeadzoneLinearity()
        testRumbleRouter()
        return passed
    }
}

fun main() {
    val count = TouchAndRumbleJvmTests.runAll()
    println("[TouchAndRumbleJvmTests] PASS ($count assertions)")
}
