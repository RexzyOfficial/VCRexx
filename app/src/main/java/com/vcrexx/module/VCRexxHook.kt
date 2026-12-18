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
import kotlin.concurrent.thread

class VCRexxHook : XposedModule() {

    @Volatile
    private var currentConfig = VoiceConfig()
    @Volatile
    private var hooksInstalled = false
    @Volatile
    private var prefsBound = false
    @Volatile
    private var nativeLoaded = false
    @Volatile
    private var loggedReadOnce = false
    private val engines = WeakHashMap<AudioRecord, VoiceDspEngine>()
    private var prefListener: SharedPreferences.OnSharedPreferenceChangeListener? = null
    private var currentProcess: String = "unknown"

    private external fun nativeUpdateConfig(
        enabled: Boolean,
        pitch: Float,
        formantSt: Float,
        hpfHz: Float,
        chestDb: Float,
        presDb: Float,
        airDb: Float,
        robot: Float,
        radio: Float,
        echo: Float,
        inputGain: Float,
        makeupGain: Float,
        gateAbsMin: Float,
        flatten: Boolean,
        flatHz: Float
    )

    private external fun nativeIsHooked(): Boolean

    private fun logBoth(priority: Int, msg: String) {
        Log.println(priority, TAG, msg)
        runCatching { log(priority, TAG, msg) }
    }

    private fun pushConfigToNative(cfg: VoiceConfig) {
        if (!nativeLoaded) return
        runCatching {
            nativeUpdateConfig(
                cfg.enabled,
                cfg.pitch,
                cfg.formantSt,
                cfg.hpfHz,
                cfg.chestDb,
                cfg.presDb,
                cfg.airDb,
                cfg.robotMix,
                cfg.radioMix,
                cfg.echoMix,
                cfg.gain,
                cfg.makeupGain,
                cfg.noiseGate,
                cfg.isFlatten,
                cfg.flatHz
            )
        }
    }

    private fun isNativeActive(): Boolean {
        if (!nativeLoaded) return false
        return runCatching { nativeIsHooked() }.getOrDefault(false)
    }

    override fun onModuleLoaded(param: XposedModuleInterface.ModuleLoadedParam) {
        currentProcess = param.processName ?: "unknown"
        logBoth(Log.INFO, "onModuleLoaded proc=$currentProcess")
    }

    override fun onPackageLoaded(param: XposedModuleInterface.PackageLoadedParam) {
        if (param.packageName == "com.vcrexx.module") return
        installIfNeeded("onPackageLoaded", param.packageName)
    }

    override fun onPackageReady(param: XposedModuleInterface.PackageReadyParam) {
        if (param.packageName == "com.vcrexx.module") return
        installIfNeeded("onPackageReady", param.packageName)
    }

    @Synchronized
    private fun installIfNeeded(stage: String, target: String) {
        if (hooksInstalled) return
        if (target.endsWith(":crash") || target.endsWith(":push") || target.endsWith(":telemetry")) {
            return
        }
        hooksInstalled = true
        try {
            System.loadLibrary("vcrexx_native")
            nativeLoaded = true
            logBoth(Log.INFO, "Loaded libvcrexx_native.so (PSOLA hooked=${isNativeActive()}) in $target")
        } catch (t: Throwable) {
            logBoth(Log.WARN, "Failed loading native lib: ${t.message}")
        }
        val count = hookAudioRecord()
        logBoth(Log.INFO, "Hooked $count Java AudioRecord methods via $stage in $target")
        bindRemotePrefsAsync()
    }

    private fun bindRemotePrefsAsync() {
        if (prefsBound) return
        prefsBound = true
        thread(name = "VCRexxPrefsInit", isDaemon = true) {
            try {
                val prefs = getRemotePreferences(VoiceConfig.PREF_GROUP)
                currentConfig = VoiceConfig.fromPrefs(prefs)
                pushConfigToNative(currentConfig)
                val listener = SharedPreferences.OnSharedPreferenceChangeListener { sp, _ ->
                    currentConfig = VoiceConfig.fromPrefs(sp)
                    pushConfigToNative(currentConfig)
                }
                prefListener = listener
                prefs.registerOnSharedPreferenceChangeListener(listener)
                logBoth(
                    Log.INFO,
                    "RemotePrefs bound! enabled=${currentConfig.enabled} preset=${currentConfig.preset} " +
                        "pitch=${currentConfig.pitch} fmt=${currentConfig.formantSt}st " +
                        "in=${currentConfig.gain} mk=${currentConfig.makeupGain} gateDb=${currentConfig.noiseGateDb}"
                )
            } catch (t: Throwable) {
                logBoth(Log.WARN, "Failed to bind remote prefs: ${t.message}")
            }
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
            logBoth(Log.INFO, "Java AudioRecord.$sig fired! count=$count nativeActive=${isNativeActive()} proc=$currentProcess")
        }
    }

    private fun hookAudioRecord(): Int {
        val cls = AudioRecord::class.java
        var ok = 0

        if (hookSafe(cls, "read", ShortArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 0) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(short[],i,i)", rec, readCount)
                if (currentConfig.enabled && !isNativeActive()) {
                    val arr = chain.getArg(0) as? ShortArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processShortArray(arr, off, readCount, currentConfig)
                }
            }
            res
        }) ok++

        if (hookSafe(cls, "read", ByteArray::class.java, Int::class.javaPrimitiveType!!, Int::class.javaPrimitiveType!!) { chain ->
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(byte[],i,i)", rec, readCount)
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (currentConfig.enabled && !isNativeActive() && fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    val arr = chain.getArg(0) as? ByteArray ?: return@hookSafe res
                    val off = (chain.getArg(1) as? Int) ?: 0
                    engineFor(rec).processByteArrayPcm16(arr, off, readCount, currentConfig)
                }
            }
            res
        }) ok++

        if (hookSafe(cls, "read", ByteBuffer::class.java, Int::class.javaPrimitiveType!!) { chain ->
            val buf = chain.getArg(0) as? ByteBuffer
            val startPos = buf?.position() ?: 0
            val res = chain.proceed()
            val readCount = (res as? Int) ?: return@hookSafe res
            if (readCount > 1 && buf != null) {
                val rec = chain.thisObject as? AudioRecord
                logReadOnce("read(ByteBuffer,i)", rec, readCount)
                val fmt = try { rec?.audioFormat ?: AudioFormat.ENCODING_PCM_16BIT } catch (_: Throwable) { AudioFormat.ENCODING_PCM_16BIT }
                if (currentConfig.enabled && !isNativeActive() && fmt == AudioFormat.ENCODING_PCM_16BIT) {
                    engineFor(rec).processByteBufferPcm16(buf, startPos, readCount, currentConfig)
                }
            }
            res
        }) ok++

        return ok
    }

    private fun hookSafe(
        cls: Class<*>,
        methodName: String,
        vararg params: Class<*>,
        handler: (XposedInterface.Chain) -> Any?
    ): Boolean {
        return try {
            val method = cls.getDeclaredMethod(methodName, *params)
            hook(method)
                .setExceptionMode(XposedInterface.ExceptionMode.PROTECTIVE)
                .intercept { chain -> handler(chain) }
            true
        } catch (t: Throwable) {
            logBoth(Log.WARN, "Skip hook $methodName: ${t.message}")
            false
        }
    }

    companion object {
        private const val TAG = "VCRexx"
    }
}
