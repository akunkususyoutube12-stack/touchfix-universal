#!/bin/sh
# Build TouchFix Universal.
#   ./build.sh         binary arm64 + arm (statis, musl) lalu zip modul Magisk -> out/
#   ./build.sh test    tes otomatis di PC (butuh cc + python3)
# Compiler ARM: zig (https://ziglang.org) atau "pip install ziglang".
set -e
cd "$(dirname "$0")"

if [ "$1" = test ]; then
  mkdir -p out
  cc -O2 -Wall -Wextra -Wno-format-truncation -DTFTEST -o out/tfbridge_test src/tfbridge.c -lm
  TFB_BIN="$PWD/out/tfbridge_test" python3 test/harness.py
  exit $?
fi

VER=$(sed -n 's/^version=//p' module/module.prop)
if command -v zig >/dev/null 2>&1; then
  ZIG=zig
elif python3 -c 'import ziglang' 2>/dev/null; then
  ZIG="python3 -m ziglang"
else
  echo "zig tidak ditemukan. Pasang dulu: pip install ziglang" >&2
  exit 1
fi
CFLAGS="-static -O2 -s -Wall -Wextra -Wno-format-truncation"

rm -rf out/module
mkdir -p out/module
cp -r module/. out/module/
mkdir -p out/module/bin
$ZIG cc -target aarch64-linux-musl $CFLAGS -o out/module/bin/tfbridge-arm64 src/tfbridge.c
$ZIG cc -target arm-linux-musleabihf -mcpu=cortex_a7 $CFLAGS -o out/module/bin/tfbridge-arm src/tfbridge.c
chmod 755 out/module/bin/* out/module/system/bin/touchfix

ZIP="out/touchfix-universal-$VER.zip"
rm -f "$ZIP"
if command -v zip >/dev/null 2>&1; then
  (cd out/module && zip -r -X -9 "../$(basename "$ZIP")" . >/dev/null)
else
  python3 - "$ZIP" <<'EOF'
import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1], 'w', zipfile.ZIP_DEFLATED)
for root, dirs, files in os.walk('out/module'):
    for f in sorted(files):
        p = os.path.join(root, f)
        z.write(p, os.path.relpath(p, 'out/module'))
z.close()
EOF
fi
echo "Selesai: $ZIP"
