package com.the3rdbirthday.recomp

import android.content.Context
import android.content.SharedPreferences

/**
 * Persistent application settings backed by SharedPreferences.
 */
data class AppSettingsData(
    val resolutionScale: Int = 1,       // 1, 2, or 3 (x 480x272)
    val frameLimitFps: Int = 60,        // 30 or 60
    val showFps: Boolean = true,
    val controlScale: Float = 1.0f,     // 0.6f .. 1.5f
    val controlOpacity: Float = 0.75f,  // 0.15f .. 1.0f
    val hapticFeedback: Boolean = true,
    val audioEnabled: Boolean = true,
    val saveDataUri: String = ""        // Optional SAF OpenDocumentTree URI; empty = app-private filesDir
)

data class ControlGroupPos(
    val cxRatio: Float,
    val cyRatio: Float
)

object ControlGroupId {
    const val DPAD = "dpad"
    const val ANALOG = "analog"
    const val FACE = "face"
    const val L_TRIG = "trig_l"
    const val R_TRIG = "trig_r"
    const val SELECT = "select"
    const val START = "start"

    val ALL = listOf(DPAD, ANALOG, FACE, L_TRIG, R_TRIG, SELECT, START)
}

class AppSettings(context: Context) {
    private val prefs: SharedPreferences =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    fun load(): AppSettingsData {
        return AppSettingsData(
            resolutionScale = prefs.getInt(KEY_RES_SCALE, 1).coerceIn(1, 3),
            frameLimitFps = if (prefs.getInt(KEY_FPS_LIMIT, 60) == 30) 30 else 60,
            showFps = prefs.getBoolean(KEY_SHOW_FPS, true),
            controlScale = prefs.getFloat(KEY_CTRL_SCALE, 1.0f).coerceIn(0.6f, 1.5f),
            controlOpacity = prefs.getFloat(KEY_CTRL_OPACITY, 0.75f).coerceIn(0.15f, 1.0f),
            hapticFeedback = prefs.getBoolean(KEY_HAPTIC, true),
            audioEnabled = prefs.getBoolean(KEY_AUDIO_ON, true),
            saveDataUri = prefs.getString(KEY_SAVE_URI, "") ?: ""
        )
    }

    fun save(data: AppSettingsData) {
        prefs.edit()
            .putInt(KEY_RES_SCALE, data.resolutionScale.coerceIn(1, 3))
            .putInt(KEY_FPS_LIMIT, if (data.frameLimitFps == 30) 30 else 60)
            .putBoolean(KEY_SHOW_FPS, data.showFps)
            .putFloat(KEY_CTRL_SCALE, data.controlScale.coerceIn(0.6f, 1.5f))
            .putFloat(KEY_CTRL_OPACITY, data.controlOpacity.coerceIn(0.15f, 1.0f))
            .putBoolean(KEY_HAPTIC, data.hapticFeedback)
            .putBoolean(KEY_AUDIO_ON, data.audioEnabled)
            .putString(KEY_SAVE_URI, data.saveDataUri)
            .apply()
    }

    fun saveControlPositions(positions: Map<String, ControlGroupPos>) {
        val editor = prefs.edit()
        for ((id, pos) in positions) {
            editor.putFloat(posKeyX(id), pos.cxRatio.coerceIn(0.05f, 0.95f))
            editor.putFloat(posKeyY(id), pos.cyRatio.coerceIn(0.06f, 0.94f))
        }
        editor.apply()
    }

    fun loadControlPositions(): Map<String, ControlGroupPos> {
        val map = mutableMapOf<String, ControlGroupPos>()
        for (id in ControlGroupId.ALL) {
            val kx = posKeyX(id)
            val ky = posKeyY(id)
            if (prefs.contains(kx) && prefs.contains(ky)) {
                map[id] = ControlGroupPos(
                    cxRatio = prefs.getFloat(kx, 0.5f).coerceIn(0.05f, 0.95f),
                    cyRatio = prefs.getFloat(ky, 0.5f).coerceIn(0.06f, 0.94f)
                )
            }
        }
        return map
    }

    fun clearControlPositions() {
        val editor = prefs.edit()
        for (id in ControlGroupId.ALL) {
            editor.remove(posKeyX(id))
            editor.remove(posKeyY(id))
        }
        editor.apply()
    }

    companion object {
        private const val PREFS_NAME = "t3b_recomp_settings"
        private const val KEY_RES_SCALE = "resolution_scale"
        private const val KEY_FPS_LIMIT = "frame_limit_fps"
        private const val KEY_SHOW_FPS = "show_fps"
        private const val KEY_CTRL_SCALE = "control_scale"
        private const val KEY_CTRL_OPACITY = "control_opacity"
        private const val KEY_HAPTIC = "haptic_feedback"
        private const val KEY_AUDIO_ON = "audio_enabled"
        private const val KEY_SAVE_URI = "save_data_uri"

        private fun posKeyX(id: String) = "ctrl_pos_${id}_x"
        private fun posKeyY(id: String) = "ctrl_pos_${id}_y"
    }
}
