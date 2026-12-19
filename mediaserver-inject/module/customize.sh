# VCRexx MediaServer Auto - installer hook
ui_print "- VCRexx MediaServer Auto v1.0.0"
ui_print "- Jalan di late_start service (BUKAN post-fs-data)"
ui_print "- Kill-switch : /data/adb/vcrexx/enabled (harus ada)"
ui_print "- Log         : /data/adb/vcrexx/media_service.log"
ui_print "- Reset auto-off: rm /data/adb/vcrexx/media_auto_off /data/adb/vcrexx/media_boot_tries"
set_perm_recursive "$MODPATH/bin" 0 0 0755 0755
set_perm "$MODPATH/service.sh" 0 0 0755
