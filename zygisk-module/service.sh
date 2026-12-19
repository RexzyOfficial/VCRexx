#!/system/bin/sh
# Sync VCRexx app SharedPreferences -> /data/adb/vcrexx/cfg
# Read by Zygisk Companion process (zero sepolicy.rule, zero /dev/vcrexx).

while [ "$(getprop sys.boot_completed)" != "1" ]; do
  sleep 2
done

mkdir -p /data/adb/vcrexx
chmod 0700 /data/adb/vcrexx

CFG="/data/adb/vcrexx/cfg"
TMP="/data/adb/vcrexx/.cfg.tmp"
LAST_HASH=""
PREF=""

find_pref() {
  local p
  for p in \
    /data/user/0/com.vcrexx.module/shared_prefs/vcrexx_prefs.xml \
    /data/user_de/0/com.vcrexx.module/shared_prefs/vcrexx_prefs.xml \
    /data/misc/*/prefs/com.vcrexx.module/vcrexx_prefs.xml; do
    if [ -f "$p" ]; then
      echo "$p"
      return 0
    fi
  done
  return 1
}

get_bool() {
  local v
  v=$(sed -n "s/.*<boolean name=\"$1\" value=\"\([^\"]*\)\".*/\1/p" "$PREF" 2>/dev/null | head -n1)
  [ "$v" = "true" ] && echo "1" || echo "0"
}

get_float() {
  local v def="$2"
  v=$(sed -n "s/.*<float name=\"$1\" value=\"\([^\"]*\)\".*/\1/p" "$PREF" 2>/dev/null | head -n1)
  [ -n "$v" ] && echo "$v" || echo "$def"
}

db_to_lin() {
  awk -v db="$1" 'BEGIN { printf "%.8f", exp(db * 0.11512925464970229) }'
}

sync_cfg() {
  local found
  found=$(find_pref) || return
  PREF="$found"

  local h
  h="${PREF}:$(cksum "$PREF" 2>/dev/null)"
  [ "$h" = "$LAST_HASH" ] && return
  LAST_HASH="$h"

  local enabled pitch fmt hpf chest pres air robot radio echo gain makeup gate_db gate_lin flat flat_hz
  enabled=$(get_bool "enabled")
  pitch=$(get_float "pitch" "1.00")
  fmt=$(get_float "formant_st" "0.00")
  hpf=$(get_float "hpf_hz" "75.0")
  chest=$(get_float "chest_db" "0.00")
  pres=$(get_float "pres_db" "0.00")
  air=$(get_float "air_db" "0.00")
  robot=$(get_float "robot_mix" "0.00")
  radio=$(get_float "radio_mix" "0.00")
  echo=$(get_float "echo_mix" "0.00")
  gain=$(get_float "gain" "1.00")
  makeup=$(get_float "makeup_gain" "1.00")
  gate_db=$(get_float "noise_gate_db" "-55.0")
  gate_lin=$(db_to_lin "$gate_db")
  flat=$(get_bool "flatten")
  flat_hz=$(get_float "flat_hz" "115.0")

  printf "%s %s %s %s %s %s %s %s %s %s %s %s %s %s %s\n" \
    "$enabled" "$pitch" "$fmt" "$hpf" "$chest" "$pres" "$air" \
    "$robot" "$radio" "$echo" "$gain" "$makeup" "$gate_lin" "$flat" "$flat_hz" > "$TMP"
  chmod 0644 "$TMP"
  mv -f "$TMP" "$CFG"
}

while true; do
  sync_cfg
  sleep 2
done
