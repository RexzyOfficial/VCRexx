package com.vcrexx.module

import android.content.SharedPreferences
import kotlin.math.pow

enum class VoicePreset(
    val id: String,
    val label: String,
    val pitch: Float,
    val formantSt: Float,
    val hpfHz: Float,
    val chestDb: Float,
    val presDb: Float,
    val airDb: Float,
    val robotMix: Float,
    val radioMix: Float,
    val echoMix: Float,
    val gain: Float,
    val makeupGain: Float,
    val noiseGateDb: Float,
    val flatten: Boolean = false,
    val flatHz: Float = 115f
) {
    NORMAL(
        "normal", "Normal",
        1.00f, 0.00f, 75f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f
    ),
    COWOK(
        "cowok", "Cowok Berat",
        0.75f, -4.98f, 75f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f
    ),
    CEWEK(
        "cewek", "Cewek",
        1.62f, 3.60f, 85f,
        -0.75f, 2.25f, 1.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f
    ),
    ROBOT(
        "robot", "Robot",
        1.00f, 0.00f, 75f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f,
        flatten = true, flatHz = 86f
    ),
    BAVIUX_MINION(
        "baviux_minion", "Minion Baviux",
        1.60f, 8.14f, 80f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f
    ),
    MEGAPHONE(
        "megaphone", "Megaphone",
        1.00f, 0.00f, 75f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f,
        flatten = true, flatHz = 200f
    ),
    TELEPHONE(
        "telephone", "Telephone",
        1.00f, 0.00f, 75f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f,
        flatten = true, flatHz = 300f
    ),
    CAVE(
        "cave", "Cave",
        1.00f, 0.00f, 75f,
        0.00f, 0.00f, 0.00f,
        0.00f, 0.00f, 0.00f,
        1.00f, 1.00f, -55f,
        flatten = true, flatHz = 400f
    );

    companion object {
        fun fromId(id: String?): VoicePreset =
            entries.firstOrNull { it.id == id } ?: NORMAL
    }
}

data class VoiceConfig(
    val enabled: Boolean = false,
    val preset: String = VoicePreset.NORMAL.id,
    val pitch: Float = 1.00f,
    val formantSt: Float = 0.00f,
    val hpfHz: Float = 75f,
    val chestDb: Float = 0.0f,
    val presDb: Float = 0.0f,
    val airDb: Float = 0.0f,
    val robotMix: Float = 0.00f,
    val radioMix: Float = 0.00f,
    val echoMix: Float = 0.00f,
    val gain: Float = 1.00f,
    val makeupGain: Float = 1.00f,
    val noiseGateDb: Float = -55f,
    val flatten: Boolean = false,
    val flatHz: Float = 115f
) {
    // Compatibility properties for legacy Kotlin VoiceDspEngine (Tes Mic Lokal)
    val tone: Float
        get() = (formantSt / 6.0f).coerceIn(-1.0f, 1.0f)

    val formantRatio: Float
        get() = 2.0f.pow(formantSt / 12.0f)

    val noiseGate: Float
        get() = 10.0.pow(noiseGateDb / 20.0).toFloat().coerceIn(0.0005f, 0.035f)

    val isFlatten: Boolean
        get() = flatten || preset == VoicePreset.ROBOT.id

    companion object {
        const val PREF_GROUP = "vcrexx_prefs"
        const val KEY_ENABLED = "enabled"
        const val KEY_PRESET = "preset"
        const val KEY_PITCH = "pitch"
        const val KEY_FORMANT_ST = "formant_st"
        const val KEY_HPF_HZ = "hpf_hz"
        const val KEY_CHEST_DB = "chest_db"
        const val KEY_PRES_DB = "pres_db"
        const val KEY_AIR_DB = "air_db"
        const val KEY_ROBOT = "robot_mix"
        const val KEY_RADIO = "radio_mix"
        const val KEY_ECHO = "echo_mix"
        const val KEY_GAIN = "gain"
        const val KEY_MAKEUP_GAIN = "makeup_gain"
        const val KEY_GATE_DB = "noise_gate_db"
        const val KEY_FLATTEN = "flatten"
        const val KEY_FLAT_HZ = "flat_hz"

        fun fromPreset(p: VoicePreset, enabled: Boolean = true): VoiceConfig = VoiceConfig(
            enabled = enabled,
            preset = p.id,
            pitch = p.pitch,
            formantSt = p.formantSt,
            hpfHz = p.hpfHz,
            chestDb = p.chestDb,
            presDb = p.presDb,
            airDb = p.airDb,
            robotMix = p.robotMix,
            radioMix = p.radioMix,
            echoMix = p.echoMix,
            gain = p.gain,
            makeupGain = p.makeupGain,
            noiseGateDb = p.noiseGateDb,
            flatten = p.flatten,
            flatHz = p.flatHz
        )

        fun fromPrefs(prefs: SharedPreferences): VoiceConfig = VoiceConfig(
            enabled = prefs.getBoolean(KEY_ENABLED, false),
            preset = prefs.getString(KEY_PRESET, VoicePreset.NORMAL.id) ?: VoicePreset.NORMAL.id,
            pitch = prefs.getFloat(KEY_PITCH, 1.00f).coerceIn(0.60f, 2.20f),
            formantSt = prefs.getFloat(KEY_FORMANT_ST, 0.00f).coerceIn(-12.0f, 12.0f),
            hpfHz = prefs.getFloat(KEY_HPF_HZ, 75f).coerceIn(70f, 180f),
            chestDb = prefs.getFloat(KEY_CHEST_DB, 0.0f).coerceIn(-6.0f, 6.0f),
            presDb = prefs.getFloat(KEY_PRES_DB, 0.0f).coerceIn(-6.0f, 6.0f),
            airDb = prefs.getFloat(KEY_AIR_DB, 0.0f).coerceIn(-6.0f, 6.0f),
            robotMix = prefs.getFloat(KEY_ROBOT, 0.00f).coerceIn(0.0f, 1.0f),
            radioMix = prefs.getFloat(KEY_RADIO, 0.00f).coerceIn(0.0f, 1.0f),
            echoMix = prefs.getFloat(KEY_ECHO, 0.00f).coerceIn(0.0f, 1.0f),
            gain = prefs.getFloat(KEY_GAIN, 1.00f).coerceIn(0.50f, 2.00f),
            makeupGain = prefs.getFloat(KEY_MAKEUP_GAIN, 1.00f).coerceIn(0.50f, 2.00f),
            noiseGateDb = prefs.getFloat(KEY_GATE_DB, -55f).coerceIn(-60f, -30f),
            flatten = prefs.getBoolean(KEY_FLATTEN, false),
            flatHz = prefs.getFloat(KEY_FLAT_HZ, 115f).coerceIn(75f, 500f)
        )

        fun writeToPrefs(prefs: SharedPreferences, cfg: VoiceConfig) {
            prefs.edit()
                .putBoolean(KEY_ENABLED, cfg.enabled)
                .putString(KEY_PRESET, cfg.preset)
                .putFloat(KEY_PITCH, cfg.pitch)
                .putFloat(KEY_FORMANT_ST, cfg.formantSt)
                .putFloat(KEY_HPF_HZ, cfg.hpfHz)
                .putFloat(KEY_CHEST_DB, cfg.chestDb)
                .putFloat(KEY_PRES_DB, cfg.presDb)
                .putFloat(KEY_AIR_DB, cfg.airDb)
                .putFloat(KEY_ROBOT, cfg.robotMix)
                .putFloat(KEY_RADIO, cfg.radioMix)
                .putFloat(KEY_ECHO, cfg.echoMix)
                .putFloat(KEY_GAIN, cfg.gain)
                .putFloat(KEY_MAKEUP_GAIN, cfg.makeupGain)
                .putFloat(KEY_GATE_DB, cfg.noiseGateDb)
                .putBoolean(KEY_FLATTEN, cfg.isFlatten)
                .putFloat(KEY_FLAT_HZ, cfg.flatHz)
                .apply()
        }
    }
}
