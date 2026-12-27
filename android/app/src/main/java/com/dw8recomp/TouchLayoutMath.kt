package com.dw8recomp

import kotlin.math.hypot

/**
 * Pure Kotlin layout & single-deadzone stick shaping math for TouchOverlayView
 * (M2.10 / P1-24 / ERR-B18). Kept free of Android runtime calls so JVM unit tests
 * run 100% offline.
 */
object TouchLayoutMath {
    const val MIN_CORNER_INSET_PX = 22
    const val DEFAULT_TOUCH_DEADZONE = 0.04f

    data class SafeInsets(
        val left: Int,
        val top: Int,
        val right: Int,
        val bottom: Int
    )

    data class StickSample(
        val x: Float,
        val y: Float,
        val preShaped: Boolean
    )

    /**
     * Computes four-corner safe insets: max(22px, RoundedCorner radius) on each edge.
     */
    fun computeFourCornerSafeInsets(
        topLeftRadiusPx: Int,
        topRightRadiusPx: Int,
        bottomRightRadiusPx: Int,
        bottomLeftRadiusPx: Int,
        minInsetPx: Int = MIN_CORNER_INSET_PX
    ): SafeInsets {
        val floor = minInsetPx.coerceAtLeast(0)
        val tl = topLeftRadiusPx.coerceAtLeast(0)
        val tr = topRightRadiusPx.coerceAtLeast(0)
        val br = bottomRightRadiusPx.coerceAtLeast(0)
        val bl = bottomLeftRadiusPx.coerceAtLeast(0)
        return SafeInsets(
            left = maxOf(floor, tl, bl),
            top = maxOf(floor, tl, tr),
            right = maxOf(floor, tr, br),
            bottom = maxOf(floor, bl, br)
        )
    }

    /**
     * Clamps a point (x, y) inside the view's safe area defined by [insets].
     */
    fun clampPointToSafeArea(
        x: Float,
        y: Float,
        viewW: Float,
        viewH: Float,
        insets: SafeInsets
    ): Pair<Float, Float> {
        val minX = insets.left.toFloat().coerceAtMost(viewW * 0.5f)
        val maxX = (viewW - insets.right.toFloat()).coerceAtLeast(minX)
        val minY = insets.top.toFloat().coerceAtMost(viewH * 0.5f)
        val maxY = (viewH - insets.bottom.toFloat()).coerceAtLeast(minY)
        return Pair(x.coerceIn(minX, maxX), y.coerceIn(minY, maxY))
    }

    /**
     * Computes a button center position clamped so the button bounds stay inside
     * the four-corner safe inset rectangle.
     */
    fun computeButtonCenter(
        nx: Float,
        ny: Float,
        viewW: Float,
        viewH: Float,
        halfW: Float,
        halfH: Float,
        insets: SafeInsets
    ): Pair<Float, Float> {
        val rawX = nx * viewW
        val rawY = ny * viewH
        val minX = (insets.left + halfW).coerceAtMost(viewW * 0.5f)
        val maxX = (viewW - insets.right - halfW).coerceAtLeast(minX)
        val minY = (insets.top + halfH).coerceAtMost(viewH * 0.5f)
        val maxY = (viewH - insets.bottom - halfH).coerceAtLeast(minY)
        return Pair(rawX.coerceIn(minX, maxX), rawY.coerceIn(minY, maxY))
    }

    /**
     * Single-deadzone linear stick response for touch input:
     * - magnitude <= deadzone (default 0.04) -> (0, 0)
     * - magnitude >  deadzone -> strictly linear rescale from (deadzone, 1) to (0, 1)
     * Always emits preShaped = true so C layer skips the legacy 0.08 double deadzone
     * when DW8_TOUCH_SINGLE_DEADZONE=1.
     */
    fun shapeStickInput(
        rawDx: Float,
        rawDy: Float,
        radiusPx: Float,
        deadzone: Float = DEFAULT_TOUCH_DEADZONE
    ): StickSample {
        val safeRad = radiusPx.coerceAtLeast(1e-4f)
        val dz = deadzone.coerceIn(0f, 0.45f)
        val nx = (rawDx / safeRad).coerceIn(-1f, 1f)
        val ny = (rawDy / safeRad).coerceIn(-1f, 1f)
        val mag = hypot(nx.toDouble(), ny.toDouble()).toFloat()
        if (mag <= dz || mag <= 1e-6f) {
            return StickSample(0f, 0f, preShaped = true)
        }
        val clampedMag = mag.coerceAtMost(1f)
        val denom = (1f - dz).coerceAtLeast(0.05f)
        val norm = ((clampedMag - dz) / denom).coerceIn(0f, 1f)
        val ux = nx / mag
        val uy = ny / mag
        return StickSample(
            x = (ux * norm).coerceIn(-1f, 1f),
            y = (uy * norm).coerceIn(-1f, 1f),
            preShaped = true
        )
    }

    fun singleDeadzoneEnabled(envValue: String?): Boolean {
        val v = envValue?.trim()
        return v != "0"
    }
}
