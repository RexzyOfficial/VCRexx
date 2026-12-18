package com.vcrexx.module

import android.Manifest
import android.annotation.SuppressLint
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.AudioTrack
import android.media.MediaRecorder
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.Gravity
import android.widget.Button
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import java.util.Locale
import kotlin.concurrent.thread
import kotlin.math.roundToInt

class MainActivity : AppCompatActivity() {

    private lateinit var statusView: TextView
    private lateinit var masterSwitch: Switch
    private lateinit var presetRow: LinearLayout
    private lateinit var micTestBtn: Button

    private val sliderLabels = mutableMapOf<String, TextView>()
    private val sliders = mutableMapOf<String, SeekBar>()

    @Volatile
    private var isMicTesting = false
    private var currentConfig = VoiceConfig()
    private val testEngine = VoiceDspEngine(16000)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        currentConfig = VCRexxApp.instance.readConfig()
        setContentView(buildUi())

        VCRexxApp.instance.onServiceChanged = { bound ->
            runOnUiThread {
                updateStatusBadge(bound)
                currentConfig = VCRexxApp.instance.readConfig()
                syncUiFromConfig()
            }
        }
        updateStatusBadge(VCRexxApp.instance.xposedService != null)
        syncUiFromConfig()
    }

    override fun onDestroy() {
        isMicTesting = false
        super.onDestroy()
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    private fun cardBg(): GradientDrawable = GradientDrawable().apply {
        cornerRadius = dp(16).toFloat()
        setColor(Color.parseColor("#161B22"))
        setStroke(dp(1), Color.parseColor("#30363D"))
    }

    private fun makeCard(title: String? = null): LinearLayout {
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = cardBg()
            setPadding(dp(16), dp(14), dp(16), dp(16))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(14) }
        }
        if (title != null) {
            val h = TextView(this).apply {
                text = title
                textSize = 13f
                setTextColor(Color.parseColor("#00D4AA"))
                paint.isFakeBoldText = true
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply { bottomMargin = dp(4) }
            }
            card.addView(h)
        }
        return card
    }

    private fun buildUi(): ScrollView {
        val scroll = ScrollView(this).apply {
            setBackgroundColor(Color.parseColor("#0D1117"))
        }
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(18), dp(24), dp(18), dp(36))
        }

        // Header
        val title = TextView(this).apply {
            text = "VCRexx"
            textSize = 28f
            setTextColor(Color.parseColor("#F0F6FC"))
            paint.isFakeBoldText = true
        }
        val subtitle = TextView(this).apply {
            text = "PSOLA Voice Changer • libxposed API 102"
            textSize = 13f
            setTextColor(Color.parseColor("#8B949E"))
        }
        statusView = TextView(this).apply {
            textSize = 12f
            setPadding(dp(12), dp(6), dp(12), dp(6))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(12) }
        }
        root.addView(title)
        root.addView(subtitle)
        root.addView(statusView)

        // Master toggle card
        val masterCard = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = cardBg()
            setPadding(dp(16), dp(14), dp(16), dp(14))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(18) }
        }
        val masterLabel = TextView(this).apply {
            text = "Aktifkan Voice Changer"
            textSize = 16f
            setTextColor(Color.parseColor("#F0F6FC"))
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
        }
        masterSwitch = Switch(this).apply {
            setOnCheckedChangeListener { _, isChecked ->
                currentConfig = currentConfig.copy(enabled = isChecked)
                VCRexxApp.instance.saveConfig(currentConfig)
            }
        }
        masterCard.addView(masterLabel)
        masterCard.addView(masterSwitch)
        root.addView(masterCard)

        // Presets
        val presetHeader = TextView(this).apply {
            text = "Preset Cepat"
            textSize = 14f
            setTextColor(Color.parseColor("#8B949E"))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(18); bottomMargin = dp(8) }
        }
        root.addView(presetHeader)

        val hScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
        }
        presetRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        hScroll.addView(presetRow)
        root.addView(hScroll)

        // Card 1: Karakter Vokal (Pitch, Formant, HPF)
        val vocalCard = makeCard("KARAKTER VOKAL")
        vocalCard.addView(makeSliderRow("pitch", "Pitch", 60, 220) { p ->
            val v = p / 100f
            currentConfig = currentConfig.copy(pitch = v, preset = "custom", flatten = false)
            saveAndLabel("pitch", "Pitch: %.2fx".format(Locale.US, v))
        })
        vocalCard.addView(makeSliderRow("formant", "Formant", 0, 120) { p ->
            val st = (p - 60) / 10f
            currentConfig = currentConfig.copy(formantSt = st, preset = "custom")
            saveAndLabel(
                "formant",
                "Formant: %+.1f st (%.2fx)".format(Locale.US, st, currentConfig.formantRatio)
            )
        })
        vocalCard.addView(makeSliderRow("hpf", "HPF", 70, 180) { p ->
            val hz = p.toFloat()
            currentConfig = currentConfig.copy(hpfHz = hz, preset = "custom")
            saveAndLabel("hpf", "HPF: $p Hz")
        })
        root.addView(vocalCard)

        // Card 2: EQ Vokal (Chest, Presence, Air — step 0.25 dB, -6..+6 dB)
        val eqCard = makeCard("EQ VOKAL")
        eqCard.addView(makeSliderRow("chest", "Chest (210 Hz)", 0, 48) { p ->
            val db = (p - 24) * 0.25f
            currentConfig = currentConfig.copy(chestDb = db, preset = "custom")
            saveAndLabel("chest", "Chest (210 Hz): %+.2f dB".format(Locale.US, db))
        })
        eqCard.addView(makeSliderRow("pres", "Presence (2.3 kHz)", 0, 48) { p ->
            val db = (p - 24) * 0.25f
            currentConfig = currentConfig.copy(presDb = db, preset = "custom")
            saveAndLabel("pres", "Presence (2.3 kHz): %+.2f dB".format(Locale.US, db))
        })
        eqCard.addView(makeSliderRow("air", "Air (4.4 kHz)", 0, 48) { p ->
            val db = (p - 24) * 0.25f
            currentConfig = currentConfig.copy(airDb = db, preset = "custom")
            saveAndLabel("air", "Air (4.4 kHz): %+.2f dB".format(Locale.US, db))
        })
        root.addView(eqCard)

        // Card 3: Gain & Gate (Input Pre, Makeup Post before limiter, Noise Gate dBFS)
        val gainCard = makeCard("GAIN & GATE")
        gainCard.addView(makeSliderRow("gain", "Input Gain (Pre)", 50, 200) { p ->
            val v = p / 100f
            currentConfig = currentConfig.copy(gain = v, preset = "custom")
            saveAndLabel("gain", "Input Gain (Pre): %.2fx".format(Locale.US, v))
        })
        gainCard.addView(makeSliderRow("makeup", "Makeup Gain (Post)", 50, 200) { p ->
            val v = p / 100f
            currentConfig = currentConfig.copy(makeupGain = v, preset = "custom")
            saveAndLabel("makeup", "Makeup Gain (Post): %.2fx".format(Locale.US, v))
        })
        gainCard.addView(makeSliderRow("gate", "Noise Gate", 0, 30) { p ->
            val db = -60f + p.toFloat()
            currentConfig = currentConfig.copy(noiseGateDb = db, preset = "custom")
            saveAndLabel("gate", "Noise Gate: %.0f dBFS".format(Locale.US, db))
        })
        root.addView(gainCard)

        // Card 4: Efek
        val fxCard = makeCard("EFEK")
        fxCard.addView(makeSliderRow("robot", "Robot Mix", 0, 100) { p ->
            val v = p / 100f
            currentConfig = currentConfig.copy(robotMix = v, preset = "custom")
            saveAndLabel("robot", "Robot Mix: $p%")
        })
        fxCard.addView(makeSliderRow("radio", "Radio Filter", 0, 100) { p ->
            val v = p / 100f
            currentConfig = currentConfig.copy(radioMix = v, preset = "custom")
            saveAndLabel("radio", "Radio Filter: $p%")
        })
        fxCard.addView(makeSliderRow("echo", "Echo / Delay", 0, 100) { p ->
            val v = p / 100f
            currentConfig = currentConfig.copy(echoMix = v, preset = "custom")
            saveAndLabel("echo", "Echo / Delay: $p%")
        })
        root.addView(fxCard)

        // Action buttons
        val overlayBtn = Button(this).apply {
            text = "Buka Floating Bubble Overlay"
            setTextColor(Color.parseColor("#0D1117"))
            background = GradientDrawable().apply {
                cornerRadius = dp(12).toFloat()
                setColor(Color.parseColor("#00D4AA"))
            }
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                dp(48)
            ).apply { topMargin = dp(20) }
            setOnClickListener { startOverlay() }
        }
        micTestBtn = Button(this).apply {
            text = "Tes Mic Lokal (Pakai Headset)"
            setTextColor(Color.parseColor("#F0F6FC"))
            background = GradientDrawable().apply {
                cornerRadius = dp(12).toFloat()
                setColor(Color.parseColor("#21262D"))
                setStroke(dp(1), Color.parseColor("#30363D"))
            }
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                dp(48)
            ).apply { topMargin = dp(10) }
            setOnClickListener { toggleMicTest() }
        }
        root.addView(overlayBtn)
        root.addView(micTestBtn)

        val note = TextView(this).apply {
            text = "Tips: Input Gain mengatur level mic sebelum Gate/PSOLA. Makeup Gain mengatur volume output tepat sebelum limiter. Untuk hasil akurat, tes langsung di VN WhatsApp (Tes Mic Lokal masih memakai engine Kotlin lama)."
            textSize = 12f
            setTextColor(Color.parseColor("#8B949E"))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(16) }
        }
        root.addView(note)

        scroll.addView(root)
        return scroll
    }

    private fun makeSliderRow(
        key: String,
        title: String,
        min: Int,
        max: Int,
        onChange: (Int) -> Unit
    ): LinearLayout {
        val wrap = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(10) }
        }
        val label = TextView(this).apply {
            text = title
            textSize = 13f
            setTextColor(Color.parseColor("#C9D1D9"))
        }
        val seek = SeekBar(this).apply {
            this.max = max - min
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, progress: Int, fromUser: Boolean) {
                    if (fromUser) onChange(progress + min)
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        }
        sliderLabels[key] = label
        sliders[key] = seek
        wrap.addView(label)
        wrap.addView(seek)
        return wrap
    }

    private fun saveAndLabel(key: String, text: String) {
        sliderLabels[key]?.text = text
        VCRexxApp.instance.saveConfig(currentConfig)
        rebuildPresets()
    }

    private fun updateStatusBadge(active: Boolean) {
        statusView.text = if (active) "● Vector API 102 Tersambung" else "○ Modul Belum Aktif di Vector"
        statusView.setTextColor(Color.parseColor(if (active) "#00D4AA" else "#F85149"))
        statusView.background = GradientDrawable().apply {
            cornerRadius = dp(999).toFloat()
            setColor(Color.parseColor(if (active) "#1A3D36" else "#3B181A"))
        }
    }

    private fun syncUiFromConfig() {
        masterSwitch.isChecked = currentConfig.enabled

        sliders["pitch"]?.progress = ((currentConfig.pitch * 100f).roundToInt() - 60).coerceIn(0, 160)
        sliderLabels["pitch"]?.text = "Pitch: %.2fx".format(Locale.US, currentConfig.pitch)

        sliders["formant"]?.progress = ((currentConfig.formantSt * 10f).roundToInt() + 60).coerceIn(0, 120)
        sliderLabels["formant"]?.text = "Formant: %+.1f st (%.2fx)".format(
            Locale.US, currentConfig.formantSt, currentConfig.formantRatio
        )

        sliders["hpf"]?.progress = (currentConfig.hpfHz.roundToInt() - 70).coerceIn(0, 110)
        sliderLabels["hpf"]?.text = "HPF: ${currentConfig.hpfHz.roundToInt()} Hz"

        sliders["chest"]?.progress = ((currentConfig.chestDb / 0.25f).roundToInt() + 24).coerceIn(0, 48)
        sliderLabels["chest"]?.text = "Chest (210 Hz): %+.2f dB".format(Locale.US, currentConfig.chestDb)

        sliders["pres"]?.progress = ((currentConfig.presDb / 0.25f).roundToInt() + 24).coerceIn(0, 48)
        sliderLabels["pres"]?.text = "Presence (2.3 kHz): %+.2f dB".format(Locale.US, currentConfig.presDb)

        sliders["air"]?.progress = ((currentConfig.airDb / 0.25f).roundToInt() + 24).coerceIn(0, 48)
        sliderLabels["air"]?.text = "Air (4.4 kHz): %+.2f dB".format(Locale.US, currentConfig.airDb)

        sliders["gain"]?.progress = ((currentConfig.gain * 100f).roundToInt() - 50).coerceIn(0, 150)
        sliderLabels["gain"]?.text = "Input Gain (Pre): %.2fx".format(Locale.US, currentConfig.gain)

        sliders["makeup"]?.progress = ((currentConfig.makeupGain * 100f).roundToInt() - 50).coerceIn(0, 150)
        sliderLabels["makeup"]?.text = "Makeup Gain (Post): %.2fx".format(Locale.US, currentConfig.makeupGain)

        sliders["gate"]?.progress = (currentConfig.noiseGateDb + 60f).roundToInt().coerceIn(0, 30)
        sliderLabels["gate"]?.text = "Noise Gate: %.0f dBFS".format(Locale.US, currentConfig.noiseGateDb)

        val rPct = (currentConfig.robotMix * 100f).roundToInt().coerceIn(0, 100)
        sliders["robot"]?.progress = rPct
        sliderLabels["robot"]?.text = "Robot Mix: $rPct%"

        val radPct = (currentConfig.radioMix * 100f).roundToInt().coerceIn(0, 100)
        sliders["radio"]?.progress = radPct
        sliderLabels["radio"]?.text = "Radio Filter: $radPct%"

        val ePct = (currentConfig.echoMix * 100f).roundToInt().coerceIn(0, 100)
        sliders["echo"]?.progress = ePct
        sliderLabels["echo"]?.text = "Echo / Delay: $ePct%"

        rebuildPresets()
    }

    private fun rebuildPresets() {
        presetRow.removeAllViews()
        VoicePreset.entries.forEach { preset ->
            val selected = currentConfig.preset == preset.id
            val chip = TextView(this).apply {
                text = preset.label
                textSize = 13f
                setPadding(dp(14), dp(8), dp(14), dp(8))
                setTextColor(if (selected) Color.parseColor("#0D1117") else Color.parseColor("#F0F6FC"))
                background = GradientDrawable().apply {
                    cornerRadius = dp(999).toFloat()
                    setColor(Color.parseColor(if (selected) "#00D4AA" else "#21262D"))
                }
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply { marginEnd = dp(8) }
                setOnClickListener {
                    currentConfig = VoiceConfig.fromPreset(preset, enabled = true)
                    VCRexxApp.instance.saveConfig(currentConfig)
                    syncUiFromConfig()
                }
            }
            presetRow.addView(chip)
        }
    }

    private fun startOverlay() {
        if (!Settings.canDrawOverlays(this)) {
            Toast.makeText(this, "Izinkan overlay di atas aplikasi lain dulu", Toast.LENGTH_SHORT).show()
            val intent = Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION, Uri.parse("package:$packageName"))
            startActivity(intent)
            return
        }
        val intent = Intent(this, FloatingOverlayService::class.java)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            startForegroundService(intent)
        } else {
            startService(intent)
        }
        Toast.makeText(this, "Floating bubble aktif!", Toast.LENGTH_SHORT).show()
    }

    private fun toggleMicTest() {
        if (isMicTesting) {
            isMicTesting = false
            micTestBtn.text = "Tes Mic Lokal (Pakai Headset)"
            return
        }
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            ActivityCompat.requestPermissions(this, arrayOf(Manifest.permission.RECORD_AUDIO), 42)
            return
        }
        isMicTesting = true
        micTestBtn.text = "Stop Tes Mic ■"
        startMicLoopback()
    }

    @SuppressLint("MissingPermission")
    private fun startMicLoopback() {
        val sampleRate = 16000
        val minRec = AudioRecord.getMinBufferSize(
            sampleRate, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT
        ).coerceAtLeast(1024)
        val minPlay = AudioTrack.getMinBufferSize(
            sampleRate, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT
        ).coerceAtLeast(1024)

        testEngine.updateSampleRate(sampleRate)

        thread(name = "VCRexxMicTest") {
            val rec = AudioRecord(
                MediaRecorder.AudioSource.MIC,
                sampleRate,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
                minRec * 2
            )
            val track = AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                        .build()
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setSampleRate(sampleRate)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .build()
                )
                .setBufferSizeInBytes(minPlay * 2)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build()

            val buf = ShortArray(512)
            try {
                rec.startRecording()
                track.play()
                while (isMicTesting) {
                    val read = rec.read(buf, 0, buf.size)
                    if (read > 0) {
                        val cfg = currentConfig
                        testEngine.processShortArray(buf, 0, read, cfg)
                        track.write(buf, 0, read)
                    }
                }
            } catch (t: Throwable) {
                runOnUiThread {
                    Toast.makeText(this, "Mic test error: ${t.message}", Toast.LENGTH_SHORT).show()
                }
            } finally {
                runCatching { rec.stop(); rec.release() }
                runCatching { track.stop(); track.release() }
                isMicTesting = false
                runOnUiThread { micTestBtn.text = "Tes Mic Lokal (Pakai Headset)" }
            }
        }
    }
}
