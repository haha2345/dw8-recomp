package com.dw8recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.Rect
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.hardware.input.InputManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.provider.Settings
import android.text.TextUtils
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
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
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import kotlin.math.abs

/**
 * Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740, arm64-v8a) launcher UI for dw8-recomp.
 *
 * Designed for physical handheld controls (D-Pad navigation, A to select, Start to launch):
 * - BYOG DW8XLCE game data selector (internal storage + external TF/SD card /storage/XXXX-XXXX)
 * - Rootless Mesa Turnip driver picker + 3-mode GPU power policy (Auto ADPF / Balanced / Max Turbo)
 * - RP6 Retro (B/A/Y/X) default button glyph layout selector + Xbox + Original PC icons
 * - Complete 17-key Graphic Setting & Sound Setting schema + PC save.dat import/export
 * - 2P Bluetooth controller routing, Rumble/Haptics, gesture exclusion & lifecycle pause/resume
 */
class MainActivity : Activity(), SurfaceHolder.Callback, InputManager.InputDeviceListener {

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
        private const val REQ_IMPORT_SAVE = 1003
        private const val REQ_EXPORT_SAVE = 1004
        private const val MAX_SAVE_BYTES = 16L * 1024L * 1024L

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

        private val GPU_POWER_LABELS = arrayOf(
            "0: Auto (ADPF Dynamic - Recommended)",
            "1: Balanced (Battery / Quiet Fan)",
            "2: Max Turbo (KGSL Locked 1080p60)"
        )

        private val GLYPH_LAYOUT_LABELS = arrayOf(
            "0: RP6 Retro (B / A / Y / X) [Default]",
            "1: Xbox (A / B / X / Y)",
            "2: Original PC Icons"
        )

        private val GRAPHICS_PROFILE_LABELS = arrayOf(
            "0: RP6 甜点高画质 (推荐 · 45~60帧稳定)",
            "1: 竞技满帧模式 (720p · 锁定60帧)",
            "2: 原生 1080p 极致画质 (1920x1080)",
            "3: 高级自定义 (展开详细参数...)"
        )
        private val VSYNC_LABELS = arrayOf("0: Off (Capped 60Hz)", "1: 60 FPS (VSync 1)", "2: 30 FPS (VSync 2)")
        private val PRESET_LABELS = arrayOf("0: 高 (High)", "1: 中 (Medium)", "2: 低 (Low)", "3: 自定义 (Custom)")
        private val CHAR_LABELS = arrayOf("0: 最多 (150人 / High)", "1: 多 (100人 / Medium)", "2: 普通 (50人 / Low)")
        private val FOG_LABELS = arrayOf("0: 最远 (1.0x / High)", "1: 远 (0.5x / Medium)", "2: 普通 (0.25x / Low)")
        private val LEVEL3_LABELS = arrayOf("0: 高 (High)", "1: 中 (Medium)", "2: 低 (Low)")
        private val FILTER_LABELS = arrayOf(
            "0: 各向异性 16x (Anisotropic)",
            "1: 三线性 (Trilinear)",
            "2: 双线性 (Bilinear)",
            "3: 关 (Point)"
        )
        private val SHADOW_LABELS = arrayOf("0: 开 (Dynamic Shadows On)", "1: 关 (Off)")
        private val POST_EFFECT_LABELS = arrayOf(
            "0: 高 (光束+景深+泛光)",
            "1: 标准锐利 (泛光·无景深模糊)",
            "2: 关 (Off)"
        )
        private val MOVIE_LABELS = arrayOf(
            "0: High (H*.bin -> M*.bin SD Fallback)",
            "1: Standard SD (M*.bin)",
            "2: Skip Cutscenes"
        )
        private val LANGUAGE_LABELS = arrayOf("0: Default / EN", "1: Traditional / Simplified Chinese")
        private val TU_DEBUG_LABELS = arrayOf(
            "Default (Auto)", "nolrzfc", "nolrz", "gmem", "sysmem", "noubwc", "sysmem,noubwc", "noconform"
        )
        private val DXVK_HUD_LABELS = arrayOf("Off", "fps", "fps,frametimes,gpuload", "full")
    }

    // Native JNI bindings (implemented in android/app/src/main/cpp/jni_bridge.cpp)
    private external fun nativeInitDriver(
        hookLibDir: String,
        internalDataDir: String,
        cacheDir: String,
        driverZipPath: String,
        useCustomDriver: Boolean,
        gpuPowerMode: Int,
        tuDebug: String,
        dxvkHud: String
    ): String

    private external fun nativeVerifyAssets(gameDir: String): String
    private external fun nativeInspectContent(gameDir: String): String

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
    private external fun nativeSetAppPaused(paused: Boolean)
    private external fun nativeSetGlyphLayout(layout: Int)
    private external fun nativeSetRumbleEnabled(enabled: Boolean)
    private external fun nativeStartGame(gameDir: String, maxFrames: Int): Boolean
    private external fun nativeStopGame(waitForJoin: Boolean)
    private external fun nativeIsGameRunning(): Boolean
    private external fun nativeGetRuntimeStatus(): String

    private external fun nativeOnPadButton(padIdx: Int, btnIdx: Int, down: Boolean)
    private external fun nativeOnPadAxis(padIdx: Int, axisIdx: Int, value: Float)
    private external fun nativeOnPadPov(padIdx: Int, povHundredthsDeg: Int)
    private external fun nativeSetPadConnected(padIdx: Int, connected: Boolean)
    private external fun nativeOnKey(dikCode: Int, down: Boolean)

    // UI references
    private lateinit var rootLayout: LinearLayout
    private lateinit var launcherScroll: ScrollView
    private lateinit var rightPane: LinearLayout
    private lateinit var statusText: TextView
    private lateinit var contentStatusText: TextView
    private lateinit var gameDirText: TextView
    private lateinit var grantStorageButton: Button
    private lateinit var driverSpinner: Spinner
    private lateinit var customZipLabel: TextView
    private lateinit var gpuPowerSpinner: Spinner
    private lateinit var tuDebugSpinner: Spinner
    private lateinit var dxvkHudSpinner: Spinner

    // Handheld Controls & UX
    private lateinit var glyphLayoutSpinner: Spinner
    private lateinit var swapAbxyCheck: CheckBox
    private lateinit var rumbleCheck: CheckBox
    private lateinit var padStatusText: TextView

    // Simplified Section 4 Graphics Profile + collapsible 14 Graphic Setting controls
    private lateinit var graphicsProfileSpinner: Spinner
    private lateinit var graphicsProfileSummary: TextView
    private lateinit var advancedGraphicsContainer: LinearLayout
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

    // Save I/O & Action buttons
    private lateinit var importSaveButton: Button
    private lateinit var exportSaveButton: Button
    private lateinit var launchButton: Button
    private lateinit var saveOnlyButton: Button
    private lateinit var stopButton: Button
    private lateinit var btnInitDriver: Button
    private lateinit var surfaceView: SurfaceView

    private var currentGameDir: String = DEFAULT_GAME_DIR
    private var customDriverZipPath: String = ""
    private var syncingPreset = false
    private var gameRunning = false
    private var stoppingInProgress = false
    private var launcherOverlayVisible = true
    private val heldDikKeys = mutableSetOf<Int>()

    private var activeSurface: Surface? = null
    private var activeSurfaceW = 0
    private var activeSurfaceH = 0
    private var lastBackPressMs: Long = 0L
    private var backCallback: OnBackInvokedCallback? = null
    private var inputManager: InputManager? = null
    private var retroidRetroFirmwareMode = false
    private val slotIsRetroidController = booleanArrayOf(false, false)

    private class PadSlotState {
        var deviceId: Int = -1
        var dpadUp = false
        var dpadRight = false
        var dpadDown = false
        var dpadLeft = false
        var hatUp = false
        var hatRight = false
        var hatDown = false
        var hatLeft = false
        var lastPov: Int = -1
        var analogL2Down = false
        var analogR2Down = false
        var digitalL2Down = false
        var digitalR2Down = false
        var selectHeld = false
        var startHeld = false

        fun resetState() {
            dpadUp = false; dpadRight = false; dpadDown = false; dpadLeft = false
            hatUp = false; hatRight = false; hatDown = false; hatLeft = false
            lastPov = -1
            analogL2Down = false; analogR2Down = false
            digitalL2Down = false; digitalR2Down = false
            selectHeld = false; startHeld = false
        }
    }

    private val padStates = arrayOf(PadSlotState(), PadSlotState())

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
    private fun launchImportSavePicker() {
        if (gameRunning || stoppingInProgress) {
            statusText.text = "Stop the game before importing save.dat"
            return
        }
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }
        startActivityForResult(intent, REQ_IMPORT_SAVE)
    }

    @Suppress("DEPRECATION")
    private fun launchExportSavePicker() {
        if (gameRunning || stoppingInProgress) {
            statusText.text = "Stop the game before exporting save.dat"
            return
        }
        val src = getInternalSaveFile()
        if (!src.exists() || src.length() <= 0L) {
            statusText.text = "No RP6 save.dat found yet to export"
            return
        }
        val intent = Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "application/octet-stream"
            putExtra(Intent.EXTRA_TITLE, "save.dat")
        }
        startActivityForResult(intent, REQ_EXPORT_SAVE)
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
                    setGameDirValue(resolved)
                    persistPrefs()
                    runAssetVerification()
                } else {
                    statusText.text = "Selected URI: $uri (use Edit Path to enter POSIX path)"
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
            REQ_IMPORT_SAVE -> {
                statusText.text = importSaveFromUri(uri)
            }
            REQ_EXPORT_SAVE -> {
                statusText.text = exportSaveToUri(uri)
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        ensureBundledDriversExtracted()
        buildGamepadUi()
        loadPrefs()
        val autoLaunchRequested = applyIntentOverrides(intent)
        nativeSetGlyphLayout(glyphLayoutSpinner.selectedItemPosition)
        nativeSetRumbleEnabled(rumbleCheck.isChecked)

        inputManager = getSystemService(Context.INPUT_SERVICE) as? InputManager
        inputManager?.registerInputDeviceListener(this, null)
        refreshConnectedPads()
        registerBackCallbackIfSupported()
        updateStoragePermissionBanner()
        refreshContentSummary()
        launchButton.requestFocus()
        if (autoLaunchRequested) {
            surfaceView.postDelayed({
                if (!gameRunning && !stoppingInProgress) {
                    onLaunchClicked()
                }
            }, 800L)
        }
    }

    private fun registerBackCallbackIfSupported() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            val cb = OnBackInvokedCallback {
                handleBackNavigationAction()
            }
            backCallback = cb
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT, cb
            )
        }
    }

    private fun handleBackNavigationAction() {
        if (gameRunning && launcherOverlayVisible) {
            launcherOverlayVisible = false
            setGameFullscreenMode(true)
            return
        }
        if (gameRunning && !launcherOverlayVisible) {
            val now = SystemClock.uptimeMillis()
            if (now - lastBackPressMs <= 600L) {
                lastBackPressMs = 0L
                showLauncherOverlay()
            } else {
                lastBackPressMs = now
            }
            return
        }
        // In launcher idle state, move focus to Launch rather than accidentally closing app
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

    override fun onPause() {
        releaseHeldControls()
        nativeSetAppPaused(true)
        window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        super.onPause()
    }

    override fun onResume() {
        super.onResume()
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        nativeSetAppPaused(false)
        updateStoragePermissionBanner()
        refreshConnectedPads()
        if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (!hasFocus) {
            releaseHeldControls()
        } else if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
        }
    }

    override fun onDestroy() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback?.let { onBackInvokedDispatcher.unregisterOnBackInvokedCallback(it) }
            backCallback = null
        }
        inputManager?.unregisterInputDeviceListener(this)
        releaseHeldControls()
        nativeStopGame(true)
        gameRunning = false
        super.onDestroy()
    }

    override fun onInputDeviceAdded(deviceId: Int) {
        refreshConnectedPads()
    }

    override fun onInputDeviceRemoved(deviceId: Int) {
        refreshConnectedPads()
    }

    override fun onInputDeviceChanged(deviceId: Int) {
        refreshConnectedPads()
    }

    private fun queryRetroidRetroFirmwareMode(): Boolean {
        return try {
            val cls = Class.forName("android.os.SystemProperties")
            val get = cls.getMethod("get", String::class.java, String::class.java)
            val v = get.invoke(null, "persist.sys.gamepad.type", "") as? String
            v?.trim() == "0"
        } catch (_: Exception) {
            false
        }
    }

    private fun isRetroidControllerDevice(dev: InputDevice?): Boolean {
        if (dev == null) return false
        val name = dev.name ?: ""
        return dev.vendorId == 0x2022 ||
            name.contains("Retroid Pocket", ignoreCase = true) ||
            (!dev.isExternal && Build.MODEL.contains("Retroid", ignoreCase = true))
    }

    private fun refreshConnectedPads() {
        retroidRetroFirmwareMode = queryRetroidRetroFirmwareMode()
        val prev0 = padStates[0].deviceId
        val prev1 = padStates[1].deviceId

        val padDevices = mutableListOf<InputDevice>()
        for (id in InputDevice.getDeviceIds()) {
            val dev = InputDevice.getDevice(id) ?: continue
            if (dev.isVirtual) continue
            val src = dev.sources
            val isPad = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
                ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            if (isPad) {
                padDevices.add(dev)
            }
        }

        // Slot 0 prefers internal/built-in handheld controls; Slot 1 gets first external BT/USB controller.
        val internal = padDevices.firstOrNull { !it.isExternal }
        val externals = padDevices.filter { it.isExternal }
        val slot0Dev = internal ?: externals.getOrNull(0)
        val slot1Dev = if (internal != null) externals.getOrNull(0) else externals.getOrNull(1)

        val new0 = slot0Dev?.id ?: -1
        val new1 = slot1Dev?.id ?: -1

        if (prev0 != new0) {
            if (prev0 != -1) clearPadSlotInputs(0)
            padStates[0].deviceId = new0
        }
        if (prev1 != new1) {
            if (prev1 != -1) clearPadSlotInputs(1)
            padStates[1].deviceId = new1
        }

        nativeSetPadConnected(0, new0 != -1 || padDevices.isEmpty())
        nativeSetPadConnected(1, new1 != -1)

        slotIsRetroidController[0] = isRetroidControllerDevice(slot0Dev)
        slotIsRetroidController[1] = isRetroidControllerDevice(slot1Dev)

        if (::padStatusText.isInitialized) {
            val p1Name = slot0Dev?.name ?: "Built-in Fallback"
            val p2Name = slot1Dev?.name ?: "Disconnected"
            val fwTag = if (slotIsRetroidController[0]) {
                if (retroidRetroFirmwareMode) " [FW: Retro]" else " [FW: Xbox]"
            } else {
                ""
            }
            padStatusText.text = "P1: $p1Name$fwTag | P2: $p2Name"
        }
    }

    private fun resolvePadSlot(deviceId: Int): Int {
        if (deviceId == padStates[0].deviceId) return 0
        if (deviceId == padStates[1].deviceId) return 1
        refreshConnectedPads()
        if (deviceId == padStates[1].deviceId) return 1
        return 0
    }

    // Called from JNI on Android rumble events (VibratorManager / Vibrator fallback)
    @Suppress("unused", "DEPRECATION")
    fun onNativeRumble(padIdx: Int, lowFreq: Int, highFreq: Int, durationMs: Int) {
        if (!::rumbleCheck.isInitialized || !rumbleCheck.isChecked) return
        val clampedMs = durationMs.coerceIn(10, 1500).toLong()
        val strength = maxOf(lowFreq, highFreq).coerceIn(0, 65535)
        if (strength <= 0) return
        val amp = ((strength * 255) / 65535).coerceIn(1, 255)

        val effect = VibrationEffect.createOneShot(clampedMs, amp)
        val targetDevId = padStates.getOrNull(padIdx)?.deviceId ?: -1

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val dev = if (targetDevId != -1) InputDevice.getDevice(targetDevId) else null
            val devVib = dev?.vibratorManager?.defaultVibrator
            if (devVib != null && devVib.hasVibrator()) {
                devVib.vibrate(effect)
                return
            }
            if (padIdx == 0) {
                val vm = getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
                val sysVib = vm?.defaultVibrator
                if (sysVib != null && sysVib.hasVibrator()) {
                    sysVib.vibrate(effect)
                }
            }
        } else if (padIdx == 0) {
            val vib = getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
            if (vib != null && vib.hasVibrator()) {
                vib.vibrate(effect)
            }
        }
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

        // Launcher / overlay gamepad navigation ergonomics
        if (!gameRunning || launcherOverlayVisible) {
            if (action == KeyEvent.ACTION_DOWN || action == KeyEvent.ACTION_UP) {
                if (keyCode == KeyEvent.KEYCODE_BUTTON_B) {
                    if (action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                        handleBackNavigationAction()
                    }
                    return true
                }
                if (keyCode == KeyEvent.KEYCODE_BACK) {
                    if (action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                        handleBackNavigationAction()
                    }
                    return true
                }
                if (keyCode == KeyEvent.KEYCODE_BUTTON_A) {
                    val mapped = KeyEvent(
                        event.downTime, event.eventTime, action,
                        KeyEvent.KEYCODE_DPAD_CENTER, event.repeatCount, event.metaState,
                        event.deviceId, event.scanCode, event.flags, event.source
                    )
                    return super.dispatchKeyEvent(mapped)
                }
                if (action == KeyEvent.ACTION_DOWN && keyCode == KeyEvent.KEYCODE_BUTTON_L1) {
                    launcherScroll.pageScroll(View.FOCUS_UP)
                    return true
                }
                if (action == KeyEvent.ACTION_DOWN && keyCode == KeyEvent.KEYCODE_BUTTON_R1) {
                    launcherScroll.pageScroll(View.FOCUS_DOWN)
                    return true
                }
            }
            return super.dispatchKeyEvent(event)
        }

        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) {
            return super.dispatchKeyEvent(event)
        }
        val isDown = (action == KeyEvent.ACTION_DOWN)

        // Double-press BACK within 600ms toggles launcher overlay cleanly
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            if (isDown && event.repeatCount == 0) {
                handleBackNavigationAction()
            }
            return true
        }

        val src = event.source
        val isGamepadSource = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
            ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
        val slot = resolvePadSlot(event.deviceId)
        val st = padStates[slot]

        // Suppress Android key-repeat spam for held gamepad/keyboard inputs
        if (isDown && event.repeatCount > 0) {
            if (mapGamepadButton(keyCode, slot) >= 0 || (isGamepadSource && isDpadKey(keyCode)) || mapAndroidKeyToDik(keyCode) != 0) {
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        val btnIdx = mapGamepadButton(keyCode, slot)
        if (btnIdx >= 0) {
            if (keyCode == KeyEvent.KEYCODE_BUTTON_SELECT) st.selectHeld = isDown
            if (keyCode == KeyEvent.KEYCODE_BUTTON_START) st.startHeld = isDown

            if (slot == 0 && isDown && st.selectHeld && st.startHeld) {
                showLauncherOverlay()
                return true
            }

            nativeOnPadButton(slot, btnIdx, isDown)
            if (keyCode == KeyEvent.KEYCODE_BUTTON_L2) {
                st.digitalL2Down = isDown
                nativeOnPadAxis(slot, 4, if (isDown) 1.0f else 0.0f)
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_R2) {
                st.digitalR2Down = isDown
                nativeOnPadAxis(slot, 5, if (isDown) 1.0f else 0.0f)
            }
            return true
        }

        if (isGamepadSource) {
            when (keyCode) {
                KeyEvent.KEYCODE_DPAD_UP -> {
                    st.dpadUp = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_RIGHT -> {
                    st.dpadRight = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_DOWN -> {
                    st.dpadDown = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_LEFT -> {
                    st.dpadLeft = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_CENTER -> {
                    nativeOnPadButton(slot, 0, isDown); return true
                }
            }
        }

        // External USB/Bluetooth keyboard passthrough -> DIK_* scancodes
        val dik = mapAndroidKeyToDik(keyCode)
        if (dik != 0) {
            if (isDown) heldDikKeys.add(dik) else heldDikKeys.remove(dik)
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

        val slot = resolvePadSlot(event.deviceId)
        val st = padStates[slot]

        val lx = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_X))
        val ly = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_Y))
        val rx = filterNoiseFloor(pickDominantAxis(
            event.getAxisValue(MotionEvent.AXIS_Z),
            event.getAxisValue(MotionEvent.AXIS_RX)
        ))
        val ry = filterNoiseFloor(pickDominantAxis(
            event.getAxisValue(MotionEvent.AXIS_RZ),
            event.getAxisValue(MotionEvent.AXIS_RY)
        ))

        // Contract B axes: 0=LX, 1=LY, 2=RX, 3=RY, 4=LT(0..1), 5=RT(0..1)
        nativeOnPadAxis(slot, 0, lx)
        nativeOnPadAxis(slot, 1, ly)
        nativeOnPadAxis(slot, 2, rx)
        nativeOnPadAxis(slot, 3, ry)

        val lTrig = maxOf(
            event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
            event.getAxisValue(MotionEvent.AXIS_BRAKE)
        ).coerceIn(0.0f, 1.0f)
        val rTrig = maxOf(
            event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
            event.getAxisValue(MotionEvent.AXIS_GAS)
        ).coerceIn(0.0f, 1.0f)

        if (!st.digitalL2Down) {
            nativeOnPadAxis(slot, 4, if (lTrig < 0.03f) 0.0f else lTrig)
        }
        if (!st.digitalR2Down) {
            nativeOnPadAxis(slot, 5, if (rTrig < 0.03f) 0.0f else rTrig)
        }

        val l2Now = if (st.analogL2Down) (lTrig > 0.15f) else (lTrig > 0.25f)
        val r2Now = if (st.analogR2Down) (rTrig > 0.15f) else (rTrig > 0.25f)
        if (l2Now != st.analogL2Down) {
            st.analogL2Down = l2Now
            nativeOnPadButton(slot, 10, l2Now)
        }
        if (r2Now != st.analogR2Down) {
            st.analogR2Down = r2Now
            nativeOnPadButton(slot, 11, r2Now)
        }

        val hx = event.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
        st.hatLeft = hx < -0.5f
        st.hatRight = hx > 0.5f
        st.hatUp = hy < -0.5f
        st.hatDown = hy > 0.5f
        updateGamepadPov(slot)

        return true
    }

    // Matches DW8 Launch.exe built-in "Controller (XBOX 360 For Windows)" Profile 10 (0x00A60518)
    private fun mapGamepadButton(keyCode: Int, slot: Int = 0): Int {
        val userSwap = ::swapAbxyCheck.isInitialized && swapAbxyCheck.isChecked
        val hwRetroSwap = retroidRetroFirmwareMode && slotIsRetroidController.getOrElse(slot) { false }
        val swap = userSwap xor hwRetroSwap
        return when (keyCode) {
            KeyEvent.KEYCODE_BUTTON_A -> if (swap) 1 else 0
            KeyEvent.KEYCODE_BUTTON_B -> if (swap) 0 else 1
            KeyEvent.KEYCODE_BUTTON_X -> if (swap) 3 else 2
            KeyEvent.KEYCODE_BUTTON_Y -> if (swap) 2 else 3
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
        KeyEvent.KEYCODE_COMMA -> 0x33
        KeyEvent.KEYCODE_PERIOD -> 0x34
        KeyEvent.KEYCODE_SLASH -> 0x35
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
        KeyEvent.KEYCODE_NUMPAD_ENTER -> 0x9C
        KeyEvent.KEYCODE_CTRL_RIGHT -> 0x9D
        KeyEvent.KEYCODE_ALT_RIGHT -> 0xB8
        KeyEvent.KEYCODE_MOVE_HOME -> 0xC7
        KeyEvent.KEYCODE_DPAD_UP -> 0xC8
        KeyEvent.KEYCODE_PAGE_UP -> 0xC9
        KeyEvent.KEYCODE_DPAD_LEFT -> 0xCB
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0xCD
        KeyEvent.KEYCODE_MOVE_END -> 0xCF
        KeyEvent.KEYCODE_DPAD_DOWN -> 0xD0
        KeyEvent.KEYCODE_PAGE_DOWN -> 0xD1
        KeyEvent.KEYCODE_INSERT -> 0xD2
        KeyEvent.KEYCODE_FORWARD_DEL -> 0xD3
        KeyEvent.KEYCODE_DPAD_CENTER -> 0x1C
        else -> 0
    }

    private fun pickDominantAxis(primary: Float, secondary: Float): Float =
        if (abs(primary) >= abs(secondary)) primary else secondary

    private fun filterNoiseFloor(raw: Float): Float {
        if (abs(raw) < 0.03f) return 0.0f
        return raw.coerceIn(-1.0f, 1.0f)
    }

    private fun updateGamepadPov(slot: Int) {
        val st = padStates[slot]
        val up = st.dpadUp || st.hatUp
        val right = st.dpadRight || st.hatRight
        val down = st.dpadDown || st.hatDown
        val left = st.dpadLeft || st.hatLeft
        val pov = when {
            up && right -> 4500
            down && right -> 13500
            down && left -> 22500
            up && left -> 31500
            up -> 0
            right -> 9000
            down -> 18000
            left -> 27000
            else -> -1
        }
        if (pov != st.lastPov) {
            st.lastPov = pov
            nativeOnPadPov(slot, pov)
        }
    }

    private fun clearPadSlotInputs(slot: Int) {
        for (b in 0..11) {
            nativeOnPadButton(slot, b, false)
        }
        for (a in 0..5) {
            nativeOnPadAxis(slot, a, 0.0f)
        }
        nativeOnPadPov(slot, -1)
        padStates[slot].resetState()
    }

    private fun releaseHeldControls() {
        clearPadSlotInputs(0)
        clearPadSlotInputs(1)
        for (dik in heldDikKeys.toList()) {
            nativeOnKey(dik, false)
        }
        heldDikKeys.clear()
    }

    private fun showLauncherOverlay() {
        launcherOverlayVisible = true
        releaseHeldControls()
        statusText.text = "Paused UI (B / BACK to resume) — ${nativeGetRuntimeStatus()}"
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

            val lp = window.attributes
            lp.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            window.attributes = lp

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
            applyEdgeGestureExclusion(true)
        } else {
            applyEdgeGestureExclusion(false)
            launcherScroll.visibility = View.VISIBLE
            launchButton.visibility = View.VISIBLE
            saveOnlyButton.visibility = View.VISIBLE
            stopButton.visibility = if (gameRunning) View.VISIBLE else View.GONE
            launchButton.text = if (gameRunning) "RESUME GAME  [BACK / B]" else "LAUNCH GAME  [START]"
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
            updateActionButtonsEnabled()
            launchButton.requestFocus()
        }
    }

    private fun applyEdgeGestureExclusion(enable: Boolean) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        rootLayout.post {
            if (!enable) {
                rootLayout.systemGestureExclusionRects = emptyList()
                return@post
            }
            val w = rootLayout.width
            val h = rootLayout.height
            if (w <= 0 || h <= 0) return@post
            val stripW = dp(32)
            val maxStripH = dp(190).coerceAtMost(h)
            val top = ((h - maxStripH) / 2).coerceAtLeast(0)
            val bottom = (top + maxStripH).coerceAtMost(h)
            rootLayout.systemGestureExclusionRects = listOf(
                Rect(0, top, stripW, bottom),
                Rect((w - stripW).coerceAtLeast(0), top, w, bottom)
            )
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        activeSurface = holder.surface
        activeSurfaceW = holder.surfaceFrame.width()
        activeSurfaceH = holder.surfaceFrame.height()
        nativeSetSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        // Deduplicate redundant surfaceChanged right after surfaceCreated or overlay padding toggle
        if (holder.surface === activeSurface && width == activeSurfaceW && height == activeSurfaceH) {
            return
        }
        if (holder.surface === activeSurface && activeSurfaceW > 0 && activeSurfaceH > 0) {
            activeSurfaceW = width
            activeSurfaceH = height
            return
        }
        activeSurface = holder.surface
        activeSurfaceW = width
        activeSurfaceH = height
        nativeSetSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        activeSurface = null
        activeSurfaceW = 0
        activeSurfaceH = 0
        nativeSetSurface(null)
    }

    private fun buildGamepadUi() {
        rootLayout = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            fitsSystemWindows = true
            setBackgroundColor(Color.parseColor("#10141B"))
            setPadding(dp(16), dp(12), dp(16), dp(12))
        }

        // Right pane ids needed early for explicit nextFocusLeft / nextFocusRight
        val launchId = View.generateViewId()
        val graphicsProfileId = View.generateViewId()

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
            text = "Status: Ready (D-Pad/L1/R1 navigate, A select, START launch)"
            setTextColor(Color.parseColor("#8CD4FF"))
            textSize = 13f
            setPadding(0, dp(4), 0, dp(4))
        }
        form.addView(statusText)

        contentStatusText = TextView(this).apply {
            text = "Content: inspecting..."
            setTextColor(Color.parseColor("#A5D6A7"))
            textSize = 12f
            setPadding(0, 0, 0, dp(8))
        }
        form.addView(contentStatusText)

        // --- Section 1: BYOG Game Data ---
        form.addView(makeSectionHeader("1. BYOG Game Data Directory (Internal or TF/SD Card)"))
        gameDirText = TextView(this).apply {
            text = DEFAULT_GAME_DIR
            setTextColor(Color.WHITE)
            textSize = 13f
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.MIDDLE
            isFocusable = true
            isClickable = true
            background = makeFocusableCardBg()
            setPadding(dp(10), dp(8), dp(10), dp(8))
            setOnClickListener { showEditGamePathDialog() }
        }
        form.addView(gameDirText)

        val dirBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(6), 0, dp(6))
        }
        dirBtnRow.addView(makeButton("Browse Folder") {
            launchFolderPicker()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(6)
        })
        dirBtnRow.addView(makeButton("Edit Path") {
            showEditGamePathDialog()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.9f).apply {
            marginEnd = dp(6)
        })
        dirBtnRow.addView(makeButton("Verify Assets") {
            persistPrefs()
            runAssetVerification()
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(dirBtnRow)

        grantStorageButton = makeButton("Grant All Files Access (Required for Android 11+ / SD Card)") {
            requestExternalStorageAccess()
        }.apply {
            visibility = View.GONE
        }
        form.addView(grantStorageButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply {
            bottomMargin = dp(6)
        })

        // --- Section 2: Mesa Turnip Driver & Power Policy ---
        form.addView(makeSectionHeader("2. Adreno 740 Vulkan / Mesa Turnip & Power"))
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
        btnInitDriver = makeButton("Init / Test Driver") {
            persistPrefs()
            runDriverInit()
        }
        drvBtnRow.addView(btnInitDriver, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(drvBtnRow)

        gpuPowerSpinner = makeSpinner(GPU_POWER_LABELS)
        tuDebugSpinner = makeSpinner(TU_DEBUG_LABELS)
        dxvkHudSpinner = makeSpinner(DXVK_HUD_LABELS)
        form.addView(makeLabeledRow("GPU Power Policy", gpuPowerSpinner))
        form.addView(makeLabeledRow("TU_DEBUG", tuDebugSpinner))
        form.addView(makeLabeledRow("DXVK_HUD", dxvkHudSpinner))

        // --- Section 3: RP6 Controls & Glyph Layout ---
        form.addView(makeSectionHeader("3. RP6 Controls, Glyphs & 2P Gamepad"))
        glyphLayoutSpinner = makeSpinner(GLYPH_LAYOUT_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    nativeSetGlyphLayout(pos)
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        swapAbxyCheck = makeCheckBox("Swap Physical A<->B / X<->Y Input Mapping", false)
        rumbleCheck = makeCheckBox("Enable Force-Feedback Rumble / Haptics", true).apply {
            setOnCheckedChangeListener { _, checked -> nativeSetRumbleEnabled(checked) }
        }
        padStatusText = TextView(this).apply {
            text = "P1: Built-in | P2: Disconnected"
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 12f
            setPadding(0, dp(4), 0, dp(2))
        }
        form.addView(makeLabeledRow("Button Glyph Layout", glyphLayoutSpinner))
        form.addView(swapAbxyCheck)
        form.addView(rumbleCheck)
        form.addView(padStatusText)

        // --- Section 4: Simplified Graphics Profile + Collapsible 14 Registry Keys ---
        form.addView(makeSectionHeader("4. 画面模式 (RP6 画质与帧率)"))
        graphicsProfileSpinner = makeSpinner(GRAPHICS_PROFILE_LABELS).apply { id = graphicsProfileId }
        graphicsProfileSummary = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#A5D6A7"))
            textSize = 12f
            setPadding(0, dp(2), 0, dp(6))
        }
        form.addView(makeLabeledRow("画面档位", graphicsProfileSpinner))
        form.addView(graphicsProfileSummary)

        advancedGraphicsContainer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        resSpinner = makeSpinner(RESOLUTION_LABELS)
        windowModeCheck = makeCheckBox("WindowMode (checked = Windowed, unchecked = Fullscreen)", false)
        vsyncSpinner = makeSpinner(VSYNC_LABELS)
        filterSpinner = makeSpinner(FILTER_LABELS)
        presetSpinner = makeSpinner(PRESET_LABELS)
        charSpinner = makeSpinner(CHAR_LABELS)
        fogSpinner = makeSpinner(FOG_LABELS)
        lodSpinner = makeSpinner(LEVEL3_LABELS)
        texSpinner = makeSpinner(LEVEL3_LABELS)
        shadowSpinner = makeSpinner(SHADOW_LABELS)
        shaderSpinner = makeSpinner(LEVEL3_LABELS)
        postEffectSpinner = makeSpinner(POST_EFFECT_LABELS)
        movieSpinner = makeSpinner(MOVIE_LABELS)
        langSpinner = makeSpinner(LANGUAGE_LABELS)

        advancedGraphicsContainer.addView(makeLabeledRow("Resolution", resSpinner))
        advancedGraphicsContainer.addView(windowModeCheck)
        advancedGraphicsContainer.addView(makeLabeledRow("Vsync / Frame Rate", vsyncSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Filter", filterSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Quality Preset (Setting)", presetSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Character Density", charSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Fog", fogSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("LOD / Draw Distance", lodSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Texture Quality", texSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Shadow Quality", shadowSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Shader Quality", shaderSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("PostEffect", postEffectSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("MovieMode", movieSpinner))
        advancedGraphicsContainer.addView(makeLabeledRow("Language", langSpinner))
        form.addView(advancedGraphicsContainer)

        graphicsProfileSpinner.onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                if (!syncingPreset) {
                    applyGraphicsProfile(pos)
                }
            }
            override fun onNothingSelected(p: AdapterView<*>?) {}
        }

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
        listOf(charSpinner, fogSpinner, lodSpinner, texSpinner, shadowSpinner, shaderSpinner, postEffectSpinner)
            .forEach { it.onItemSelectedListener = detailCustomListener }

        // --- Section 5: Sound Setting (0..15) ---
        form.addView(makeSectionHeader("5. Sound Setting (0..15)"))
        val (bgmRow, bgmSb, bgmTv) = makeVolumeSlider("BgmVolume", 15)
        val (seRow, seSb, seTv) = makeVolumeSlider("SeVolume", 15)
        val (voiceRow, voiceSb, voiceTv) = makeVolumeSlider("VoiceVolume", 15)
        bgmSeek = bgmSb; bgmValText = bgmTv
        seSeek = seSb; seValText = seTv
        voiceSeek = voiceSb; voiceValText = voiceTv
        form.addView(bgmRow)
        form.addView(seRow)
        form.addView(voiceRow)

        // --- Section 6: PC Save Import / Export ---
        form.addView(makeSectionHeader("6. Save Data (PC <-> RP6 save.dat)"))
        val saveBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(8))
        }
        importSaveButton = makeButton("Import PC Save") {
            launchImportSavePicker()
        }
        exportSaveButton = makeButton("Export Save") {
            launchExportSavePicker()
        }
        saveBtnRow.addView(importSaveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(8)
        })
        saveBtnRow.addView(exportSaveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(saveBtnRow)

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
            isFocusable = false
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
            id = launchId
            textSize = 16f
            setPadding(dp(16), dp(14), dp(16), dp(14))
            nextFocusLeftId = graphicsProfileId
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
        }.apply {
            nextFocusLeftId = graphicsProfileId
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
            nextFocusLeftId = graphicsProfileId
        }
        rightPane.addView(stopButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ))

        rootLayout.addView(rightPane)
        setContentView(rootLayout)
    }

    private fun setGameDirValue(path: String) {
        currentGameDir = path.trim().ifEmpty { DEFAULT_GAME_DIR }
        gameDirText.text = currentGameDir
        updateStoragePermissionBanner()
        refreshContentSummary()
    }

    private fun showEditGamePathDialog() {
        val input = EditText(this).apply {
            setText(currentGameDir)
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#1A222E"))
            setPadding(dp(12), dp(10), dp(12), dp(10))
        }
        AlertDialog.Builder(this)
            .setTitle("DW8 Game Directory Path")
            .setView(input)
            .setPositiveButton("Apply") { _, _ ->
                setGameDirValue(input.text.toString())
                persistPrefs()
                runAssetVerification()
            }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun applyMasterPresetToDetailSpinners(preset: Int) {
        syncingPreset = true
        when (preset) {
            0 -> { // High (0 = highest in Launch.exe 0x009BD860 / 0x009CA760)
                charSpinner.setSelection(0); fogSpinner.setSelection(0); lodSpinner.setSelection(0)
                texSpinner.setSelection(0); shadowSpinner.setSelection(0); shaderSpinner.setSelection(0)
                postEffectSpinner.setSelection(0)
            }
            1 -> { // Medium (Default)
                charSpinner.setSelection(1); fogSpinner.setSelection(1); lodSpinner.setSelection(1)
                texSpinner.setSelection(1); shadowSpinner.setSelection(0); shaderSpinner.setSelection(1)
                postEffectSpinner.setSelection(1)
            }
            2 -> { // Low
                charSpinner.setSelection(2); fogSpinner.setSelection(2); lodSpinner.setSelection(2)
                texSpinner.setSelection(2); shadowSpinner.setSelection(1); shaderSpinner.setSelection(2)
                postEffectSpinner.setSelection(2)
            }
        }
        syncingPreset = false
    }

    private fun applyGraphicsProfile(profile: Int) {
        val prevSync = syncingPreset
        syncingPreset = true
        when (profile) {
            0 -> {
                // RP6 Sweet-Spot True High (verified live in Bo Wang Po outdoor DLC: 46.77-61.54 FPS, avg 57.06 FPS)
                resSpinner.setSelection(7) // 1600x900
                windowModeCheck.isChecked = false
                vsyncSpinner.setSelection(1) // 60 FPS
                filterSpinner.setSelection(0) // Anisotropic 16x
                presetSpinner.setSelection(3) // Custom explicit values
                charSpinner.setSelection(1) // 100 visible troops (balanced CPU draw-call load)
                fogSpinner.setSelection(1) // Far view distance (0.50x)
                lodSpinner.setSelection(0) // High-poly character & soldier meshes
                texSpinner.setSelection(0) // Full-res textures (+0 mip skip)
                shadowSpinner.setSelection(0) // Dynamic Shadows On
                shaderSpinner.setSelection(0) // High Shader
                postEffectSpinner.setSelection(2) // Off (zero DoF blur & zero RT stall -> 57+ FPS avg)
                movieSpinner.setSelection(0)
                langSpinner.setSelection(1)
                advancedGraphicsContainer.visibility = View.GONE
                graphicsProfileSummary.text = "当前参数：1600x900 · 真高建模/全高清贴图/动态阴影/16x过滤 · 实测 47~60 FPS(均57)"
            }
            1 -> {
                resSpinner.setSelection(3) // 1280x720
                windowModeCheck.isChecked = false
                vsyncSpinner.setSelection(1)
                filterSpinner.setSelection(0) // Anisotropic 16x
                presetSpinner.setSelection(3)
                charSpinner.setSelection(1) // 100 troops
                fogSpinner.setSelection(1) // Far
                lodSpinner.setSelection(0) // Keep crisp High-poly soldier models
                texSpinner.setSelection(0) // Keep full-res textures
                shadowSpinner.setSelection(1) // Shadows Off for max headroom
                shaderSpinner.setSelection(1) // Medium Shader
                postEffectSpinner.setSelection(2) // PostEffect Off
                movieSpinner.setSelection(0)
                langSpinner.setSelection(1)
                advancedGraphicsContainer.visibility = View.GONE
                graphicsProfileSummary.text = "当前参数：1280x720 · 高精建模贴图 + 16x各向异性 · 关闭阴影 · 锁定 60 FPS"
            }
            2 -> {
                resSpinner.setSelection(9) // 1920x1080
                windowModeCheck.isChecked = false
                vsyncSpinner.setSelection(1)
                filterSpinner.setSelection(0) // Anisotropic 16x
                presetSpinner.setSelection(3) // Custom (sharp 1080p without heavy DoF RT blur)
                charSpinner.setSelection(0) // Most (150)
                fogSpinner.setSelection(0) // Farthest
                lodSpinner.setSelection(0) // High-poly models
                texSpinner.setSelection(0) // Full-res textures
                shadowSpinner.setSelection(0) // Dynamic Shadows On
                shaderSpinner.setSelection(0) // High Shader
                postEffectSpinner.setSelection(2) // Off (razor-sharp 1080p edges)
                movieSpinner.setSelection(0)
                langSpinner.setSelection(1)
                advancedGraphicsContainer.visibility = View.GONE
                graphicsProfileSummary.text = "当前参数：1920x1080 (RP6 原生点对点) · 真高建模/全高清贴图/阴影/着色/16x过滤"
            }
            else -> {
                advancedGraphicsContainer.visibility = View.VISIBLE
                graphicsProfileSummary.text = "已展开 14 项底层画质参数（注意：DW8 底层 0=最高画质, 1=中, 2=低）"
            }
        }
        syncingPreset = prevSync
    }

    private fun applyIntentOverrides(launchIntent: Intent?): Boolean {
        if (launchIntent == null) return false
        var changed = false
        if (launchIntent.hasExtra("dxvkHud")) {
            dxvkHudSpinner.setSelection(launchIntent.getIntExtra("dxvkHud", 0).coerceIn(0, DXVK_HUD_LABELS.lastIndex))
            changed = true
        }
        if (launchIntent.hasExtra("gpuPowerMode")) {
            gpuPowerSpinner.setSelection(launchIntent.getIntExtra("gpuPowerMode", 0).coerceIn(0, GPU_POWER_LABELS.lastIndex))
            changed = true
        }
        if (launchIntent.hasExtra("graphicsProfile")) {
            val gp = launchIntent.getIntExtra("graphicsProfile", 0).coerceIn(0, 3)
            val prevSync = syncingPreset
            syncingPreset = true
            graphicsProfileSpinner.setSelection(gp)
            syncingPreset = prevSync
            applyGraphicsProfile(gp)
            changed = true
        }
        val fineKeys = arrayOf("Resolution", "Filter", "Shadow", "PostEffect", "Character", "Fog", "LOD", "Texture", "Shader")
        if (fineKeys.any { launchIntent.hasExtra(it) }) {
            val prevSync = syncingPreset
            syncingPreset = true
            if (launchIntent.hasExtra("Resolution")) {
                resSpinner.setSelection(launchIntent.getIntExtra("Resolution", resSpinner.selectedItemPosition).coerceIn(0, RESOLUTION_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("Filter")) {
                filterSpinner.setSelection(launchIntent.getIntExtra("Filter", filterSpinner.selectedItemPosition).coerceIn(0, FILTER_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("Shadow")) {
                shadowSpinner.setSelection(launchIntent.getIntExtra("Shadow", shadowSpinner.selectedItemPosition).coerceIn(0, SHADOW_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("PostEffect")) {
                postEffectSpinner.setSelection(launchIntent.getIntExtra("PostEffect", postEffectSpinner.selectedItemPosition).coerceIn(0, POST_EFFECT_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("Character")) {
                charSpinner.setSelection(launchIntent.getIntExtra("Character", charSpinner.selectedItemPosition).coerceIn(0, CHAR_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("Fog")) {
                fogSpinner.setSelection(launchIntent.getIntExtra("Fog", fogSpinner.selectedItemPosition).coerceIn(0, FOG_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("LOD")) {
                lodSpinner.setSelection(launchIntent.getIntExtra("LOD", lodSpinner.selectedItemPosition).coerceIn(0, LEVEL3_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("Texture")) {
                texSpinner.setSelection(launchIntent.getIntExtra("Texture", texSpinner.selectedItemPosition).coerceIn(0, LEVEL3_LABELS.lastIndex))
            }
            if (launchIntent.hasExtra("Shader")) {
                shaderSpinner.setSelection(launchIntent.getIntExtra("Shader", shaderSpinner.selectedItemPosition).coerceIn(0, LEVEL3_LABELS.lastIndex))
            }
            presetSpinner.setSelection(3)
            graphicsProfileSpinner.setSelection(3)
            syncingPreset = prevSync
            applyGraphicsProfile(3)
            changed = true
        }
        if (changed) {
            persistPrefs()
        }
        return launchIntent.getBooleanExtra("autoLaunch", false)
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

    private fun updateActionButtonsEnabled() {
        val idle = !gameRunning && !stoppingInProgress
        btnInitDriver.isEnabled = idle
        btnInitDriver.alpha = if (idle) 1.0f else 0.5f
        importSaveButton.isEnabled = idle
        importSaveButton.alpha = if (idle) 1.0f else 0.5f
        exportSaveButton.isEnabled = idle
        exportSaveButton.alpha = if (idle) 1.0f else 0.5f
    }

    private fun runDriverInit(): String {
        if (gameRunning || stoppingInProgress || nativeIsGameRunning()) {
            val msg = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running"
            statusText.text = msg
            return msg
        }
        val (useCustom, zipPath) = resolveSelectedDriverZip()
        val tuDebug = if (tuDebugSpinner.selectedItemPosition == 0) "" else TU_DEBUG_LABELS[tuDebugSpinner.selectedItemPosition]
        val dxvkHud = if (dxvkHudSpinner.selectedItemPosition == 0) "" else DXVK_HUD_LABELS[dxvkHudSpinner.selectedItemPosition]
        val res = nativeInitDriver(
            applicationInfo.nativeLibraryDir,
            filesDir.absolutePath,
            cacheDir.absolutePath,
            zipPath,
            useCustom,
            gpuPowerSpinner.selectedItemPosition,
            tuDebug,
            dxvkHud
        )
        statusText.text = res
        return res
    }

    private fun needsAllFilesAccess(gameDir: String): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return false
        if (Environment.isExternalStorageManager()) return false
        return gameDir.startsWith("/storage/") || gameDir.startsWith("/sdcard")
    }

    private fun updateStoragePermissionBanner() {
        if (!::grantStorageButton.isInitialized) return
        grantStorageButton.visibility =
            if (needsAllFilesAccess(currentGameDir)) View.VISIBLE else View.GONE
    }

    private fun refreshContentSummary() {
        if (!::contentStatusText.isInitialized) return
        if (needsAllFilesAccess(currentGameDir)) {
            contentStatusText.text = "Content: Grant All Files Access to inspect $currentGameDir"
            return
        }
        contentStatusText.text = nativeInspectContent(currentGameDir)
    }

    private fun runAssetVerification(): String {
        val gameDir = currentGameDir
        if (needsAllFilesAccess(gameDir)) {
            updateStoragePermissionBanner()
            requestExternalStorageAccess()
            val msg = "PERMISSION: Grant 'All Files Access' for $gameDir, then retry"
            statusText.text = msg
            return msg
        }
        val res = nativeVerifyAssets(gameDir)
        statusText.text = res
        refreshContentSummary()
        return res
    }

    private fun applyNativeConfig(): Boolean {
        nativeSetGlyphLayout(glyphLayoutSpinner.selectedItemPosition)
        nativeSetRumbleEnabled(rumbleCheck.isChecked)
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

    private fun pollGameLifecycle() {
        if (!gameRunning) return
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            releaseHeldControls()
            updateActionButtonsEnabled()
            launchButton.isEnabled = true
            stopButton.isEnabled = true
            statusText.text = "Exited — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
            return
        }
        launchButton.postDelayed({ pollGameLifecycle() }, 500L)
    }

    private fun pollStopCompletion() {
        if (!stoppingInProgress) return
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            releaseHeldControls()
            launchButton.isEnabled = true
            stopButton.isEnabled = true
            updateActionButtonsEnabled()
            statusText.text = "Stopped — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
            return
        }
        launchButton.postDelayed({ pollStopCompletion() }, 100L)
    }

    private fun onLaunchClicked() {
        if (stoppingInProgress || (!gameRunning && nativeIsGameRunning())) {
            statusText.text = "Please wait: previous game session is still stopping..."
            return
        }
        if (gameRunning) {
            persistPrefs()
            nativeSetGlyphLayout(glyphLayoutSpinner.selectedItemPosition)
            nativeSetRumbleEnabled(rumbleCheck.isChecked)
            launcherOverlayVisible = false
            setGameFullscreenMode(true)
            return
        }
        persistPrefs()
        val gameDir = currentGameDir
        if (needsAllFilesAccess(gameDir)) {
            updateStoragePermissionBanner()
            requestExternalStorageAccess()
            statusText.text = "PERMISSION: Please grant All Files Access for $gameDir, then press Launch again"
            return
        }
        val assetCheck = nativeVerifyAssets(gameDir)
        refreshContentSummary()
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
        launcherOverlayVisible = false
        releaseHeldControls()
        setGameFullscreenMode(true)
        surfaceView.post {
            val started = nativeStartGame(gameDir, 0)
            if (started) {
                gameRunning = true
                updateActionButtonsEnabled()
                refreshConnectedPads()
                statusText.text = "Launched ($drvResult) — ${nativeGetRuntimeStatus()}"
                launchButton.postDelayed({ pollGameLifecycle() }, 500L)
            } else {
                launcherOverlayVisible = true
                setGameFullscreenMode(false)
                statusText.text = "Game is already running"
            }
        }
    }

    private fun onStopClicked() {
        nativeStopGame(false)
        releaseHeldControls()
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            launchButton.isEnabled = true
            stopButton.isEnabled = true
            updateActionButtonsEnabled()
            statusText.text = "Stopped — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
        } else {
            stoppingInProgress = true
            launchButton.isEnabled = false
            stopButton.isEnabled = false
            updateActionButtonsEnabled()
            launchButton.text = "STOPPING..."
            statusText.text = "Stopping game (flushing saves & caches)..."
            launchButton.postDelayed({ pollStopCompletion() }, 100L)
        }
    }

    private fun getInternalSaveFile(): File {
        val dir = File(filesDir, "dw8_docs/TecmoKoei/Shin Sangokumusou 7 TC/Savedata")
        return File(dir, "save.dat")
    }

    private fun importSaveFromUri(uri: Uri): String {
        return try {
            val dst = getInternalSaveFile()
            dst.parentFile?.mkdirs()
            val tmp = File(dst.parentFile, "save.dat.import.tmp")
            var total = 0L
            contentResolver.openInputStream(uri)?.use { input ->
                FileOutputStream(tmp).use { output ->
                    val buf = ByteArray(16384)
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        total += n
                        if (total > MAX_SAVE_BYTES) {
                            throw IllegalStateException("File exceeds 16 MiB save limit")
                        }
                        output.write(buf, 0, n)
                    }
                    output.fd.sync()
                }
            } ?: return "ERROR: Cannot open selected save file"

            if (total <= 0L) {
                tmp.delete()
                return "ERROR: Selected save.dat is empty"
            }
            if (dst.exists() && dst.length() > 0L) {
                val bak = File(dst.parentFile, "save.dat.bak")
                dst.copyTo(bak, overwrite = true)
            }
            if (!tmp.renameTo(dst)) {
                tmp.copyTo(dst, overwrite = true)
                tmp.delete()
            }
            "Imported save.dat ($total bytes, previous backed up to save.dat.bak)"
        } catch (e: Exception) {
            "ERROR importing save: ${e.message}"
        }
    }

    private fun exportSaveToUri(uri: Uri): String {
        return try {
            val src = getInternalSaveFile()
            if (!src.exists() || src.length() <= 0L) {
                return "No save.dat found at ${src.absolutePath}"
            }
            contentResolver.openOutputStream(uri)?.use { output ->
                FileInputStream(src).use { input ->
                    input.copyTo(output)
                }
                output.flush()
            } ?: return "ERROR: Cannot open destination URI"
            "Exported save.dat (${src.length()} bytes)"
        } catch (e: Exception) {
            "ERROR exporting save: ${e.message}"
        }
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
        val parts = docId.split(":", limit = 2)
        if (parts.isEmpty()) return null
        val volId = parts[0]
        val subPath = if (parts.size > 1) parts[1].trimStart('/') else ""
        if (volId.equals("primary", ignoreCase = true)) {
            val base = Environment.getExternalStorageDirectory().absolutePath
            return if (subPath.isEmpty()) base else "$base/$subPath"
        }
        // External TF/SD card volume (e.g. "1234-5678:DW8" -> "/storage/1234-5678/DW8")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val sm = getSystemService(Context.STORAGE_SERVICE) as? StorageManager
            sm?.storageVolumes?.forEach { vol ->
                val uuid = vol.uuid
                if (uuid != null && uuid.equals(volId, ignoreCase = true)) {
                    val dir = vol.directory?.absolutePath
                    if (!dir.isNullOrEmpty()) {
                        return if (subPath.isEmpty()) dir else "$dir/$subPath"
                    }
                }
            }
        }
        val directVol = File("/storage/$volId")
        if (directVol.exists() && directVol.isDirectory) {
            return if (subPath.isEmpty()) directVol.absolutePath else "${directVol.absolutePath}/$subPath"
        }
        return null
    }

    private fun requestExternalStorageAccess() {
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
            putString("gameDir", currentGameDir)
            putInt("driverProfile", driverSpinner.selectedItemPosition)
            putString("customDriverZipPath", customDriverZipPath)
            putInt("gpuPowerMode", gpuPowerSpinner.selectedItemPosition)
            putInt("tuDebug", tuDebugSpinner.selectedItemPosition)
            putInt("dxvkHud", dxvkHudSpinner.selectedItemPosition)
            putInt("glyphLayout", glyphLayoutSpinner.selectedItemPosition)
            putBoolean("swapAbxy", swapAbxyCheck.isChecked)
            putBoolean("rumbleEnabled", rumbleCheck.isChecked)
            putInt("graphicsProfile", graphicsProfileSpinner.selectedItemPosition)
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
        currentGameDir = p.getString("gameDir", DEFAULT_GAME_DIR) ?: DEFAULT_GAME_DIR
        gameDirText.text = currentGameDir
        driverSpinner.setSelection(p.getInt("driverProfile", 0))
        customDriverZipPath = p.getString("customDriverZipPath", "") ?: ""
        if (customDriverZipPath.isNotEmpty()) {
            customZipLabel.text = "Custom ZIP: ${File(customDriverZipPath).name}"
        }
        gpuPowerSpinner.setSelection(p.getInt("gpuPowerMode", 0))
        tuDebugSpinner.setSelection(p.getInt("tuDebug", 0))
        dxvkHudSpinner.setSelection(p.getInt("dxvkHud", 0))

        // Default RP6 physical glyph layout = 0 (Retro B/A/Y/X)
        glyphLayoutSpinner.setSelection(p.getInt("glyphLayout", 0))
        swapAbxyCheck.isChecked = p.getBoolean("swapAbxy", false)
        rumbleCheck.isChecked = p.getBoolean("rumbleEnabled", true)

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

        if (!p.getBoolean("rp6SweetSpotMigratedV5", false)) {
            driverSpinner.setSelection(0)
            gpuPowerSpinner.setSelection(0)
            tuDebugSpinner.setSelection(0)
            dxvkHudSpinner.setSelection(0)
            glyphLayoutSpinner.setSelection(0)
            swapAbxyCheck.isChecked = false
            rumbleCheck.isChecked = true
            graphicsProfileSpinner.setSelection(0)
            syncingPreset = false
            applyGraphicsProfile(0)
            p.edit().putBoolean("rp6SweetSpotMigratedV5", true).apply()
            persistPrefs()
        } else {
            val prof = p.getInt("graphicsProfile", 0).coerceIn(0, 3)
            graphicsProfileSpinner.setSelection(prof)
            syncingPreset = false
            applyGraphicsProfile(prof)
        }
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
