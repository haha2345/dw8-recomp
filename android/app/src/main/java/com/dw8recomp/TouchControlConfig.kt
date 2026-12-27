package com.dw8recomp

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * Clean-room Y700 Tablet Musou Touch & Gamepad Configuration Schema (`touch_config_v1.json`).
 *
 * Maps directly to runtime/input/sdl_input_backend.h XInput bitmasks and
 * DirectInput DIK_* scancodes for Dynasty Warriors 8: XLCE.
 */
object Dw8TouchConstants {
    // XInput-compatible bitmasks matching runtime/input/sdl_input_backend.h
    const val XINPUT_DPAD_UP = 0x0001
    const val XINPUT_DPAD_DOWN = 0x0002
    const val XINPUT_DPAD_LEFT = 0x0004
    const val XINPUT_DPAD_RIGHT = 0x0008
    const val XINPUT_START = 0x0010
    const val XINPUT_BACK = 0x0020
    const val XINPUT_LEFT_THUMB = 0x0040
    const val XINPUT_RIGHT_THUMB = 0x0080
    const val XINPUT_LEFT_SHOULDER = 0x0100
    const val XINPUT_RIGHT_SHOULDER = 0x0200
    const val XINPUT_A = 0x1000
    const val XINPUT_B = 0x2000
    const val XINPUT_X = 0x4000
    const val XINPUT_Y = 0x8000

    const val DIK_ESCAPE = 0x01
    const val DIK_RETURN = 0x1C
    const val DIK_SPACE = 0x39
}

enum class Dw8TouchShape { CIRCLE, PILL }

enum class Dw8TouchActionKind {
    NONE,
    XINPUT_BTN,
    XINPUT_AXIS_LT,
    XINPUT_AXIS_RT,
    DIK_KEY
}

data class Dw8TouchActionSpec(
    val kind: Dw8TouchActionKind = Dw8TouchActionKind.NONE,
    val code: Int = 0
) {
    fun encode(): String = when (kind) {
        Dw8TouchActionKind.NONE -> "NONE"
        Dw8TouchActionKind.XINPUT_BTN -> "XBTN:$code"
        Dw8TouchActionKind.XINPUT_AXIS_LT -> "XAXIS:LT"
        Dw8TouchActionKind.XINPUT_AXIS_RT -> "XAXIS:RT"
        Dw8TouchActionKind.DIK_KEY -> "DIK:$code"
    }

    companion object {
        fun decode(raw: String?): Dw8TouchActionSpec {
            if (raw.isNullOrBlank() || raw == "NONE") return Dw8TouchActionSpec()
            return when {
                raw.startsWith("XBTN:") -> Dw8TouchActionSpec(
                    Dw8TouchActionKind.XINPUT_BTN, raw.removePrefix("XBTN:").toIntOrNull() ?: 0
                )
                raw == "XAXIS:LT" -> Dw8TouchActionSpec(Dw8TouchActionKind.XINPUT_AXIS_LT, 4)
                raw == "XAXIS:RT" -> Dw8TouchActionSpec(Dw8TouchActionKind.XINPUT_AXIS_RT, 5)
                raw.startsWith("DIK:") -> Dw8TouchActionSpec(
                    Dw8TouchActionKind.DIK_KEY, raw.removePrefix("DIK:").toIntOrNull() ?: 0
                )
                else -> Dw8TouchActionSpec()
            }
        }

        fun xbtn(mask: Int) = Dw8TouchActionSpec(Dw8TouchActionKind.XINPUT_BTN, mask)
        fun lt() = Dw8TouchActionSpec(Dw8TouchActionKind.XINPUT_AXIS_LT, 4)
        fun rt() = Dw8TouchActionSpec(Dw8TouchActionKind.XINPUT_AXIS_RT, 5)
        fun dik(code: Int) = Dw8TouchActionSpec(Dw8TouchActionKind.DIK_KEY, code)
    }
}

data class Dw8TouchButtonSpec(
    val id: String,
    var label: String,
    var subLabel: String,
    var nx: Float,
    var ny: Float,
    var scale: Float = 1.0f,
    var idleAlpha: Float = 0.34f,
    var activeAlpha: Float = 0.86f,
    var accentColor: Int = 0xFF4FC3F7.toInt(),
    var visible: Boolean = true,
    var shape: Dw8TouchShape = Dw8TouchShape.CIRCLE,
    var action: Dw8TouchActionSpec = Dw8TouchActionSpec()
) {
    fun toJson(): JSONObject = JSONObject().apply {
        put("id", id)
        put("label", label)
        put("subLabel", subLabel)
        put("nx", nx.toDouble())
        put("ny", ny.toDouble())
        put("scale", scale.toDouble())
        put("idleAlpha", idleAlpha.toDouble())
        put("activeAlpha", activeAlpha.toDouble())
        put("accentColor", accentColor)
        put("visible", visible)
        put("shape", shape.name)
        put("action", action.encode())
    }

    companion object {
        fun fromJson(o: JSONObject): Dw8TouchButtonSpec = Dw8TouchButtonSpec(
            id = o.optString("id", "btn"),
            label = o.optString("label", "BTN"),
            subLabel = o.optString("subLabel", ""),
            nx = o.optDouble("nx", 0.5).toFloat().coerceIn(0.03f, 0.97f),
            ny = o.optDouble("ny", 0.5).toFloat().coerceIn(0.04f, 0.96f),
            scale = o.optDouble("scale", 1.0).toFloat().coerceIn(0.6f, 1.8f),
            idleAlpha = o.optDouble("idleAlpha", 0.34).toFloat().coerceIn(0.10f, 0.95f),
            activeAlpha = o.optDouble("activeAlpha", 0.86).toFloat().coerceIn(0.25f, 1.0f),
            accentColor = o.optInt("accentColor", 0xFF4FC3F7.toInt()),
            visible = o.optBoolean("visible", true),
            shape = runCatching {
                Dw8TouchShape.valueOf(o.optString("shape", "CIRCLE"))
            }.getOrDefault(Dw8TouchShape.CIRCLE),
            action = Dw8TouchActionSpec.decode(o.optString("action", "NONE"))
        )
    }
}

data class Dw8TouchStickConfig(
    var floating: Boolean = true,
    var anchorNx: Float = 0.14f,
    var anchorNy: Float = 0.62f,
    var radiusDp: Float = 80f,
    var deadzone: Float = 0.04f
) {
    fun toJson(): JSONObject = JSONObject().apply {
        put("floating", floating)
        put("anchorNx", anchorNx.toDouble())
        put("anchorNy", anchorNy.toDouble())
        put("radiusDp", radiusDp.toDouble())
        put("deadzone", deadzone.toDouble())
    }

    companion object {
        fun fromJson(o: JSONObject?): Dw8TouchStickConfig = if (o == null) Dw8TouchStickConfig() else Dw8TouchStickConfig(
            floating = o.optBoolean("floating", true),
            anchorNx = o.optDouble("anchorNx", 0.14).toFloat().coerceIn(0.08f, 0.40f),
            anchorNy = o.optDouble("anchorNy", 0.62).toFloat().coerceIn(0.25f, 0.85f),
            radiusDp = o.optDouble("radiusDp", 80.0).toFloat().coerceIn(56f, 150f),
            deadzone = o.optDouble("deadzone", 0.04).toFloat().coerceIn(0.0f, 0.20f)
        )
    }
}

data class Dw8CameraTouchConfig(
    var sensX: Float = 1.15f,
    var sensY: Float = 0.95f,
    var invertY: Boolean = false
) {
    fun toJson(): JSONObject = JSONObject().apply {
        put("sensX", sensX.toDouble())
        put("sensY", sensY.toDouble())
        put("invertY", invertY)
    }

    companion object {
        fun fromJson(o: JSONObject?): Dw8CameraTouchConfig = if (o == null) Dw8CameraTouchConfig() else Dw8CameraTouchConfig(
            sensX = o.optDouble("sensX", 1.15).toFloat().coerceIn(0.3f, 3.0f),
            sensY = o.optDouble("sensY", 0.95).toFloat().coerceIn(0.3f, 3.0f),
            invertY = o.optBoolean("invertY", false)
        )
    }
}

data class Dw8TouchProfile(
    var schemaVersion: Int = 1,
    var activePresetId: String = PRESET_Y700_MUSOU,
    var touchEnabled: Boolean = true,
    var autoHideOnPad: Boolean = true,
    var overlayOpacityScale: Float = 1.0f,
    var leftStick: Dw8TouchStickConfig = Dw8TouchStickConfig(),
    var camera: Dw8CameraTouchConfig = Dw8CameraTouchConfig(),
    val buttons: MutableList<Dw8TouchButtonSpec> = mutableListOf()
) {
    fun toJson(): JSONObject = JSONObject().apply {
        put("schemaVersion", schemaVersion)
        put("activePresetId", activePresetId)
        put("touchEnabled", touchEnabled)
        put("autoHideOnPad", autoHideOnPad)
        put("overlayOpacityScale", overlayOpacityScale.toDouble())
        put("leftStick", leftStick.toJson())
        put("camera", camera.toJson())
        put("buttons", JSONArray().apply { buttons.forEach { put(it.toJson()) } })
    }

    companion object {
        const val PRESET_Y700_MUSOU = "preset_y700_musou_default"

        fun fromJson(o: JSONObject): Dw8TouchProfile {
            val base = Dw8TouchPresetFactory.buildDefault()
            val list = mutableListOf<Dw8TouchButtonSpec>()
            val arr = o.optJSONArray("buttons")
            if (arr != null && arr.length() > 0) {
                for (i in 0 until arr.length()) {
                    arr.optJSONObject(i)?.let { list.add(Dw8TouchButtonSpec.fromJson(it)) }
                }
            }
            if (list.isEmpty()) {
                list.addAll(base.buttons)
            }
            return Dw8TouchProfile(
                schemaVersion = o.optInt("schemaVersion", 1),
                activePresetId = o.optString("activePresetId", PRESET_Y700_MUSOU),
                touchEnabled = o.optBoolean("touchEnabled", true),
                autoHideOnPad = o.optBoolean("autoHideOnPad", true),
                overlayOpacityScale = o.optDouble("overlayOpacityScale", 1.0).toFloat().coerceIn(0.25f, 1.5f),
                leftStick = Dw8TouchStickConfig.fromJson(o.optJSONObject("leftStick")),
                camera = Dw8CameraTouchConfig.fromJson(o.optJSONObject("camera")),
                buttons = list
            )
        }
    }
}

object Dw8TouchPresetFactory {
    private const val CONFIG_FILE_NAME = "touch_config_v1.json"

    fun buildDefault(): Dw8TouchProfile {
        val btns = mutableListOf(
            // Primary Musou Right-Thumb Arc (8.8" 3040x1904 ergonomic reach)
            Dw8TouchButtonSpec(
                id = "normal_atk", label = "普通", subLabel = "N",
                nx = 0.80f, ny = 0.72f, scale = 1.18f,
                idleAlpha = 0.38f, activeAlpha = 0.90f,
                accentColor = 0xFF29B6F6.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_X)
            ),
            Dw8TouchButtonSpec(
                id = "charge_atk", label = "蓄力", subLabel = "C",
                nx = 0.84f, ny = 0.53f, scale = 1.04f,
                idleAlpha = 0.36f, activeAlpha = 0.88f,
                accentColor = 0xFFFFB74D.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_Y)
            ),
            Dw8TouchButtonSpec(
                id = "musou", label = "无双", subLabel = "M",
                nx = 0.92f, ny = 0.64f, scale = 1.06f,
                idleAlpha = 0.38f, activeAlpha = 0.90f,
                accentColor = 0xFFEF5350.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_B)
            ),
            Dw8TouchButtonSpec(
                id = "jump", label = "跳跃", subLabel = "J",
                nx = 0.72f, ny = 0.84f, scale = 0.96f,
                idleAlpha = 0.34f, activeAlpha = 0.86f,
                accentColor = 0xFF26A69A.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_A)
            ),
            // Guard, Switch Officer/Weapon, Rage Awakening
            Dw8TouchButtonSpec(
                id = "guard", label = "防御", subLabel = "L1",
                nx = 0.92f, ny = 0.43f, scale = 0.90f,
                idleAlpha = 0.32f, activeAlpha = 0.85f,
                accentColor = 0xFF90CAF9.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_LEFT_SHOULDER)
            ),
            Dw8TouchButtonSpec(
                id = "switch_officer", label = "易武", subLabel = "R1",
                nx = 0.70f, ny = 0.62f, scale = 0.88f,
                idleAlpha = 0.32f, activeAlpha = 0.85f,
                accentColor = 0xFFCE93D8.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_RIGHT_SHOULDER)
            ),
            Dw8TouchButtonSpec(
                id = "rage_awakening", label = "觉醒", subLabel = "R2",
                nx = 0.82f, ny = 0.34f, scale = 0.86f,
                idleAlpha = 0.30f, activeAlpha = 0.85f,
                accentColor = 0xFFFF8A65.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.rt()
            ),
            // Left-Side Mount / D-Pad / Map / Pause
            Dw8TouchButtonSpec(
                id = "call_horse", label = "唤马", subLabel = "L2",
                nx = 0.075f, ny = 0.32f, scale = 0.90f,
                idleAlpha = 0.34f, activeAlpha = 0.86f,
                accentColor = 0xFFA5D6A7.toInt(), shape = Dw8TouchShape.CIRCLE,
                action = Dw8TouchActionSpec.lt()
            ),
            Dw8TouchButtonSpec(
                id = "dpad_left", label = "左", subLabel = "",
                nx = 0.055f, ny = 0.17f, scale = 0.72f,
                idleAlpha = 0.28f, activeAlpha = 0.82f,
                accentColor = 0xFFB0BEC5.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_DPAD_LEFT)
            ),
            Dw8TouchButtonSpec(
                id = "dpad_right", label = "右", subLabel = "",
                nx = 0.135f, ny = 0.17f, scale = 0.72f,
                idleAlpha = 0.28f, activeAlpha = 0.82f,
                accentColor = 0xFFB0BEC5.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_DPAD_RIGHT)
            ),
            Dw8TouchButtonSpec(
                id = "dpad_up", label = "上", subLabel = "",
                nx = 0.095f, ny = 0.11f, scale = 0.70f,
                idleAlpha = 0.28f, activeAlpha = 0.82f,
                accentColor = 0xFFB0BEC5.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_DPAD_UP)
            ),
            Dw8TouchButtonSpec(
                id = "dpad_down", label = "下", subLabel = "",
                nx = 0.095f, ny = 0.23f, scale = 0.70f,
                idleAlpha = 0.28f, activeAlpha = 0.82f,
                accentColor = 0xFFB0BEC5.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_DPAD_DOWN)
            ),
            Dw8TouchButtonSpec(
                id = "map_toggle", label = "地图", subLabel = "MAP",
                nx = 0.19f, ny = 0.06f, scale = 0.82f,
                idleAlpha = 0.30f, activeAlpha = 0.84f,
                accentColor = 0xFF81D4FA.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_BACK)
            ),
            Dw8TouchButtonSpec(
                id = "pause_menu", label = "暂停", subLabel = "PAUSE",
                nx = 0.88f, ny = 0.06f, scale = 0.82f,
                idleAlpha = 0.30f, activeAlpha = 0.84f,
                accentColor = 0xFFFFCC80.toInt(), shape = Dw8TouchShape.PILL,
                action = Dw8TouchActionSpec.xbtn(Dw8TouchConstants.XINPUT_START)
            )
        )
        return Dw8TouchProfile(buttons = btns)
    }

    fun load(context: Context): Dw8TouchProfile {
        val f = File(context.filesDir, CONFIG_FILE_NAME)
        val raw = AtomicFileUtil.readTextWithBakFallback(f) { text ->
            try {
                JSONObject(text)
                true
            } catch (_: Exception) {
                false
            }
        } ?: return buildDefault()
        return try {
            Dw8TouchProfile.fromJson(JSONObject(raw))
        } catch (_: Exception) {
            buildDefault()
        }
    }

    fun save(context: Context, profile: Dw8TouchProfile) {
        try {
            val f = File(context.filesDir, CONFIG_FILE_NAME)
            AtomicFileUtil.writeAtomicText(
                f,
                profile.toJson().toString(2),
                AtomicPolicy.CRITICAL_DATA
            )
        } catch (_: Exception) {
        }
    }
}
