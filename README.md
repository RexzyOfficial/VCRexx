# VCRexx (MVP)

Real-time DSP Voice Changer berbasis **modern libxposed API 102** (cocok buat **Vector v2.2 / LSPosed**).
Hook dipasang khusus di `android.media.AudioRecord.read(...)`, jadi aman dan nggak bentrok sama modul WhatsApp lain kayak **Wa Enhancer X**.

## Fitur MVP
- 7 Preset cepat: **Normal, Cewek, Cowok Berat, Anime, Robot, Radio, Horror**
- Slider real-time: **Pitch, Tone/Formant EQ, Robot Mix, Radio Filter, Echo/Delay, Mic Gain**
- **Floating Bubble Overlay** buat ganti preset langsung pas WA Call/VC, TikTok Live, atau game
- **Tes Mic Lokal** (pakai headset biar nggak feedback)
- Sinkronisasi setting instan lewat `libxposed:service` (`getRemotePreferences`)

## Cara Build lewat GitHub Actions (dari Termux)
1. Ekstrak zip ini, lalu push isi foldernya ke repo GitHub baru lu:
   ```bash
   unzip VCRexx-MVP.zip
   cd VCRexx
   git init
   git add .
   git commit -m "Initial VCRexx MVP"
   git branch -M main
   git remote add origin https://github.com/USERNAME/VCRexx.git
   git push -u origin main
   ```
2. Buka tab **Actions** di repo GitHub lu -> tunggu workflow **Build VCRexx APK** selesai.
3. Download artifact **VCRexx-debug-apk**, ekstrak dan install APK-nya di Samsung A13 4G lu.
4. Buka **Vector** -> aktifkan modul **VCRexx** -> centang scope app target (WhatsApp, TikTok, Discord, game, dll).
5. **Force Stop** app target yang dicentang, lalu buka lagi.

## Catatan Fase 2
- Hook `AudioRecord` langsung jalan buat **WA VN, WA Call/VC, TikTok Live, Telegram, Discord**, dan game yang pakai Java `AudioRecord`.
- Untuk game yang pakai audio native (`OpenSL ES` / `AAudio`), nanti kita tambah native hook di Fase 2.
- Untuk telpon seluler GSM biasa (non-VoIP), audio lewat modem/hardware sehingga nggak lewat `AudioRecord`.
