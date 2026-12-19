#!/system/bin/sh
# =============================================================================
# VCRexx MediaServer Auto (late_start service.sh)
#   - Nunggu boot_completed + delay, BUKAN post-fs-data
#   - Kill-switch  : /data/adb/vcrexx/enabled harus ada
#   - Auto-off flag: /data/adb/vcrexx/media_auto_off (diset otomatis kalau gagal berulang)
#   - Boot counter : /data/adb/vcrexx/media_boot_tries (>=3 boot tanpa sesi stabil -> auto-off)
#   - PID watcher  : mediaserver restart (PID baru) -> inject ulang
#   - Test manual  : VCX_TEST=1 sh service.sh  (tanpa delay, foreground, log ke layar)
# =============================================================================
MODDIR=${0%/*}
CFGDIR=/data/adb/vcrexx
LOG=$CFGDIR/media_service.log
EN=$CFGDIR/enabled
OFF=$CFGDIR/media_auto_off
TRIES=$CFGDIR/media_boot_tries
STAGE=/dev/vcx_media
SO=$STAGE/libvcrexx_media.so
INJ_DIR=/data/local/tmp/vcx_media
INJ=$INJ_DIR/vcrexx-inject
TEST=${VCX_TEST:-0}

mkdir -p "$CFGDIR" 2>/dev/null

log() {
  _m="$(date '+%m-%d %H:%M:%S') [vcx-media] $*"
  echo "$_m" >> "$LOG"
  [ "$TEST" = "1" ] && echo "$_m"
}

num()     { case "$1" in ''|*[!0-9]*) echo 0 ;; *) echo "$1" ;; esac; }
now()     { date +%s; }
mod_off() { [ -f "$MODDIR/disable" ] || [ -f "$MODDIR/remove" ]; }
sw_off()  { [ ! -f "$EN" ] || [ -f "$OFF" ] || mod_off; }

# Copy binary ke lokasi yang sama persis kayak vcx_media.sh (terverifikasi).
# .so HANYA dicopy kalau belum ada: overwrite .so yang lagi ke-map di mediaserver bisa bikin crash.
prepare() {
  _abi=$(getprop ro.product.cpu.abi)
  case "$_abi" in
    arm64-v8a) ARCH="arm64-v8a" ;;
    *)         ARCH="armeabi-v7a" ;;
  esac
  if grep -q "/system/lib/libaudioclient.so" "/proc/$1/maps" 2>/dev/null; then
    ARCH="armeabi-v7a"
  fi
  _src="$MODDIR/bin/$ARCH"
  if [ ! -f "$_src/libvcrexx_media.so" ] || [ ! -f "$_src/vcrexx-inject" ]; then
    log "bin $ARCH tidak ada di modul"
    return 1
  fi
  mkdir -p "$STAGE" "$INJ_DIR" 2>/dev/null
  if [ ! -f "$SO" ]; then
    cp -f "$_src/libvcrexx_media.so" "$SO" || { log "gagal copy .so"; return 1; }
  fi
  if [ -z "$(pidof vcrexx-inject)" ]; then
    cp -f "$_src/vcrexx-inject" "$INJ" || { log "gagal copy injector"; return 1; }
  fi
  chmod 0755 "$STAGE" "$SO" "$INJ" 2>/dev/null
  chcon u:object_r:system_file:s0 "$STAGE" "$SO" 2>/dev/null
  return 0
}

watcher() {
  if [ "$TEST" != "1" ]; then
    until [ "$(getprop sys.boot_completed)" = "1" ]; do sleep 3; done
    sleep 45
  fi
  if [ -f "$LOG" ] && [ "$(wc -c < "$LOG")" -gt 262144 ]; then mv -f "$LOG" "$LOG.old"; fi
  log "watcher start (test=$TEST)"

  FAILS=0; COUNTED=0; IPID=""
  trap '[ -n "$IPID" ] && kill -TERM "$IPID" 2>/dev/null; log "watcher stop"; exit 0' TERM INT

  while :; do
    if mod_off; then log "modul disable/remove -> watcher exit"; break; fi
    if sw_off; then sleep 5; continue; fi

    # jangan tabrakan sama injector manual / instance lain
    if [ -n "$(pidof vcrexx-inject)" ]; then sleep 5; continue; fi

    set -- $(pidof mediaserver)
    MPID=$1
    if [ -z "$MPID" ]; then sleep 3; continue; fi
    sleep 3                                   # kasih waktu mediaserver selesai init
    kill -0 "$MPID" 2>/dev/null || continue

    # boot counter: hitung 1x per boot, tepat sebelum inject pertama
    if [ "$COUNTED" = "0" ] && [ "$TEST" != "1" ]; then
      _t=$(num "$(cat "$TRIES" 2>/dev/null)")
      if [ "$_t" -ge 3 ]; then
        touch "$OFF"
        log "3 boot berturut-turut tanpa sesi stabil -> AUTO-OFF (hapus $OFF & $TRIES buat nyalain lagi)"
        continue
      fi
      echo $((_t + 1)) > "$TRIES"
      COUNTED=1
    fi

    if ! prepare "$MPID"; then
      FAILS=$((FAILS + 1))
      if [ "$FAILS" -ge 3 ]; then touch "$OFF"; log "prepare gagal 3x -> AUTO-OFF"; continue; fi
      sleep 10; continue
    fi

    T0=$(now); RESET=0; STOPPED=0
    log "inject mediaserver pid=$MPID arch=$ARCH"
    "$INJ" "$SO" "$CFGDIR/cfg" mediaserver >> "$LOG" 2>&1 &
    IPID=$!

    while kill -0 "$IPID" 2>/dev/null; do
      if sw_off; then STOPPED=1; kill -TERM "$IPID" 2>/dev/null; break; fi
      if [ "$RESET" = "0" ] && [ $(( $(now) - T0 )) -ge 60 ]; then
        echo 0 > "$TRIES"; FAILS=0; RESET=1
        log "sesi stabil >=60s (counter direset)"
      fi
      sleep 2
    done
    wait "$IPID" 2>/dev/null; RC=$?
    IPID=""
    DUR=$(( $(now) - T0 ))

    if [ "$STOPPED" = "1" ]; then log "dihentikan kill-switch (DSP dimatiin bersih)"; continue; fi

    if [ "$DUR" -ge 60 ]; then
      FAILS=0
      log "sesi selesai ${DUR}s rc=$RC (mediaserver restart?) -> re-inject"
      sleep 3
    else
      FAILS=$((FAILS + 1))
      log "sesi pendek ${DUR}s rc=$RC fails=$FAILS"
      if [ "$FAILS" -ge 3 ]; then
        touch "$OFF"
        log "gagal 3x berturut-turut -> AUTO-OFF (hapus $OFF buat nyalain lagi)"
        continue
      fi
      sleep $((FAILS * 10))
    fi
  done
}

if [ "$TEST" = "1" ]; then
  watcher
else
  watcher >/dev/null 2>&1 &
fi
exit 0
