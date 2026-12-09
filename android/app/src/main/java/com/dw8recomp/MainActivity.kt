package com.dw8recomp

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.SystemClock
import android.provider.DocumentsContract
import android.provider.Settings
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.TextView
import java.io.File
import java.io.FileOutputStream
import kotlin.math.abs

/**
 * Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740, arm64-v8a) launcher UI for dw8-recomp.
 *
 * Designed for physical handheld controls (D-Pad navigation, A/Center to select, Start to launch):
 * - BYOG DW8XLCE game data folder selector & asset verification
 * - Rootless Mesa Turnip driver picker (v25.3.0-R11 baseline / v26.0.0-R8 latest / custom .zip / system)
 * - Complete 17-key Graphic Setting & Sound Setting schema matching docs/config_registry_spec.md
 * - Launch Game button driving libdw8recomp.so via JNI
 */
class MainActivity : Activity(), SurfaceHolder.Callback {

    companion object {
        init {
            System.loadLibrary("c++_shared")
            System.loadLibrary("SDL2")
            System.loadLibrary("dxvk_d3d9")
            System.loadLibrary("dw8recomp")
        }

        private const val PREFS_NAME = "dw8_recomp_rp6_prefs"
        private const val DEFAULT_GAME_DIR = "/storage/emulated/0/DW8"
        private const val REQ_PICK_GAME_DIR = 1001
        private const val REQ_PICK_DRIVER_ZIP = 1002

        // Matches Launch.exe Resolution table (0x00a03b20 / docs/config_registry_spec.md §2.3)
        private val RESOLUTION_LABELS = arrayOf(
            "0: 640x480 (4:3)",
            "1: 800x600 (4:3)",
            "2: 1024x768 (4:3)",
            "3: 1280x720 (16:9 Default)",
            "4: 1280x768 (5:3)",
            "5: 1280x960 (4:3)",
            "6: 1280x1024 (5:4)",
            "7: 1600x900 (16:9)",
            "8: 1600x1200 (4:3)",
            "9: 1920x1080 (16:9 RP6 Native)",
            "10: 1920x1200 (16:10)"
        )

        private val DRIVER_PROFILES = arrayOf(
            "Turnip v25.3.0-R11 (Recommended / Stable)",
            "Turnip v26.0.0-R8 (Experimental)",
            "Custom Turnip .zip...",
            "System Adreno Vulkan (Stock)"
        )

        private val VSYNC_LABELS = arrayOf("0: Off (Uncapped)", "1: 60 FPS (VSync 1)", "2: 30 FPS (VSync 2)")
        private val PRESET_LABELS = arrayOf("0: Low", "1: Medium", "2: High", "3: Custom")
        private val LEVEL3_LABELS = arrayOf("0: Low", "1: Normal", "2: High")
        private val FILTER_LABELS = arrayOf("0: Off", "1: Standard", "2: High", "3: Max")
        private val SHADOW_LABELS = arrayOf("0: Low / Off", "1: High")
        private val MOVIE_LABELS = arrayOf("0: Standard", "1: High", "2: Skip / Low")
        private val LANGUAGE_LABELS = arrayOf("0: Default / EN", "1: Traditional / Simplified Chinese")
        private val TU_DEBUG_LABELS = arrayOf("Default (Auto)", "gmem", "sysmem", "noconform")
        private val DXVK_HUD_LABELS = arrayOf("Off", "fps", "fps,frametimes,gpuload", "full")
    }

    // Native JNI bindings (implemented in android/app/src/main/cpp/jni_bridge.cpp)
    private external fun nativeInitDriver(
        hookLibDir: String,
        internalDataDir: String,
        cacheDir: String,
        driverZipPath: String,
        useCustomDriver: Boolean,
        turboClocks: Boolean,
        disableTimelineSemaphores: Boolean,
        tuDebug: String,
        dxvkHud: String
    ): String

    private external fun nativeVerifyAssets(gameDir: String): String

    private external fun nativeApplyConfig(
        internalDataDir: String,
        resolution: Int,
        windowMode: Int,
        vsync: Int,
        filter: Int,
        settingPreset: Int,
        characterDensity: Int,
        fog: Int,
        lod: Int,
        textureQuality: Int,
        shadowQuality: Int,
        shaderQuality: Int,
        postEffect: Int,
        movieMode: Int,
        language: Int,
        bgmVolume: Int,
        seVolume: Int,
        voiceVolume: Int
    ): Boolean

    private external fun nativeSetSurface(surface: Any?)
    private external fun nativeStartGame(gameDir: String, maxFrames: Int): Boolean
    private external fun nativeStopGame()
    private external fun nativeGetRuntimeStatus(): String
    private external fun nativeOnGamepadButton(btnIdx: Int, down: Boolean)
    private external fun nativeOnGamepadAxis(axisIdx: Int, value: Int)
    private external fun nativeOnGamepadPov(povHundredthsDeg: Int)
    private external fun nativeOnKey(dikCode: Int, down: Boolean)
    private external fun nativeSetInputGamepadConnected(connected: Boolean)

    // UI references
    private lateinit var rootLayout: LinearLayout
    private lateinit var launcherScroll: ScrollView
    private lateinit var rightPane: LinearLayout
    private lateinit var statusText: TextView
    private lateinit var gameDirInput: EditText
    private lateinit var driverSpinner: Spinner
    private lateinit var customZipLabel: TextView
    private lateinit var turboCheck: CheckBox
    private lateinit var disableTimelineCheck: CheckBox
    private lateinit var tuDebugSpinner: Spinner
    private lateinit var dxvkHudSpinner: Spinner

    // 14 Graphic Setting controls
    private lateinit var resSpinner: Spinner
    private lateinit var windowModeCheck: CheckBox
    private lateinit var vsyncSpinner: Spinner
    private lateinit var filterSpinner: Spinner
    private lateinit var presetSpinner: Spinner
    private lateinit var charSpinner: Spinner
    private lateinit var fogSpinner: Spinner
    private lateinit var lodSpinner: Spinner
    private lateinit var texSpinner: Spinner
    private lateinit var shadowSpinner: Spinner
    private lateinit var shaderSpinner: Spinner
    private lateinit var postEffectSpinner: Spinner
    private lateinit var movieSpinner: Spinner
    private lateinit var langSpinner: Spinner

    // 3 Sound Setting controls (0..15)
    private lateinit var bgmSeek: SeekBar
    private lateinit var seSeek: SeekBar
    private lateinit var voiceSeek: SeekBar
    private lateinit var bgmValText: TextView
    private lateinit var seValText: TextView
    private lateinit var voiceValText: TextView

    private lateinit var launchButton: Button
    private lateinit var saveOnlyButton: Button
    private lateinit var stopButton: Button
    private lateinit var surfaceView: SurfaceView

    private var customDriverZipPath: String = ""
    private var syncingPreset = false
    private var gameRunning = false
    private var launcherOverlayVisible = true

    // Physical gamepad & D-Pad/hat tracking for Retroid Pocket 6
    private var dpadUp = false
    private var dpadRight = false
    private var dpadDown = false
    private var dpadLeft = false
    private var hatUp = false
    private var hatRight = false
    private var hatDown = false
    private var hatLeft = false
    private var lastPov: Int = -1
    private var analogL2Down = false
    private var analogR2Down = false
    private var selectHeld = false
    private var startHeld = false
    private var lastBackPressMs: Long = 0L

    @Suppress("DEPRECATION")
    private fun launchFolderPicker() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        startActivityForResult(intent, REQ_PICK_GAME_DIR)
    }

    @Suppress("DEPRECATION")
    private fun launchDriverZipPicker() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
            putExtra(Intent.EXTRA_MIME_TYPES, arrayOf("application/zip", "application/octet-stream"))
        }
        startActivityForResult(intent, REQ_PICK_DRIVER_ZIP)
    }

    @Suppress("DEPRECATION")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (resultCode != RESULT_OK || data == null) return
        val uri = data.data ?: return
        when (requestCode) {
            REQ_PICK_GAME_DIR -> {
                val resolved = resolveTreeUriToPath(uri)
                if (resolved != null) {
                    gameDirInput.setText(resolved)
                    persistPrefs()
                    runAssetVerification()
                } else {
                    statusText.text = "Selected URI: $uri (enter POSIX path manually if external)"
                }
            }
            REQ_PICK_DRIVER_ZIP -> {
                val imported = importDriverZipToInternalStorage(uri)
                if (imported != null) {
                    customDriverZipPath = imported
                    customZipLabel.text = "Custom ZIP: ${File(imported).name}"
                    driverSpinner.setSelection(2)
                    persistPrefs()
                    statusText.text = "Imported Turnip zip: ${File(imported).name}"
                } else {
                    statusText.text = "ERROR: Failed to import selected driver .zip"
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        ensureBundledDriversExtracted()
        requestExternalStorageAccessIfNeeded()
        buildGamepadUi()
        loadPrefs()
        launchButton.requestFocus()
    }

    private fun ensureBundledDriversExtracted() {
        val outDir = File(filesDir, "driver_zips").apply { mkdirs() }
        val bundled = try {
            assets.list("drivers") ?: emptyArray()
        } catch (_: Exception) {
            emptyArray()
        }
        for (name in bundled) {
            if (!name.endsWith(".zip", ignoreCase = true)) continue
            val dst = File(outDir, name)
            if (dst.exists() && dst.length() > 0L) continue
            try {
                assets.open("drivers/$name").use { input ->
                    FileOutputStream(dst).use { output ->
                        input.copyTo(output)
                    }
                }
            } catch (_: Exception) {
                dst.delete()
            }
        }
    }

    override fun onDestroy() {
        nativeStopGame()
        gameRunning = false
        super.onDestroy()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if ((!gameRunning || launcherOverlayVisible) && keyCode == KeyEvent.KEYCODE_BUTTON_START) {
            onLaunchClicked()
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val action = event.action
        val keyCode = event.keyCode

        // Always allow hardware volume keys to control Android media volume
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            keyCode == KeyEvent.KEYCODE_VOLUME_DOWN ||
            keyCode == KeyEvent.KEYCODE_VOLUME_MUTE) {
            return super.dispatchKeyEvent(event)
        }

        if (gameRunning && launcherOverlayVisible) {
            if (action == KeyEvent.ACTION_DOWN && event.repeatCount == 0 && keyCode == KeyEvent.KEYCODE_BACK) {
                launcherOverlayVisible = false
                setGameFullscreenMode(true)
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        if (!gameRunning) {
            return super.dispatchKeyEvent(event)
        }

        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) {
            return super.dispatchKeyEvent(event)
        }
        val isDown = (action == KeyEvent.ACTION_DOWN)

        // Double-press BACK within 600ms toggles launcher overlay cleanly
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            if (isDown && event.repeatCount == 0) {
                val now = SystemClock.uptimeMillis()
                if (now - lastBackPressMs <= 600L) {
                    lastBackPressMs = 0L
                    showLauncherOverlay()
                } else {
                    lastBackPressMs = now
                }
            }
            return true
        }

        // Suppress Android key-repeat spam for held gamepad/keyboard inputs
        if (isDown && event.repeatCount > 0) {
            if (mapGamepadButton(keyCode) >= 0 || isDpadKey(keyCode) || mapAndroidKeyToDik(keyCode) != 0) {
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        // Standard DirectInput 12-button gamepad layout (Retroid Pocket 6)
        val btnIdx = mapGamepadButton(keyCode)
        if (btnIdx >= 0) {
            if (keyCode == KeyEvent.KEYCODE_BUTTON_SELECT) selectHeld = isDown
            if (keyCode == KeyEvent.KEYCODE_BUTTON_START) startHeld = isDown

            // Select + Start held together toggles launcher UI overlay
            if (isDown && selectHeld && startHeld) {
                showLauncherOverlay()
                return true
            }

            nativeOnGamepadButton(btnIdx, isDown)
            return true
        }

        // Physical D-Pad -> DirectInput POV (0 / 9000 / 18000 / 27000 + diagonals)
        when (keyCode) {
            KeyEvent.KEYCODE_DPAD_UP -> {
                dpadUp = isDown
                updateGamepadPov()
                return true
            }
            KeyEvent.KEYCODE_DPAD_RIGHT -> {
                dpadRight = isDown
                updateGamepadPov()
                return true
            }
            KeyEvent.KEYCODE_DPAD_DOWN -> {
                dpadDown = isDown
                updateGamepadPov()
                return true
            }
            KeyEvent.KEYCODE_DPAD_LEFT -> {
                dpadLeft = isDown
                updateGamepadPov()
                return true
            }
            KeyEvent.KEYCODE_DPAD_CENTER -> {
                nativeOnGamepadButton(0, isDown)
                return true
            }
        }

        // External USB/Bluetooth keyboard passthrough -> DIK_* scancodes
        val dik = mapAndroidKeyToDik(keyCode)
        if (dik != 0) {
            nativeOnKey(dik, isDown)
            return true
        }

        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        if (!gameRunning || launcherOverlayVisible) {
            return super.dispatchGenericMotionEvent(event)
        }
        val src = event.source
        val isGamepadAxis = ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) ||
            ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)
        if (!isGamepadAxis || event.action != MotionEvent.ACTION_MOVE) {
            return super.dispatchGenericMotionEvent(event)
        }

        val lx = event.getAxisValue(MotionEvent.AXIS_X)
        val ly = event.getAxisValue(MotionEvent.AXIS_Y)
        val rx = pickDominantAxis(
            event.getAxisValue(MotionEvent.AXIS_Z),
            event.getAxisValue(MotionEvent.AXIS_RX)
        )
        val ry = pickDominantAxis(
            event.getAxisValue(MotionEvent.AXIS_RZ),
            event.getAxisValue(MotionEvent.AXIS_RY)
        )

        nativeOnGamepadAxis(0, scaleAxisWithDeadzone(lx))
        nativeOnGamepadAxis(1, scaleAxisWithDeadzone(ly))
        nativeOnGamepadAxis(2, scaleAxisWithDeadzone(rx))
        nativeOnGamepadAxis(5, scaleAxisWithDeadzone(ry))

        // Analog triggers -> L2 (btn 10) / R2 (btn 11) matching DW8 Xbox 360 Profile 10
        val lTrig = maxOf(
            event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
            event.getAxisValue(MotionEvent.AXIS_BRAKE)
        )
        val rTrig = maxOf(
            event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
            event.getAxisValue(MotionEvent.AXIS_GAS)
        )
        val l2Now = lTrig > 0.25f
        val r2Now = rTrig > 0.25f
        if (l2Now != analogL2Down) {
            analogL2Down = l2Now
            nativeOnGamepadButton(10, l2Now)
        }
        if (r2Now != analogR2Down) {
            analogR2Down = r2Now
            nativeOnGamepadButton(11, r2Now)
        }

        // Hat switch D-Pad (AXIS_HAT_X / AXIS_HAT_Y) -> POV
        val hx = event.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
        hatLeft = hx < -0.5f
        hatRight = hx > 0.5f
        hatUp = hy < -0.5f
        hatDown = hy > 0.5f
        updateGamepadPov()

        return true
    }

    // Matches DW8 Launch.exe built-in "Controller (XBOX 360 For Windows)" Profile 10 (0x00A60298)
    private fun mapGamepadButton(keyCode: Int): Int = when (keyCode) {
        KeyEvent.KEYCODE_BUTTON_A -> 0
        KeyEvent.KEYCODE_BUTTON_B -> 1
        KeyEvent.KEYCODE_BUTTON_X -> 2
        KeyEvent.KEYCODE_BUTTON_Y -> 3
        KeyEvent.KEYCODE_BUTTON_L1 -> 4
        KeyEvent.KEYCODE_BUTTON_R1 -> 5
        KeyEvent.KEYCODE_BUTTON_SELECT -> 6
        KeyEvent.KEYCODE_BUTTON_START -> 7
        KeyEvent.KEYCODE_BUTTON_THUMBL -> 8
        KeyEvent.KEYCODE_BUTTON_THUMBR -> 9
        KeyEvent.KEYCODE_BUTTON_L2 -> 10
        KeyEvent.KEYCODE_BUTTON_R2 -> 11
        else -> -1
    }

    private fun isDpadKey(keyCode: Int): Boolean =
        keyCode == KeyEvent.KEYCODE_DPAD_UP ||
            keyCode == KeyEvent.KEYCODE_DPAD_RIGHT ||
            keyCode == KeyEvent.KEYCODE_DPAD_DOWN ||
            keyCode == KeyEvent.KEYCODE_DPAD_LEFT ||
            keyCode == KeyEvent.KEYCODE_DPAD_CENTER

    private fun mapAndroidKeyToDik(keyCode: Int): Int = when (keyCode) {
        KeyEvent.KEYCODE_ESCAPE -> 0x01
        KeyEvent.KEYCODE_1 -> 0x02
        KeyEvent.KEYCODE_2 -> 0x03
        KeyEvent.KEYCODE_3 -> 0x04
        KeyEvent.KEYCODE_4 -> 0x05
        KeyEvent.KEYCODE_5 -> 0x06
        KeyEvent.KEYCODE_6 -> 0x07
        KeyEvent.KEYCODE_7 -> 0x08
        KeyEvent.KEYCODE_8 -> 0x09
        KeyEvent.KEYCODE_9 -> 0x0A
        KeyEvent.KEYCODE_0 -> 0x0B
        KeyEvent.KEYCODE_DEL -> 0x0E
        KeyEvent.KEYCODE_TAB -> 0x0F
        KeyEvent.KEYCODE_Q -> 0x10
        KeyEvent.KEYCODE_W -> 0x11
        KeyEvent.KEYCODE_E -> 0x12
        KeyEvent.KEYCODE_R -> 0x13
        KeyEvent.KEYCODE_T -> 0x14
        KeyEvent.KEYCODE_Y -> 0x15
        KeyEvent.KEYCODE_U -> 0x16
        KeyEvent.KEYCODE_I -> 0x17
        KeyEvent.KEYCODE_O -> 0x18
        KeyEvent.KEYCODE_P -> 0x19
        KeyEvent.KEYCODE_ENTER -> 0x1C
        KeyEvent.KEYCODE_CTRL_LEFT -> 0x1D
        KeyEvent.KEYCODE_A -> 0x1E
        KeyEvent.KEYCODE_S -> 0x1F
        KeyEvent.KEYCODE_D -> 0x20
        KeyEvent.KEYCODE_F -> 0x21
        KeyEvent.KEYCODE_G -> 0x22
        KeyEvent.KEYCODE_H -> 0x23
        KeyEvent.KEYCODE_J -> 0x24
        KeyEvent.KEYCODE_K -> 0x25
        KeyEvent.KEYCODE_L -> 0x26
        KeyEvent.KEYCODE_SHIFT_LEFT -> 0x2A
        KeyEvent.KEYCODE_Z -> 0x2C
        KeyEvent.KEYCODE_X -> 0x2D
        KeyEvent.KEYCODE_C -> 0x2E
        KeyEvent.KEYCODE_V -> 0x2F
        KeyEvent.KEYCODE_B -> 0x30
        KeyEvent.KEYCODE_N -> 0x31
        KeyEvent.KEYCODE_M -> 0x32
        KeyEvent.KEYCODE_SHIFT_RIGHT -> 0x36
        KeyEvent.KEYCODE_ALT_LEFT -> 0x38
        KeyEvent.KEYCODE_SPACE -> 0x39
        KeyEvent.KEYCODE_F1 -> 0x3B
        KeyEvent.KEYCODE_F2 -> 0x3C
        KeyEvent.KEYCODE_F3 -> 0x3D
        KeyEvent.KEYCODE_F4 -> 0x3E
        KeyEvent.KEYCODE_F5 -> 0x3F
        KeyEvent.KEYCODE_F6 -> 0x40
        KeyEvent.KEYCODE_F7 -> 0x41
        KeyEvent.KEYCODE_F8 -> 0x42
        KeyEvent.KEYCODE_F9 -> 0x43
        KeyEvent.KEYCODE_F10 -> 0x44
        KeyEvent.KEYCODE_F11 -> 0x57
        KeyEvent.KEYCODE_F12 -> 0x58
        else -> 0
    }

    private fun pickDominantAxis(primary: Float, secondary: Float): Float =
        if (abs(primary) >= abs(secondary)) primary else secondary

    private fun scaleAxisWithDeadzone(raw: Float): Int {
        if (abs(raw) < 0.12f) return 0
        return (raw.coerceIn(-1.0f, 1.0f) * 32767.0f).toInt()
    }

    private fun updateGamepadPov() {
        val up = dpadUp || hatUp
        val right = dpadRight || hatRight
        val down = dpadDown || hatDown
        val left = dpadLeft || hatLeft
        val pov = when {
            up && right -> 4500
            down && right -> 13500
            down && left -> 22500
            up && left -> 31500
            up -> 0
            right -> 9000
            down -> 18000
            left -> 27000
            else -> -1 // 0xFFFFFFFF (centered)
        }
        if (pov != lastPov) {
            lastPov = pov
            nativeOnGamepadPov(pov)
        }
    }

    private fun releaseHeldControls() {
        for (b in 0..11) {
            nativeOnGamepadButton(b, false)
        }
        nativeOnGamepadAxis(0, 0)
        nativeOnGamepadAxis(1, 0)
        nativeOnGamepadAxis(2, 0)
        nativeOnGamepadAxis(5, 0)
        nativeOnGamepadPov(-1)
        dpadUp = false; dpadRight = false; dpadDown = false; dpadLeft = false
        hatUp = false; hatRight = false; hatDown = false; hatLeft = false
        lastPov = -1
        analogL2Down = false; analogR2Down = false
        selectHeld = false; startHeld = false
    }

    private fun showLauncherOverlay() {
        launcherOverlayVisible = true
        releaseHeldControls()
        statusText.text = "Paused UI (BACK to resume) — ${nativeGetRuntimeStatus()}"
        setGameFullscreenMode(false)
    }

    @Suppress("DEPRECATION")
    private fun setGameFullscreenMode(fullscreen: Boolean) {
        if (fullscreen) {
            launcherScroll.visibility = View.GONE
            launchButton.visibility = View.GONE
            saveOnlyButton.visibility = View.GONE
            stopButton.visibility = View.GONE
            rootLayout.fitsSystemWindows = false
            rootLayout.setPadding(0, 0, 0, 0)
            rightPane.setPadding(0, 0, 0, 0)
            (surfaceView.layoutParams as LinearLayout.LayoutParams).bottomMargin = 0
            surfaceView.requestLayout()

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.insetsController?.let { controller ->
                    controller.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                    controller.systemBarsBehavior =
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                }
            } else {
                window.decorView.systemUiVisibility = (
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                        View.SYSTEM_UI_FLAG_FULLSCREEN or
                        View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                        View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                        View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                        View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    )
            }
        } else {
            launcherScroll.visibility = View.VISIBLE
            launchButton.visibility = View.VISIBLE
            saveOnlyButton.visibility = View.VISIBLE
            stopButton.visibility = if (gameRunning) View.VISIBLE else View.GONE
            launchButton.text = if (gameRunning) "RESUME GAME  [BACK]" else "LAUNCH GAME  [START]"
            rootLayout.fitsSystemWindows = true
            rootLayout.setPadding(dp(16), dp(12), dp(16), dp(12))
            rightPane.setPadding(dp(12), 0, 0, 0)
            (surfaceView.layoutParams as LinearLayout.LayoutParams).bottomMargin = dp(12)
            surfaceView.requestLayout()

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.insetsController?.show(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
            } else {
                window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_VISIBLE
            }
            launchButton.requestFocus()
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        nativeSetSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        nativeSetSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        nativeSetSurface(null)
    }

    private fun buildGamepadUi() {
        rootLayout = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            fitsSystemWindows = true
            setBackgroundColor(Color.parseColor("#10141B"))
            setPadding(dp(16), dp(12), dp(16), dp(12))
        }

        // Left pane: scrollable gamepad-navigable configuration
        launcherScroll = ScrollView(this).apply {
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.35f)
            isFillViewport = true
        }
        val form = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 0, dp(12), dp(12))
        }

        form.addView(makeTitle("DW8XLCE Recomp — Retroid Pocket 6 (Adreno 740)"))
        statusText = TextView(this).apply {
            text = "Status: Ready (D-Pad to navigate, A to select, START to launch)"
            setTextColor(Color.parseColor("#8CD4FF"))
            textSize = 13f
            setPadding(0, dp(4), 0, dp(10))
        }
        form.addView(statusText)

        // --- Section 1: BYOG Game Data ---
        form.addView(makeSectionHeader("1. BYOG Game Data Directory"))
        gameDirInput = EditText(this).apply {
            setText(DEFAULT_GAME_DIR)
            setTextColor(Color.WHITE)
            setHintTextColor(Color.GRAY)
            hint = "/storage/emulated/0/DW8"
            background = makeFocusableCardBg()
            setPadding(dp(10), dp(8), dp(10), dp(8))
        }
        form.addView(gameDirInput)

        val dirBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(6), 0, dp(10))
        }
        dirBtnRow.addView(makeButton("Browse Folder") {
            launchFolderPicker()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(8)
        })
        dirBtnRow.addView(makeButton("Verify Assets") {
            persistPrefs()
            runAssetVerification()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(dirBtnRow)

        // --- Section 2: Mesa Turnip Driver (libadrenotools) ---
        form.addView(makeSectionHeader("2. Adreno 740 Vulkan / Mesa Turnip Driver"))
        driverSpinner = makeSpinner(DRIVER_PROFILES)
        form.addView(makeLabeledRow("Driver Profile", driverSpinner))

        customZipLabel = TextView(this).apply {
            text = "Custom ZIP: (none)"
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 12f
            setPadding(0, dp(2), 0, dp(4))
        }
        form.addView(customZipLabel)

        val drvBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(6))
        }
        drvBtnRow.addView(makeButton("Pick Custom .zip") {
            launchDriverZipPicker()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(8)
        })
        drvBtnRow.addView(makeButton("Init / Test Driver") {
            persistPrefs()
            runDriverInit()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(drvBtnRow)

        turboCheck = makeCheckBox("Enable KGSL Turbo Clocks (RP6 Active Cooling)", true)
        disableTimelineCheck = makeCheckBox("DXVK_DISABLE_TIMELINE_SEMAPHORES=1 (Workaround)", false)
        form.addView(turboCheck)
        form.addView(disableTimelineCheck)

        tuDebugSpinner = makeSpinner(TU_DEBUG_LABELS)
        dxvkHudSpinner = makeSpinner(DXVK_HUD_LABELS)
        form.addView(makeLabeledRow("TU_DEBUG", tuDebugSpinner))
        form.addView(makeLabeledRow("DXVK_HUD", dxvkHudSpinner))

        // --- Section 3: Graphic Setting (docs/config_registry_spec.md §2.1) ---
        form.addView(makeSectionHeader("3. Graphic Setting (14 Registry Keys)"))
        resSpinner = makeSpinner(RESOLUTION_LABELS)
        windowModeCheck = makeCheckBox("WindowMode (checked = Windowed, unchecked = Fullscreen)", false)
        vsyncSpinner = makeSpinner(VSYNC_LABELS)
        filterSpinner = makeSpinner(FILTER_LABELS)
        presetSpinner = makeSpinner(PRESET_LABELS)
        charSpinner = makeSpinner(LEVEL3_LABELS)
        fogSpinner = makeSpinner(LEVEL3_LABELS)
        lodSpinner = makeSpinner(LEVEL3_LABELS)
        texSpinner = makeSpinner(LEVEL3_LABELS)
        shadowSpinner = makeSpinner(SHADOW_LABELS)
        shaderSpinner = makeSpinner(LEVEL3_LABELS)
        postEffectSpinner = makeSpinner(LEVEL3_LABELS)
        movieSpinner = makeSpinner(MOVIE_LABELS)
        langSpinner = makeSpinner(LANGUAGE_LABELS)

        form.addView(makeLabeledRow("Resolution", resSpinner))
        form.addView(windowModeCheck)
        form.addView(makeLabeledRow("Vsync / Frame Rate", vsyncSpinner))
        form.addView(makeLabeledRow("Filter", filterSpinner))
        form.addView(makeLabeledRow("Quality Preset (Setting)", presetSpinner))
        form.addView(makeLabeledRow("Character Density", charSpinner))
        form.addView(makeLabeledRow("Fog", fogSpinner))
        form.addView(makeLabeledRow("LOD / Draw Distance", lodSpinner))
        form.addView(makeLabeledRow("Texture Quality", texSpinner))
        form.addView(makeLabeledRow("Shadow Quality", shadowSpinner))
        form.addView(makeLabeledRow("Shader Quality", shaderSpinner))
        form.addView(makeLabeledRow("PostEffect", postEffectSpinner))
        form.addView(makeLabeledRow("MovieMode", movieSpinner))
        form.addView(makeLabeledRow("Language", langSpinner))

        presetSpinner.onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                if (!syncingPreset && pos in 0..2) {
                    applyMasterPresetToDetailSpinners(pos)
                }
            }
            override fun onNothingSelected(p: AdapterView<*>?) {}
        }

        val detailCustomListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                if (!syncingPreset && presetSpinner.selectedItemPosition != 3) {
                    syncingPreset = true
                    presetSpinner.setSelection(3) // Custom
                    syncingPreset = false
                }
            }
            override fun onNothingSelected(p: AdapterView<*>?) {}
        }
        listOf(charSpinner, fogSpinner, lodSpinner, texSpinner, shadowSpinner, shaderSpinner)
            .forEach { it.onItemSelectedListener = detailCustomListener }

        // --- Section 4: Sound Setting (docs/config_registry_spec.md §2.2) ---
        form.addView(makeSectionHeader("4. Sound Setting (0..15)"))
        val (bgmRow, bgmSb, bgmTv) = makeVolumeSlider("BgmVolume", 15)
        val (seRow, seSb, seTv) = makeVolumeSlider("SeVolume", 15)
        val (voiceRow, voiceSb, voiceTv) = makeVolumeSlider("VoiceVolume", 15)
        bgmSeek = bgmSb; bgmValText = bgmTv
        seSeek = seSb; seValText = seTv
        voiceSeek = voiceSb; voiceValText = voiceTv
        form.addView(bgmRow)
        form.addView(seRow)
        form.addView(voiceRow)

        launcherScroll.addView(form)
        rootLayout.addView(launcherScroll)

        // Right pane: Launch panel + live Vulkan SurfaceView preview
        rightPane = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 0.9f)
            setPadding(dp(12), 0, 0, 0)
        }

        surfaceView = SurfaceView(this).apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f
            ).apply {
                bottomMargin = dp(12)
            }
            holder.setFormat(PixelFormat.RGBX_8888)
            val (fixedW, fixedH) = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                val b = windowManager.currentWindowMetrics.bounds
                maxOf(b.width(), b.height()).coerceAtLeast(1280) to
                    minOf(b.width(), b.height()).coerceAtLeast(720)
            } else {
                val dm = resources.displayMetrics
                maxOf(dm.widthPixels, dm.heightPixels).coerceAtLeast(1280) to
                    minOf(dm.widthPixels, dm.heightPixels).coerceAtLeast(720)
            }
            holder.setFixedSize(fixedW, fixedH)
            holder.addCallback(this@MainActivity)
        }
        rightPane.addView(surfaceView)

        launchButton = makeButton("LAUNCH GAME  [START]") {
            onLaunchClicked()
        }.apply {
            textSize = 16f
            setPadding(dp(16), dp(14), dp(16), dp(14))
        }
        rightPane.addView(launchButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply {
            bottomMargin = dp(8)
        })

        saveOnlyButton = makeButton("Save Settings Only") {
            persistPrefs()
            val ok = applyNativeConfig()
            statusText.text = if (ok) "Saved dw8_config.ini (17 keys)" else "ERROR saving dw8_config.ini"
        }
        rightPane.addView(saveOnlyButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply {
            bottomMargin = dp(8)
        })

        stopButton = makeButton("Stop Game") {
            onStopClicked()
        }.apply {
            visibility = View.GONE
        }
        rightPane.addView(stopButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ))

        rootLayout.addView(rightPane)
        setContentView(rootLayout)
    }

    private fun applyMasterPresetToDetailSpinners(preset: Int) {
        // Exact table from docs/config_registry_spec.md §2.4
        syncingPreset = true
        when (preset) {
            0 -> { // Low
                charSpinner.setSelection(0); fogSpinner.setSelection(0); lodSpinner.setSelection(0)
                texSpinner.setSelection(0); shadowSpinner.setSelection(0); shaderSpinner.setSelection(0)
                postEffectSpinner.setSelection(0)
            }
            1 -> { // Medium (Default)
                charSpinner.setSelection(1); fogSpinner.setSelection(1); lodSpinner.setSelection(1)
                texSpinner.setSelection(1); shadowSpinner.setSelection(0); shaderSpinner.setSelection(1)
                postEffectSpinner.setSelection(1)
            }
            2 -> { // High
                charSpinner.setSelection(2); fogSpinner.setSelection(2); lodSpinner.setSelection(2)
                texSpinner.setSelection(2); shadowSpinner.setSelection(1); shaderSpinner.setSelection(2)
                postEffectSpinner.setSelection(2)
            }
        }
        syncingPreset = false
    }

    private fun resolveSelectedDriverZip(): Pair<Boolean, String> {
        val driversRoot = File(filesDir, "driver_zips")
        val extDriversRoot = File(getExternalFilesDir(null), "drivers")
        return when (driverSpinner.selectedItemPosition) {
            0 -> true to findFirstExisting(
                File(driversRoot, "Turnip_v25.3.0_R11.zip"),
                File(extDriversRoot, "Turnip_v25.3.0_R11.zip"),
                File("/storage/emulated/0/DW8/drivers/Turnip_v25.3.0_R11.zip")
            )
            1 -> true to findFirstExisting(
                File(driversRoot, "Turnip_v26.0.0_R8.zip"),
                File(extDriversRoot, "Turnip_v26.0.0_R8.zip"),
                File("/storage/emulated/0/DW8/drivers/Turnip_v26.0.0_R8.zip")
            )
            2 -> true to customDriverZipPath
            else -> false to ""
        }
    }

    private fun findFirstExisting(vararg candidates: File): String {
        for (f in candidates) {
            if (f.exists() && f.isFile) return f.absolutePath
        }
        return candidates.first().absolutePath
    }

    private fun runDriverInit(): String {
        val (useCustom, zipPath) = resolveSelectedDriverZip()
        val tuDebug = if (tuDebugSpinner.selectedItemPosition == 0) "" else TU_DEBUG_LABELS[tuDebugSpinner.selectedItemPosition]
        val dxvkHud = if (dxvkHudSpinner.selectedItemPosition == 0) "" else DXVK_HUD_LABELS[dxvkHudSpinner.selectedItemPosition]
        val res = nativeInitDriver(
            applicationInfo.nativeLibraryDir,
            filesDir.absolutePath,
            cacheDir.absolutePath,
            zipPath,
            useCustom,
            turboCheck.isChecked,
            disableTimelineCheck.isChecked,
            tuDebug,
            dxvkHud
        )
        statusText.text = res
        return res
    }

    private fun runAssetVerification(): String {
        val gameDir = gameDirInput.text.toString().trim()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R &&
            !Environment.isExternalStorageManager() &&
            (gameDir.startsWith("/storage/emulated/0") || gameDir.startsWith("/sdcard"))) {
            requestExternalStorageAccessIfNeeded()
            val msg = "PERMISSION: Grant 'All Files Access' for $gameDir, then retry"
            statusText.text = msg
            return msg
        }
        val res = nativeVerifyAssets(gameDir)
        statusText.text = res
        return res
    }

    private fun applyNativeConfig(): Boolean {
        return nativeApplyConfig(
            filesDir.absolutePath,
            resSpinner.selectedItemPosition,
            if (windowModeCheck.isChecked) 1 else 0,
            vsyncSpinner.selectedItemPosition,
            filterSpinner.selectedItemPosition,
            presetSpinner.selectedItemPosition,
            charSpinner.selectedItemPosition,
            fogSpinner.selectedItemPosition,
            lodSpinner.selectedItemPosition,
            texSpinner.selectedItemPosition,
            shadowSpinner.selectedItemPosition,
            shaderSpinner.selectedItemPosition,
            postEffectSpinner.selectedItemPosition,
            movieSpinner.selectedItemPosition,
            langSpinner.selectedItemPosition,
            bgmSeek.progress,
            seSeek.progress,
            voiceSeek.progress
        )
    }

    private fun onLaunchClicked() {
        if (gameRunning) {
            launcherOverlayVisible = false
            setGameFullscreenMode(true)
            return
        }
        persistPrefs()
        val gameDir = gameDirInput.text.toString().trim()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R &&
            !Environment.isExternalStorageManager() &&
            (gameDir.startsWith("/storage/emulated/0") || gameDir.startsWith("/sdcard"))) {
            requestExternalStorageAccessIfNeeded()
            statusText.text = "PERMISSION: Please grant All Files Access for $gameDir, then press Launch again"
            return
        }
        val assetCheck = nativeVerifyAssets(gameDir)
        if (!assetCheck.startsWith("OK:")) {
            statusText.text = assetCheck
            return
        }
        val drvResult = runDriverInit()
        if (drvResult.startsWith("DRIVER_ERR:")) {
            return
        }
        if (!applyNativeConfig()) {
            statusText.text = "ERROR: Failed to write dw8_config.ini"
            return
        }
        // Expand SurfaceView to fullscreen FIRST so ANativeWindow has final dimensions
        // before dxvk-native creates VkSurfaceKHR / VkSwapchainKHR.
        launcherOverlayVisible = false
        releaseHeldControls()
        setGameFullscreenMode(true)
        surfaceView.post {
            val started = nativeStartGame(gameDir, 0)
            if (started) {
                gameRunning = true
                nativeSetInputGamepadConnected(true)
                statusText.text = "Launched ($drvResult) — ${nativeGetRuntimeStatus()}"
            } else {
                launcherOverlayVisible = true
                setGameFullscreenMode(false)
                statusText.text = "Game is already running"
            }
        }
    }

    private fun onStopClicked() {
        nativeStopGame()
        gameRunning = false
        launcherOverlayVisible = true
        releaseHeldControls()
        statusText.text = "Stopped — ${nativeGetRuntimeStatus()}"
        setGameFullscreenMode(false)
    }

    private fun importDriverZipToInternalStorage(uri: Uri): String? {
        return try {
            val outDir = File(filesDir, "driver_zips").apply { mkdirs() }
            val outFile = File(outDir, "custom_turnip.zip")
            contentResolver.openInputStream(uri)?.use { input ->
                FileOutputStream(outFile).use { output ->
                    input.copyTo(output)
                }
            } ?: return null
            outFile.absolutePath
        } catch (_: Exception) {
            null
        }
    }

    private fun resolveTreeUriToPath(treeUri: Uri): String? {
        val docId = DocumentsContract.getTreeDocumentId(treeUri)
        val parts = docId.split(":")
        if (parts.size == 2 && parts[0].equals("primary", ignoreCase = true)) {
            return "${Environment.getExternalStorageDirectory().absolutePath}/${parts[1]}"
        }
        return null
    }

    private fun requestExternalStorageAccessIfNeeded() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
            try {
                val intent = Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION).apply {
                    data = Uri.parse("package:$packageName")
                }
                startActivity(intent)
            } catch (_: Exception) {
                // User can grant via system settings if launcher lacks handler
            }
        }
    }

    private fun persistPrefs() {
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().apply {
            putString("gameDir", gameDirInput.text.toString().trim())
            putInt("driverProfile", driverSpinner.selectedItemPosition)
            putString("customDriverZipPath", customDriverZipPath)
            putBoolean("turboClocks", turboCheck.isChecked)
            putBoolean("disableTimeline", disableTimelineCheck.isChecked)
            putInt("tuDebug", tuDebugSpinner.selectedItemPosition)
            putInt("dxvkHud", dxvkHudSpinner.selectedItemPosition)
            putInt("Resolution", resSpinner.selectedItemPosition)
            putBoolean("WindowMode", windowModeCheck.isChecked)
            putInt("Vsync", vsyncSpinner.selectedItemPosition)
            putInt("Filter", filterSpinner.selectedItemPosition)
            putInt("Setting", presetSpinner.selectedItemPosition)
            putInt("Character", charSpinner.selectedItemPosition)
            putInt("Fog", fogSpinner.selectedItemPosition)
            putInt("LOD", lodSpinner.selectedItemPosition)
            putInt("Texture", texSpinner.selectedItemPosition)
            putInt("Shadow", shadowSpinner.selectedItemPosition)
            putInt("Shader", shaderSpinner.selectedItemPosition)
            putInt("PostEffect", postEffectSpinner.selectedItemPosition)
            putInt("MovieMode", movieSpinner.selectedItemPosition)
            putInt("Language", langSpinner.selectedItemPosition)
            putInt("BgmVolume", bgmSeek.progress)
            putInt("SeVolume", seSeek.progress)
            putInt("VoiceVolume", voiceSeek.progress)
            apply()
        }
    }

    private fun loadPrefs() {
        val p = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        syncingPreset = true
        gameDirInput.setText(p.getString("gameDir", DEFAULT_GAME_DIR))
        driverSpinner.setSelection(p.getInt("driverProfile", 0))
        customDriverZipPath = p.getString("customDriverZipPath", "") ?: ""
        if (customDriverZipPath.isNotEmpty()) {
            customZipLabel.text = "Custom ZIP: ${File(customDriverZipPath).name}"
        }
        turboCheck.isChecked = p.getBoolean("turboClocks", true)
        disableTimelineCheck.isChecked = p.getBoolean("disableTimeline", false)
        tuDebugSpinner.setSelection(p.getInt("tuDebug", 0))
        dxvkHudSpinner.setSelection(p.getInt("dxvkHud", 0))

        // Retroid Pocket 6 Day-1 safe defaults: 1280x720 (index 3), Vsync 60 FPS (1), Medium (1)
        // (1920x1080 / High selectable in dropdown after Day-1 verification)
        resSpinner.setSelection(p.getInt("Resolution", 3))
        windowModeCheck.isChecked = p.getBoolean("WindowMode", false)
        vsyncSpinner.setSelection(p.getInt("Vsync", 1))
        filterSpinner.setSelection(p.getInt("Filter", 1))
        presetSpinner.setSelection(p.getInt("Setting", 1))
        charSpinner.setSelection(p.getInt("Character", 1))
        fogSpinner.setSelection(p.getInt("Fog", 1))
        lodSpinner.setSelection(p.getInt("LOD", 1))
        texSpinner.setSelection(p.getInt("Texture", 1))
        shadowSpinner.setSelection(p.getInt("Shadow", 0))
        shaderSpinner.setSelection(p.getInt("Shader", 1))
        postEffectSpinner.setSelection(p.getInt("PostEffect", 1))
        movieSpinner.setSelection(p.getInt("MovieMode", 0))
        langSpinner.setSelection(p.getInt("Language", 1))

        bgmSeek.progress = p.getInt("BgmVolume", 15)
        seSeek.progress = p.getInt("SeVolume", 15)
        voiceSeek.progress = p.getInt("VoiceVolume", 15)
        bgmValText.text = bgmSeek.progress.toString()
        seValText.text = seSeek.progress.toString()
        voiceValText.text = voiceSeek.progress.toString()
        syncingPreset = false
    }

    // ---- Focus-aware handheld UI helpers ----

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun makeTitle(text: String) = TextView(this).apply {
        this.text = text
        setTextColor(Color.WHITE)
        textSize = 18f
        setPadding(0, 0, 0, dp(2))
    }

    private fun makeSectionHeader(text: String) = TextView(this).apply {
        this.text = text
        setTextColor(Color.parseColor("#FFB74D"))
        textSize = 14f
        setPadding(0, dp(10), 0, dp(4))
    }

    private fun makeSpinner(items: Array<String>): Spinner {
        val adapter = object : ArrayAdapter<String>(this, android.R.layout.simple_spinner_item, items) {
            override fun getView(pos: Int, convertView: View?, parent: ViewGroup): View {
                val tv = super.getView(pos, convertView, parent) as TextView
                tv.setTextColor(Color.WHITE)
                tv.textSize = 13f
                return tv
            }
            override fun getDropDownView(pos: Int, convertView: View?, parent: ViewGroup): View {
                val tv = super.getDropDownView(pos, convertView, parent) as TextView
                tv.setTextColor(Color.WHITE)
                tv.setBackgroundColor(Color.parseColor("#1E2633"))
                tv.setPadding(dp(12), dp(8), dp(12), dp(8))
                return tv
            }
        }
        return Spinner(this).apply {
            this.adapter = adapter
            isFocusable = true
            background = makeFocusableCardBg()
            setPadding(dp(8), dp(6), dp(8), dp(6))
        }
    }

    private fun makeLabeledRow(label: String, control: View): LinearLayout {
        return LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(3), 0, dp(3))
            addView(TextView(this@MainActivity).apply {
                text = label
                setTextColor(Color.parseColor("#CFD8DC"))
                textSize = 13f
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.9f))
            addView(control, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.3f))
        }
    }

    private fun makeCheckBox(label: String, defaultChecked: Boolean) = CheckBox(this).apply {
        text = label
        isChecked = defaultChecked
        setTextColor(Color.parseColor("#ECEFF1"))
        textSize = 13f
        isFocusable = true
        background = makeFocusableCardBg()
        setPadding(dp(8), dp(4), dp(8), dp(4))
    }

    private fun makeVolumeSlider(label: String, defaultVal: Int): Triple<LinearLayout, SeekBar, TextView> {
        val valTv = TextView(this).apply {
            text = defaultVal.toString()
            setTextColor(Color.WHITE)
            textSize = 13f
            gravity = Gravity.END
        }
        val sb = SeekBar(this).apply {
            max = 15
            progress = defaultVal
            isFocusable = true
            background = makeFocusableCardBg()
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(s: SeekBar?, progress: Int, fromUser: Boolean) {
                    valTv.text = progress.toString()
                }
                override fun onStartTrackingTouch(s: SeekBar?) {}
                override fun onStopTrackingTouch(s: SeekBar?) {}
            })
        }
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(3), 0, dp(3))
            addView(TextView(this@MainActivity).apply {
                text = label
                setTextColor(Color.parseColor("#CFD8DC"))
                textSize = 13f
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.8f))
            addView(sb, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.3f))
            addView(valTv, LinearLayout.LayoutParams(dp(32), ViewGroup.LayoutParams.WRAP_CONTENT))
        }
        return Triple(row, sb, valTv)
    }

    private fun makeButton(label: String, onClick: () -> Unit) = Button(this).apply {
        text = label
        setTextColor(Color.WHITE)
        isAllCaps = false
        isFocusable = true
        background = makeFocusableButtonBg()
        setPadding(dp(10), dp(8), dp(10), dp(8))
        setOnClickListener { onClick() }
    }

    private fun makeFocusableCardBg(): StateListDrawable {
        val focused = GradientDrawable().apply {
            setColor(Color.parseColor("#233044"))
            setStroke(dp(2), Color.parseColor("#4FC3F7"))
            cornerRadius = dp(6).toFloat()
        }
        val normal = GradientDrawable().apply {
            setColor(Color.parseColor("#1A222E"))
            setStroke(dp(1), Color.parseColor("#2E3B4E"))
            cornerRadius = dp(6).toFloat()
        }
        return StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_focused), focused)
            addState(intArrayOf(), normal)
        }
    }

    private fun makeFocusableButtonBg(): StateListDrawable {
        val focused = GradientDrawable().apply {
            setColor(Color.parseColor("#0288D1"))
            setStroke(dp(2), Color.parseColor("#E1F5FE"))
            cornerRadius = dp(8).toFloat()
        }
        val normal = GradientDrawable().apply {
            setColor(Color.parseColor("#263447"))
            setStroke(dp(1), Color.parseColor("#455A64"))
            cornerRadius = dp(8).toFloat()
        }
        return StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_focused), focused)
            addState(intArrayOf(), normal)
        }
    }
}
