package com.dw8recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.Typeface
import android.os.Build
import android.os.SystemClock
import android.view.Choreographer
import android.view.InputDevice
import android.view.MotionEvent
import android.view.RoundedCorner
import android.view.View
import android.view.WindowInsets
import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.hypot
import kotlin.math.roundToInt

/**
 * 120 Hz Choreographer-driven Musou Touch Overlay for Lenovo Legion Y700 Gen 5 (3040x1904 16:10).
 *
 * Features:
 * - Zero-allocation pre-allocated pointer pool (16 simultaneous pointers)
 * - Floating left thumbstick + Musou action buttons (Normal/Charge/Musou/Jump/Guard/Call Horse/Switch/Map/Pause)
 * - 120 Hz unbuffered touch + MotionEvent.getHistoricalX/Y right-half camera look
 * - Automatic physical gamepad hot-plug hide + 1-tap restore pill callback
 */
class TouchOverlayView(
    context: Context,
    private val onTouchStateChanged: (xbtns: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) -> Unit,
    private val onTouchActiveChanged: (active: Boolean) -> Unit,
    private val onInjectKey: (dikCode: Int, down: Boolean) -> Unit,
    private val onOpenLauncherOverlay: () -> Unit
) : View(context), Choreographer.FrameCallback {

    var profile: Dw8TouchProfile = Dw8TouchPresetFactory.buildDefault()
        set(value) {
            field = value
            releaseAllActiveTouches()
            needsRedraw = true
            invalidate()
        }

    private var gameActive = false
    private var physicalPadConnected = false
    private var hiddenByPhysicalPad = false
    private var userForcedTouchVisible = false
    private var runningLoop = false
    private var choreographerPosted = false
    private var throttledIdleMode = false
    private var needsRedraw = true
    private var lastReportedActive = false

    private val density = resources.displayMetrics.density
    private fun dp(v: Float): Float = v * density

    private class ActiveBtnTouch(
        var pointerId: Int = -1,
        var specIndex: Int = -1,
        var curX: Float = 0f,
        var curY: Float = 0f
    )

    private val activeBtnPool = Array(16) { ActiveBtnTouch() }

    // Floating Left Stick state
    private var stickPointerId = -1
    private var stickCenterX = 0f
    private var stickCenterY = 0f
    private var stickDx = 0f
    private var stickDy = 0f

    // Right-half camera look state (with historical sampling)
    private var lookPointerId = -1
    private var lookLastX = 0f
    private var lookLastY = 0f
    private var lookPendingDx = 0f
    private var lookPendingDy = 0f
    private var lookVelX = 0f
    private var lookVelY = 0f
    private var lastFrameTimeNanos = 0L

    // Top-center quick menu pill
    private val menuPillRect = RectF()
    private val tmpBtnRect = RectF()
    private var safeInsets = TouchLayoutMath.computeFourCornerSafeInsets(0, 0, 0, 0)

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(1.6f)
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        typeface = Typeface.DEFAULT_BOLD
        textSize = dp(12.5f)
    }
    private val subTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        typeface = Typeface.DEFAULT
        textSize = dp(9.5f)
    }

    var onPadAutoHideStateChanged: ((Boolean) -> Unit)? = null

    private val idlePollRunnable = Runnable {
        if (!runningLoop) return@Runnable
        throttledIdleMode = false
        lastFrameTimeNanos = 0L
        stepAndEmit(1f / 30f)
        scheduleNextTick()
    }

    init {
        setLayerType(LAYER_TYPE_NONE, null)
        isClickable = false
        isFocusable = false
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            requestUnbufferedDispatch(InputDevice.SOURCE_TOUCHSCREEN)
        }
        requestApplyInsets()
    }

    override fun onApplyWindowInsets(insets: WindowInsets): WindowInsets {
        safeInsets = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val tl = insets.getRoundedCorner(RoundedCorner.POSITION_TOP_LEFT)?.radius ?: 0
            val tr = insets.getRoundedCorner(RoundedCorner.POSITION_TOP_RIGHT)?.radius ?: 0
            val br = insets.getRoundedCorner(RoundedCorner.POSITION_BOTTOM_RIGHT)?.radius ?: 0
            val bl = insets.getRoundedCorner(RoundedCorner.POSITION_BOTTOM_LEFT)?.radius ?: 0
            TouchLayoutMath.computeFourCornerSafeInsets(tl, tr, br, bl)
        } else {
            TouchLayoutMath.computeFourCornerSafeInsets(0, 0, 0, 0)
        }
        needsRedraw = true
        invalidate()
        return super.onApplyWindowInsets(insets)
    }

    override fun onDetachedFromWindow() {
        stopFrameLoop()
        super.onDetachedFromWindow()
    }

    fun isHiddenByPhysicalPad(): Boolean = hiddenByPhysicalPad

    fun setGameSessionActive(active: Boolean) {
        gameActive = active
        if (active) {
            needsRedraw = true
            syncVisibilityWithPadState()
        } else {
            stopFrameLoop()
            releaseAllActiveTouches()
            pushTouchActive(false)
            visibility = GONE
            onPadAutoHideStateChanged?.invoke(false)
        }
        needsRedraw = true
        invalidate()
    }

    fun onPhysicalPadInventoryChanged(connected: Boolean) {
        physicalPadConnected = connected
        if (connected && profile.autoHideOnPad) {
            if (!userForcedTouchVisible && !hiddenByPhysicalPad) {
                hiddenByPhysicalPad = true
                releaseAllActiveTouches()
                pushTouchActive(false)
                needsRedraw = true
            }
        } else if (!connected) {
            userForcedTouchVisible = false
            if (hiddenByPhysicalPad) {
                hiddenByPhysicalPad = false
                needsRedraw = true
            }
            pushTouchActive(shouldEmitTouch())
        }
        if (gameActive) {
            syncVisibilityWithPadState()
        }
        invalidate()
    }

    fun notifyPhysicalGamepadActivity() {
        if (profile.autoHideOnPad && !userForcedTouchVisible && !hiddenByPhysicalPad) {
            hiddenByPhysicalPad = true
            releaseAllActiveTouches()
            pushTouchActive(false)
            needsRedraw = true
            if (gameActive) {
                syncVisibilityWithPadState()
            }
            invalidate()
        }
    }

    fun restoreFromPhysicalPadHide() {
        hiddenByPhysicalPad = false
        userForcedTouchVisible = true
        pushTouchActive(shouldEmitTouch())
        if (gameActive) {
            syncVisibilityWithPadState()
        }
        needsRedraw = true
        invalidate()
    }

    fun getGestureExclusionRects(w: Int, h: Int): List<Rect> {
        if (!gameActive || !profile.touchEnabled || hiddenByPhysicalPad || w <= 0 || h <= 0) {
            return emptyList()
        }
        val stripW = dp(28f).roundToInt()
        val maxH = dp(190f).roundToInt().coerceAtMost((h * 0.48f).roundToInt())
        val botTop = (h - maxH).coerceAtLeast(0)
        return listOf(
            Rect(0, botTop, stripW, h),
            Rect((w - stripW).coerceAtLeast(0), botTop, w, h)
        )
    }

    fun releaseAllActiveTouches() {
        for (i in 0 until activeBtnPool.size) {
            val slot = activeBtnPool[i]
            if (slot.pointerId != -1 && slot.specIndex in profile.buttons.indices) {
                val act = profile.buttons[slot.specIndex].action
                if (act.kind == Dw8TouchActionKind.DIK_KEY) {
                    onInjectKey(act.code, false)
                }
            }
            slot.pointerId = -1
            slot.specIndex = -1
        }
        stickPointerId = -1
        stickDx = 0f
        stickDy = 0f
        lookPointerId = -1
        lookPendingDx = 0f
        lookPendingDy = 0f
        lookVelX = 0f
        lookVelY = 0f
        lastFrameTimeNanos = 0L
        onTouchStateChanged(0, 0f, 0f, 0f, 0f, 0f, 0f)
    }

    private fun shouldEmitTouch(): Boolean =
        gameActive && profile.touchEnabled && !hiddenByPhysicalPad

    private fun pushTouchActive(active: Boolean) {
        if (active != lastReportedActive) {
            lastReportedActive = active
            onTouchActiveChanged(active)
        }
    }

    private fun syncVisibilityWithPadState() {
        val show = shouldEmitTouch()
        if (show) {
            if (visibility != VISIBLE) {
                visibility = VISIBLE
            }
            startFrameLoop()
        } else {
            stopFrameLoop()
            if (visibility != GONE) {
                visibility = GONE
            }
        }
        onPadAutoHideStateChanged?.invoke(gameActive && profile.touchEnabled && hiddenByPhysicalPad)
    }

    private fun startFrameLoop() {
        if (!runningLoop) {
            runningLoop = true
            lastFrameTimeNanos = 0L
            removeCallbacks(idlePollRunnable)
            throttledIdleMode = false
            if (!choreographerPosted) {
                choreographerPosted = true
                Choreographer.getInstance().postFrameCallback(this)
            }
        }
    }

    private fun stopFrameLoop() {
        if (runningLoop) {
            runningLoop = false
            removeCallbacks(idlePollRunnable)
            throttledIdleMode = false
            if (choreographerPosted) {
                choreographerPosted = false
                Choreographer.getInstance().removeFrameCallback(this)
            }
        }
    }

    private fun hasActiveButtonTouch(): Boolean {
        for (i in 0 until activeBtnPool.size) {
            if (activeBtnPool[i].pointerId != -1) return true
        }
        return false
    }

    private fun isIdle(): Boolean =
        !hasActiveButtonTouch() &&
            stickPointerId == -1 &&
            lookPointerId == -1 &&
            abs(lookVelX) < 1e-4f &&
            abs(lookVelY) < 1e-4f

    private fun scheduleNextTick() {
        if (!runningLoop) return
        if (isIdle()) {
            if (!throttledIdleMode) {
                throttledIdleMode = true
                postDelayed(idlePollRunnable, 33L)
            }
        } else {
            if (throttledIdleMode) {
                removeCallbacks(idlePollRunnable)
                throttledIdleMode = false
            }
            if (!choreographerPosted) {
                choreographerPosted = true
                Choreographer.getInstance().postFrameCallback(this)
            }
        }
    }

    private fun markDirtyAndWake() {
        needsRedraw = true
        if (runningLoop && throttledIdleMode) {
            removeCallbacks(idlePollRunnable)
            throttledIdleMode = false
            lastFrameTimeNanos = 0L
            if (!choreographerPosted) {
                choreographerPosted = true
                Choreographer.getInstance().postFrameCallback(this)
            }
        }
        invalidate()
    }

    override fun doFrame(frameTimeNanos: Long) {
        choreographerPosted = false
        if (!runningLoop) return
        val dtSec = if (lastFrameTimeNanos == 0L) {
            1f / 120f
        } else {
            ((frameTimeNanos - lastFrameTimeNanos) / 1_000_000_000f).coerceIn(0.002f, 0.05f)
        }
        lastFrameTimeNanos = frameTimeNanos

        stepAndEmit(dtSec)
        scheduleNextTick()
    }

    private fun stepAndEmit(dtSec: Float) {
        // Exponential decay smoothing on camera look deltas
        val w = width.toFloat().coerceAtLeast(1f)
        val h = height.toFloat().coerceAtLeast(1f)
        val invScale = 1f / (minOf(w, h) * 0.24f).coerceAtLeast(1f)
        val rawVx = (lookPendingDx * invScale * profile.camera.sensX) / dtSec.coerceAtLeast(0.004f)
        val rawVy = (lookPendingDy * invScale * profile.camera.sensY) / dtSec.coerceAtLeast(0.004f)
        lookPendingDx = 0f
        lookPendingDy = 0f

        if (lookPointerId != -1) {
            val alpha = 1f - exp((-28f * dtSec).toDouble()).toFloat()
            lookVelX += (rawVx - lookVelX) * alpha
            lookVelY += (rawVy - lookVelY) * alpha
        } else {
            val decay = exp((-22f * dtSec).toDouble()).toFloat()
            lookVelX *= decay
            lookVelY *= decay
            if (abs(lookVelX) < 0.01f) lookVelX = 0f
            if (abs(lookVelY) < 0.01f) lookVelY = 0f
        }

        val emit = shouldEmitTouch()
        pushTouchActive(emit)
        if (emit) {
            var xbtns = 0
            var lt = 0f
            var rt = 0f
            val buttons = profile.buttons
            for (i in 0 until activeBtnPool.size) {
                val t = activeBtnPool[i]
                if (t.pointerId == -1 || t.specIndex !in buttons.indices) continue
                val act = buttons[t.specIndex].action
                when (act.kind) {
                    Dw8TouchActionKind.XINPUT_BTN -> xbtns = xbtns or act.code
                    Dw8TouchActionKind.XINPUT_AXIS_LT -> lt = 1.0f
                    Dw8TouchActionKind.XINPUT_AXIS_RT -> rt = 1.0f
                    else -> {}
                }
            }

            // Normalized Left Stick (single-deadzone pre_shaped=true via TouchLayoutMath)
            var lx = 0f
            var ly = 0f
            if (stickPointerId != -1) {
                val rad = dp(profile.leftStick.radiusDp).coerceAtLeast(1f)
                val shaped = TouchLayoutMath.shapeStickInput(
                    stickDx, stickDy, rad, profile.leftStick.deadzone
                )
                lx = shaped.x
                ly = shaped.y
            }

            val rx = (lookVelX * 0.25f).coerceIn(-1f, 1f)
            val ryRaw = (lookVelY * 0.25f).coerceIn(-1f, 1f)
            val ry = if (profile.camera.invertY) -ryRaw else ryRaw
            onTouchStateChanged(xbtns, lx, ly, rx, ry, lt, rt)
        }

        if (needsRedraw) {
            needsRedraw = false
            invalidate()
        }
    }

    private fun computeButtonRect(spec: Dw8TouchButtonSpec, viewW: Float, viewH: Float, out: RectF) {
        if (spec.shape == Dw8TouchShape.PILL) {
            val hw = dp(28f) * spec.scale
            val hh = dp(16f) * spec.scale
            val (cx, cy) = TouchLayoutMath.computeButtonCenter(
                spec.nx, spec.ny, viewW, viewH, hw, hh, safeInsets
            )
            out.set(cx - hw, cy - hh, cx + hw, cy + hh)
        } else {
            val r = dp(27f) * spec.scale
            val (cx, cy) = TouchLayoutMath.computeButtonCenter(
                spec.nx, spec.ny, viewW, viewH, r, r, safeInsets
            )
            out.set(cx - r, cy - r, cx + r, cy + r)
        }
    }

    private fun hitTestButtonIndex(x: Float, y: Float, viewW: Float, viewH: Float): Int {
        val buttons = profile.buttons
        val pad = dp(6f)
        for (i in buttons.indices.reversed()) {
            val b = buttons[i]
            if (!b.visible) continue
            computeButtonRect(b, viewW, viewH, tmpBtnRect)
            tmpBtnRect.inset(-pad, -pad)
            if (tmpBtnRect.contains(x, y)) {
                return i
            }
        }
        return -1
    }

    private fun findActiveSlotByPointer(pid: Int): ActiveBtnTouch? {
        for (i in 0 until activeBtnPool.size) {
            val s = activeBtnPool[i]
            if (s.pointerId == pid) return s
        }
        return null
    }

    private fun allocActiveSlot(pid: Int, specIdx: Int, x: Float, y: Float): ActiveBtnTouch? {
        val cur = findActiveSlotByPointer(pid)
        val slot = cur ?: run {
            var free: ActiveBtnTouch? = null
            for (i in 0 until activeBtnPool.size) {
                if (activeBtnPool[i].pointerId == -1) {
                    free = activeBtnPool[i]
                    break
                }
            }
            free
        } ?: return null
        slot.pointerId = pid
        slot.specIndex = specIdx
        slot.curX = x
        slot.curY = y
        return slot
    }

    private fun isButtonIndexPressed(specIdx: Int): Boolean {
        for (i in 0 until activeBtnPool.size) {
            val s = activeBtnPool[i]
            if (s.pointerId != -1 && s.specIndex == specIdx) return true
        }
        return false
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (!shouldEmitTouch()) return false
        val w = width.toFloat().coerceAtLeast(1f)
        val h = height.toFloat().coerceAtLeast(1f)
        val actionMasked = event.actionMasked

        when (actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = event.actionIndex
                val pid = event.getPointerId(idx)
                val x = event.getX(idx)
                val y = event.getY(idx)

                // Top-center quick launcher overlay pill
                val pillHalfW = dp(34f)
                val pillTop = maxOf(dp(6f), safeInsets.top.toFloat())
                menuPillRect.set(w * 0.5f - pillHalfW, pillTop, w * 0.5f + pillHalfW, pillTop + dp(26f))
                if (menuPillRect.contains(x, y)) {
                    onOpenLauncherOverlay()
                    return true
                }

                val hitIdx = hitTestButtonIndex(x, y, w, h)
                if (hitIdx >= 0) {
                    allocActiveSlot(pid, hitIdx, x, y)
                    val act = profile.buttons[hitIdx].action
                    if (act.kind == Dw8TouchActionKind.DIK_KEY) {
                        onInjectKey(act.code, true)
                    }
                    markDirtyAndWake()
                    return true
                }

                if (x < w * 0.45f && stickPointerId == -1) {
                    stickPointerId = pid
                    if (profile.leftStick.floating) {
                        stickCenterX = x
                        stickCenterY = y
                        stickDx = 0f
                        stickDy = 0f
                    } else {
                        stickCenterX = profile.leftStick.anchorNx * w
                        stickCenterY = profile.leftStick.anchorNy * h
                        stickDx = x - stickCenterX
                        stickDy = y - stickCenterY
                    }
                    markDirtyAndWake()
                    return true
                }

                if (x >= w * 0.45f && lookPointerId == -1) {
                    lookPointerId = pid
                    lookLastX = x
                    lookLastY = y
                    markDirtyAndWake()
                    return true
                }
            }

            MotionEvent.ACTION_MOVE -> {
                val count = event.pointerCount
                val histSize = event.historySize
                for (i in 0 until count) {
                    val pid = event.getPointerId(i)
                    val x = event.getX(i)
                    val y = event.getY(i)

                    if (pid == stickPointerId) {
                        stickDx = x - stickCenterX
                        stickDy = y - stickCenterY
                        needsRedraw = true
                        continue
                    }

                    if (pid == lookPointerId) {
                        for (hIdx in 0 until histSize) {
                            val hx = event.getHistoricalX(i, hIdx)
                            val hy = event.getHistoricalY(i, hIdx)
                            lookPendingDx += (hx - lookLastX)
                            lookPendingDy += (hy - lookLastY)
                            lookLastX = hx
                            lookLastY = hy
                        }
                        lookPendingDx += (x - lookLastX)
                        lookPendingDy += (y - lookLastY)
                        lookLastX = x
                        lookLastY = y
                        continue
                    }

                    val slot = findActiveSlotByPointer(pid)
                    if (slot != null) {
                        slot.curX = x
                        slot.curY = y
                    }
                }
                if (needsRedraw) invalidate()
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                if (actionMasked == MotionEvent.ACTION_CANCEL) {
                    releaseAllActiveTouches()
                    markDirtyAndWake()
                    return true
                }
                val idx = event.actionIndex
                val pid = event.getPointerId(idx)

                if (pid == stickPointerId) {
                    stickPointerId = -1
                    stickDx = 0f
                    stickDy = 0f
                    markDirtyAndWake()
                    return true
                }
                if (pid == lookPointerId) {
                    lookPointerId = -1
                    markDirtyAndWake()
                    return true
                }
                val slot = findActiveSlotByPointer(pid)
                if (slot != null) {
                    if (slot.specIndex in profile.buttons.indices) {
                        val act = profile.buttons[slot.specIndex].action
                        if (act.kind == Dw8TouchActionKind.DIK_KEY) {
                            onInjectKey(act.code, false)
                        }
                    }
                    slot.pointerId = -1
                    slot.specIndex = -1
                    markDirtyAndWake()
                    return true
                }
            }
        }
        return true
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        if (!shouldEmitTouch()) return

        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return

        val opScale = profile.overlayOpacityScale

        // 1. Top-center compact menu pill ("⚙ 菜单")
        val pillHalfW = dp(34f)
        val pillTop = maxOf(dp(6f), safeInsets.top.toFloat())
        menuPillRect.set(w * 0.5f - pillHalfW, pillTop, w * 0.5f + pillHalfW, pillTop + dp(26f))
        fillPaint.color = Color.argb((110f * opScale).roundToInt().coerceIn(20, 220), 16, 22, 32)
        canvas.drawRoundRect(menuPillRect, dp(13f), dp(13f), fillPaint)
        strokePaint.color = Color.argb((150f * opScale).roundToInt().coerceIn(30, 230), 140, 212, 255)
        canvas.drawRoundRect(menuPillRect, dp(13f), dp(13f), strokePaint)
        textPaint.textSize = dp(10.5f)
        textPaint.color = Color.argb((210f * opScale).roundToInt().coerceIn(50, 255), 235, 244, 252)
        canvas.drawText("设置/菜单", menuPillRect.centerX(), menuPillRect.centerY() + dp(3.8f), textPaint)

        // 2. Floating Left Stick
        val stickRad = dp(profile.leftStick.radiusDp)
        val (restScx, restScy) = TouchLayoutMath.computeButtonCenter(
            profile.leftStick.anchorNx, profile.leftStick.anchorNy,
            w, h, stickRad, stickRad, safeInsets
        )
        val scx = if (stickPointerId != -1) stickCenterX else restScx
        val scy = if (stickPointerId != -1) stickCenterY else restScy
        val baseAlpha = if (stickPointerId != -1) 0.55f else 0.24f
        val bA = (baseAlpha * 255f * opScale).roundToInt().coerceIn(16, 220)
        fillPaint.color = Color.argb((bA * 0.45f).roundToInt(), 18, 26, 38)
        canvas.drawCircle(scx, scy, stickRad, fillPaint)
        strokePaint.color = Color.argb(bA, 130, 210, 255)
        canvas.drawCircle(scx, scy, stickRad, strokePaint)

        var kx = scx
        var ky = scy
        if (stickPointerId != -1) {
            val dist = hypot(stickDx.toDouble(), stickDy.toDouble()).toFloat()
            if (dist > stickRad && dist > 1f) {
                kx = scx + (stickDx / dist) * stickRad
                ky = scy + (stickDy / dist) * stickRad
            } else {
                kx = scx + stickDx
                ky = scy + stickDy
            }
        }
        val knobR = stickRad * 0.36f
        fillPaint.color = Color.argb((if (stickPointerId != -1) 210 else 110), 160, 224, 255)
        canvas.drawCircle(kx, ky, knobR, fillPaint)

        // 3. Musou Touch Buttons
        val buttons = profile.buttons
        for (i in buttons.indices) {
            val b = buttons[i]
            if (!b.visible) continue
            computeButtonRect(b, w, h, tmpBtnRect)
            val pressed = isButtonIndexPressed(i)
            val alphaFrac = ((if (pressed) b.activeAlpha else b.idleAlpha) * opScale).coerceIn(0.08f, 1.0f)
            val aInt = (alphaFrac * 255f).roundToInt()

            val r = Color.red(b.accentColor)
            val g = Color.green(b.accentColor)
            val bl = Color.blue(b.accentColor)

            if (b.shape == Dw8TouchShape.PILL) {
                fillPaint.color = Color.argb((aInt * (if (pressed) 0.55f else 0.36f)).roundToInt(), 18, 24, 34)
                canvas.drawRoundRect(tmpBtnRect, dp(12f), dp(12f), fillPaint)
                strokePaint.color = Color.argb(aInt, r, g, bl)
                canvas.drawRoundRect(tmpBtnRect, dp(12f), dp(12f), strokePaint)
            } else {
                val radius = tmpBtnRect.width() * 0.5f
                fillPaint.color = Color.argb((aInt * (if (pressed) 0.52f else 0.34f)).roundToInt(), 18, 24, 34)
                canvas.drawCircle(tmpBtnRect.centerX(), tmpBtnRect.centerY(), radius, fillPaint)
                strokePaint.color = Color.argb(aInt, r, g, bl)
                canvas.drawCircle(tmpBtnRect.centerX(), tmpBtnRect.centerY(), radius, strokePaint)
            }

            textPaint.textSize = dp(12.5f * b.scale.coerceIn(0.85f, 1.2f))
            textPaint.color = Color.argb((aInt + 40).coerceAtMost(255), 245, 250, 255)
            if (b.subLabel.isNotEmpty()) {
                canvas.drawText(b.label, tmpBtnRect.centerX(), tmpBtnRect.centerY() + dp(1.0f), textPaint)
                subTextPaint.color = Color.argb(aInt, r, g, bl)
                canvas.drawText(b.subLabel, tmpBtnRect.centerX(), tmpBtnRect.centerY() + dp(12.5f), subTextPaint)
            } else {
                canvas.drawText(b.label, tmpBtnRect.centerX(), tmpBtnRect.centerY() + dp(4.5f), textPaint)
            }
        }
    }
}
