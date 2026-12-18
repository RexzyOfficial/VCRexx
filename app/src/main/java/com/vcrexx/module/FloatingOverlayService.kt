package com.vcrexx.module

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.IBinder
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.TextView
import kotlin.math.abs

class FloatingOverlayService : Service() {

    private lateinit var wm: WindowManager
    private var rootView: View? = null
    private var panelView: LinearLayout? = null
    private var bubbleView: TextView? = null
    private var isExpanded = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        wm = getSystemService(WINDOW_SERVICE) as WindowManager
        startAsForeground()
        showBubble()
    }

    override fun onDestroy() {
        rootView?.let { runCatching { wm.removeView(it) } }
        rootView = null
        super.onDestroy()
    }

    private fun startAsForeground() {
        val channelId = "vcrexx_overlay"
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val ch = NotificationChannel(
                channelId,
                "VCRexx Overlay",
                NotificationManager.IMPORTANCE_LOW
            )
            getSystemService(NotificationManager::class.java).createNotificationChannel(ch)
        }
        val notif = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Notification.Builder(this, channelId)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }
            .setContentTitle("VCRexx Floating Control")
            .setContentText("Aktif buat ganti preset cepat pas call/live")
            .setSmallIcon(android.R.drawable.ic_btn_speak_now)
            .build()

        startForeground(1001, notif)
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    private fun showBubble() {
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.END
        }

        val bubble = TextView(this).apply {
            text = "VC"
            textSize = 14f
            gravity = Gravity.CENTER
            setTextColor(Color.parseColor("#0D1117"))
            background = GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                setColor(Color.parseColor("#00D4AA"))
                setStroke(dp(2), Color.parseColor("#161B22"))
            }
            layoutParams = LinearLayout.LayoutParams(dp(48), dp(48))
        }
        bubbleView = bubble

        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(dp(12), dp(12), dp(12), dp(12))
            background = GradientDrawable().apply {
                cornerRadius = dp(16).toFloat()
                setColor(Color.parseColor("#EE161B22"))
                setStroke(dp(1), Color.parseColor("#30363D"))
            }
            layoutParams = LinearLayout.LayoutParams(dp(160), LinearLayout.LayoutParams.WRAP_CONTENT).apply {
                topMargin = dp(8)
            }
        }
        panelView = panel
        rebuildPanel()

        container.addView(bubble)
        container.addView(panel)

        val params = WindowManager.LayoutParams(
            WindowManager.LayoutParams.WRAP_CONTENT,
            WindowManager.LayoutParams.WRAP_CONTENT,
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
            else
                @Suppress("DEPRECATION") WindowManager.LayoutParams.TYPE_PHONE,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE,
            PixelFormat.TRANSLUCENT
        ).apply {
            gravity = Gravity.TOP or Gravity.START
            x = dp(16)
            y = dp(240)
        }

        var initialX = 0
        var initialY = 0
        var touchX = 0f
        var touchY = 0f
        var moved = false

        bubble.setOnTouchListener { _, event ->
            when (event.action) {
                MotionEvent.ACTION_DOWN -> {
                    initialX = params.x
                    initialY = params.y
                    touchX = event.rawX
                    touchY = event.rawY
                    moved = false
                    true
                }
                MotionEvent.ACTION_MOVE -> {
                    val dx = (event.rawX - touchX).toInt()
                    val dy = (event.rawY - touchY).toInt()
                    if (abs(dx) > 10 || abs(dy) > 10) moved = true
                    params.x = initialX + dx
                    params.y = initialY + dy
                    wm.updateViewLayout(container, params)
                    true
                }
                MotionEvent.ACTION_UP -> {
                    if (!moved) {
                        isExpanded = !isExpanded
                        panel.visibility = if (isExpanded) View.VISIBLE else View.GONE
                        if (isExpanded) rebuildPanel()
                    }
                    true
                }
                else -> false
            }
        }

        rootView = container
        wm.addView(container, params)
    }

    private fun rebuildPanel() {
        val panel = panelView ?: return
        panel.removeAllViews()
        val app = VCRexxApp.instance
        val cfg = app.readConfig()

        val toggleBtn = TextView(this).apply {
            text = if (cfg.enabled) "ON ● (Tap Matikan)" else "OFF ○ (Tap Aktifkan)"
            textSize = 12f
            gravity = Gravity.CENTER
            setPadding(dp(8), dp(8), dp(8), dp(8))
            setTextColor(if (cfg.enabled) Color.parseColor("#0D1117") else Color.parseColor("#F0F6FC"))
            background = GradientDrawable().apply {
                cornerRadius = dp(10).toFloat()
                setColor(if (cfg.enabled) Color.parseColor("#00D4AA") else Color.parseColor("#21262D"))
            }
            setOnClickListener {
                app.saveConfig(cfg.copy(enabled = !cfg.enabled))
                refreshBubbleTint(!cfg.enabled)
                rebuildPanel()
            }
        }
        panel.addView(toggleBtn)

        VoicePreset.entries.forEach { preset ->
            val selected = cfg.preset == preset.id
            val btn = TextView(this).apply {
                text = preset.label
                textSize = 12f
                setPadding(dp(10), dp(7), dp(10), dp(7))
                setTextColor(if (selected) Color.parseColor("#00D4AA") else Color.parseColor("#C9D1D9"))
                background = GradientDrawable().apply {
                    cornerRadius = dp(8).toFloat()
                    setColor(if (selected) Color.parseColor("#1A3D36") else Color.TRANSPARENT)
                }
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply { topMargin = dp(4) }
                setOnClickListener {
                    val next = VoiceConfig(
                        enabled = true,
                        preset = preset.id,
                        pitch = preset.pitch,
                        tone = preset.tone,
                        robotMix = preset.robotMix,
                        radioMix = preset.radioMix,
                        echoMix = preset.echoMix,
                        gain = preset.gain,
                        noiseGate = preset.noiseGate
                    )
                    app.saveConfig(next)
                    refreshBubbleTint(true)
                    rebuildPanel()
                }
            }
            panel.addView(btn)
        }

        val closeBtn = TextView(this).apply {
            text = "Tutup Overlay"
            textSize = 11f
            gravity = Gravity.CENTER
            setPadding(dp(8), dp(6), dp(8), dp(6))
            setTextColor(Color.parseColor("#F85149"))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(6) }
            setOnClickListener { stopSelf() }
        }
        panel.addView(closeBtn)
    }

    private fun refreshBubbleTint(enabled: Boolean) {
        (bubbleView?.background as? GradientDrawable)?.setColor(
            Color.parseColor(if (enabled) "#00D4AA" else "#484F58")
        )
    }
}
