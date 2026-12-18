package com.vcrexx.module

import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.sin
import kotlin.math.tanh

/**
 * Lightweight, zero-allocation real-time PCM DSP engine.
 * Designed for low CPU/RAM overhead on ARMv7 devices like Samsung Galaxy A13 4G.
 */
class VoiceDspEngine(initialSampleRate: Int = 16000) {
    private var sampleRate: Int = initialSampleRate.coerceIn(8000, 48000)

    // Dual-tap granular pitch shifter ring buffer (~128ms at 48kHz)
    private val pitchBufSize = 8192
    private val pitchBufMask = pitchBufSize - 1
    private val pitchBuf = FloatArray(pitchBufSize)
    private var pitchWritePos = 0
    private var phase = 0f

    // Echo delay line (~320ms max at 48kHz)
    private val echoBufSize = 16384
    private val echoBufMask = echoBufSize - 1
    private val echoBuf = FloatArray(echoBufSize)
    private var echoWritePos = 0

    // Robot ring-modulator oscillator
    private var modPhase = 0.0

    // Simple 1-pole filters for tone tilt & radio bandpass
    private var toneLpState = 0f
    private var radioHpState = 0f
    private var radioPrevIn = 0f
    private var radioLpState = 0f

    // Envelope follower for noise gate
    private var gateEnv = 0f

    @Synchronized
    fun updateSampleRate(newRate: Int) {
        val clamped = newRate.coerceIn(8000, 48000)
        if (clamped != sampleRate) {
            sampleRate = clamped
        }
    }

    @Synchronized
    fun processShortArray(buffer: ShortArray, offset: Int, count: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || count <= 0) return
        val end = (offset + count).coerceAtMost(buffer.size)
        for (i in offset until end) {
            val s = buffer[i] / 32768f
            val out = processSample(s, cfg)
            buffer[i] = (out * 32767f).toInt().coerceIn(-32768, 32767).toShort()
        }
    }

    @Synchronized
    fun processByteArrayPcm16(buffer: ByteArray, offset: Int, byteCount: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || byteCount < 2) return
        val end = (offset + byteCount).coerceAtMost(buffer.size) - 1
        var i = offset
        while (i < end) {
            val lo = buffer[i].toInt() and 0xFF
            val hi = buffer[i + 1].toInt()
            val sample = ((hi shl 8) or lo).toShort()
            val out = (processSample(sample / 32768f, cfg) * 32767f)
                .toInt().coerceIn(-32768, 32767)
            buffer[i] = (out and 0xFF).toByte()
            buffer[i + 1] = ((out ushr 8) and 0xFF).toByte()
            i += 2
        }
    }

    @Synchronized
    fun processFloatArray(buffer: FloatArray, offset: Int, count: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || count <= 0) return
        val end = (offset + count).coerceAtMost(buffer.size)
        for (i in offset until end) {
            buffer[i] = processSample(buffer[i], cfg)
        }
    }

    @Synchronized
    fun processByteBufferPcm16(buf: ByteBuffer, startPos: Int, byteCount: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || byteCount < 2) return
        val order = buf.order()
        buf.order(ByteOrder.LITTLE_ENDIAN)
        try {
            val end = (startPos + byteCount).coerceAtMost(buf.capacity()) - 1
            var i = startPos
            while (i < end) {
                val sample = buf.getShort(i)
                val out = (processSample(sample / 32768f, cfg) * 32767f)
                    .toInt().coerceIn(-32768, 32767).toShort()
                buf.putShort(i, out)
                i += 2
            }
        } finally {
            buf.order(order)
        }
    }

    private fun processSample(input: Float, cfg: VoiceConfig): Float {
        // 1. Noise gate
        val absIn = abs(input)
        gateEnv = if (absIn > gateEnv) gateEnv * 0.85f + absIn * 0.15f else gateEnv * 0.9992f
        val gated = if (cfg.noiseGate > 0.001f && gateEnv < cfg.noiseGate) input * 0.08f else input

        // 2. Dual-tap fractional delay pitch shifter (window ~32ms)
        pitchBuf[pitchWritePos] = gated
        val pitchRatio = cfg.pitch.coerceIn(0.5f, 2.0f)
        val pitched = if (abs(pitchRatio - 1.0f) < 0.02f) {
            gated
        } else {
            val windowSamples = (sampleRate * 0.032f).coerceIn(256f, 2048f)
            val rate = (1.0f - pitchRatio) / windowSamples
            phase += rate
            if (phase >= 1f) phase -= 1f
            if (phase < 0f) phase += 1f

            val phase2 = if (phase >= 0.5f) phase - 0.5f else phase + 0.5f
            val delay1 = phase * windowSamples + 4f
            val delay2 = phase2 * windowSamples + 4f

            val w1 = 0.5f * (1f - cos(2.0 * PI * phase).toFloat())
            val w2 = 1f - w1

            readPitchLinear(delay1) * w1 + readPitchLinear(delay2) * w2
        }
        pitchWritePos = (pitchWritePos + 1) and pitchBufMask

        // 3. Tone tilt (negative = deeper/warmer, positive = brighter/crisper)
        val lpCoeff = 0.18f
        toneLpState += lpCoeff * (pitched - toneLpState)
        val highPart = pitched - toneLpState
        val toned = if (cfg.tone >= 0f) {
            pitched + highPart * cfg.tone * 1.15f
        } else {
            pitched + (toneLpState - pitched) * (-cfg.tone) * 0.65f
        }

        // 4. Robot ring modulator (~55 Hz carrier)
        val robotOut = if (cfg.robotMix > 0.01f) {
            modPhase += 2.0 * PI * 55.0 / sampleRate
            if (modPhase > 2.0 * PI) modPhase -= 2.0 * PI
            val carrier = sin(modPhase).toFloat()
            toned * (1f - cfg.robotMix) + (toned * carrier * 1.45f) * cfg.robotMix
        } else {
            toned
        }

        // 5. Radio bandpass (~350Hz - 3.2kHz approximation)
        val radioOut = if (cfg.radioMix > 0.01f) {
            val hp = 0.88f * (radioHpState + robotOut - radioPrevIn)
            radioPrevIn = robotOut
            radioHpState = hp
            radioLpState += 0.42f * (hp - radioLpState)
            val grit = tanh((radioLpState * 1.8f).toDouble()).toFloat()
            robotOut * (1f - cfg.radioMix) + grit * cfg.radioMix
        } else {
            robotOut
        }

        // 6. Echo / Delay (~185ms)
        val echoOut = if (cfg.echoMix > 0.01f) {
            val delaySamples = (sampleRate * 0.185f).toInt().coerceIn(512, echoBufSize - 1)
            val readIdx = (echoWritePos - delaySamples) and echoBufMask
            val delayed = echoBuf[readIdx]
            echoBuf[echoWritePos] = radioOut + delayed * (0.38f * cfg.echoMix + 0.12f)
            echoWritePos = (echoWritePos + 1) and echoBufMask
            radioOut + delayed * cfg.echoMix
        } else {
            echoBuf[echoWritePos] = 0f
            echoWritePos = (echoWritePos + 1) and echoBufMask
            radioOut
        }

        // 7. Gain + soft limiter to prevent harsh clipping
        val amplified = echoOut * cfg.gain
        return tanh(amplified.toDouble()).toFloat().coerceIn(-0.98f, 0.98f)
    }

    private fun readPitchLinear(delaySamples: Float): Float {
        var idxF = pitchWritePos - delaySamples
        while (idxF < 0f) idxF += pitchBufSize
        val idx0 = idxF.toInt() and pitchBufMask
        val idx1 = (idx0 + 1) and pitchBufMask
        val frac = idxF - idxF.toInt()
        return pitchBuf[idx0] * (1f - frac) + pitchBuf[idx1] * frac
    }
}
