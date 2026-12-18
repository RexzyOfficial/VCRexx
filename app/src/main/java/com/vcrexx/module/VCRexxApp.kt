package com.vcrexx.module

import android.app.Application
import android.content.Context
import android.content.SharedPreferences
import io.github.libxposed.service.XposedService
import io.github.libxposed.service.XposedServiceHelper

class VCRexxApp : Application() {

    @Volatile
    var xposedService: XposedService? = null
        private set

    var onServiceChanged: ((Boolean) -> Unit)? = null

    override fun onCreate() {
        super.onCreate()
        instance = this
        XposedServiceHelper.registerListener(object : XposedServiceHelper.OnServiceListener {
            override fun onServiceBind(service: XposedService) {
                xposedService = service
                // Sync local backup prefs into remote prefs on bind
                val localCfg = VoiceConfig.fromPrefs(localPrefs())
                try {
                    VoiceConfig.writeToPrefs(service.getRemotePreferences(VoiceConfig.PREF_GROUP), localCfg)
                } catch (_: Throwable) {}
                onServiceChanged?.invoke(true)
            }

            override fun onServiceDied(service: XposedService) {
                if (xposedService == service) {
                    xposedService = null
                    onServiceChanged?.invoke(false)
                }
            }
        })
    }

    fun localPrefs(): SharedPreferences =
        getSharedPreferences(VoiceConfig.PREF_GROUP, Context.MODE_PRIVATE)

    fun readConfig(): VoiceConfig {
        val remote = try {
            xposedService?.getRemotePreferences(VoiceConfig.PREF_GROUP)
        } catch (_: Throwable) {
            null
        }
        return VoiceConfig.fromPrefs(remote ?: localPrefs())
    }

    fun saveConfig(cfg: VoiceConfig) {
        VoiceConfig.writeToPrefs(localPrefs(), cfg)
        try {
            xposedService?.getRemotePreferences(VoiceConfig.PREF_GROUP)?.let {
                VoiceConfig.writeToPrefs(it, cfg)
            }
        } catch (_: Throwable) {}
    }

    companion object {
        lateinit var instance: VCRexxApp
            private set
    }
}
