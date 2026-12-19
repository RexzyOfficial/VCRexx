#!/system/bin/sh
ui_print "- Installing VCRexx Global Voice Changer (Zygisk)"
ui_print "- Supports armeabi-v7a (32-bit) & arm64-v8a (64-bit)"
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
ui_print "- Reboot to activate. Open VCRexx app to pick preset."
ui_print "- Optional denylist: /data/adb/vcrexx/deny.txt"
