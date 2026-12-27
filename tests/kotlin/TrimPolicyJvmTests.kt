package com.dw8recomp

/**
 * Pure JVM unit tests for TrimPolicy (M2.8 / P1-19).
 * Uses zero external dependencies so run_kotlin_jvm_tests.sh runs 100% offline.
 */
object TrimPolicyJvmTests {
    private var passed = 0

    private fun check(cond: Boolean, msg: String) {
        if (!cond) {
            throw AssertionError("FAIL: $msg")
        }
        passed++
    }

    private fun testLevelMapping() {
        val none = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_RUNNING_MODERATE)
        check(none.action == TrimPolicy.TrimAction.NONE, "RUNNING_MODERATE -> NONE")
        check(!none.shouldInvokeNativeReclaim, "RUNNING_MODERATE should not reclaim")
        check(!none.dropCaches, "RUNNING_MODERATE should not drop caches")

        val low = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_RUNNING_LOW)
        check(low.action == TrimPolicy.TrimAction.SOFT_RECLAIM, "RUNNING_LOW -> SOFT_RECLAIM")
        check(low.shouldInvokeNativeReclaim, "RUNNING_LOW should reclaim")
        check(!low.dropCaches, "RUNNING_LOW should not drop caches aggressively")

        val crit = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_RUNNING_CRITICAL)
        check(crit.action == TrimPolicy.TrimAction.AGGRESSIVE_RECLAIM, "RUNNING_CRITICAL -> AGGRESSIVE_RECLAIM")
        check(crit.shouldInvokeNativeReclaim && crit.dropCaches, "RUNNING_CRITICAL drops caches")

        val hidden = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_UI_HIDDEN)
        check(hidden.action == TrimPolicy.TrimAction.AGGRESSIVE_RECLAIM, "UI_HIDDEN -> AGGRESSIVE_RECLAIM")
        check(hidden.shouldInvokeNativeReclaim, "UI_HIDDEN should reclaim")

        val bg = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_BACKGROUND)
        check(bg.action == TrimPolicy.TrimAction.AGGRESSIVE_RECLAIM, "BACKGROUND -> AGGRESSIVE_RECLAIM")

        val mod = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_MODERATE)
        check(mod.action == TrimPolicy.TrimAction.AGGRESSIVE_RECLAIM, "MODERATE -> AGGRESSIVE_RECLAIM")

        val comp = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_COMPLETE)
        check(comp.action == TrimPolicy.TrimAction.CRITICAL_FLUSH, "COMPLETE -> CRITICAL_FLUSH")
        check(comp.shouldInvokeNativeReclaim && comp.dropCaches, "COMPLETE flushes and drops caches")
    }

    private fun testKillSwitch() {
        val off = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_COMPLETE, "0")
        check(!off.envEnabled, "DW8_TRIM_MEMORY=0 disables policy")
        check(off.action == TrimPolicy.TrimAction.NONE, "disabled action must be NONE")
        check(!off.shouldInvokeNativeReclaim, "disabled must not invoke native reclaim")
        check(!off.dropCaches, "disabled must not drop caches")

        val defNull = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_RUNNING_LOW, null)
        check(defNull.envEnabled && defNull.shouldInvokeNativeReclaim, "null env defaults enabled")

        val defEmpty = TrimPolicy.evaluate(TrimPolicy.TRIM_MEMORY_RUNNING_LOW, "")
        check(defEmpty.envEnabled && defEmpty.shouldInvokeNativeReclaim, "empty env defaults enabled")
    }

    private fun testLabelsAndBounds() {
        val neg = TrimPolicy.evaluate(-1)
        check(neg.action == TrimPolicy.TrimAction.NONE && !neg.shouldInvokeNativeReclaim, "negative level -> NONE")
        check(TrimPolicy.labelForLevel(TrimPolicy.TRIM_MEMORY_COMPLETE) == "COMPLETE", "COMPLETE label")
        check(TrimPolicy.labelForLevel(TrimPolicy.TRIM_MEMORY_UI_HIDDEN) == "UI_HIDDEN", "UI_HIDDEN label")
        check(TrimPolicy.labelForLevel(99) == "LEVEL_99", "custom level label")
    }

    fun runAll(): Int {
        testLevelMapping()
        testKillSwitch()
        testLabelsAndBounds()
        return passed
    }
}

fun main() {
    val count = TrimPolicyJvmTests.runAll()
    println("[TrimPolicyJvmTests] PASS ($count assertions)")
}
