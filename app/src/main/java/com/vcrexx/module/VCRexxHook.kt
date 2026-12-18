package com.vcrexx.module

import android.content.SharedPreferences
import android.media.AudioFormat
import android.media.AudioRecord
import android.util.Log
import io.github.libxposed.api.XposedInterface
import io.github.libxposed.api.XposedModule
import io.github.libxposed.api.XposedModuleInterface
import java.nio.ByteBuffer
import java.util.WeakHashMap

/**
 * Modern libxposed API 102 module entry point for VCRexx.
 * Hooks standard android.media.AudioRecord.read(...) methods only so it stays
 * compatible with other WhatsApp modules such as Wa Enhancer X.
 */
class VCRexxHook : XposedModule() {

    @Volatile
    private var currentConfig = VoiceConfig()
    private var hooksInstalled = false
    private val engines = WeakHashMap<AudioRecord, VoiceDspEngine>()
    private var prefListener: SharedPreferences.OnSharedPreferenceChangeListener? = null

    override fun onPackageReady(param: XposedModuleInterface.PackageReadyParam) {
        if (hooksInstalled) return
        if (param.packageName == "com.vcrexx.module") return

        // Avoid injecting into unnecessary crash/push helper processes
        val proc = param.applicationInfo?.processName ?: param.packageName
        if (proc.endsWith(":crash") || proc.endsWith(":push") || proc.endsWith(":telemetry")) {
            return
        }

        hooksInstalled = true
        bindRemotePrefs()
        hookAudioRecord()
        log(Log.INFO, TAG, "VCRexx hooked AudioRecord in ${param.packageName} ($proc)")
    }

    private fun bindRemotePrefs() {
        try {
            val prefs = getRemotePreferences(VoiceConfig.PREF_GROUP)
            currentConfig = VoiceConfig.fromPrefs(prefs)
            val listener = SharedPreferences.OnSharedPreferenceChangeListener { sp, _ ->
                currentConfig = VoiceConfig.fromPrefs(sp)
            }
            prefListener = listener
            prefs.registerOnSharedPreferenceChangeListener(listener)
        } catch (t: Throwable) {
            log(Log.WARN, TAG, "Failed to bind remote prefs: ${t.message}")
        }
    }

    private fun engineFor(record: AudioRecord?): VoiceDspEngine {
        synchronized(engines) {
            if (record == null) return VoiceDspEngine(16000)
            val existing = engines[record]
            if (existing != null) return existing
            val rate = try { record.sampleRate } catch (_: Throwable) { 16000 }
            val created = VoiceDspEngine(rate)
            engines[record] = created
            return created
        }
    }

    private fun hookAudioRecord() {
        val cls = AudioRecord::class.java

        // read(short[] audioData, int offsetInShorts, int sizeInShorts)
        hookSafe(cls, "read", ShortArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0 && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val arr = chain.getArg(0) as? ShortArray ?: return@hookSafe res
                val off = (chain.getArg(1) as? Int) ?: 0
                engineFor(rec).processShortArray(arr, off, readCount, currentConfig)
            }
            res
        }

        // read(short[] audioData, int offsetInShorts, int sizeInShorts, int readMode)
        hookSafe(cls, "read", ShortArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0 && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val arr = chain.getArg(0) as? ShortArray ?: return@hookSafe res
                val off = (chain.getArg(1) as? Int) ?: 0
                engineFor(rec).processShortArray(arr, off, readCount, currentConfig)
            }
            res
        }

        // read(byte[] audioData, int offsetInBytes, int sizeInBytes)
        hookSafe(cls, "read", ByteArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    val arr = chain.getArg(0) as? ByteArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processByteArrayPcm16(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        // read(byte[] audioData, int offsetInBytes, int sizeInBytes, int readMode)
        hookSafe(cls, "read", ByteArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    val arr = chain.getArg(0) as? ByteArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processByteArrayPcm16(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        // read(float[] audioData, int offsetInFloats, int sizeInFloats, int readMode)
        hookSafe(cls, "read", FloatArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0 && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val arr = chain.getArg(0) as? FloatArray ?: return@hookSafe res
                val off = (chain.getArg(1) as? Int) ?: 0
                engineFor(rec).processFloatArray(arr, off, readCount, currentConfig)
            }
            res
        }

        // read(ByteBuffer audioBuffer, int sizeInBytes)
        hookSafe(cls, "read", ByteBuffer::class.java, Int::class.javaPrimitiveType!!) { chain ->
            val buf = chain.getArg(0) as? ByteBuffer
            val startPos = buf?.position() ?: 0
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && buf != null && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    engineFor(rec).processByteBufferPcm16(buf, startPos, readCount, currentConfig)
                }
            }
            res
        }

        // read(ByteBuffer audioBuffer, int sizeInBytes, int readMode)
        hookSafe(cls, "read", ByteBuffer::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val buf = chain.getArg(0) as? ByteBuffer
            val startPos = buf?.position() ?: 0
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && buf != null && currentConfig.enabled) {
                val rec = chain.thisObject as? AudioRecord
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    engineFor(rec).processByteBufferPcm16(buf, startPos, readCount, currentConfig)
                }
            }
            res
        }
    }

    private fun hookSafe(
        cls: Class<*>,
        methodName: String,
        vararg params: Class<*>,
        handler: (XposedInterface.Chain) -> Any?
    ) {
        try {
            val method = cls.getDeclaredMethod(methodName, *params)
            hook(method)
                .setExceptionMode(XposedInterface.ExceptionMode.PROTECTIVE)
                .intercept { chain -> handler(chain) }
        } catch (t: Throwable) {
            log(Log.WARN, TAG, "Skip hook $methodName: ${t.message}")
        }
    }

    companion object {
        private const val TAG = "VCRexx"
    }
}
