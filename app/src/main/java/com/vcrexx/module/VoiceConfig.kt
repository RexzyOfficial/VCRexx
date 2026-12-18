package com.vcrexx.module

import android.content.SharedPreferences

enum class VoicePreset(
    val id: String,
    val label: String,
    val pitch: Float,
    val tone: Float,
    val robotMix: Float,
    val radioMix: Float,
    val echoMix: Float,
    val gain: Float,
    val noiseGate: Float
) {
    NORMAL("normal", "Normal", 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f),
    CEWEK("cewek", "Cewek", 1.38f, 0.55f, 0.0f, 0.0f, 0.05f, 1.15f, 0.01f),
    COWOK("cowok", "Cowok Berat", 0.72f, -0.60f, 0.0f, 0.0f, 0.05f, 1.20f, 0.01f),
    ANIME("anime", "Anime", 1.68f, 0.80f, 0.0f, 0.0f, 0.0f, 1.10f, 0.01f),
    ROBOT("robot", "Robot", 0.92f, 0.10f, 0.85f, 0.25f, 0.12f, 1.15f, 0.01f),
    RADIO("radio", "Radio", 1.0f, 0.25f, 0.0f, 1.0f, 0.04f, 1.35f, 0.02f),
    HORROR("horror", "Horror", 0.62f, -0.75f, 0.15f, 0.0f, 0.55f, 1.30f, 0.01f);

    companion object {
        fun fromId(id: String?): VoicePreset =
            entries.firstOrNull { it.id == id } ?: NORMAL
    }
}

data class VoiceConfig(
    val enabled: Boolean = false,
    val preset: String = VoicePreset.NORMAL.id,
    val pitch: Float = 1.0f,
    val tone: Float = 0.0f,
    val robotMix: Float = 0.0f,
    val radioMix: Float = 0.0f,
    val echoMix: Float = 0.0f,
    val gain: Float = 1.0f,
    val noiseGate: Float = 0.0f
) {
    companion object {
        const val PREF_GROUP = "vcrexx_prefs"
        const val KEY_ENABLED = "enabled"
        const val KEY_PRESET = "preset"
        const val KEY_PITCH = "pitch"
        const val KEY_TONE = "tone"
        const val KEY_ROBOT = "robot_mix"
        const val KEY_RADIO = "radio_mix"
        const val KEY_ECHO = "echo_mix"
        const val KEY_GAIN = "gain"
        const val KEY_GATE = "noise_gate"

        fun fromPrefs(prefs: SharedPreferences): VoiceConfig = VoiceConfig(
            enabled = prefs.getBoolean(KEY_ENABLED, false),
            preset = prefs.getString(KEY_PRESET, VoicePreset.NORMAL.id) ?: VoicePreset.NORMAL.id,
            pitch = prefs.getFloat(KEY_PITCH, 1.0f).coerceIn(0.5f, 2.0f),
            tone = prefs.getFloat(KEY_TONE, 0.0f).coerceIn(-1.0f, 1.0f),
            robotMix = prefs.getFloat(KEY_ROBOT, 0.0f).coerceIn(0.0f, 1.0f),
            radioMix = prefs.getFloat(KEY_RADIO, 0.0f).coerceIn(0.0f, 1.0f),
            echoMix = prefs.getFloat(KEY_ECHO, 0.0f).coerceIn(0.0f, 1.0f),
            gain = prefs.getFloat(KEY_GAIN, 1.0f).coerceIn(0.5f, 2.5f),
            noiseGate = prefs.getFloat(KEY_GATE, 0.0f).coerceIn(0.0f, 0.15f)
        )

        fun writeToPrefs(prefs: SharedPreferences, cfg: VoiceConfig) {
            prefs.edit()
                .putBoolean(KEY_ENABLED, cfg.enabled)
                .putString(KEY_PRESET, cfg.preset)
                .putFloat(KEY_PITCH, cfg.pitch)
                .putFloat(KEY_TONE, cfg.tone)
                .putFloat(KEY_ROBOT, cfg.robotMix)
                .putFloat(KEY_RADIO, cfg.radioMix)
                .putFloat(KEY_ECHO, cfg.echoMix)
                .putFloat(KEY_GAIN, cfg.gain)
                .putFloat(KEY_GATE, cfg.noiseGate)
                .apply()
        }
    }
}
