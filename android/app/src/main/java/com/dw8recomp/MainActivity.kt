package com.dw8recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.Rect
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.hardware.display.DisplayManager
import android.hardware.input.InputManager
import android.net.Uri
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.CombinedVibration
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.provider.Settings
import android.system.Os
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
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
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
 * Lenovo Legion Y700 Gen 5 (TB323FU, SM8850P Oryon 2+6, Adreno 840 Vulkan 1.4,
 * 3040x1904 @ 120 Hz, Android 16 / SDK 36) launcher & Musou tablet/gamepad host UI.
 */
class MainActivity : Activity(), SurfaceHolder.Callback, InputManager.InputDeviceListener {

    companion object {
        init {
            System.loadLibrary("c++_shared")
            System.loadLibrary("SDL2")
            System.loadLibrary("dw8recomp")
        }

        private const val PREFS_NAME = "dw8_recomp_y700_prefs"
        private const val DEFAULT_GAME_DIR = "/storage/emulated/0/DW8"
        private const val Y700_NATIVE_W = 3040
        private const val Y700_NATIVE_H = 1904
        private const val REQ_PICK_GAME_DIR = 1001
        private const val REQ_IMPORT_SAVE = 1003
        private const val REQ_EXPORT_SAVE = 1004
        private const val REQ_PICK_ARCHIVE_PACK = 1005
        private const val REQ_PICK_EXTRACT_DEST = 1006
        private const val MAX_SAVE_BYTES = 16L * 1024L * 1024L

        private val RESOLUTION_LABELS = arrayOf(
            "0: 640x480 (4:3)",
            "1: 800x600 (4:3)",
            "2: 1024x768 (4:3)",
            "3: 1280x720 (16:9)",
            "4: 1280x768 (5:3)",
            "5: 1280x960 (4:3)",
            "6: 1280x1024 (5:4)",
            "7: 1600x1000 (16:10)",
            "8: 1920x1200 (16:10)",
            "9: 2560x1600 (16:10)",
            "10: 3040x1904 (Y700 原生 16:10)"
        )

        private val GPU_POWER_LABELS = arrayOf(
            "0: Auto ADPF (120Hz 2:1 锁 60 FPS · 温控自动护航)",
            "1: Eco Balanced (长续航低温 · <5.5W 省电)",
            "2: Turbo 60 (高负载性能优先 · 温控保护仍生效)"
        )

        private val GLYPH_LAYOUT_LABELS = arrayOf(
            "0: Y700 平板触控提示 (自动随外接手柄切换 Xbox)",
            "1: Xbox 手柄提示 (A / B / X / Y)",
            "2: 原版 PC 图标 (LINKDATA)",
            "3: DualSense 手柄提示 (Cross/Circle/Square/Triangle)",
            "4: GameSir X5 Lite 手柄提示 (A/B/X/Y · Hall)"
        )

        private val GRAPHICS_PROFILE_LABELS = arrayOf(
            "0: Y700 原生 3K 60帧 (3040x1904 · 16:10 视口（待 Vert+） · 推荐)",
            "1: 长续航稳帧模式 (3040x1904 · 关闭景深/降兵数)",
            "2: 高级自定义 (展开 14 项底层参数...)"
        )
        private val VSYNC_LABELS = arrayOf("0: Off (60 FPS Paced)", "1: 60 FPS (120Hz 2:1 Lock)", "2: 30 FPS (VSync 2)")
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
            "0: 高 (光束+移动端单Pass景深+泛光)",
            "1: 标准锐利 (泛光·无景深模糊)",
            "2: 关 (Off)"
        )
        private val MOVIE_LABELS = arrayOf(
            "0: High (H*.bin -> M*.bin SD Fallback)",
            "1: Standard SD (M*.bin)",
            "2: Skip Cutscenes"
        )
        private val LANGUAGE_LABELS = arrayOf("0: Default / EN", "1: Traditional / Simplified Chinese")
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
    private external fun nativeSurfaceResized(width: Int, height: Int)
    private external fun nativeSetAppPaused(paused: Boolean)
    private external fun nativeSetGlyphLayout(layout: Int)
    private external fun nativeGetGlyphLayout(): Int
    private external fun nativeSetRumbleEnabled(enabled: Boolean)
    private external fun nativeSetTouchActive(active: Boolean)
    private external fun nativeOnTouchState(
        xbtns: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float
    )
    private external fun nativeSetAutoGlyphSync(enabled: Boolean)
    private external fun nativeGetTelemetrySummary(): String
    private external fun nativeStartGame(gameDir: String, maxFrames: Int): Boolean
    private external fun nativeStopGame(waitForJoin: Boolean)
    private external fun nativeIsGameRunning(): Boolean
    private external fun nativeGetRuntimeStatus(): String

    private external fun nativeInspectArchive(archivePath: String): String
    private external fun nativeStartArchiveExtract(archivePath: String, destDir: String): String
    private external fun nativeGetExtractProgress(): String
    private external fun nativeCancelArchiveExtract()

    private external fun nativeOnPadButton(padIdx: Int, btnIdx: Int, down: Boolean)
    private external fun nativeOnPadAxis(padIdx: Int, axisIdx: Int, value: Float)
    private external fun nativeOnPadPov(padIdx: Int, povHundredthsDeg: Int)
    private external fun nativeSetPadConnected(padIdx: Int, connected: Boolean)
    private external fun nativeOnKey(dikCode: Int, down: Boolean)

    // Phase A Wave 2 native hooks (exact 1:1 match with jni_bridge.cpp)
    private external fun nativeApplyEnvOverrides(iniPath: String, intentOverrides: String): Int
    private external fun nativeSetAudioFocusState(event: Int)
    private external fun nativeTriggerSaveBackup(bypassDebounce: Boolean, reason: String): Boolean
    private external fun nativeRollbackSaveBackup(slotId: String): String
    private external fun nativeListSaveBackupsJson(): String
    private external fun nativeExportDiagnosticsZip(outZipPath: String): String
    private external fun nativeMarkIssue(label: String): String
    private external fun nativePushBatteryTelemetry(
        tempDeciDegC: Int,
        isCharging: Boolean,
        isBypass: Boolean
    )
    private external fun nativeOnTrimMemory(level: Int)
    private external fun nativeRunDeviceFactsProbe(outJsonPath: String): String

    // UI references
    private lateinit var rootFrame: FrameLayout
    private lateinit var gameContainer: LinearLayout
    private lateinit var launcherScroll: ScrollView
    private lateinit var rightPane: LinearLayout
    private lateinit var surfaceView: SurfaceView
    private lateinit var touchOverlay: TouchOverlayView
    private lateinit var restoreTouchPill: Button

    private lateinit var statusText: TextView
    private lateinit var telemetryText: TextView
    private lateinit var contentStatusText: TextView
    private lateinit var gameDirText: TextView
    private lateinit var grantStorageButton: Button
    private lateinit var gpuPowerSpinner: Spinner

    // Tablet Touch & Physical Gamepad UX
    private lateinit var touchOverlayCheck: CheckBox
    private lateinit var autoHideTouchCheck: CheckBox
    private lateinit var glyphLayoutSpinner: Spinner
    private lateinit var swapAbxyCheck: CheckBox
    private lateinit var rumbleCheck: CheckBox
    private lateinit var padStatusText: TextView

    // Graphics Profile + collapsible 14 Registry Keys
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

    // Sound Settings (0..15)
    private lateinit var bgmSeek: SeekBar
    private lateinit var seSeek: SeekBar
    private lateinit var voiceSeek: SeekBar
    private lateinit var bgmValText: TextView
    private lateinit var seValText: TextView
    private lateinit var voiceValText: TextView

    // Save I/O & Action buttons
    private lateinit var importSaveButton: Button
    private lateinit var exportSaveButton: Button
    private lateinit var backupNowButton: Button
    private lateinit var rollbackBackupButton: Button
    private lateinit var exportDiagButton: Button
    private lateinit var markIssueButton: Button
    private lateinit var backupWarnBanner: TextView
    private lateinit var recoveryBanner: TextView
    private lateinit var noisyResumeBanner: Button
    private var audioFocusController: AudioFocusController? = null
    private var batteryReceiverRegistered = false
    private var pendingExitSummaries: List<DiagnosticsExporter.ExitEventSummary> = emptyList()
    private val batteryReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            if (intent?.action != Intent.ACTION_BATTERY_CHANGED) return
            val tempDeci = intent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -10)
            val status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, -1)
            val plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0)
            val isCharging = status == BatteryManager.BATTERY_STATUS_CHARGING
            val isBypass = (plugged != 0) &&
                (status == BatteryManager.BATTERY_STATUS_NOT_CHARGING || status == BatteryManager.BATTERY_STATUS_FULL)
            val powerMode = if (::gpuPowerSpinner.isInitialized) {
                gpuPowerSpinner.selectedItemPosition
            } else {
                PowerPolicy.MODE_BALANCED
            }
            val decision = PowerPolicy.evaluate(powerMode, isCharging, isBypass)
            requestY700120HzDisplayMode(decision.powerMode)
            nativePushBatteryTelemetry(tempDeci, isCharging, isBypass)
        }
    }
    private lateinit var pickArchiveButton: Button
    private lateinit var extractArchiveButton: Button
    private lateinit var launchButton: Button
    private lateinit var saveOnlyButton: Button
    private lateinit var stopButton: Button
    private lateinit var btnInitDriver: Button

    private var touchProfile: Dw8TouchProfile = Dw8TouchPresetFactory.buildDefault()
    private var currentGameDir: String = DEFAULT_GAME_DIR
    private var syncingPreset = false
    private var gameRunning = false
    private var stoppingInProgress = false
    private var extractingInProgress = false
    private var pendingExtractAfterPick = false
    private var activeExtractDestInput: EditText? = null
    private var launcherOverlayVisible = true
    private val heldDikKeys = mutableSetOf<Int>()

    private var activeSurface: Surface? = null
    private var activeSurfaceW = 0
    private var activeSurfaceH = 0
    private var lastBackPressMs: Long = 0L
    private var backCallback: OnBackInvokedCallback? = null
    private var inputManager: InputManager? = null

    // Stage 2a debug-repro Intent diagnostic state (strictly ignored on release builds)
    private var diagAutoLoadSavePath: String? = null
    private var diagGamepadReplay: String? = null
    private var diagStateScript: String? = null
    private var diagEnableVvl: Boolean = false
    private var diagMaxFrames: Int = 0
    private var diagDumpFrame: String? = null
    private var diagPassBisectFrame: Int = 0
    private var diagPassBisectOut: String? = null
    private var diagStubReportJson: String? = null
    private var diagMicroProbeRequested: Boolean = false
    private var diagMicroProbeOut: String = "/sdcard/Download/dw8_device_facts.json"
    private var diagMicroProbeDispatched: Boolean = false
    private var diagAutoExit: Boolean = false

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
    private fun launchArchivePicker(forExtract: Boolean) {
        if (gameRunning || stoppingInProgress || extractingInProgress) {
            statusText.text = "请先停止游戏或等待当前解压完成"
            return
        }
        pendingExtractAfterPick = forExtract
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }
        startActivityForResult(intent, REQ_PICK_ARCHIVE_PACK)
    }

    @Suppress("DEPRECATION")
    private fun launchExtractDestFolderPicker() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        startActivityForResult(intent, REQ_PICK_EXTRACT_DEST)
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
            statusText.text = "No Y700 save.dat found yet to export"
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
            REQ_IMPORT_SAVE -> {
                statusText.text = importSaveFromUri(uri)
            }
            REQ_EXPORT_SAVE -> {
                statusText.text = exportSaveToUri(uri)
            }
            REQ_PICK_ARCHIVE_PACK -> {
                val forceExtract = pendingExtractAfterPick
                pendingExtractAfterPick = false
                val resolved = resolveDocumentUriToPath(uri)
                if (resolved != null) {
                    onArchiveSelected(resolved, forceExtract)
                } else {
                    AlertDialog.Builder(this)
                        .setTitle("无法解析所选文件真实路径")
                        .setMessage("系统返回了 URI：$uri\n请点击「Edit Path」直接输入路径，或确认已授予「所有文件访问权限」。")
                        .setPositiveButton("确定", null)
                        .show()
                }
            }
            REQ_PICK_EXTRACT_DEST -> {
                val resolved = resolveTreeUriToPath(uri)
                if (resolved != null) {
                    val normDest = if (File(resolved).name.equals("DW8", ignoreCase = true)) {
                        resolved
                    } else {
                        "${resolved.trimEnd('/')}/DW8"
                    }
                    activeExtractDestInput?.setText(normDest)
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        DiagnosticsExporter.installUncaughtExceptionHandler(this)
        applyEarlyEnvOverrides(intent)

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        requestY700120HzDisplayMode()

        pendingExitSummaries = DiagnosticsExporter.collectHistoricalExitReasons(this)
        audioFocusController = AudioFocusController(
            context = this,
            onNativeAudioFocusEvent = { ev -> nativeSetAudioFocusState(ev) },
            onNoisyBannerVisibilityChanged = { visible ->
                runOnUiThread {
                    if (::noisyResumeBanner.isInitialized) {
                        noisyResumeBanner.visibility = if (visible) View.VISIBLE else View.GONE
                    }
                }
            }
        )

        touchProfile = Dw8TouchPresetFactory.load(this)
        unpackPrewarmAssets()
        buildY700Ui()
        loadPrefs()

        if (pendingExitSummaries.isNotEmpty() && ::recoveryBanner.isInitialized) {
            val latest = pendingExitSummaries.last()
            recoveryBanner.text = "检测到上次异常退出 (${latest.reasonLabel})，点击导出诊断包"
            recoveryBanner.visibility = View.VISIBLE
        }

        val autoLaunchRequested = applyIntentOverrides(intent)
        syncGlyphLayoutToNative(glyphLayoutSpinner.selectedItemPosition)
        nativeSetRumbleEnabled(rumbleCheck.isChecked)

        inputManager = getSystemService(Context.INPUT_SERVICE) as? InputManager
        inputManager?.registerInputDeviceListener(this, null)
        refreshConnectedPads()
        registerBackCallbackIfSupported()
        registerBatteryReceiver()
        updateStoragePermissionBanner()
        refreshContentSummary()
        launchButton.requestFocus()
        if (autoLaunchRequested && !diagMicroProbeRequested) {
            surfaceView.postDelayed({
                if (!gameRunning && !stoppingInProgress) {
                    onLaunchClicked()
                }
            }, 600L)
        } else if (diagMicroProbeRequested) {
            scheduleMicroProbeRun()
        }
    }

    private fun applyEarlyEnvOverrides(launchIntent: Intent?) {
        val iniFile = File(filesDir, "dw8_docs/dw8_env_overrides.ini")
        val rawIntentEnv = launchIntent?.getStringExtra("dw8_env") ?: ""
        val intentEnv = if (isDebugReproBuild()) {
            if (rawIntentEnv.isBlank()) "DW8_DEBUG_REPRO_BUILD=1" else "DW8_DEBUG_REPRO_BUILD=1;$rawIntentEnv"
        } else {
            rawIntentEnv
        }
        try {
            nativeApplyEnvOverrides(iniFile.absolutePath, intentEnv)
        } catch (t: Throwable) {
            android.util.Log.w("DW8JNI", "applyEarlyEnvOverrides failed: ${t.message}")
        }
    }

    private fun registerBatteryReceiver() {
        if (batteryReceiverRegistered) return
        val filter = IntentFilter(Intent.ACTION_BATTERY_CHANGED)
        val sticky = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(batteryReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            registerReceiver(batteryReceiver, filter)
        }
        batteryReceiverRegistered = true
        sticky?.let { batteryReceiver.onReceive(this, it) }
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent?.hasExtra("dw8_env") == true) {
            applyEarlyEnvOverrides(intent)
        }
        if (::launchButton.isInitialized) {
            val autoLaunch = applyIntentOverrides(intent)
            if (diagMicroProbeRequested) {
                diagMicroProbeDispatched = false
                scheduleMicroProbeRun()
            } else if (autoLaunch) {
                surfaceView.post {
                    if (!gameRunning && !stoppingInProgress) {
                        onLaunchClicked()
                    }
                }
            }
        }
    }

    private fun unpackPrewarmAssets() {
        val prewarmDir = File(filesDir, "prewarm")
        try {
            if (!prewarmDir.exists()) {
                prewarmDir.mkdirs()
            }
            val pkgInfo = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                packageManager.getPackageInfo(packageName, android.content.pm.PackageManager.PackageInfoFlags.of(0L))
            } else {
                @Suppress("DEPRECATION")
                packageManager.getPackageInfo(packageName, 0)
            }
            val verCode = pkgInfo.longVersionCode
            val stamp = "${verCode}_${pkgInfo.lastUpdateTime}"
            val stampFile = File(prewarmDir, ".prewarm_stamp")
            val prevStamp = if (stampFile.isFile) stampFile.readText().trim() else ""
            val stampMatches = (prevStamp == stamp)

            val entries = assets.list("prewarm") ?: emptyArray()
            var readyCount = 0
            for (name in entries) {
                if (name.isNullOrBlank()) continue
                val dst = File(prewarmDir, name)
                if (!stampMatches || !dst.isFile || dst.length() <= 0L) {
                    val data = assets.open("prewarm/$name").use { it.readBytes() }
                    AtomicFileUtil.writeAtomic(dst, data, AtomicPolicy.REGENERABLE_CACHE)
                }
                if (dst.isFile && dst.length() > 0L) {
                    readyCount++
                }
            }
            if (!stampMatches && readyCount > 0) {
                AtomicFileUtil.writeAtomicText(stampFile, stamp, AtomicPolicy.REGENERABLE_CACHE)
            }
            Os.setenv("DW8_PREWARM_DIR", prewarmDir.absolutePath, true)
            android.util.Log.i(
                "DW8JNI",
                "Prewarm cache ready: DW8_PREWARM_DIR=${prewarmDir.absolutePath} files=$readyCount stamp=$stamp"
            )
        } catch (e: Exception) {
            android.util.Log.w("DW8JNI", "unpackPrewarmAssets skipped/failed: ${e.message}")
            try {
                Os.setenv("DW8_PREWARM_DIR", prewarmDir.absolutePath, true)
            } catch (_: Exception) {
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun requestY700120HzDisplayMode(powerMode: Int = PowerPolicy.MODE_BALANCED) {
        try {
            val dm = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
            val disp = dm?.getDisplay(android.view.Display.DEFAULT_DISPLAY) ?: return
            val candidates = disp.supportedModes.map {
                DisplayModePolicy.DisplayModeCandidate(
                    modeId = it.modeId,
                    physicalWidth = it.physicalWidth,
                    physicalHeight = it.physicalHeight,
                    refreshRate = it.refreshRate
                )
            }
            // NEW-B01: DisplayModePolicy strictly picks exact target Hz (Eco=60Hz, Balanced/Turbo=120Hz), never 165Hz.
            val best = DisplayModePolicy.selectDisplayMode(
                candidates,
                powerMode,
                Y700_NATIVE_W,
                Y700_NATIVE_H
            )
            if (best != null) {
                val lp = window.attributes
                if (lp.preferredDisplayModeId != best.modeId) {
                    lp.preferredDisplayModeId = best.modeId
                    window.attributes = lp
                }
            }
        } catch (_: Exception) {
        }
    }

    private fun syncGlyphLayoutToNative(spinnerPos: Int) {
        val layout = spinnerPos.coerceIn(0, GLYPH_LAYOUT_LABELS.lastIndex)
        nativeSetGlyphLayout(layout)
        nativeSetAutoGlyphSync(layout != 2)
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
        launchButton.requestFocus()
    }

    override fun onPause() {
        releaseHeldControls()
        touchOverlay.setGameSessionActive(false)
        nativeSetAppPaused(true)
        window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        super.onPause()
    }

    override fun onResume() {
        super.onResume()
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        audioFocusController?.register()
        nativeSetAppPaused(false)
        updateStoragePermissionBanner()
        refreshConnectedPads()
        if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
            touchOverlay.setGameSessionActive(true)
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (!hasFocus) {
            releaseHeldControls()
            touchOverlay.releaseAllActiveTouches()
        } else if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
        }
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        val decision = TrimPolicy.evaluate(level, System.getenv("DW8_TRIM_MEMORY"))
        if (decision.shouldInvokeNativeReclaim) {
            nativeOnTrimMemory(level)
        }
    }

    override fun onDestroy() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback?.let { onBackInvokedDispatcher.unregisterOnBackInvokedCallback(it) }
            backCallback = null
        }
        if (batteryReceiverRegistered) {
            try {
                unregisterReceiver(batteryReceiver)
            } catch (_: IllegalArgumentException) {
            }
            batteryReceiverRegistered = false
        }
        audioFocusController?.unregister()
        inputManager?.unregisterInputDeviceListener(this)
        touchOverlay.setGameSessionActive(false)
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

    private fun refreshConnectedPads() {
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

        val slot0Dev = padDevices.getOrNull(0)
        val slot1Dev = padDevices.getOrNull(1)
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

        val physPadPresent = (new0 != -1)
        nativeSetPadConnected(0, physPadPresent)
        nativeSetPadConnected(1, new1 != -1)

        if (::touchOverlay.isInitialized) {
            touchOverlay.onPhysicalPadInventoryChanged(physPadPresent)
        }

        // Sync Pack-7 glyph polarity spinner if auto-sync switched Touch <-> Xbox
        val activeGlyph = nativeGetGlyphLayout().coerceIn(0, GLYPH_LAYOUT_LABELS.lastIndex)
        if (::glyphLayoutSpinner.isInitialized && glyphLayoutSpinner.selectedItemPosition != activeGlyph) {
            syncingPreset = true
            glyphLayoutSpinner.setSelection(activeGlyph)
            syncingPreset = false
        }

        if (::padStatusText.isInitialized) {
            val p1Name = slot0Dev?.name ?: "Touch Overlay (虚拟触控)"
            val p2Name = slot1Dev?.name ?: "Disconnected"
            val glyphStr = when (activeGlyph) {
                1 -> "Xbox"
                2 -> "PC Orig"
                3 -> "DualSense"
                4 -> "GameSir X5L"
                else -> "Touch"
            }
            padStatusText.text = "P1: $p1Name | P2: $p2Name | 提示极性: $glyphStr"
        }
    }

    private fun resolvePadSlot(deviceId: Int): Int {
        if (deviceId == padStates[0].deviceId) return 0
        if (deviceId == padStates[1].deviceId) return 1
        refreshConnectedPads()
        if (deviceId == padStates[1].deviceId) return 1
        return 0
    }

    // Called from JNI on CPU 0 DW8_Rumble worker events (per-pad dual-motor CombinedVibration.startParallel)
    @Suppress("unused", "DEPRECATION")
    fun onNativeRumble(padIdx: Int, lowFreq: Int, highFreq: Int, durationMs: Int) {
        if (!::rumbleCheck.isInitialized || !rumbleCheck.isChecked) return
        val dualEnabled = RumbleRouter.isDualMotorEnabled(
            runCatching { Os.getenv("DW8_RUMBLE_DUAL_MOTOR") }.getOrNull()
        )
        val targetDevId = padStates.getOrNull(padIdx)?.deviceId ?: -1

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val dev = if (targetDevId != -1) InputDevice.getDevice(targetDevId) else null
            val extMgr = dev?.vibratorManager
            val extIds = extMgr?.vibratorIds ?: IntArray(0)
            val extHasVib = extIds.isNotEmpty() || (extMgr?.defaultVibrator?.hasVibrator() == true)
            val extCount = if (extIds.isNotEmpty()) extIds.size else if (extHasVib) 1 else 0

            val sysMgr = getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
            val sysIds = sysMgr?.vibratorIds ?: IntArray(0)
            val sysHasVib = sysIds.isNotEmpty() || (sysMgr?.defaultVibrator?.hasVibrator() == true)
            val sysCount = if (sysIds.isNotEmpty()) sysIds.size else if (sysHasVib) 1 else 0

            val plan = RumbleRouter.plan(
                padIdx = padIdx,
                lowFreq = lowFreq,
                highFreq = highFreq,
                durationMs = durationMs,
                hasExternalVibrator = extHasVib,
                externalVibratorCount = extCount,
                hasTabletVibrator = sysHasVib,
                tabletVibratorCount = sysCount,
                dualMotorEnabled = dualEnabled
            )
            val mgr = when (plan.target) {
                RumbleRouter.RumbleTarget.EXTERNAL_PAD -> extMgr
                RumbleRouter.RumbleTarget.TABLET_MOTOR -> sysMgr
                RumbleRouter.RumbleTarget.NONE -> null
            } ?: return
            val ids = mgr.vibratorIds
            if (plan.mode == RumbleRouter.RumbleMode.DUAL_PARALLEL && ids.size >= 2) {
                val parallel = CombinedVibration.startParallel()
                    .addVibrator(
                        ids[0],
                        VibrationEffect.createOneShot(plan.durationMs, plan.lowAmp.coerceIn(1, 255))
                    )
                    .addVibrator(
                        ids[1],
                        VibrationEffect.createOneShot(plan.durationMs, plan.highAmp.coerceIn(1, 255))
                    )
                    .combine()
                mgr.vibrate(parallel)
            } else {
                val vib = mgr.defaultVibrator
                if (vib.hasVibrator()) {
                    vib.vibrate(VibrationEffect.createOneShot(plan.durationMs, plan.combinedAmp.coerceIn(1, 255)))
                }
            }
        } else {
            val vib = getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
            val plan = RumbleRouter.plan(
                padIdx = padIdx,
                lowFreq = lowFreq,
                highFreq = highFreq,
                durationMs = durationMs,
                hasExternalVibrator = false,
                externalVibratorCount = 0,
                hasTabletVibrator = vib?.hasVibrator() == true,
                tabletVibratorCount = if (vib?.hasVibrator() == true) 1 else 0,
                dualMotorEnabled = dualEnabled
            )
            if (plan.target == RumbleRouter.RumbleTarget.TABLET_MOTOR && vib != null) {
                vib.vibrate(VibrationEffect.createOneShot(plan.durationMs, plan.combinedAmp.coerceIn(1, 255)))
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

        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            keyCode == KeyEvent.KEYCODE_VOLUME_DOWN ||
            keyCode == KeyEvent.KEYCODE_VOLUME_MUTE) {
            return super.dispatchKeyEvent(event)
        }

        if (!gameRunning || launcherOverlayVisible) {
            if (action == KeyEvent.ACTION_DOWN || action == KeyEvent.ACTION_UP) {
                if (keyCode == KeyEvent.KEYCODE_BUTTON_B || keyCode == KeyEvent.KEYCODE_BACK) {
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

        if (isDown && event.repeatCount > 0) {
            if (mapGamepadButton(keyCode) >= 0 || (isGamepadSource && isDpadKey(keyCode)) || mapAndroidKeyToDik(keyCode) != 0) {
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        val btnIdx = mapGamepadButton(keyCode)
        if (btnIdx >= 0) {
            if (slot == 0 && ::touchOverlay.isInitialized) {
                touchOverlay.notifyPhysicalGamepadActivity()
            }
            if (keyCode == KeyEvent.KEYCODE_BUTTON_SELECT) st.selectHeld = isDown
            if (keyCode == KeyEvent.KEYCODE_BUTTON_START) st.startHeld = isDown

            if (slot == 0 && isDown && st.selectHeld && st.startHeld) {
                showLauncherOverlay()
                return true
            }
            if (slot == 0 && isDown && st.selectHeld && keyCode == KeyEvent.KEYCODE_BUTTON_THUMBR) {
                onMarkIssueClicked("Select+R3")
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
                    touchOverlay.notifyPhysicalGamepadActivity()
                    st.dpadUp = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_RIGHT -> {
                    touchOverlay.notifyPhysicalGamepadActivity()
                    st.dpadRight = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_DOWN -> {
                    touchOverlay.notifyPhysicalGamepadActivity()
                    st.dpadDown = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_LEFT -> {
                    touchOverlay.notifyPhysicalGamepadActivity()
                    st.dpadLeft = isDown; updateGamepadPov(slot); return true
                }
                KeyEvent.KEYCODE_DPAD_CENTER -> {
                    touchOverlay.notifyPhysicalGamepadActivity()
                    nativeOnPadButton(slot, 0, isDown); return true
                }
            }
        }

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
        val dev = InputDevice.getDevice(event.deviceId)
        val dz = if (dev != null) {
            GameSirX5LiteProfile.innerDeadzoneFor(dev.vendorId, dev.productId)
        } else {
            GameSirX5LiteProfile.HALL_INNER_DEADZONE
        }

        val lx = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_X), dz)
        val ly = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_Y), dz)
        val rx = filterNoiseFloor(pickDominantAxis(
            event.getAxisValue(MotionEvent.AXIS_Z),
            event.getAxisValue(MotionEvent.AXIS_RX)
        ), dz)
        val ry = filterNoiseFloor(pickDominantAxis(
            event.getAxisValue(MotionEvent.AXIS_RZ),
            event.getAxisValue(MotionEvent.AXIS_RY)
        ), dz)

        val lTrig = maxOf(
            event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
            event.getAxisValue(MotionEvent.AXIS_BRAKE)
        ).coerceIn(0.0f, 1.0f)
        val rTrig = maxOf(
            event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
            event.getAxisValue(MotionEvent.AXIS_GAS)
        ).coerceIn(0.0f, 1.0f)

        val hx = event.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y)

        if (slot == 0 && (abs(lx) > 0.12f || abs(ly) > 0.12f || abs(rx) > 0.12f || abs(ry) > 0.12f ||
                lTrig > 0.12f || rTrig > 0.12f || abs(hx) > 0.5f || abs(hy) > 0.5f)) {
            touchOverlay.notifyPhysicalGamepadActivity()
        }

        nativeOnPadAxis(slot, 0, lx)
        nativeOnPadAxis(slot, 1, ly)
        nativeOnPadAxis(slot, 2, rx)
        nativeOnPadAxis(slot, 3, ry)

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

        st.hatLeft = hx < -0.5f
        st.hatRight = hx > 0.5f
        st.hatUp = hy < -0.5f
        st.hatDown = hy > 0.5f
        updateGamepadPov(slot)

        return true
    }

    private fun mapGamepadButton(keyCode: Int): Int {
        val swap = ::swapAbxyCheck.isInitialized && swapAbxyCheck.isChecked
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

    private fun filterNoiseFloor(raw: Float, deadzone: Float = GameSirX5LiteProfile.HALL_INNER_DEADZONE): Float {
        if (abs(raw) < deadzone) return 0.0f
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
        touchOverlay.setGameSessionActive(false)
        releaseHeldControls()
        statusText.text = "Paused UI (B / BACK to resume) — ${nativeGetRuntimeStatus()}"
        telemetryText.text = "Telemetry: ${nativeGetTelemetrySummary()}"
        setGameFullscreenMode(false)
    }

    @Suppress("DEPRECATION")
    private fun setGameFullscreenMode(fullscreen: Boolean) {
        if (fullscreen) {
            launcherScroll.visibility = View.GONE
            launchButton.visibility = View.GONE
            saveOnlyButton.visibility = View.GONE
            stopButton.visibility = View.GONE
            gameContainer.fitsSystemWindows = false
            gameContainer.setPadding(0, 0, 0, 0)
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
            touchOverlay.setGameSessionActive(gameRunning)
            applyEdgeGestureExclusion(true)
        } else {
            touchOverlay.setGameSessionActive(false)
            restoreTouchPill.visibility = View.GONE
            applyEdgeGestureExclusion(false)
            launcherScroll.visibility = View.VISIBLE
            launchButton.visibility = View.VISIBLE
            saveOnlyButton.visibility = View.VISIBLE
            stopButton.visibility = if (gameRunning) View.VISIBLE else View.GONE
            launchButton.text = if (gameRunning) "RESUME GAME  [BACK / B]" else "LAUNCH GAME  [START]"
            gameContainer.fitsSystemWindows = true
            gameContainer.setPadding(dp(16), dp(12), dp(16), dp(12))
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
        rootFrame.post {
            if (!enable) {
                rootFrame.systemGestureExclusionRects = emptyList()
                return@post
            }
            val w = rootFrame.width
            val h = rootFrame.height
            if (w <= 0 || h <= 0) return@post
            rootFrame.systemGestureExclusionRects = touchOverlay.getGestureExclusionRects(w, h)
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        activeSurface = holder.surface
        activeSurfaceW = holder.surfaceFrame.width()
        activeSurfaceH = holder.surfaceFrame.height()
        nativeSetSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (holder.surface === activeSurface && width == activeSurfaceW && height == activeSurfaceH) {
            return
        }
        if (holder.surface === activeSurface && activeSurfaceW > 0 && activeSurfaceH > 0) {
            activeSurfaceW = width
            activeSurfaceH = height
            nativeSurfaceResized(width, height)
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

    private fun buildY700Ui() {
        rootFrame = FrameLayout(this).apply {
            setBackgroundColor(Color.parseColor("#10141B"))
        }

        gameContainer = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            fitsSystemWindows = true
            setBackgroundColor(Color.parseColor("#10141B"))
            setPadding(dp(16), dp(12), dp(16), dp(12))
        }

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

        form.addView(makeTitle("真·三国无双7 猛将传 — Legion Y700 Gen 5 原生版 (3040×1904 @ 120Hz)"))
        statusText = TextView(this).apply {
            text = "Status: Y700 Ready (Adreno 840 Vulkan 1.4 · Oryon 2+6)"
            setTextColor(Color.parseColor("#8CD4FF"))
            textSize = 13f
            setPadding(0, dp(4), 0, dp(2))
        }
        form.addView(statusText)

        telemetryText = TextView(this).apply {
            text = "Telemetry: Power < 7.0W | Bat < 36.0C | Skin < 40.0C"
            setTextColor(Color.parseColor("#80CBC4"))
            textSize = 12f
            setPadding(0, 0, 0, dp(2))
        }
        form.addView(telemetryText)

        contentStatusText = TextView(this).apply {
            text = "Content: inspecting..."
            setTextColor(Color.parseColor("#A5D6A7"))
            textSize = 12f
            setPadding(0, 0, 0, dp(4))
        }
        form.addView(contentStatusText)

        recoveryBanner = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#10141B"))
            setBackgroundColor(Color.parseColor("#FFB74D"))
            textSize = 12f
            setPadding(dp(10), dp(6), dp(10), dp(6))
            visibility = View.GONE
            isClickable = true
            setOnClickListener { onExportDiagnosticsClicked() }
        }
        form.addView(recoveryBanner, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(6) })

        // --- Section 1: External DW8 Data Directory ---
        form.addView(makeSectionHeader("1. 外部游戏数据目录 (DW8 / RES / DW8_DLC_*.dpk / dw8_save)"))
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

        val arcBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(6), 0, dp(4))
        }
        pickArchiveButton = makeButton("选择压缩包 (.rar / .zip)") {
            launchArchivePicker(forExtract = false)
        }
        extractArchiveButton = makeButton("解压数据包到目录...") {
            onExtractButtonClicked()
        }
        arcBtnRow.addView(pickArchiveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.1f).apply {
            marginEnd = dp(6)
        })
        arcBtnRow.addView(extractArchiveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(arcBtnRow)

        val dirBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(6))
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

        grantStorageButton = makeButton("Grant All Files Access (Android 16 External Storage)") {
            requestExternalStorageAccess()
        }.apply {
            visibility = View.GONE
        }
        form.addView(grantStorageButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply {
            bottomMargin = dp(6)
        })

        // --- Section 2: Adreno 840 Stock Vulkan & Oryon 2+6 ADPF Policy ---
        form.addView(makeSectionHeader("2. Adreno 840 系统 Vulkan 1.4 与 ADPF 功耗温控"))
        gpuPowerSpinner = makeSpinner(GPU_POWER_LABELS)
        form.addView(makeLabeledRow("ADPF / 功耗策略", gpuPowerSpinner))

        val drvBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(6))
        }
        btnInitDriver = makeButton("校验系统 Adreno 840 Vulkan & 刷新遥测") {
            persistPrefs()
            runDriverInit()
            telemetryText.text = "Telemetry: ${nativeGetTelemetrySummary()}"
        }
        drvBtnRow.addView(btnInitDriver, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(drvBtnRow)

        // --- Section 3: Tablet Touch Overlay, Physical Gamepad Auto-Switch & Pack-7 Glyphs ---
        form.addView(makeSectionHeader("3. 平板触控叠加层、外接手柄自动切换与 Pack-7 按键提示"))
        touchOverlayCheck = makeCheckBox("启用无双透明触控叠加层 (左浮动摇杆 + 普通/蓄力/无双/跳跃/防御/唤马/易武/地图)", true).apply {
            setOnCheckedChangeListener { _, checked ->
                touchProfile.touchEnabled = checked
                Dw8TouchPresetFactory.save(this@MainActivity, touchProfile)
            }
        }
        autoHideTouchCheck = makeCheckBox("检测到实体手柄时自动隐藏触控层并切换 Xbox 按键提示", true).apply {
            setOnCheckedChangeListener { _, checked ->
                touchProfile.autoHideOnPad = checked
                Dw8TouchPresetFactory.save(this@MainActivity, touchProfile)
            }
        }
        glyphLayoutSpinner = makeSpinner(GLYPH_LAYOUT_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (!syncingPreset) {
                        syncGlyphLayoutToNative(pos)
                    }
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        swapAbxyCheck = makeCheckBox("交换外接手柄 A<->B / X<->Y 映射", false)
        rumbleCheck = makeCheckBox("启用 VibratorManager 震动反馈 (CPU 0 DW8_Rumble)", true).apply {
            setOnCheckedChangeListener { _, checked -> nativeSetRumbleEnabled(checked) }
        }
        padStatusText = TextView(this).apply {
            text = "P1: Touch Overlay | P2: Disconnected"
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 12f
            setPadding(0, dp(4), 0, dp(2))
        }
        form.addView(touchOverlayCheck)
        form.addView(autoHideTouchCheck)
        form.addView(makeLabeledRow("Pack-7 按键图标极性", glyphLayoutSpinner))
        form.addView(swapAbxyCheck)
        form.addView(rumbleCheck)
        form.addView(padStatusText)

        // --- Section 4: Y700 3040x1904 Graphics Profile + 14 Registry Keys ---
        form.addView(makeSectionHeader("4. Y700 原生 3040×1904 画质设置"))
        graphicsProfileSpinner = makeSpinner(GRAPHICS_PROFILE_LABELS).apply { id = graphicsProfileId }
        graphicsProfileSummary = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#A5D6A7"))
            textSize = 12f
            setPadding(0, dp(2), 0, dp(6))
        }
        form.addView(makeLabeledRow("画质档位", graphicsProfileSpinner))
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
        advancedGraphicsContainer.addView(makeLabeledRow("Vsync / 120Hz 2:1 Pacing", vsyncSpinner))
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
                    presetSpinner.setSelection(3)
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

        // --- Section 6: PC Save Import / Export, Backup Time Machine & Diagnostics ---
        form.addView(makeSectionHeader("6. 存档管理、备份与诊断 (PC <-> Y700 save.dat)"))
        backupWarnBanner = TextView(this).apply {
            text = SaveBackupManager.PRIVATE_FALLBACK_WARNING
            setTextColor(Color.parseColor("#10141B"))
            setBackgroundColor(Color.parseColor("#FFE082"))
            textSize = 11f
            setPadding(dp(8), dp(4), dp(8), dp(4))
            visibility = View.GONE
        }
        form.addView(backupWarnBanner, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(4) })

        val saveBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(4))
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

        val backupBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(4))
        }
        backupNowButton = makeButton("Backup Now") {
            val ok = nativeTriggerSaveBackup(true, "manual")
            statusText.text = if (ok) "Save backup triggered" else "Save backup skipped/failed"
        }
        rollbackBackupButton = makeButton("Restore Backup...") {
            showSaveBackupsDialog()
        }
        backupBtnRow.addView(backupNowButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(8)
        })
        backupBtnRow.addView(rollbackBackupButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(backupBtnRow)

        val diagBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(8))
        }
        exportDiagButton = makeButton("Export Diag ZIP") {
            onExportDiagnosticsClicked()
        }
        markIssueButton = makeButton("Mark Issue (Select+R3)") {
            onMarkIssueClicked("button")
        }
        diagBtnRow.addView(exportDiagButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(8)
        })
        diagBtnRow.addView(markIssueButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(diagBtnRow)

        launcherScroll.addView(form)
        gameContainer.addView(launcherScroll)

        // Right pane: Launch panel + live 3040x1904 Vulkan SurfaceView preview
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
                maxOf(b.width(), b.height()).coerceAtLeast(Y700_NATIVE_W) to
                    minOf(b.width(), b.height()).coerceAtLeast(Y700_NATIVE_H)
            } else {
                val dm = resources.displayMetrics
                maxOf(dm.widthPixels, dm.heightPixels).coerceAtLeast(Y700_NATIVE_W) to
                    minOf(dm.widthPixels, dm.heightPixels).coerceAtLeast(Y700_NATIVE_H)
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

        gameContainer.addView(rightPane)
        rootFrame.addView(gameContainer, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT
        ))

        // Musou Touch Overlay View
        touchOverlay = TouchOverlayView(
            context = this,
            onTouchStateChanged = { xbtns, lx, ly, rx, ry, lt, rt ->
                nativeOnTouchState(xbtns, lx, ly, rx, ry, lt, rt)
            },
            onTouchActiveChanged = { active ->
                nativeSetTouchActive(active)
            },
            onInjectKey = { dik, down ->
                nativeOnKey(dik, down)
            },
            onOpenLauncherOverlay = {
                showLauncherOverlay()
            }
        ).apply {
            profile = touchProfile
            visibility = View.GONE
        }
        rootFrame.addView(touchOverlay, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT
        ))

        // 1-Tap Restore Pill when physical gamepad auto-hides touch overlay
        restoreTouchPill = Button(this).apply {
            text = "显示触控"
            textSize = 11f
            isAllCaps = false
            setTextColor(Color.WHITE)
            background = GradientDrawable().apply {
                setColor(Color.argb(150, 20, 30, 44))
                setStroke(dp(1), Color.parseColor("#4FC3F7"))
                cornerRadius = dp(14).toFloat()
            }
            setPadding(dp(10), dp(4), dp(10), dp(4))
            visibility = View.GONE
            setOnClickListener {
                touchOverlay.restoreFromPhysicalPadHide()
            }
        }
        val pillLp = FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply {
            gravity = Gravity.TOP or Gravity.END
            topMargin = dp(8)
            marginEnd = dp(12)
        }
        rootFrame.addView(restoreTouchPill, pillLp)

        touchOverlay.onPadAutoHideStateChanged = { autoHidden ->
            restoreTouchPill.visibility = if (autoHidden && gameRunning && !launcherOverlayVisible) {
                View.VISIBLE
            } else {
                View.GONE
            }
        }

        // Explicit audio resume banner when ACTION_AUDIO_BECOMING_NOISY fires (headset unplug)
        noisyResumeBanner = Button(this).apply {
            text = "音频输出已切换，已暂停音频 — 点击恢复"
            textSize = 12f
            isAllCaps = false
            setTextColor(Color.parseColor("#10141B"))
            setBackgroundColor(Color.parseColor("#FFD54F"))
            setPadding(dp(14), dp(8), dp(14), dp(8))
            visibility = View.GONE
            setOnClickListener {
                audioFocusController?.confirmNoisyResume()
            }
        }
        rootFrame.addView(
            noisyResumeBanner,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                gravity = Gravity.TOP or Gravity.CENTER_HORIZONTAL
                topMargin = dp(10)
            }
        )

        setContentView(rootFrame)
    }

    private fun isArchivePath(path: String): Boolean {
        val low = path.trim().lowercase()
        return low.endsWith(".rar") || low.endsWith(".zip") || Regex(".*\\.zip\\.\\d{3}$").matches(low)
    }

    private fun updateGameDirDisplay() {
        if (isArchivePath(currentGameDir)) {
            gameDirText.text = "[压缩包直读] $currentGameDir"
            gameDirText.setTextColor(Color.parseColor("#80CBC4"))
        } else {
            gameDirText.text = currentGameDir
            gameDirText.setTextColor(Color.WHITE)
        }
    }

    private fun setGameDirValue(path: String) {
        currentGameDir = path.trim().ifEmpty { DEFAULT_GAME_DIR }
        updateGameDirDisplay()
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
            .setTitle("游戏目录或压缩包路径 (.rar / .zip)")
            .setView(input)
            .setPositiveButton("应用并校验") { _, _ ->
                val entered = input.text.toString().trim()
                if (isArchivePath(entered)) {
                    onArchiveSelected(entered, forceExtractDialog = false)
                } else {
                    setGameDirValue(entered)
                    persistPrefs()
                    runAssetVerification()
                }
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun onExtractButtonClicked() {
        if (gameRunning || stoppingInProgress || extractingInProgress) {
            statusText.text = "请先停止游戏或等待当前解压完成"
            return
        }
        if (isArchivePath(currentGameDir)) {
            onArchiveSelected(currentGameDir, forceExtractDialog = true)
        } else {
            launchArchivePicker(forExtract = true)
        }
    }

    private fun onArchiveSelected(rawPath: String, forceExtractDialog: Boolean) {
        if (needsAllFilesAccess(rawPath)) {
            setGameDirValue(rawPath)
            persistPrefs()
            requestExternalStorageAccess()
            statusText.text = "请授予【所有文件访问权限】以便读取分卷压缩包"
            return
        }

        val tsv = nativeInspectArchive(rawPath)
        val cols = tsv.split('\t')
        val ok = cols.getOrNull(0) == "1"
        val directPlay = cols.getOrNull(1) == "1"
        val volCount = cols.getOrNull(2)?.toIntOrNull() ?: 0
        val totalMiB = cols.getOrNull(3)?.toLongOrNull() ?: 0L
        val dpkParts = cols.getOrNull(4)?.toIntOrNull() ?: 0
        val dpkEntries = cols.getOrNull(5)?.toLongOrNull() ?: 0L
        val sdMovies = cols.getOrNull(6)?.toIntOrNull() ?: 0
        val bgmFiles = cols.getOrNull(7)?.toIntOrNull() ?: 0
        val normPath = cols.getOrNull(8).orEmpty().ifEmpty { rawPath }
        val msg = cols.getOrNull(9).orEmpty().ifEmpty { "未知错误" }
        val hasCore = cols.getOrNull(10) == "1"

        if (!ok) {
            AlertDialog.Builder(this)
                .setTitle("压缩包检查失败")
                .setMessage("路径：$normPath\n\n原因：$msg")
                .setPositiveButton("确定", null)
                .show()
            statusText.text = "ARCHIVE_ERR: $msg"
            return
        }

        if (forceExtractDialog) {
            showExtractDestinationDialog(normPath)
            return
        }

        val sizeGiB = String.format("%.2f GiB", totalMiB.toDouble() / 1024.0)
        val infoMsg = buildString {
            appendLine("首分卷：${File(normPath).name}")
            appendLine("分卷数：$volCount | 大小：$sizeGiB")
            appendLine("DLC：$dpkParts .dpk ($dpkEntries 条目) · 动画 $sdMovies · BGM $bgmFiles")
        }

        val dlg = AlertDialog.Builder(this)
            .setTitle("已识别游戏数据包压缩包")
            .setMessage(infoMsg)
            .setNegativeButton("取消", null)

        if (directPlay && hasCore) {
            dlg.setPositiveButton("零解压直读运行") { _, _ ->
                setGameDirValue(normPath)
                persistPrefs()
                runAssetVerification()
            }
            dlg.setNeutralButton("解压到目录...") { _, _ ->
                showExtractDestinationDialog(normPath)
            }
        } else {
            dlg.setPositiveButton("立即解压到目录...") { _, _ ->
                showExtractDestinationDialog(normPath)
            }
        }
        dlg.show()
    }

    private fun defaultExtractDestForArchive(archivePath: String): String {
        val sdMatch = Regex("^(/storage/[^/]+)/.*").find(archivePath)
        return if (archivePath.startsWith("/storage/emulated/0")) {
            "/storage/emulated/0/DW8"
        } else if (sdMatch != null) {
            "${sdMatch.groupValues[1]}/DW8"
        } else {
            val parent = File(archivePath).parent ?: Environment.getExternalStorageDirectory().absolutePath
            "${parent.trimEnd('/')}/DW8"
        }
    }

    private fun showExtractDestinationDialog(archivePath: String) {
        val defaultDest = defaultExtractDestForArchive(archivePath)
        val input = EditText(this).apply {
            setText(defaultDest)
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#1A222E"))
            setPadding(dp(12), dp(10), dp(12), dp(10))
        }
        activeExtractDestInput = input

        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(18), dp(10), dp(18), dp(6))
            addView(input)
            addView(makeButton("浏览目标目录...") {
                launchExtractDestFolderPicker()
            }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                topMargin = dp(8)
            })
        }

        AlertDialog.Builder(this)
            .setTitle("设置解压目标目录")
            .setView(container)
            .setPositiveButton("开始解压") { _, _ ->
                activeExtractDestInput = null
                val dest = input.text.toString().trim().ifEmpty { defaultDest }
                if (needsAllFilesAccess(dest)) {
                    requestExternalStorageAccess()
                    return@setPositiveButton
                }
                showExtractionProgressDialog(archivePath, dest)
            }
            .setNegativeButton("取消") { _, _ -> activeExtractDestInput = null }
            .setOnDismissListener { activeExtractDestInput = null }
            .show()
    }

    private fun showExtractionProgressDialog(archivePath: String, destDir: String) {
        val startRes = nativeStartArchiveExtract(archivePath, destDir)
        if (startRes != "OK") {
            AlertDialog.Builder(this)
                .setTitle("无法启动解压")
                .setMessage(startRes)
                .setPositiveButton("确定", null)
                .show()
            return
        }

        extractingInProgress = true
        updateActionButtonsEnabled()

        val fileTv = TextView(this).apply {
            text = "正在扫描压缩包..."
            setTextColor(Color.WHITE)
            textSize = 13f
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.MIDDLE
            setPadding(0, 0, 0, dp(8))
        }
        val bar = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            progress = 0
        }
        val statsTv = TextView(this).apply {
            text = "准备中..."
            setTextColor(Color.parseColor("#8CD4FF"))
            textSize = 12f
            setPadding(0, dp(8), 0, 0)
        }
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(14), dp(20), dp(8))
            addView(fileTv)
            addView(bar)
            addView(statsTv)
        }

        val dlg = AlertDialog.Builder(this)
            .setTitle("正在解压 DW8 数据包")
            .setView(box)
            .setCancelable(false)
            .setNegativeButton("取消解压", null)
            .create()
        dlg.show()
        dlg.getButton(AlertDialog.BUTTON_NEGATIVE)?.setOnClickListener {
            it.isEnabled = false
            nativeCancelArchiveExtract()
        }

        val startMs = SystemClock.uptimeMillis()
        fun pollProgress() {
            val cols = nativeGetExtractProgress().split('\t')
            val state = cols.getOrNull(0)?.toIntOrNull() ?: 0
            val fDone = cols.getOrNull(1)?.toLongOrNull() ?: 0L
            val fTotal = cols.getOrNull(2)?.toLongOrNull() ?: 0L
            val bDone = cols.getOrNull(3)?.toLongOrNull() ?: 0L
            val bTotal = cols.getOrNull(4)?.toLongOrNull() ?: 0L
            val curFile = cols.getOrNull(5).orEmpty()
            val msg = cols.getOrNull(6).orEmpty()

            if (curFile.isNotEmpty()) fileTv.text = "正在解压：$curFile"
            val pct = if (bTotal > 0L) (bDone.toDouble() * 100.0 / bTotal.toDouble()).coerceIn(0.0, 100.0) else 0.0
            bar.progress = (pct * 10.0).toInt().coerceIn(0, 1000)
            val elapsedSec = ((SystemClock.uptimeMillis() - startMs).coerceAtLeast(1L)).toDouble() / 1000.0
            val speedMBs = (bDone.toDouble() / (1024.0 * 1024.0)) / elapsedSec
            statsTv.text = String.format("%.1f%% · %.1f MB/s · %d/%d", pct, speedMBs, fDone, fTotal)

            if (state == 1) {
                bar.postDelayed({ pollProgress() }, 200L)
                return
            }

            extractingInProgress = false
            updateActionButtonsEnabled()
            if (dlg.isShowing) dlg.dismiss()

            if (state == 2) {
                setGameDirValue(destDir)
                persistPrefs()
                runAssetVerification()
            } else {
                statusText.text = "Extract state=$state: $msg"
            }
        }
        bar.postDelayed({ pollProgress() }, 200L)
    }

    private fun applyMasterPresetToDetailSpinners(preset: Int) {
        syncingPreset = true
        when (preset) {
            0 -> {
                charSpinner.setSelection(0); fogSpinner.setSelection(0); lodSpinner.setSelection(0)
                texSpinner.setSelection(0); shadowSpinner.setSelection(0); shaderSpinner.setSelection(0)
                postEffectSpinner.setSelection(0)
            }
            1 -> {
                charSpinner.setSelection(1); fogSpinner.setSelection(1); lodSpinner.setSelection(1)
                texSpinner.setSelection(1); shadowSpinner.setSelection(0); shaderSpinner.setSelection(1)
                postEffectSpinner.setSelection(1)
            }
            2 -> {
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
                // Y700 Gen 5 Native 3040x1904 @ 120 Hz 2:1 -> 60 FPS (DRS & SGSR off)
                resSpinner.setSelection(10) // 3040x1904
                windowModeCheck.isChecked = false
                vsyncSpinner.setSelection(1) // 60 FPS 2:1 lock
                filterSpinner.setSelection(0) // Anisotropic 16x
                presetSpinner.setSelection(3) // Custom explicit values
                charSpinner.setSelection(0) // 150 troops
                fogSpinner.setSelection(0) // Farthest
                lodSpinner.setSelection(0) // High
                texSpinner.setSelection(0) // Full-res
                shadowSpinner.setSelection(0) // Dynamic Shadows On
                shaderSpinner.setSelection(0) // High Shader
                postEffectSpinner.setSelection(1) // Standard crisp bloom (no DoF blur)
                movieSpinner.setSelection(0)
                langSpinner.setSelection(1)
                advancedGraphicsContainer.visibility = View.GONE
                graphicsProfileSummary.text = "当前参数：3040×1904 原生直出 · 120Hz 2:1 锁 60 FPS · 16:10 视口（待 Vert+） · 无 DRS/缩放"
            }
            1 -> {
                resSpinner.setSelection(10) // 3040x1904
                windowModeCheck.isChecked = false
                vsyncSpinner.setSelection(1)
                filterSpinner.setSelection(0)
                presetSpinner.setSelection(3)
                charSpinner.setSelection(1) // 100 troops
                fogSpinner.setSelection(1)
                lodSpinner.setSelection(0)
                texSpinner.setSelection(0)
                shadowSpinner.setSelection(1) // Shadows Off for low power
                shaderSpinner.setSelection(1)
                postEffectSpinner.setSelection(2)
                movieSpinner.setSelection(0)
                langSpinner.setSelection(1)
                advancedGraphicsContainer.visibility = View.GONE
                graphicsProfileSummary.text = "当前参数：3040×1904 原生 · 长续航低温档 (<5.5W)"
            }
            else -> {
                advancedGraphicsContainer.visibility = View.VISIBLE
                graphicsProfileSummary.text = "已展开 14 项底层画质参数（0=最高, 1=中, 2=低）"
            }
        }
        syncingPreset = prevSync
    }

    private fun isDebugReproBuild(): Boolean =
        (applicationInfo.flags and android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0

    private fun tokenizeCliArgs(raw: String): List<String> {
        val out = mutableListOf<String>()
        val cur = StringBuilder()
        var inSingle = false
        var inDouble = false
        var i = 0
        while (i < raw.length) {
            val ch = raw[i]
            if (ch == '\\' && i + 1 < raw.length && !inSingle) {
                cur.append(raw[i + 1])
                i += 2
                continue
            }
            if (ch == '\'' && !inDouble) {
                inSingle = !inSingle
                i++
                continue
            }
            if (ch == '"' && !inSingle) {
                inDouble = !inDouble
                i++
                continue
            }
            if (!inSingle && !inDouble && ch.isWhitespace()) {
                if (cur.isNotEmpty()) {
                    out.add(cur.toString())
                    cur.setLength(0)
                }
                i++
                continue
            }
            cur.append(ch)
            i++
        }
        if (cur.isNotEmpty()) out.add(cur.toString())
        return out
    }

    private fun parseDebugReproDiagnosticsIntent(launchIntent: Intent): Boolean {
        val hasDiagExtra = launchIntent.hasExtra("cli_args") ||
            launchIntent.hasExtra("auto_load_save") ||
            launchIntent.hasExtra("gamepad_replay") ||
            launchIntent.hasExtra("input_script") ||
            launchIntent.hasExtra("state_script") ||
            launchIntent.hasExtra("enable_vvl") ||
            launchIntent.hasExtra("max_frames") ||
            launchIntent.hasExtra("dump_frame") ||
            launchIntent.hasExtra("pass_bisect_frame") ||
            launchIntent.hasExtra("pass_bisect_out") ||
            launchIntent.hasExtra("stub_report_json") ||
            launchIntent.hasExtra("micro_probe") ||
            launchIntent.hasExtra("auto_exit")

        if (!isDebugReproBuild()) {
            if (hasDiagExtra) {
                android.util.Log.w("DW8Diag", "Ignoring debug-repro diagnostic intent extras on release build")
            }
            return false
        }
        if (!hasDiagExtra) return false

        diagAutoLoadSavePath = null
        diagGamepadReplay = null
        diagStateScript = null
        diagEnableVvl = false
        diagMaxFrames = 0
        diagDumpFrame = null
        diagPassBisectFrame = 0
        diagPassBisectOut = null
        diagStubReportJson = null
        diagMicroProbeRequested = false
        diagMicroProbeOut = "/sdcard/Download/dw8_device_facts.json"
        diagAutoExit = false

        var autoLaunchFromDiag = false

        // 1) Parse --es cli_args "..."
        val cliRaw = launchIntent.getStringExtra("cli_args")
        if (!cliRaw.isNullOrBlank()) {
            val toks = tokenizeCliArgs(cliRaw)
            var idx = 0
            while (idx < toks.size) {
                val t = toks[idx]
                when {
                    t == "--auto-load-save" -> {
                        if (idx + 1 < toks.size && !toks[idx + 1].startsWith("--")) {
                            diagAutoLoadSavePath = toks[++idx]
                        } else {
                            diagAutoLoadSavePath = "default"
                        }
                        autoLaunchFromDiag = true
                    }
                    t.startsWith("--auto-load-save=") -> {
                        diagAutoLoadSavePath = t.removePrefix("--auto-load-save=").ifBlank { "default" }
                        autoLaunchFromDiag = true
                    }
                    t == "--gamepad-replay" || t == "--input-script" -> {
                        if (idx + 1 < toks.size) diagGamepadReplay = toks[++idx]
                    }
                    t.startsWith("--gamepad-replay=") -> diagGamepadReplay = t.removePrefix("--gamepad-replay=")
                    t.startsWith("--input-script=") -> diagGamepadReplay = t.removePrefix("--input-script=")
                    t == "--state-script" -> {
                        if (idx + 1 < toks.size) diagStateScript = toks[++idx]
                    }
                    t.startsWith("--state-script=") -> diagStateScript = t.removePrefix("--state-script=")
                    t == "--enable-vvl" || t == "--vvl" -> diagEnableVvl = true
                    t == "--max-frames" -> {
                        if (idx + 1 < toks.size) diagMaxFrames = toks[++idx].toIntOrNull() ?: 0
                    }
                    t.startsWith("--max-frames=") -> diagMaxFrames = t.removePrefix("--max-frames=").toIntOrNull() ?: 0
                    t == "--dump-frame" -> {
                        if (idx + 1 < toks.size) diagDumpFrame = toks[++idx]
                    }
                    t.startsWith("--dump-frame=") -> diagDumpFrame = t.removePrefix("--dump-frame=")
                    t == "--pass-bisect-frame" -> {
                        if (idx + 1 < toks.size) diagPassBisectFrame = toks[++idx].toIntOrNull() ?: 0
                    }
                    t.startsWith("--pass-bisect-frame=") -> diagPassBisectFrame = t.removePrefix("--pass-bisect-frame=").toIntOrNull() ?: 0
                    t == "--pass-bisect-out" -> {
                        if (idx + 1 < toks.size) diagPassBisectOut = toks[++idx]
                    }
                    t.startsWith("--pass-bisect-out=") -> diagPassBisectOut = t.removePrefix("--pass-bisect-out=")
                    t == "--stub-report-json" -> {
                        if (idx + 1 < toks.size) diagStubReportJson = toks[++idx]
                    }
                    t.startsWith("--stub-report-json=") -> diagStubReportJson = t.removePrefix("--stub-report-json=")
                    t == "--micro-probe" -> {
                        diagMicroProbeRequested = true
                        if (idx + 1 < toks.size && !toks[idx + 1].startsWith("--")) {
                            diagMicroProbeOut = toks[++idx]
                        }
                    }
                    t.startsWith("--micro-probe=") -> {
                        diagMicroProbeRequested = true
                        diagMicroProbeOut = t.removePrefix("--micro-probe=").ifBlank { diagMicroProbeOut }
                    }
                    t == "--auto-exit" -> diagAutoExit = true
                    t == "--auto-launch" -> autoLaunchFromDiag = true
                }
                idx++
            }
        }

        // 2) Direct Intent extras override cli_args when present
        if (launchIntent.hasExtra("auto_load_save")) {
            val s = launchIntent.getStringExtra("auto_load_save")
            if (!s.isNullOrBlank()) {
                diagAutoLoadSavePath = s
                autoLaunchFromDiag = true
            } else if (launchIntent.getBooleanExtra("auto_load_save", false)) {
                diagAutoLoadSavePath = "default"
                autoLaunchFromDiag = true
            }
        }
        launchIntent.getStringExtra("gamepad_replay")?.takeIf { it.isNotBlank() }?.let { diagGamepadReplay = it }
        launchIntent.getStringExtra("input_script")?.takeIf { it.isNotBlank() }?.let { diagGamepadReplay = it }
        launchIntent.getStringExtra("state_script")?.takeIf { it.isNotBlank() }?.let { diagStateScript = it }
        if (launchIntent.hasExtra("enable_vvl")) {
            diagEnableVvl = launchIntent.getBooleanExtra("enable_vvl", diagEnableVvl)
        }
        if (launchIntent.hasExtra("max_frames")) {
            diagMaxFrames = launchIntent.getIntExtra("max_frames", diagMaxFrames)
        }
        launchIntent.getStringExtra("dump_frame")?.takeIf { it.isNotBlank() }?.let { diagDumpFrame = it }
        if (launchIntent.hasExtra("pass_bisect_frame")) {
            diagPassBisectFrame = launchIntent.getIntExtra("pass_bisect_frame", diagPassBisectFrame)
        }
        launchIntent.getStringExtra("pass_bisect_out")?.takeIf { it.isNotBlank() }?.let { diagPassBisectOut = it }
        launchIntent.getStringExtra("stub_report_json")?.takeIf { it.isNotBlank() }?.let { diagStubReportJson = it }
        if (launchIntent.hasExtra("micro_probe")) {
            diagMicroProbeRequested = launchIntent.getBooleanExtra("micro_probe", diagMicroProbeRequested)
        }
        launchIntent.getStringExtra("micro_probe_out")?.takeIf { it.isNotBlank() }?.let { diagMicroProbeOut = it }
        if (launchIntent.hasExtra("auto_exit")) {
            diagAutoExit = launchIntent.getBooleanExtra("auto_exit", diagAutoExit)
        }

        if (diagEnableVvl) {
            try {
                Os.setenv("DW8_VK_VALIDATION", "1", true)
            } catch (_: Exception) {
            }
            nativeApplyEnvOverrides("", "DW8_VK_VALIDATION=1")
            android.util.Log.i("DW8Diag", "debug-repro VVL enabled via Intent (DW8_VK_VALIDATION=1)")
        }
        if (diagPassBisectFrame > 0 || !diagGamepadReplay.isNullOrBlank() || !diagStateScript.isNullOrBlank() ||
            diagMaxFrames > 0 || !diagDumpFrame.isNullOrBlank()) {
            autoLaunchFromDiag = true
        }
        return autoLaunchFromDiag
    }

    private fun stageIsolatedReproSave(gameDir: String): Pair<Boolean, String> {
        val req = diagAutoLoadSavePath ?: return Pair(true, "")
        val srcFile = if (req.equals("default", ignoreCase = true) || req.equals("true", ignoreCase = true)) {
            val ext = File(gameDir, "dw8_save/TecmoKoei/Shin Sangokumusou 7 TC/Savedata/save.dat")
            if (ext.isFile) ext else getInternalSaveFile()
        } else {
            File(req)
        }
        if (!srcFile.isFile || srcFile.length() <= 0L || srcFile.length() > MAX_SAVE_BYTES) {
            val err = "auto_load_save ERROR: invalid save file '${srcFile.absolutePath}'"
            android.util.Log.e("DW8Diag", err)
            return Pair(false, err)
        }
        val reproDocs = File(filesDir, "diagnostics/repro_docs")
        val reproSaveDir = File(reproDocs, "TecmoKoei/Shin Sangokumusou 7 TC/Savedata")
        reproSaveDir.mkdirs()
        val dstSave = File(reproSaveDir, "save.dat")
        val bytes = srcFile.readBytes()
        if (!AtomicFileUtil.writeAtomic(dstSave, bytes, AtomicPolicy.CRITICAL_DATA)) {
            val err = "auto_load_save ERROR: atomic copy failed -> ${dstSave.absolutePath}"
            android.util.Log.e("DW8Diag", err)
            return Pair(false, err)
        }
        // Mirror any sibling inputmap*.dat into the isolated sandbox
        val srcParent = srcFile.parentFile?.parentFile
        if (srcParent != null && srcParent.isDirectory) {
            for (imap in listOf("inputmap1.dat", "inputmap2.dat", "inputmapm.dat")) {
                val sf = File(srcParent, imap)
                if (sf.isFile && sf.length() in 1..65536) {
                    val df = File(reproDocs, "TecmoKoei/Shin Sangokumusou 7 TC/$imap")
                    df.parentFile?.mkdirs()
                    AtomicFileUtil.writeAtomic(df, sf.readBytes(), AtomicPolicy.REGENERABLE_CACHE)
                }
            }
        }
        // Copy freshly written dw8_config.ini into repro_docs
        val srcIni = File(filesDir, "dw8_docs/dw8_config.ini")
        val dstIni = File(reproDocs, "dw8_config.ini")
        if (srcIni.isFile) {
            AtomicFileUtil.writeAtomic(dstIni, srcIni.readBytes(), AtomicPolicy.REGENERABLE_CACHE)
        }
        val overrides = "DW8_DOCS_DIR=${reproDocs.absolutePath};DW8_CONFIG_INI=${dstIni.absolutePath}"
        nativeApplyEnvOverrides("", overrides)
        android.util.Log.i("DW8Diag", "Isolated repro save staged: ${srcFile.absolutePath} (${bytes.size} B) -> ${dstSave.absolutePath}")
        return Pair(true, reproDocs.absolutePath)
    }

    private fun scheduleMicroProbeRun() {
        if (diagMicroProbeDispatched || !isDebugReproBuild()) return
        diagMicroProbeDispatched = true
        setGameFullscreenMode(true)
        fun runOnce() {
            if (activeSurface == null) {
                surfaceView.postDelayed({ executeMicroProbeWorker() }, 1200L)
            } else {
                executeMicroProbeWorker()
            }
        }
        surfaceView.postDelayed({ runOnce() }, 300L)
    }

    private fun executeMicroProbeWorker() {
        val outPath = diagMicroProbeOut
        Thread({
            val res = try {
                nativeRunDeviceFactsProbe(outPath)
            } catch (t: Throwable) {
                "ERR: exception ${t.message}"
            }
            android.util.Log.i("DW8Probe", "UI result: $res")
            runOnUiThread {
                statusText.text = "MicroProbe: $res"
                if (diagAutoExit) {
                    finish()
                }
            }
        }, "DW8_MicroProbe").start()
    }

    private fun applyIntentOverrides(launchIntent: Intent?): Boolean {
        if (launchIntent == null) return false
        var changed = false
        val intentGameDir = launchIntent.getStringExtra("game_dir")
            ?: launchIntent.getStringExtra("gameDir")
        if (!intentGameDir.isNullOrBlank()) {
            setGameDirValue(intentGameDir)
            changed = true
        }
        if (launchIntent.hasExtra("gpuPowerMode")) {
            gpuPowerSpinner.setSelection(launchIntent.getIntExtra("gpuPowerMode", 0).coerceIn(0, GPU_POWER_LABELS.lastIndex))
            changed = true
        }
        if (launchIntent.hasExtra("graphicsProfile")) {
            val gp = launchIntent.getIntExtra("graphicsProfile", 0).coerceIn(0, GRAPHICS_PROFILE_LABELS.lastIndex)
            val prevSync = syncingPreset
            syncingPreset = true
            graphicsProfileSpinner.setSelection(gp)
            syncingPreset = prevSync
            applyGraphicsProfile(gp)
            changed = true
        }
        if (launchIntent.hasExtra("glyphLayout")) {
            val gl = launchIntent.getIntExtra("glyphLayout", 0).coerceIn(0, GLYPH_LAYOUT_LABELS.lastIndex)
            glyphLayoutSpinner.setSelection(gl)
            syncGlyphLayoutToNative(gl)
            changed = true
        }
        if (changed) {
            persistPrefs()
        }
        val diagAutoLaunch = parseDebugReproDiagnosticsIntent(launchIntent)
        return launchIntent.getBooleanExtra("autoLaunch", false) || diagAutoLaunch
    }

    private fun updateActionButtonsEnabled() {
        val idle = !gameRunning && !stoppingInProgress && !extractingInProgress && !nativeIsGameRunning()
        btnInitDriver.isEnabled = idle
        btnInitDriver.alpha = if (idle) 1.0f else 0.5f
        importSaveButton.isEnabled = idle
        importSaveButton.alpha = if (idle) 1.0f else 0.5f
        exportSaveButton.isEnabled = idle
        exportSaveButton.alpha = if (idle) 1.0f else 0.5f
        if (::backupNowButton.isInitialized) {
            backupNowButton.isEnabled = idle
            backupNowButton.alpha = if (idle) 1.0f else 0.5f
        }
        if (::rollbackBackupButton.isInitialized) {
            rollbackBackupButton.isEnabled = idle
            rollbackBackupButton.alpha = if (idle) 1.0f else 0.5f
        }
        if (::pickArchiveButton.isInitialized) {
            pickArchiveButton.isEnabled = idle
            pickArchiveButton.alpha = if (idle) 1.0f else 0.5f
        }
        if (::extractArchiveButton.isInitialized) {
            extractArchiveButton.isEnabled = idle
            extractArchiveButton.alpha = if (idle) 1.0f else 0.5f
        }
        if (::launchButton.isInitialized && !gameRunning && !stoppingInProgress) {
            launchButton.isEnabled = !extractingInProgress
            launchButton.alpha = if (!extractingInProgress) 1.0f else 0.5f
        }
    }

    private fun runDriverInit(): String {
        if (gameRunning || stoppingInProgress || nativeIsGameRunning()) {
            val msg = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running"
            statusText.text = msg
            return msg
        }
        unpackPrewarmAssets()
        val powerMode = gpuPowerSpinner.selectedItemPosition
        requestY700120HzDisplayMode(powerMode)
        val res = nativeInitDriver(
            applicationInfo.nativeLibraryDir,
            filesDir.absolutePath,
            cacheDir.absolutePath,
            "",
            false,
            powerMode,
            "",
            ""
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
        val hasAllFiles = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Environment.isExternalStorageManager()
        } else {
            true
        }
        if (::grantStorageButton.isInitialized) {
            grantStorageButton.visibility =
                if (needsAllFilesAccess(currentGameDir)) View.VISIBLE else View.GONE
        }
        if (::backupWarnBanner.isInitialized) {
            backupWarnBanner.visibility = if (!hasAllFiles) View.VISIBLE else View.GONE
        }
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
        syncGlyphLayoutToNative(glyphLayoutSpinner.selectedItemPosition)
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
            touchOverlay.setGameSessionActive(false)
            releaseHeldControls()
            updateActionButtonsEnabled()
            launchButton.isEnabled = true
            stopButton.isEnabled = true
            statusText.text = "Exited — ${nativeGetRuntimeStatus()}"
            android.util.Log.i("DW8Diag", "Game session exited cleanly (autoExit=$diagAutoExit, status=${nativeGetRuntimeStatus()})")
            setGameFullscreenMode(false)
            if (isDebugReproBuild() && diagAutoExit) {
                finish()
            }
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
            touchOverlay.setGameSessionActive(false)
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
            syncGlyphLayoutToNative(glyphLayoutSpinner.selectedItemPosition)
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
            statusText.text = "PERMISSION: Please grant All Files Access for $gameDir"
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
        var effectiveMaxFrames = 0
        if (isDebugReproBuild()) {
            val kvs = mutableListOf<String>()
            val stubReportFile = diagStubReportJson?.takeIf { it.isNotBlank() }
                ?: File(filesDir, "diagnostics/stub_hits.json").absolutePath
            File(stubReportFile).parentFile?.mkdirs()
            kvs.add("DW8_STUB_REPORT_JSON=$stubReportFile")
            if (diagEnableVvl) kvs.add("DW8_VK_VALIDATION=1")
            if (!diagGamepadReplay.isNullOrBlank()) kvs.add("DW8_GAMEPAD_REPLAY=${diagGamepadReplay}")
            if (!diagStateScript.isNullOrBlank()) kvs.add("DW8_STATE_SCRIPT=${diagStateScript}")
            if (!diagDumpFrame.isNullOrBlank()) {
                val spec = diagDumpFrame!!
                val colon = spec.indexOf(':')
                if (colon > 0 && spec.substring(0, colon).all { it.isDigit() }) {
                    kvs.add("DW8_DUMP_FRAME_NUM=${spec.substring(0, colon)}")
                    kvs.add("DW8_DUMP_FRAME=${spec.substring(colon + 1)}")
                } else {
                    kvs.add("DW8_DUMP_FRAME=$spec")
                }
            }
            if (diagPassBisectFrame > 0) {
                val outDir = diagPassBisectOut?.takeIf { it.isNotBlank() }
                    ?: "/sdcard/Download/dw8_pass_bisect_f$diagPassBisectFrame"
                kvs.add("DW8_VK_BISECT_FRAME=$diagPassBisectFrame")
                kvs.add("DW8_VK_BISECT_OUT=$outDir")
            }
            if (kvs.isNotEmpty()) {
                nativeApplyEnvOverrides("", kvs.joinToString(";"))
            }
            if (diagAutoLoadSavePath != null) {
                val (okSave, msg) = stageIsolatedReproSave(gameDir)
                if (!okSave) {
                    statusText.text = msg
                    return
                }
            }
            if (diagMaxFrames > 0) {
                effectiveMaxFrames = diagMaxFrames
            }
        }
        launcherOverlayVisible = false
        releaseHeldControls()
        setGameFullscreenMode(true)
        surfaceView.post {
            val started = nativeStartGame(gameDir, effectiveMaxFrames)
            if (started) {
                gameRunning = true
                updateActionButtonsEnabled()
                refreshConnectedPads()
                touchOverlay.setGameSessionActive(true)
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
        touchOverlay.setGameSessionActive(false)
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
            val bufStream = java.io.ByteArrayOutputStream()
            var total = 0L
            contentResolver.openInputStream(uri)?.use { input ->
                val chunk = ByteArray(16384)
                while (true) {
                    val n = input.read(chunk)
                    if (n <= 0) break
                    total += n
                    if (total > MAX_SAVE_BYTES) {
                        throw IllegalStateException("File exceeds 16 MiB save limit")
                    }
                    bufStream.write(chunk, 0, n)
                }
            } ?: return "ERROR: Cannot open selected save file"

            if (total <= 0L) {
                return "ERROR: Selected save.dat is empty"
            }
            if (!AtomicFileUtil.writeAtomic(dst, bufStream.toByteArray(), AtomicPolicy.CRITICAL_DATA)) {
                return "ERROR: Atomic write failed for save.dat"
            }
            // Immediate backup bypassing debounce on SAF import
            nativeTriggerSaveBackup(true, "saf_import")
            "Imported save.dat ($total bytes, atomic + backup triggered)"
        } catch (e: Exception) {
            "ERROR importing save: ${e.message}"
        }
    }

    private fun showSaveBackupsDialog() {
        if (gameRunning || stoppingInProgress || nativeIsGameRunning()) {
            statusText.text = "Cannot rollback backup while game is running"
            return
        }
        val json = nativeListSaveBackupsJson()
        val slotMatches = Regex("\"slot_id\"\\s*:\\s*\"([^\"]+)\"").findAll(json)
            .map { it.groupValues[1] }
            .distinct()
            .toList()
        if (slotMatches.isEmpty()) {
            AlertDialog.Builder(this)
                .setTitle("存档备份")
                .setMessage("暂无可恢复的备份槽位。")
                .setPositiveButton("确定", null)
                .show()
            return
        }
        val items = slotMatches.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle("选择要恢复的备份槽位")
            .setItems(items) { _, which ->
                val res = nativeRollbackSaveBackup(items[which])
                statusText.text = "Rollback(${items[which]}): $res"
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun onExportDiagnosticsClicked() {
        val preInfo = nativeExportDiagnosticsZip("pending").split('\t')
        val buildId = preInfo.getOrNull(0).orEmpty().ifBlank { "unknown" }
        DiagnosticsExporter.exportDiagnosticsZipAsync(
            context = this,
            buildId = buildId,
            includeSave = false
        ) { result ->
            runOnUiThread {
                result.onSuccess { file ->
                    statusText.text = "Diag ZIP exported: ${file.absolutePath}"
                    if (::recoveryBanner.isInitialized) {
                        recoveryBanner.visibility = View.GONE
                    }
                }.onFailure { err ->
                    statusText.text = "ERROR exporting diag ZIP: ${err.message}"
                }
            }
        }
    }

    private fun onMarkIssueClicked(label: String) {
        val stateJson = nativeMarkIssue(label)
        val dir = DiagnosticsExporter.markIssue(this, label, stateJson = stateJson)
        runOnUiThread {
            if (::statusText.isInitialized) {
                statusText.text = "Marked issue: ${dir.name}"
            }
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

    private fun resolveDocumentUriToPath(uri: Uri): String? {
        if ("file".equals(uri.scheme, ignoreCase = true)) {
            return uri.path
        }
        if (DocumentsContract.isDocumentUri(this, uri)) {
            val docId = DocumentsContract.getDocumentId(uri)
            if (docId.startsWith("raw:", ignoreCase = true)) {
                val rawPath = docId.substring(4)
                if (rawPath.startsWith("/")) return rawPath
            }
            val parts = docId.split(":", limit = 2)
            if (parts.size == 2) {
                val volId = parts[0]
                val subPath = parts[1].trimStart('/')
                if (volId.equals("primary", ignoreCase = true)) {
                    val base = Environment.getExternalStorageDirectory().absolutePath
                    val cand = if (subPath.isEmpty()) base else "$base/$subPath"
                    if (File(cand).exists()) return cand
                } else {
                    val directCand = if (subPath.isEmpty()) "/storage/$volId" else "/storage/$volId/$subPath"
                    if (File(directCand).exists()) return directCand
                }
            }
        }
        try {
            contentResolver.openFileDescriptor(uri, "r")?.use { pfd ->
                val target = Os.readlink("/proc/self/fd/${pfd.fd}")
                val normalized = normalizeFuseProcPath(target)
                if (normalized != null && File(normalized).exists()) {
                    return normalized
                }
            }
        } catch (_: Exception) {
        }
        val displayName = queryDocumentDisplayName(uri)
        if (!displayName.isNullOrEmpty()) {
            val primary = Environment.getExternalStorageDirectory()
            val cand = File(File(primary, "Download"), displayName)
            if (cand.exists() && cand.isFile) return cand.absolutePath
        }
        return null
    }

    private fun normalizeFuseProcPath(raw: String): String? {
        if (!raw.startsWith("/")) return null
        val rPrimary = Regex("^/mnt/(?:user|pass_through)/\\d+/(?:emulated/0|primary)/(.*)$").find(raw)
        if (rPrimary != null) return "/storage/emulated/0/${rPrimary.groupValues[1]}"
        if (raw.startsWith("/data/media/0/")) return "/storage/emulated/0/${raw.removePrefix("/data/media/0/")}"
        val rSd = Regex("^/mnt/(?:media_rw|user/\\d+|pass_through/\\d+)/([0-9A-Fa-f]{4}-[0-9A-Fa-f]{4})/(.*)$").find(raw)
        if (rSd != null) return "/storage/${rSd.groupValues[1]}/${rSd.groupValues[2]}"
        if (raw.startsWith("/storage/") && File(raw).exists()) return raw
        return null
    }

    private fun queryDocumentDisplayName(uri: Uri): String? {
        return try {
            contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) c.getString(0) else null
            }
        } catch (_: Exception) {
            null
        }
    }

    private fun requestExternalStorageAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
            try {
                val intent = Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION).apply {
                    data = Uri.parse("package:$packageName")
                }
                startActivity(intent)
            } catch (_: Exception) {
            }
        }
    }

    private fun persistPrefs() {
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().apply {
            putString("gameDir", currentGameDir)
            putInt("gpuPowerMode", gpuPowerSpinner.selectedItemPosition)
            putBoolean("touchEnabled", touchOverlayCheck.isChecked)
            putBoolean("autoHideOnPad", autoHideTouchCheck.isChecked)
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
        updateGameDirDisplay()

        gpuPowerSpinner.setSelection(p.getInt("gpuPowerMode", 0))
        touchOverlayCheck.isChecked = p.getBoolean("touchEnabled", touchProfile.touchEnabled)
        autoHideTouchCheck.isChecked = p.getBoolean("autoHideOnPad", touchProfile.autoHideOnPad)
        touchProfile.touchEnabled = touchOverlayCheck.isChecked
        touchProfile.autoHideOnPad = autoHideTouchCheck.isChecked

        // Default Y700 Pack-7 glyph layout = 0 (Touch)
        glyphLayoutSpinner.setSelection(p.getInt("glyphLayout", 0))
        swapAbxyCheck.isChecked = p.getBoolean("swapAbxy", false)
        rumbleCheck.isChecked = p.getBoolean("rumbleEnabled", true)

        resSpinner.setSelection(p.getInt("Resolution", 10))
        windowModeCheck.isChecked = p.getBoolean("WindowMode", false)
        vsyncSpinner.setSelection(p.getInt("Vsync", 1))
        filterSpinner.setSelection(p.getInt("Filter", 0))
        presetSpinner.setSelection(p.getInt("Setting", 3))
        charSpinner.setSelection(p.getInt("Character", 0))
        fogSpinner.setSelection(p.getInt("Fog", 0))
        lodSpinner.setSelection(p.getInt("LOD", 0))
        texSpinner.setSelection(p.getInt("Texture", 0))
        shadowSpinner.setSelection(p.getInt("Shadow", 0))
        shaderSpinner.setSelection(p.getInt("Shader", 0))
        postEffectSpinner.setSelection(p.getInt("PostEffect", 1))
        movieSpinner.setSelection(p.getInt("MovieMode", 0))
        langSpinner.setSelection(p.getInt("Language", 1))

        bgmSeek.progress = p.getInt("BgmVolume", 15)
        seSeek.progress = p.getInt("SeVolume", 15)
        voiceSeek.progress = p.getInt("VoiceVolume", 15)
        bgmValText.text = bgmSeek.progress.toString()
        seValText.text = seSeek.progress.toString()
        voiceValText.text = voiceSeek.progress.toString()

        val prof = p.getInt("graphicsProfile", 0).coerceIn(0, GRAPHICS_PROFILE_LABELS.lastIndex)
        graphicsProfileSpinner.setSelection(prof)
        syncingPreset = false
        applyGraphicsProfile(prof)
    }

    // ---- Focus-aware UI helpers ----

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
