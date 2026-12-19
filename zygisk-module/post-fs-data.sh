#!/system/bin/sh
# VCRexx Global v2: NO /dev/vcrexx, NO custom chcon, NO sepolicy edits.
mkdir -p /data/adb/vcrexx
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

if [ ! -f /data/adb/vcrexx/cfg ]; then
  printf "0 1.00 0.00 75.0 0.00 0.00 0.00 0.00 0.00 0.00 1.00 1.00 0.00177828 0 115.0\n" > /data/adb/vcrexx/cfg
  chmod 0644 /data/adb/vcrexx/cfg
fi
