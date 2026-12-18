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

class VCRexxHook : XposedModule() {

    @Volatile
    private var currentConfig = VoiceConfig()
    @Volatile
    private var hooksInstalled = false
    @Volatile
    private var loggedReadOnce = false
    private val engines = WeakHashMap<AudioRecord, VoiceDspEngine>()
    private var prefListener: SharedPreferences.OnSharedPreferenceChangeListener? = null
    private var currentProcess: String = "unknown"

    override fun onModuleLoaded(param: XposedModuleInterface.ModuleLoadedParam) {
        currentProcess = param.processName ?: "unknown"
        log(Log.INFO, TAG, "onModuleLoaded proc=$currentProcess")
        if (currentProcess == "com.vcrexx.module") return
        installIfNeeded("onModuleLoaded", currentProcess)
    }

    override fun onPackageLoaded(param: XposedModuleInterface.PackageLoadedParam) {
        if (param.packageName == "com.vcrexx.module") return
        log(Log.INFO, TAG, "onPackageLoaded pkg=${param.packageName}")
        installIfNeeded("onPackageLoaded", param.packageName)
    }

    override fun onPackageReady(param: XposedModuleInterface.PackageReadyParam) {
        if (param.packageName == "com.vcrexx.module") return
        log(Log.INFO, TAG, "onPackageReady pkg=${param.packageName}")
        installIfNeeded("onPackageReady", param.packageName)
    }

    @Synchronized
    private fun installIfNeeded(stage: String, target: String) {
        if (hooksInstalled) return
        if (target.endsWith(":crash") || target.endsWith(":push") || target.endsWith(":telemetry")) {
            return
        }
        hooksInstalled = true
        bindRemotePrefs()
        hookAudioRecord()
        log(Log.INFO, TAG, "VCRexx hooked AudioRecord via $stage in $target (enabled=${currentConfig.enabled}, pitch=${currentConfig.pitch})")
    }

    private fun bindRemotePrefs() {
        try {
            val prefs = getRemotePreferences(VoiceConfig.PREF_GROUP)
            currentConfig = VoiceConfig.fromPrefs(prefs)
            val listener = SharedPreferences.OnSharedPreferenceChangeListener { sp, _ ->
                currentConfig = VoiceConfig.fromPrefs(sp)
                log(Log.INFO, TAG, "Prefs updated: enabled=${currentConfig.enabled} preset=${currentConfig.preset} pitch=${currentConfig.pitch}")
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

    private fun logReadOnce(sig: String, record: AudioRecord?, count: Int) {
        if (!loggedReadOnce) {
            loggedReadOnce = true
            val rate = try { record?.sampleRate } catch (_: Throwable) { -1 }
            val fmt = try { record?.audioFormat } catch (_: Throwable) { -1 }
            log(Log.INFO, TAG, "AudioRecord.$sig fired! count=$count rate=$rate fmt=$fmt enabled=${currentConfig.enabled} proc=$currentProcess")
        }
    }

    private fun hookAudioRecord() {
        val cls = AudioRecord::class.java

        hookSafe(cls, "read", ShortArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(short[],i,i)", rec, readCount)
                if (currentConfig.enabled) {
                    val arr = chain.getArg(0) as? ShortArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processShortArray(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        hookSafe(cls, "read", ShortArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(short[],i,i,i)", rec, readCount)
                if (currentConfig.enabled) {
                    val arr = chain.getArg(0) as? ShortArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processShortArray(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        hookSafe(cls, "read", ByteArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(byte[],i,i)", rec, readCount)
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (currentConfig.enabled && fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    val arr = chain.getArg(0) as? ByteArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processByteArrayPcm16(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        hookSafe(cls, "read", ByteArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(byte[],i,i,i)", rec, readCount)
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (currentConfig.enabled && fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    val arr = chain.getArg(0) as? ByteArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processByteArrayPcm16(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        hookSafe(cls, "read", FloatArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(float[],i,i,i)", rec, readCount)
                if (currentConfig.enabled) {
                    val arr = chain.getArg(0) as? FloatArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processFloatArray(arr, off, readCount, currentConfig)
                }
            }
            res
        }

        hookSafe(cls, "read", ByteBuffer::class.java, Int::class.javaPrimitiveType!!) { chain ->
            val buf = chain.getArg(0) as? ByteBuffer
            val startPos = buf?.position() ?: 0
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && buf != null) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(ByteBuffer,i)", rec, readCount)
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (currentConfig.enabled && fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    engineFor(rec).processByteBufferPcm16(buf, startPos, readCount, currentConfig)
                }
            }
            res
        }

        hookSafe(cls, "read", ByteBuffer::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val buf = chain.getArg(0) as? ByteBuffer
            val startPos = buf?.position() ?: 0
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && buf != null) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(ByteBuffer,i,i)", rec, readCount)
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (currentConfig.enabled && fmt == AudioFormat.ENCODING_PCM_16BIT) {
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
