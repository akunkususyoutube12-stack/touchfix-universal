SKIPUNZIP=0
OLD=/data/adb/modules/touchfix_rosemary
PREV=/data/adb/modules/touchfix_universal

ui_print " "
ui_print "  TouchFix Universal v2.3"
ui_print "  sambung sentuhan putus + filter ghost touch"
ui_print " "

case "$ARCH" in
  arm64) B=tfbridge-arm64 ;;
  arm) B=tfbridge-arm ;;
  *) abort "! Arsitektur $ARCH tidak didukung" ;;
esac
mv -f "$MODPATH/bin/$B" "$MODPATH/bin/tfbridge"
rm -f "$MODPATH/bin/tfbridge-arm" "$MODPATH/bin/tfbridge-arm64"

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/tfbridge" 0 0 0755
set_perm "$MODPATH/system/bin/touchfix" 0 0 0755

if $BOOTMODE; then
  if [ ! -e /dev/uinput ] && [ ! -e /dev/input/uinput ] && [ ! -e /dev/misc/uinput ]; then
    abort "! Kernel HP ini tidak punya /dev/uinput, modul tidak bisa jalan"
  fi
  "$MODPATH/bin/tfbridge" probe > "$TMPDIR/tf_probe.txt" 2>&1
  rc=$?
  while IFS= read -r l; do ui_print "  $l"; done < "$TMPDIR/tf_probe.txt"
  [ "$rc" = 0 ] || abort "! Layar sentuh HP ini tidak didukung (lihat di atas)"
  ui_print " "
fi

if [ -f "$PREV/config.txt" ]; then
  cp -f "$PREV/config.txt" "$MODPATH/config.txt"
  sed -i 's/^BRIDGE=.*/BRIDGE=1/' "$MODPATH/config.txt"
  grep -q '^GHOSTMS=' "$MODPATH/config.txt" || echo 'GHOSTMS=12' >> "$MODPATH/config.txt"
  grep -q '^FLICK=' "$MODPATH/config.txt" || echo 'FLICK=1' >> "$MODPATH/config.txt"
  grep -q '^CAS=' "$MODPATH/config.txt" || echo 'CAS=1' >> "$MODPATH/config.txt"
  grep -q '^CASMS=' "$MODPATH/config.txt" || echo 'CASMS=30' >> "$MODPATH/config.txt"
  ui_print "- Pengaturan lama dipertahankan (status dinyalakan lagi)"
fi
set_perm "$MODPATH/config.txt" 0 0 0644

if [ -d "$OLD" ]; then
  touch "$OLD/remove"
  ui_print "- Modul lama 'TouchFix Game' dihapus otomatis saat reboot"
fi

ui_print " "
ui_print "  Setelah reboot cek di Termux:  su -c touchfix"
ui_print "  Matikan kapan saja:            su -c 'touchfix off'"
ui_print " "
