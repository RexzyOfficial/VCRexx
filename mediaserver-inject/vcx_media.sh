#!/system/bin/sh
# Manual post-boot launcher for VCRexx MediaServer (Instagram VN / MediaRecorder)
# Zero bootloop risk: nothing persists across reboot.
DIR=$(cd "$(dirname "$0")" && pwd)
ABI=$(getprop ro.product.cpu.abi)
case "$ABI" in
  arm64-v8a) ARCH="arm64-v8a" ;;
  *)         ARCH="armeabi-v7a" ;;
esac
# Galaxy A13 4G mediaserver is 32-bit even on some arm64 devices; match actual maps
MPID=$(pidof mediaserver)
if [ -n "$MPID" ] && grep -q "/system/lib/libaudioclient.so" "/proc/$MPID/maps" 2>/dev/null; then
  ARCH="armeabi-v7a"
fi

echo "[*] Detected mediaserver arch: $ARCH (pid=$MPID)"
mkdir -p /data/local/tmp/vcx_media
cp -f "$DIR/bin/$ARCH/libvcrexx_media.so" /data/local/tmp/vcx_media/libvcrexx_media.so
cp -f "$DIR/bin/$ARCH/vcrexx-inject" /data/local/tmp/vcx_media/vcrexx-inject
chmod 0755 /data/local/tmp/vcx_media/libvcrexx_media.so /data/local/tmp/vcx_media/vcrexx-inject
chcon u:object_r:system_file:s0 /data/local/tmp/vcx_media/libvcrexx_media.so 2>/dev/null || true

exec /data/local/tmp/vcx_media/vcrexx-inject /data/local/tmp/vcx_media/libvcrexx_media.so /data/adb/vcrexx/cfg mediaserver
