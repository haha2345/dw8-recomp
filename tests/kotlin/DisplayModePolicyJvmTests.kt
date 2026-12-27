package com.dw8recomp.tests

import com.dw8recomp.DisplayModePolicy
import com.dw8recomp.PowerPolicy

private fun checkEq(actual: Any?, expected: Any?, msg: String) {
    if (actual != expected) {
        throw AssertionError("FAIL: $msg (expected=$expected, actual=$actual)")
    }
}

private fun checkTrue(cond: Boolean, msg: String) {
    if (!cond) {
        throw AssertionError("FAIL: $msg")
    }
}

private fun y700Modes(): List<DisplayModePolicy.DisplayModeCandidate> = listOf(
    DisplayModePolicy.DisplayModeCandidate(modeId = 1, physicalWidth = 3040, physicalHeight = 1904, refreshRate = 120.0f),
    DisplayModePolicy.DisplayModeCandidate(modeId = 2, physicalWidth = 3040, physicalHeight = 1904, refreshRate = 165.0f),
    DisplayModePolicy.DisplayModeCandidate(modeId = 3, physicalWidth = 3040, physicalHeight = 1904, refreshRate = 144.0f),
    DisplayModePolicy.DisplayModeCandidate(modeId = 4, physicalWidth = 3040, physicalHeight = 1904, refreshRate = 90.0f),
    DisplayModePolicy.DisplayModeCandidate(modeId = 5, physicalWidth = 3040, physicalHeight = 1904, refreshRate = 60.0f),
    DisplayModePolicy.DisplayModeCandidate(modeId = 6, physicalWidth = 1920, physicalHeight = 1200, refreshRate = 120.0f)
)

private fun testExactRefreshSelectionZero165Hz() {
    val modes = y700Modes()
    var count165 = 0

    val eco = DisplayModePolicy.selectDisplayMode(modes, DisplayModePolicy.MODE_ECO)
    checkTrue(eco != null, "Eco mode must select a mode")
    checkEq(eco!!.modeId, 5, "Eco must select 60 Hz modeId=5")
    checkEq(eco.refreshRate, 60.0f, "Eco refreshRate must be 60 Hz")
    if (eco.modeId == 2 || eco.refreshRate >= 164.0f) count165++

    val balanced = DisplayModePolicy.selectDisplayMode(modes, DisplayModePolicy.MODE_BALANCED)
    checkTrue(balanced != null, "Balanced mode must select a mode")
    checkEq(balanced!!.modeId, 1, "Balanced must select 120 Hz modeId=1")
    checkEq(balanced.refreshRate, 120.0f, "Balanced refreshRate must be 120 Hz")
    if (balanced.modeId == 2 || balanced.refreshRate >= 164.0f) count165++

    val turbo = DisplayModePolicy.selectDisplayMode(modes, DisplayModePolicy.MODE_TURBO)
    checkTrue(turbo != null, "Turbo mode must select a mode")
    checkEq(turbo!!.modeId, 1, "Turbo must select 120 Hz modeId=1")
    checkEq(turbo.refreshRate, 120.0f, "Turbo refreshRate must be 120 Hz")
    if (turbo.modeId == 2 || turbo.refreshRate >= 164.0f) count165++

    // Also test reversed order & fractional panel Hz (119.99 / 59.94)
    val shuffled = listOf(
        DisplayModePolicy.DisplayModeCandidate(2, 1904, 3040, 165.0f),
        DisplayModePolicy.DisplayModeCandidate(3, 1904, 3040, 144.0f),
        DisplayModePolicy.DisplayModeCandidate(1, 1904, 3040, 119.98f),
        DisplayModePolicy.DisplayModeCandidate(5, 1904, 3040, 59.94f)
    )
    val ecoFrac = DisplayModePolicy.selectDisplayMode(shuffled, DisplayModePolicy.MODE_ECO)
    val balFrac = DisplayModePolicy.selectDisplayMode(shuffled, DisplayModePolicy.MODE_BALANCED)
    val trbFrac = DisplayModePolicy.selectDisplayMode(shuffled, DisplayModePolicy.MODE_TURBO)
    checkEq(ecoFrac?.modeId, 5, "Eco fractional 59.94 Hz must match modeId=5")
    checkEq(balFrac?.modeId, 1, "Balanced fractional 119.98 Hz must match modeId=1")
    checkEq(trbFrac?.modeId, 1, "Turbo fractional 119.98 Hz must match modeId=1")
    if (ecoFrac?.modeId == 2 || balFrac?.modeId == 2 || trbFrac?.modeId == 2) count165++

    checkEq(count165, 0, "165 Hz modeId=2 must be selected 0 times")
}

private fun testFallbackNeverPicks165OverLower() {
    val no120 = listOf(
        DisplayModePolicy.DisplayModeCandidate(2, 3040, 1904, 165.0f),
        DisplayModePolicy.DisplayModeCandidate(4, 3040, 1904, 90.0f),
        DisplayModePolicy.DisplayModeCandidate(5, 3040, 1904, 60.0f)
    )
    val picked = DisplayModePolicy.selectDisplayMode(no120, DisplayModePolicy.MODE_BALANCED)
    checkEq(picked?.modeId, 4, "Without 120 Hz, Balanced must cap at 90 Hz instead of picking 165 Hz")
    checkEq(DisplayModePolicy.selectDisplayMode(emptyList(), DisplayModePolicy.MODE_BALANCED), null, "Empty list returns null")
}

private fun testPowerPolicyD13() {
    // Battery default -> DRS 2 (2280x1428, <7.0 W)
    val balBat = PowerPolicy.evaluate(PowerPolicy.MODE_BALANCED, isCharging = false, isBypassCharging = false)
    checkEq(balBat.drsLevel, 2, "D-13 battery Balanced must default to DRS 2")
    checkEq(balBat.sceneWidth, 2280, "D-13 battery width must be 2280")
    checkEq(balBat.sceneHeight, 1428, "D-13 battery height must be 1428")
    checkEq(balBat.targetRefreshHz, 120.0f, "Balanced target refresh must be 120 Hz")
    checkEq(balBat.preferPowerEfficiency, false, "Balanced NORMAL must not force pe=true")

    val ecoBat = PowerPolicy.evaluate(PowerPolicy.MODE_ECO, isCharging = false, isBypassCharging = false)
    checkEq(ecoBat.drsLevel, 2, "Eco battery must use DRS 2")
    checkEq(ecoBat.targetRefreshHz, 60.0f, "Eco target refresh must be 60 Hz")
    checkEq(ecoBat.preferPowerEfficiency, true, "Eco must set pe=true")

    val trbBat = PowerPolicy.evaluate(PowerPolicy.MODE_TURBO, isCharging = false, isBypassCharging = false)
    checkEq(trbBat.drsLevel, 2, "D-13 battery Turbo must still default to DRS 2")
    checkEq(trbBat.targetRefreshHz, 120.0f, "Turbo target refresh must be 120 Hz")
    checkEq(trbBat.preferPowerEfficiency, false, "Turbo NORMAL must set pe=false")

    // Bypass charging -> full 3040x1904 (DRS 0)
    val balBypass = PowerPolicy.evaluate(PowerPolicy.MODE_BALANCED, isCharging = false, isBypassCharging = true)
    checkEq(balBypass.drsLevel, 0, "D-13 bypass charging must restore DRS 0")
    checkEq(balBypass.sceneWidth, 3040, "D-13 bypass width must be 3040")
    checkEq(balBypass.sceneHeight, 1904, "D-13 bypass height must be 1904")

    // Thermal critical overrides bypass back to DRS 2 + pe=true
    val critBypass = PowerPolicy.evaluate(PowerPolicy.MODE_TURBO, isCharging = false, isBypassCharging = true, thermalLevel = 3)
    checkEq(critBypass.drsLevel, 2, "CRITICAL thermal must cap bypass back to DRS 2")
    checkEq(critBypass.preferPowerEfficiency, true, "CRITICAL thermal must escalate pe=true")
}

fun main() {
    testExactRefreshSelectionZero165Hz()
    testFallbackNeverPicks165OverLower()
    testPowerPolicyD13()
    println("PASS DisplayModePolicyJvmTests (Eco=60Hz id=5, Balanced&Turbo=120Hz id=1, 165Hz=0, D-13 battery DRS2 / bypass DRS0)")
}
