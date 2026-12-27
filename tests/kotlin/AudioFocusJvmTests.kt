package com.dw8recomp.tests

import com.dw8recomp.AudioFocusStateMachine
import com.dw8recomp.GameSirX5LiteProfile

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

private fun checkNear(actual: Float, expected: Float, eps: Float, msg: String) {
    if (kotlin.math.abs(actual - expected) > eps) {
        throw AssertionError("FAIL: $msg (expected=$expected +/- $eps, actual=$actual)")
    }
}

private fun testInitialState() {
    val sm = AudioFocusStateMachine()
    checkEq(sm.pauseReasons, 0, "initial pauseReasons must be 0")
    checkTrue(!sm.isPaused, "initial isPaused must be false")
    checkTrue(!sm.ducked, "initial ducked must be false")
    checkTrue(!sm.noisyResumeBannerVisible, "initial banner must be hidden")
    checkTrue(sm.shouldAutoRequestFocusOnResume(), "should auto-request focus initially")
}

private fun testCanDuckWithoutPausing() {
    val sm = AudioFocusStateMachine()
    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT_CAN_DUCK)
    checkEq(sm.pauseReasons, 0, "CAN_DUCK must not set any pause bit")
    checkTrue(!sm.isPaused, "CAN_DUCK must keep playing")
    checkTrue(sm.ducked, "CAN_DUCK must set ducked=true")

    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_GAIN)
    checkEq(sm.pauseReasons, 0, "GAIN keeps pauseReasons=0")
    checkTrue(!sm.ducked, "GAIN must clear ducked")
}

private fun testTransientAndPermanentLoss() {
    val sm = AudioFocusStateMachine()
    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT)
    checkEq(sm.pauseReasons, AudioFocusStateMachine.PAUSE_FOCUS, "LOSS_TRANSIENT sets PAUSE_FOCUS")
    checkTrue(sm.isPaused, "LOSS_TRANSIENT pauses")
    checkTrue(!sm.permanentLossNeedsManualResume, "LOSS_TRANSIENT allows auto-resume on GAIN")
    checkTrue(sm.shouldAutoRequestFocusOnResume(), "auto-request allowed after transient loss")

    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_GAIN)
    checkEq(sm.pauseReasons, 0, "GAIN clears PAUSE_FOCUS after transient loss")
    checkTrue(!sm.isPaused, "resumes when no other pause reason set")

    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS)
    checkEq(sm.pauseReasons, AudioFocusStateMachine.PAUSE_FOCUS, "LOSS sets PAUSE_FOCUS")
    checkTrue(sm.permanentLossNeedsManualResume, "LOSS marks manual resume required")
    checkTrue(!sm.shouldAutoRequestFocusOnResume(), "LOSS must not auto-request focus on resume")

    val ev = sm.onExplicitFocusRequestGranted()
    checkEq(ev, AudioFocusStateMachine.FOCUS_GAIN, "explicit focus grant returns FOCUS_GAIN")
    checkTrue(!sm.permanentLossNeedsManualResume, "explicit grant clears manual-resume flag")
    checkEq(sm.pauseReasons, 0, "explicit grant resumes when no other reason held")
}

private fun testGainNeverClearsNoisyAppOrSurface() {
    val sm = AudioFocusStateMachine()
    sm.setAppPaused(true)
    sm.setSurfacePaused(true)
    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_BECOMING_NOISY)
    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT)

    checkTrue(sm.noisyResumeBannerVisible, "BECOMING_NOISY shows noisyResumeBanner")
    val expectedAll = AudioFocusStateMachine.PAUSE_APP or
        AudioFocusStateMachine.PAUSE_SURFACE or
        AudioFocusStateMachine.PAUSE_NOISY or
        AudioFocusStateMachine.PAUSE_FOCUS
    checkEq(sm.pauseReasons, expectedAll, "all four pause bits set independently")

    sm.onFocusEvent(AudioFocusStateMachine.FOCUS_GAIN)
    val expectedAfterGain = AudioFocusStateMachine.PAUSE_APP or
        AudioFocusStateMachine.PAUSE_SURFACE or
        AudioFocusStateMachine.PAUSE_NOISY
    checkEq(sm.pauseReasons, expectedAfterGain, "GAIN must preserve NOISY, APP, and SURFACE")
    checkTrue(sm.isPaused, "still paused after GAIN while other reasons remain")
    checkTrue(sm.noisyResumeBannerVisible, "GAIN must not hide noisyResumeBanner")

    sm.setAppPaused(false)
    sm.setSurfacePaused(false)
    checkEq(sm.pauseReasons, AudioFocusStateMachine.PAUSE_NOISY, "only PAUSE_NOISY remains")
    checkTrue(sm.isPaused, "still paused until user confirms noisy resume")

    val clearEv = sm.onUserConfirmNoisyResume()
    checkEq(clearEv, AudioFocusStateMachine.FOCUS_CLEAR_NOISY, "confirm emits FOCUS_CLEAR_NOISY")
    checkEq(sm.pauseReasons, 0, "user confirm clears PAUSE_NOISY")
    checkTrue(!sm.isPaused, "resumes once last reason cleared")
    checkTrue(!sm.noisyResumeBannerVisible, "banner hidden after user confirm")
}

private fun testEnvDisableFlags() {
    val noFocus = AudioFocusStateMachine(focusDisabled = true, duckDisabled = false)
    noFocus.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS)
    noFocus.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT_CAN_DUCK)
    checkEq(noFocus.pauseReasons, 0, "focusDisabled ignores LOSS")
    checkTrue(!noFocus.ducked, "focusDisabled ignores CAN_DUCK")
    noFocus.onFocusEvent(AudioFocusStateMachine.FOCUS_BECOMING_NOISY)
    checkEq(noFocus.pauseReasons, AudioFocusStateMachine.PAUSE_NOISY, "BECOMING_NOISY still active")

    val noDuck = AudioFocusStateMachine(focusDisabled = false, duckDisabled = true)
    noDuck.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT_CAN_DUCK)
    checkTrue(!noDuck.ducked, "duckDisabled prevents ducking")
    noDuck.onFocusEvent(AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT)
    checkEq(noDuck.pauseReasons, AudioFocusStateMachine.PAUSE_FOCUS, "duckDisabled keeps focus pause")
}

private fun testGameSirX5LiteProfile() {
    checkEq(GameSirX5LiteProfile.VENDOR_ID, 0x3537, "GameSir X5 Lite VID")
    checkEq(GameSirX5LiteProfile.PRODUCT_ID, 0x1116, "GameSir X5 Lite PID")
    checkNear(GameSirX5LiteProfile.HALL_INNER_DEADZONE, 0.06f, 1e-6f, "Hall deadzone")
    checkNear(GameSirX5LiteProfile.GENERIC_INNER_DEADZONE, 0.12f, 1e-6f, "Generic deadzone")
    checkNear(GameSirX5LiteProfile.innerDeadzoneFor(0x3537, 0x1116), 0.06f, 1e-6f, "X5 Lite lookup")
    checkNear(GameSirX5LiteProfile.innerDeadzoneFor(0x045E, 0x02EA), 0.12f, 1e-6f, "Generic lookup")
    checkTrue(GameSirX5LiteProfile.ABXY_SWAP_NOTE.contains("M+A"), "M+A swap note")
    checkTrue(GameSirX5LiteProfile.DUAL_USBC_BYPASS_NOTE.contains("AC-Bypass"), "USB-C bypass note")
}

fun main() {
    val tests = listOf(
        "initialState" to ::testInitialState,
        "canDuckWithoutPausing" to ::testCanDuckWithoutPausing,
        "transientAndPermanentLoss" to ::testTransientAndPermanentLoss,
        "gainNeverClearsNoisyAppOrSurface" to ::testGainNeverClearsNoisyAppOrSurface,
        "envDisableFlags" to ::testEnvDisableFlags,
        "gameSirX5LiteProfile" to ::testGameSirX5LiteProfile
    )
    for ((name, fn) in tests) {
        fn()
        println("[AudioFocusJvmTests] PASS $name")
    }
    println("[AudioFocusJvmTests] ALL ${tests.size}/${tests.size} PASS")
}
