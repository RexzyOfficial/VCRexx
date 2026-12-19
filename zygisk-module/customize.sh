#!/system/bin/sh
ui_print "- Installing VCRexx Global Voice Changer v2 (Safe Zygisk)"
ui_print "- Supports armeabi-v7a (32-bit) & arm64-v8a (64-bit)"
ui_print "- Zero custom sepolicy rules (Samsung One UI 6.1 safe)"
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
ui_print "- Starts in SAFE STANDBY (no apps hooked until enabled)."
ui_print "- Enable: touch /data/adb/vcrexx/enabled"
ui_print "- Optional allowlist: /data/adb/vcrexx/allow.txt"
ui_print "- Optional denylist: /data/adb/vcrexx/deny.txt"
