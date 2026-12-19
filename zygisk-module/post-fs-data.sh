#!/system/bin/sh
MODDIR=${0%/*}
mkdir -p /dev/vcrexx /data/adb/vcrexx
chmod 0755 /dev/vcrexx
chmod 0700 /data/adb/vcrexx

if [ ! -f /data/adb/vcrexx/deny.txt ]; then
  cat << 'EOF' > /data/adb/vcrexx/deny.txt
# Add package names (one per line) to exclude from VCRexx Global
# Example: banking apps or strict anti-cheat games
# com.mobile.legends
# com.dts.freefireth
EOF
  chmod 0644 /data/adb/vcrexx/deny.txt
fi

if [ ! -f /dev/vcrexx/cfg ]; then
  printf "0 1.00 0.00 75.0 0.00 0.00 0.00 0.00 0.00 0.00 1.00 1.00 0.00177828 0 115.0\n" > /dev/vcrexx/cfg
fi
cp -f /data/adb/vcrexx/deny.txt /dev/vcrexx/deny.txt 2>/dev/null || true

chmod 0644 /dev/vcrexx/cfg /dev/vcrexx/deny.txt
chcon -R u:object_r:vcrexx_shm:s0 /dev/vcrexx 2>/dev/null || true
