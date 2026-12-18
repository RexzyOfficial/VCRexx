package com.vcrexx.module

import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.floor
import kotlin.math.pow
import kotlin.math.sin
import kotlin.math.tanh

/**
 * Upgraded real-time PCM DSP engine matching native C++ vcrexx_native.cpp:
 * - 3-tap Hann-windowed Hermite pitch shifter with 64-sample safety margin
 * - RBJ Biquad EQ bank (HPF, LPF anti-hiss, chest formant cut/boost, presence, de-harsh)
 * - Clean transparent soft limiter (no raspy tanh clipping on normal voice)
 */
class VoiceDspEngine(initialSampleRate: Int = 16000) {
    private var sampleRate: Float = initialSampleRate.coerceIn(8000, 48000).toFloat()
    private var lastSr = -1f
    private var lastTone = 999f
    private var lastPitch = 999f

    private class Biquad {
        var b0 = 1f; var b1 = 0f; var b2 = 0f; var a1 = 0f; var a2 = 0f
        var x1 = 0f; var x2 = 0f; var y1 = 0f; var y2 = 0f

        fun process(x: Float): Float {
            val y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
            x2 = x1; x1 = x
            y2 = y1; y1 = y
            return y
        }

        fun setHighPass(sr: Float, freq: Float, q: Float) {
            val f = freq.coerceIn(20f, sr * 0.42f)
            val w0 = (2.0 * PI * f / sr).toFloat()
            val c = cos(w0); val s = sin(w0)
            val alpha = s / (2f * q)
            val a0 = 1f + alpha
            b0 = ((1f + c) * 0.5f) / a0
            b1 = -(1f + c) / a0
            b2 = ((1f + c) * 0.5f) / a0
            a1 = (-2f * c) / a0
            a2 = (1f - alpha) / a0
        }

        fun setLowPass(sr: Float, freq: Float, q: Float) {
            val f = freq.coerceIn(100f, sr * 0.45f)
            val w0 = (2.0 * PI * f / sr).toFloat()
            val c = cos(w0); val s = sin(w0)
            val alpha = s / (2f * q)
            val a0 = 1f + alpha
            b0 = ((1f - c) * 0.5f) / a0
            b1 = (1f - c) / a0
            b2 = ((1f - c) * 0.5f) / a0
            a1 = (-2f * c) / a0
            a2 = (1f - alpha) / a0
        }

        fun setPeaking(sr: Float, freq: Float, q: Float, gainDb: Float) {
            val f = freq.coerceIn(30f, sr * 0.42f)
            val a = 10.0.pow(gainDb / 40.0).toFloat()
            val w0 = (2.0 * PI * f / sr).toFloat()
            val c = cos(w0); val s = sin(w0)
            val alpha = s / (2f * q)
            val a0 = 1f + alpha / a
            b0 = (1f + alpha * a) / a0
            b1 = (-2f * c) / a0
            b2 = (1f - alpha * a) / a0
            a1 = (-2f * c) / a0
            a2 = (1f - alpha / a) / a0
        }
    }

    private val hpIn = Biquad()
    private val lpAnti = Biquad()
    private val eqChest = Biquad()
    private val eqPresence = Biquad()
    private val eqAir = Biquad()
    private val radioHp = Biquad()
    private val radioLp = Biquad()

    private val pitchBufSize = 16384
    private val pitchBufMask = pitchBufSize - 1
    private val pitchBuf = FloatArray(pitchBufSize)
    private var pitchW = 0
    private var phase = 0f
    private var pitchSmooth = 1f

    private val echoBufSize = 32768
    private val echoBufMask = echoBufSize - 1
    private val echoBuf = FloatArray(echoBufSize)
    private var echoW = 0

    private var modPhase = 0.0
    private var gateEnv = 0f
    private var gateGain = 1f

    @Synchronized
    fun updateSampleRate(newRate: Int) {
        sampleRate = newRate.coerceIn(8000, 48000).toFloat()
    }

    private fun updateFilters(sr: Float, tone: Float, pitch: Float) {
        if (abs(sr - lastSr) < 1f && abs(tone - lastTone) < 0.01f && abs(pitch - lastPitch) < 0.01f) return
        lastSr = sr; lastTone = tone; lastPitch = pitch

        val hpFreq = if (tone > 0.05f) 85f + tone * 115f else 85f
        hpIn.setHighPass(sr, hpFreq, 0.707f)

        var lpFreq = if (sr > 24000f) 8800f else 6500f
        if (tone < -0.1f) lpFreq *= (1f + tone * 0.25f)
        lpAnti.setLowPass(sr, lpFreq, 0.707f)

        val chestDb = if (tone >= 0f) -tone * 7.5f else -tone * 6.5f
        eqChest.setPeaking(sr, 210f, 1.1f, chestDb)

        val presDb = if (tone >= 0f) tone * 4.5f else tone * 2.5f
        eqPresence.setPeaking(sr, 2300f, 1.0f, presDb)

        val airDb = if (pitch > 1.2f) -2.2f else 0f
        eqAir.setPeaking(sr, 4400f, 1.4f, airDb)

        radioHp.setHighPass(sr, 420f, 0.9f)
        radioLp.setLowPass(sr, 2850f, 0.9f)
    }

    @Synchronized
    fun processShortArray(buffer: ShortArray, offset: Int, count: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || count <= 0) return
        updateFilters(sampleRate, cfg.tone, cfg.pitch)
        val end = (offset + count).coerceAtMost(buffer.size)
        for (i in offset until end) {
            val out = processSample(buffer[i] / 32768f, cfg)
            buffer[i] = (out * 32767f).toInt().coerceIn(-32768, 32767).toShort()
        }
    }

    @Synchronized
    fun processByteArrayPcm16(buffer: ByteArray, offset: Int, byteCount: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || byteCount < 2) return
        updateFilters(sampleRate, cfg.tone, cfg.pitch)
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
        updateFilters(sampleRate, cfg.tone, cfg.pitch)
        val end = (offset + count).coerceAtMost(buffer.size)
        for (i in offset until end) {
            buffer[i] = processSample(buffer[i], cfg)
        }
    }

    @Synchronized
    fun processByteBufferPcm16(buf: ByteBuffer, startPos: Int, byteCount: Int, cfg: VoiceConfig) {
        if (!cfg.enabled || byteCount < 2) return
        updateFilters(sampleRate, cfg.tone, cfg.pitch)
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

    private fun readPitchHermite(delaySamples: Float): Float {
        var idxF = pitchW - delaySamples
        while (idxF < 0f) idxF += pitchBufSize
        val i1 = idxF.toInt() and pitchBufMask
        val t = idxF - floor(idxF)

        val y0 = pitchBuf[(i1 - 1) and pitchBufMask]
        val y1 = pitchBuf[i1]
        val y2 = pitchBuf[(i1 + 1) and pitchBufMask]
        val y3 = pitchBuf[(i1 + 2) and pitchBufMask]

        val c0 = y1
        val c1 = 0.5f * (y2 - y0)
        val c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3
        val c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2)
        return ((c3 * t + c2) * t + c1) * t + c0
    }

    private fun softLimit(x: Float): Float {
        val a = abs(x)
        if (a <= 0.75f) return x
        val excess = (a - 0.75f) / 0.25f
        val compressed = 0.75f + 0.22f * tanh(excess.toDouble()).toFloat()
        return if (x >= 0f) compressed else -compressed
    }

    private fun processSample(input: Float, cfg: VoiceConfig): Float {
        val sr = sampleRate
        pitchSmooth += 0.005f * (cfg.pitch.coerceIn(0.5f, 2.0f) - pitchSmooth)

        var x = hpIn.process(input)
        val absIn = abs(x)
        gateEnv = if (absIn > gateEnv) gateEnv * 0.88f + absIn * 0.12f else gateEnv * 0.9985f
        val targetG = if (cfg.noiseGate > 0.001f && gateEnv < cfg.noiseGate) 0.12f else 1f
        gateGain += 0.015f * (targetG - gateGain)
        x *= gateGain

        pitchBuf[pitchW] = x
        val pitched = if (abs(pitchSmooth - 1f) < 0.02f) {
            x
        } else {
            val win = (sr * 0.048f).coerceIn(512f, 3072f)
            val rate = (1f - pitchSmooth) / win
            phase += rate
            while (phase >= 1f) phase -= 1f
            while (phase < 0f) phase += 1f

            var sum = 0f
            var wsum = 0f
            for (k in 0 until 3) {
                var ph = phase + k * (1f / 3f)
                if (ph >= 1f) ph -= 1f
                val s = sin((PI * ph).toFloat())
                val w = s * s
                sum += readPitchHermite(ph * win + 64f) * w
                wsum += w
            }
            if (wsum > 0.0001f) sum / wsum else x
        }
        pitchW = (pitchW + 1) and pitchBufMask

        var eq = eqChest.process(pitched)
        eq = eqPresence.process(eq)
        eq = eqAir.process(eq)
        eq = lpAnti.process(eq)

        val robotOut = if (cfg.robotMix > 0.01f) {
            modPhase += 2.0 * PI * 65.0 / sr
            if (modPhase > 2.0 * PI) modPhase -= 2.0 * PI
            val c1 = sin(modPhase).toFloat()
            val c2 = sin(modPhase * 2.0).toFloat() * 0.35f
            val mod = eq * (c1 + c2) * 1.15f
            eq * (1f - cfg.robotMix) + mod * cfg.robotMix
        } else {
            eq
        }

        val radioOut = if (cfg.radioMix > 0.01f) {
            val bp = radioLp.process(radioHp.process(robotOut))
            val grit = tanh((bp * 1.9f).toDouble()).toFloat() * 0.85f
            robotOut * (1f - cfg.radioMix) + grit * cfg.radioMix
        } else {
            robotOut
        }

        val echoOut = if (cfg.echoMix > 0.01f) {
            val delayS = (sr * 0.19f).toInt().coerceIn(512, echoBufSize - 1)
            val rIdx = (echoW - delayS) and echoBufMask
            val delayed = echoBuf[rIdx]
            echoBuf[echoW] = radioOut + delayed * (0.35f * cfg.echoMix + 0.08f)
            echoW = (echoW + 1) and echoBufMask
            radioOut + delayed * (cfg.echoMix * 0.72f)
        } else {
            echoBuf[echoW] = 0f
            echoW = (echoW + 1) and echoBufMask
            radioOut
        }

        return softLimit(echoOut * cfg.gain)
    }
}
