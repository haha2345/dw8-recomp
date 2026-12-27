package com.dw8recomp

/**
 * Pure-Kotlin Android onTrimMemory() policy for Lenovo Legion Y700 Gen 5 (TB323FU).
 *
 * Maps Android ComponentCallbacks2 TRIM_MEMORY_* levels to deterministic native
 * memory-reclaim actions while honoring the DW8_TRIM_MEMORY runtime kill-switch.
 *
 * Keep integer constants aligned with android.content.ComponentCallbacks2 so this
 * module remains 100% pure JVM unit-testable without an Android framework stub.
 */
object TrimPolicy {
    const val TRIM_MEMORY_COMPLETE = 80
    const val TRIM_MEMORY_MODERATE = 60
    const val TRIM_MEMORY_BACKGROUND = 40
    const val TRIM_MEMORY_UI_HIDDEN = 20
    const val TRIM_MEMORY_RUNNING_CRITICAL = 15
    const val TRIM_MEMORY_RUNNING_LOW = 10
    const val TRIM_MEMORY_RUNNING_MODERATE = 5

    enum class TrimAction {
        NONE,
        SOFT_RECLAIM,
        AGGRESSIVE_RECLAIM,
        CRITICAL_FLUSH
    }

    data class TrimDecision(
        val level: Int,
        val action: TrimAction,
        val shouldInvokeNativeReclaim: Boolean,
        val dropCaches: Boolean,
        val envEnabled: Boolean
    )

    fun isEnvEnabled(rawEnv: String?): Boolean {
        if (rawEnv.isNullOrEmpty()) return true
        return rawEnv != "0"
    }

    fun actionForLevel(level: Int): TrimAction = when {
        level >= TRIM_MEMORY_COMPLETE -> TrimAction.CRITICAL_FLUSH
        level >= TRIM_MEMORY_BACKGROUND -> TrimAction.AGGRESSIVE_RECLAIM
        level >= TRIM_MEMORY_RUNNING_CRITICAL -> TrimAction.AGGRESSIVE_RECLAIM
        level >= TRIM_MEMORY_RUNNING_LOW -> TrimAction.SOFT_RECLAIM
        else -> TrimAction.NONE
    }

    fun evaluate(level: Int, rawEnv: String? = "1"): TrimDecision {
        val enabled = isEnvEnabled(rawEnv)
        if (!enabled) {
            return TrimDecision(
                level = level,
                action = TrimAction.NONE,
                shouldInvokeNativeReclaim = false,
                dropCaches = false,
                envEnabled = false
            )
        }
        val action = actionForLevel(level)
        val shouldReclaim = action != TrimAction.NONE
        val dropCaches = (action == TrimAction.AGGRESSIVE_RECLAIM ||
            action == TrimAction.CRITICAL_FLUSH)
        return TrimDecision(
            level = level,
            action = action,
            shouldInvokeNativeReclaim = shouldReclaim,
            dropCaches = dropCaches,
            envEnabled = true
        )
    }

    fun labelForLevel(level: Int): String = when (level) {
        TRIM_MEMORY_COMPLETE -> "COMPLETE"
        TRIM_MEMORY_MODERATE -> "MODERATE"
        TRIM_MEMORY_BACKGROUND -> "BACKGROUND"
        TRIM_MEMORY_UI_HIDDEN -> "UI_HIDDEN"
        TRIM_MEMORY_RUNNING_CRITICAL -> "RUNNING_CRITICAL"
        TRIM_MEMORY_RUNNING_LOW -> "RUNNING_LOW"
        TRIM_MEMORY_RUNNING_MODERATE -> "RUNNING_MODERATE"
        else -> "LEVEL_$level"
    }
}
