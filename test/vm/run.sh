#!/bin/sh
# Tes TouchFix di kernel Linux asli (evdev + uinput) lewat VM qemu.
# Layar sentuh palsu "fts_ts" dan tombol volume dibuat dengan uinput di dalam VM,
# lalu tfbridge (build x86_64) dijalankan seperti di HP dan hasilnya diperiksa.
#
# Butuh: qemu-system-x86_64, busybox statis, zig (atau "pip install ziglang"), python3,
#        kernel x86_64 dengan CONFIG_INPUT_UINPUT=y dan CONFIG_INPUT_EVDEV=y
#        (misalnya vmlinuz dari paket linux-image-generic Ubuntu).
# Pakai:  KERNEL=/path/ke/vmlinuz ./test/vm/run.sh
set -e
cd "$(dirname "$0")"
: "${KERNEL:?isi KERNEL=/path/ke/vmlinuz}"
BB=${BUSYBOX:-/bin/busybox}
if command -v zig >/dev/null 2>&1; then ZIG=zig; else ZIG="python3 -m ziglang"; fi

W=$(mktemp -d)
R=$W/root
mkdir -p "$R/bin" "$R/proc" "$R/sys" "$R/dev" "$R/tmp" "$R/vendor/usr/idc"
cp "$BB" "$R/bin/busybox"
$ZIG cc -target x86_64-linux-musl -static -O2 -Wno-format-truncation -o "$R/tfbridge" ../../src/tfbridge.c
$ZIG cc -target x86_64-linux-musl -static -O2 -o "$R/uinj" uinj.c
$ZIG cc -target x86_64-linux-musl -static -O2 -o "$R/evrec" evrec.c
cp init scenario.txt "$R/"
sed '1s|.*|#!/bin/sh|' ../fake_dumpsys.sh > "$R/fake_dumpsys.sh"
chmod 755 "$R/init" "$R/fake_dumpsys.sh"
printf 'touch.deviceType = touchScreen\nkeyboard.layout = fts_ts\n' > "$R/vendor/usr/idc/fts_ts.idc"
(cd "$R" && find . | "$BB" cpio -o -H newc 2>/dev/null | gzip -1 > "$W/initrd.gz")

echo "Menjalankan VM (sekitar 1 menit)..."
qemu-system-x86_64 -m 512M -smp 2 -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.gz" \
  -append "console=ttyS0 rdinit=/init panic=-1 quiet loglevel=3" > "$W/vm.out" 2>&1 || true
echo "Output lengkap VM: $W/vm.out"
python3 analyze.py "$W/vm.out"
