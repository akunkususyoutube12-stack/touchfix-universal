#!/system/bin/sh
MODDIR=${0%/*}
"$MODDIR/bin/tfbridge" stop >/dev/null 2>&1
for f in idc/touchfix-ts.idc keylayout/touchfix-ts.kl keychars/touchfix-ts.kcm; do
  rm -f "/data/system/devices/$f"
done
rm -rf /dev/touchfix
