package com.dw8recomp

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.os.Build

/**
 * D-07 locked primary gamepad profile: GameSir X5 Lite (TB323FU).
 */
object GameSirX5LiteProfile {
    const val VENDOR_ID: Int = 0x3537
    const val PRODUCT_ID: Int = 0x1116
    const val HALL_INNER_DEADZONE: Float = 0.06f
    const val GENERIC_INNER_DEADZONE: Float = 0.12f
    const val ABXY_SWAP_NOTE: String = "Hold M+A for 2s to swap Xbox/Switch ABXY button labels"
    const val DUAL_USBC_BYPASS_NOTE: String =
        "Short-edge USB-C: GameSir X5 Lite controller; Long-edge USB-C: AC-Bypass power input"

    fun isGameSirX5Lite(vendorId: Int, productId: Int): Boolean =
        vendorId == VENDOR_ID && productId == PRODUCT_ID

    fun innerDeadzoneFor(vendorId: Int, productId: Int): Float =
        if (isGameSirX5Lite(vendorId, productId)) HALL_INNER_DEADZONE else GENERIC_INNER_DEADZONE
}

/**
 * Pure JVM-testable audio focus & BECOMING_NOISY state machine matching
 * runtime/audio/faudio_backend.h bitmask & event constants.
 */
class AudioFocusStateMachine(
    private val focusDisabled: Boolean = false,
    private val duckDisabled: Boolean = false
) {
    companion object {
        const val PAUSE_APP: Int = 1 shl 0
        const val PAUSE_SURFACE: Int = 1 shl 1
        const val PAUSE_FOCUS: Int = 1 shl 2
        const val PAUSE_NOISY: Int = 1 shl 3

        const val FOCUS_GAIN: Int = 1
        const val FOCUS_LOSS: Int = -1
        const val FOCUS_LOSS_TRANSIENT: Int = -2
        const val FOCUS_LOSS_TRANSIENT_CAN_DUCK: Int = -3
        const val FOCUS_BECOMING_NOISY: Int = -10
        const val FOCUS_CLEAR_NOISY: Int = 10

        const val DUCK_DB: Float = -12.0f
        const val DUCK_RAMP_MS: Int = 15
    }

    var pauseReasons: Int = 0
        private set

    var ducked: Boolean = false
        private set

    var noisyResumeBannerVisible: Boolean = false
        private set

    var permanentLossNeedsManualResume: Boolean = false
        private set

    val isPaused: Boolean
        get() = pauseReasons != 0

    fun setAppPaused(paused: Boolean): Boolean = setReason(PAUSE_APP, paused)

    fun setSurfacePaused(paused: Boolean): Boolean = setReason(PAUSE_SURFACE, paused)

    fun onFocusEvent(event: Int): Boolean {
        val prevPaused = isPaused
        when (event) {
            FOCUS_BECOMING_NOISY -> {
                pauseReasons = pauseReasons or PAUSE_NOISY
                noisyResumeBannerVisible = true
            }
            FOCUS_CLEAR_NOISY -> {
                pauseReasons = pauseReasons and PAUSE_NOISY.inv()
                noisyResumeBannerVisible = false
            }
            FOCUS_LOSS -> {
                if (!focusDisabled) {
                    pauseReasons = pauseReasons or PAUSE_FOCUS
                    permanentLossNeedsManualResume = true
                    ducked = false
                }
            }
            FOCUS_LOSS_TRANSIENT -> {
                if (!focusDisabled) {
                    pauseReasons = pauseReasons or PAUSE_FOCUS
                    ducked = false
                }
            }
            FOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                if (!focusDisabled && !duckDisabled) {
                    // Ducking never sets any pause bit.
                    ducked = true
                }
            }
            FOCUS_GAIN -> {
                if (!focusDisabled) {
                    // Never clear PAUSE_NOISY, PAUSE_APP, or PAUSE_SURFACE.
                    pauseReasons = pauseReasons and PAUSE_FOCUS.inv()
                    ducked = false
                }
            }
        }
        return prevPaused != isPaused
    }

    /**
     * Explicit user click on noisyResumeBanner or resume menu button.
     */
    fun onUserConfirmNoisyResume(): Int {
        onFocusEvent(FOCUS_CLEAR_NOISY)
        return FOCUS_CLEAR_NOISY
    }

    /**
     * Explicit user click or launcher resume that re-requests audio focus after permanent loss.
     */
    fun onExplicitFocusRequestGranted(): Int {
        permanentLossNeedsManualResume = false
        onFocusEvent(FOCUS_GAIN)
        return FOCUS_GAIN
    }

    fun shouldAutoRequestFocusOnResume(): Boolean =
        !focusDisabled && !permanentLossNeedsManualResume

    private fun setReason(bit: Int, paused: Boolean): Boolean {
        val prev = pauseReasons
        pauseReasons = if (paused) (prev or bit) else (prev and bit.inv())
        return (prev != 0) != (pauseReasons != 0)
    }
}

/**
 * Android framework wrapper around [AudioFocusStateMachine].
 * Configures AudioFocusRequest(USAGE_GAME) and ACTION_AUDIO_BECOMING_NOISY receiver
 * with Context.RECEIVER_NOT_EXPORTED on API >= 33 (Android 13+).
 */
class AudioFocusController(
    private val context: Context,
    private val onNativeAudioFocusEvent: (Int) -> Unit,
    private val onNoisyBannerVisibilityChanged: (Boolean) -> Unit,
    focusDisabled: Boolean = false,
    duckDisabled: Boolean = false
) {
    val stateMachine = AudioFocusStateMachine(
        focusDisabled = focusDisabled,
        duckDisabled = duckDisabled
    )

    private val audioManager: AudioManager? =
        context.getSystemService(Context.AUDIO_SERVICE) as? AudioManager

    private val focusChangeListener = AudioManager.OnAudioFocusChangeListener { change ->
        val mapped = when (change) {
            AudioManager.AUDIOFOCUS_GAIN -> AudioFocusStateMachine.FOCUS_GAIN
            AudioManager.AUDIOFOCUS_LOSS -> AudioFocusStateMachine.FOCUS_LOSS
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK ->
                AudioFocusStateMachine.FOCUS_LOSS_TRANSIENT_CAN_DUCK
            else -> return@OnAudioFocusChangeListener
        }
        stateMachine.onFocusEvent(mapped)
        onNativeAudioFocusEvent(mapped)
        onNoisyBannerVisibilityChanged(stateMachine.noisyResumeBannerVisible)
    }

    private val focusRequest: AudioFocusRequest = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
        .setAudioAttributes(
            AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_GAME)
                .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                .build()
        )
        .setAcceptsDelayedFocusGain(true)
        .setOnAudioFocusChangeListener(focusChangeListener)
        .build()

    private val noisyReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            if (intent?.action == AudioManager.ACTION_AUDIO_BECOMING_NOISY) {
                stateMachine.onFocusEvent(AudioFocusStateMachine.FOCUS_BECOMING_NOISY)
                onNativeAudioFocusEvent(AudioFocusStateMachine.FOCUS_BECOMING_NOISY)
                onNoisyBannerVisibilityChanged(stateMachine.noisyResumeBannerVisible)
            }
        }
    }

    private var noisyReceiverRegistered: Boolean = false

    fun register(): Int {
        if (!noisyReceiverRegistered) {
            val filter = IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                context.registerReceiver(noisyReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
            } else {
                context.registerReceiver(noisyReceiver, filter)
            }
            noisyReceiverRegistered = true
        }
        return requestFocus(explicitUserAction = false)
    }

    fun requestFocus(explicitUserAction: Boolean = true): Int {
        if (!explicitUserAction && !stateMachine.shouldAutoRequestFocusOnResume()) {
            return AudioManager.AUDIOFOCUS_REQUEST_FAILED
        }
        val am = audioManager ?: return AudioManager.AUDIOFOCUS_REQUEST_FAILED
        val res = am.requestAudioFocus(focusRequest)
        if (res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            val ev = if (explicitUserAction) {
                stateMachine.onExplicitFocusRequestGranted()
            } else {
                stateMachine.onFocusEvent(AudioFocusStateMachine.FOCUS_GAIN)
                AudioFocusStateMachine.FOCUS_GAIN
            }
            onNativeAudioFocusEvent(ev)
        }
        return res
    }

    fun confirmNoisyResume() {
        val ev = stateMachine.onUserConfirmNoisyResume()
        onNativeAudioFocusEvent(ev)
        onNoisyBannerVisibilityChanged(stateMachine.noisyResumeBannerVisible)
        if (stateMachine.permanentLossNeedsManualResume) {
            requestFocus(explicitUserAction = true)
        }
    }

    fun unregister() {
        if (noisyReceiverRegistered) {
            try {
                context.unregisterReceiver(noisyReceiver)
            } catch (_: IllegalArgumentException) {
            }
            noisyReceiverRegistered = false
        }
        audioManager?.abandonAudioFocusRequest(focusRequest)
    }
}
