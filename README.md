# TouchFix Universal

Modul Magisk untuk layar sentuh yang **suka putus-putus** (sentuhan hilang sesaat walau jari masih menempel) dan **ghost touch**. Berlaku di semua aplikasi dan game. Modul ini tidak mengutak-atik register chip touch, jadi bisa dipakai di HP Android root mana pun yang kernelnya punya `/dev/uinput`.

> **English TL;DR.** A Magisk module that sits between the touchscreen and Android. It grabs the real touchscreen (`EVIOCGRAB`) and re-emits every touch through a virtual uinput touchscreen. On the way it stitches short false lifts (touch dropouts) into one continuous touch and filters ghost blips. It is device-agnostic: no vendor registers, only evdev and uinput.

**Versi terbaru: v2.1.** Download: [`release/touchfix-universal-v2.1.zip`](release/touchfix-universal-v2.1.zip)

---

## Masalah yang diatasi

| Gejala | Yang dilakukan TouchFix |
|---|---|
| Analog game tiba-tiba lepas saat jari bergerak cepat, lalu berubah jadi swipe kamera | Putus sesaat disambung, jadi analog tetap "ditekan" |
| Garis di *Pointer location* terputus walau layar ditekan ringan | Putus yang tidak lebih lama dari jeda (bawaan 80 ms) disambung jadi satu garis |
| Ghost touch: sentuhan super singkat muncul sendiri | Disaring. Mode bawaan menyala otomatis kalau ghost terdeteksi berulang |
| Sentuhan "nyangkut" dan tidak mau lepas | Opsional: dilepas paksa setelah diam sekian detik |

Penyebab aslinya biasanya hardware: layar pengganti yang kualitasnya kurang, flex, atau firmware chip touch. Modul ini **menyamarkan gejalanya**, bukan memperbaiki hardware.

## Cara kerja

```
 jari -> chip touch -> /dev/input/eventX  (layar asli, misalnya "fts_ts")
                            |  diambil alih (EVIOCGRAB): Android tidak membacanya langsung lagi
                            v
                      tfbridge (daemon)
                        - sambung putus   - filter ghost   - usapan cepat dilepas cepat
                            |  uinput
                            v
                layar sentuh virtual "touchfix-ts"  ->  Android (semua aplikasi)
```

- **Sambung putus.** Saat chip melapor "jari diangkat", laporan itu ditahan sebentar (*jeda*). Kalau selama jeda jari muncul lagi di dekat posisi terakhir, atau di posisi yang diperkirakan dari kecepatan geraknya, Android tetap melihat satu sentuhan utuh dengan ID yang sama.
  - Tahan/geser (≥ 120 ms atau bergerak ≥ 4% lebar layar) memakai jeda penuh `HOLD`, bawaan 80 ms.
  - Tap singkat memakai jeda pendek `TAP`, bawaan 20 ms.
- **Usapan cepat (v2.1).** Ini usapan singkat (≤ 300 ms), cukup jauh dan lurus, yang jarinya masih bergerak cepat saat diangkat: scroll, swipe halaman, gestur home. Usapan seperti ini dilepas memakai jeda `TAP`, supaya scroll tidak tertahan dulu sebelum meluncur. Analog game ditahan lama atau bergerak di area kecil, jadi tetap memakai jeda penuh.
- **Filter ghost.** Sentuhan baru ditahan sebentar (`GHOSTMS`, bawaan 12 ms) sampai terbukti nyata, yaitu bertahan atau bergerak. Sentuhan yang sudah hilang sebelum itu dibuang. Mode `auto` baru menyala setelah 6 ghost terdeteksi dalam 10 menit.
- **Lepas paksa (opsional).** Sentuhan yang diam tanpa perubahan selama `STUCK` detik dilepas.

Semua jarak dihitung relatif terhadap ukuran layar, jadi tidak tergantung resolusi. Tombol dari layar sentuh, misalnya gestur saat layar mati, tetap diteruskan. File IDC/KL milik layar asli ikut disalin untuk layar virtual.

## Pengaman

TouchFix mengambil alih layar sentuh, jadi pengamannya dibuat berlapis:

1. **Crash tetap aman.** Kalau proses mati dengan cara apa pun, kernel otomatis melepas layar asli dan menghapus layar virtual, jadi layar langsung normal lagi.
2. **Cek 1 sebelum mengambil alih.** Lewat `dumpsys input`, Android harus mengenali layar virtual sebagai layar sentuh dengan viewport, skala, dan orientasi yang **sama persis** dengan layar asli. Kalau beda, layar asli tidak disentuh sama sekali.
3. **Hanya mengambil alih saat tidak ada jari di layar.**
4. **Cek 2 setelah sentuhan pertama.** Memastikan sentuhan dari layar virtual benar-benar diterima Android. Kalau tidak, TouchFix mati sendiri dan tetap mati.
5. **Watchdog.** Proses penjaga terpisah mematikan bridge yang tidak merespons lebih dari 3 detik.
6. **Tombol darurat.** Tahan **Vol+ & Vol- selama 3 detik**, TouchFix langsung mati dan tetap mati walau reboot. Nyalakan lagi dengan `su -c 'touchfix on'`.
7. **Terlalu sering error** (5 kali dalam 10 menit) membuat TouchFix berhenti sampai reboot.

## Pasang

Syarat:
- Root Magisk v20.4 atau lebih baru
- Kernel dengan `/dev/uinput` (dicek otomatis saat pasang)
- Layar sentuh multi-touch protokol B, yang dipakai hampir semua HP modern (dicek otomatis)
- CPU arm64 atau arm 32-bit

Langkah:
1. Download [`touchfix-universal-v2.1.zip`](release/touchfix-universal-v2.1.zip).
2. Buka Magisk → Modules → Install from storage → pilih zip.
3. Reboot.
4. Cek di Termux dengan `su -c touchfix`. Harus muncul `Status : AKTIF`, dan `Cek sentuh : ok` setelah layar disentuh sekali.

Untuk update, pasang zip versi baru menimpa yang lama lalu reboot. Pengaturan tetap tersimpan.

## Perintah (Termux)

| Perintah | Fungsi |
|---|---|
| `su -c touchfix` | Status |
| `su -c 'touchfix on'` | Nyalakan |
| `su -c 'touchfix off'` | Matikan (tetap mati walau reboot) |
| `su -c 'touchfix restart'` | Jalankan ulang |
| `su -c 'touchfix jeda 80'` | Putus sampai N ms disambung (20–250). Naikkan kalau masih putus, turunkan kalau lepas jari terasa telat |
| `su -c 'touchfix tap 20'` | Jeda untuk tap singkat dan usapan cepat (0–60) |
| `su -c 'touchfix scroll on'` | Usapan cepat dilepas tanpa jeda penuh (bawaan). `off` = semua geser ditahan selama jeda |
| `su -c 'touchfix ghost auto'` | Filter ghost menyala sendiri kalau terdeteksi (bawaan). Pilihan lain: `on`, `off` |
| `su -c 'touchfix ghost on 30'` | Filter lebih kuat: buang sentuhan di bawah 30 ms (5–60). Makin besar makin kuat, tapi tap makin lambat muncul |
| `su -c 'touchfix macet 10'` | Lepas paksa sentuhan yang diam 10 detik (0 = mati). Jangan dipakai kalau sering menahan tombol lama tanpa gerak |
| `su -c 'touchfix stat'` | Statistik sejak boot + saran pengaturan |
| `su -c 'touchfix live'` | Pantau langsung: setiap sambungan dan ghost dicatat |
| `su -c 'touchfix log'` | Lihat catatan |
| `su -c 'touchfix cek'` | Cek layar sentuh dan dukungan HP |
| `su -c 'touchfix reset'` | Kembalikan pengaturan bawaan |

`touchfix stat` menampilkan berapa sentuhan yang disambung, histogram lama putusnya, dan putus yang terlalu lama untuk disambung. Saran jedanya diambil dari angka-angka itu.

## Pengaturan

File `/data/adb/modules/touchfix_universal/config.txt`. Lebih aman diubah lewat perintah di atas, karena perubahan langsung dipakai tanpa restart.

| Kunci | Bawaan | Arti |
|---|---|---|
| `BRIDGE` | `1` | `0` = mati |
| `HOLD` | `80` | Jeda sambung untuk tahan/geser (ms) |
| `TAP` | `20` | Jeda sambung untuk tap singkat dan usapan cepat (ms) |
| `GHOST` | `auto` | `auto`, `on`, atau `off` |
| `GHOSTMS` | `12` | Lama konfirmasi sentuhan baru saat filter ghost aktif (ms) |
| `FLICK` | `1` | `1` = usapan cepat dilepas memakai jeda `TAP` |
| `STUCK` | `0` | Detik sebelum sentuhan diam dilepas paksa (`0` = mati) |
| `DEV` | kosong | Paksa nama/path layar sentuh tertentu. Kosong = otomatis |

Log ada di `/data/adb/modules/touchfix_universal/log.txt`.

## Batasan

- **Bukan perbaikan hardware.** Putus yang lebih lama dari jeda tetap putus. Ghost touch yang mirip sentuhan asli (tap atau geser panjang) tidak bisa dibedakan.
- **Lepas jari sedikit telat:** 80 ms untuk tahan/geser, 20 ms untuk tap dan usapan cepat. Saat menyentuh tidak ada jeda, kecuali filter ghost aktif (+12 ms).
- Saat putus sedang disambung, gerakan diam sesaat lalu menyusul posisi jari, karena selama chip kehilangan jari posisinya memang tidak diketahui.
- Usapan cepat yang singkat tidak dilindungi jeda penuh, jadi putus di tengahnya bisa tetap terasa.
- **Anti-cheat game** bisa mendeteksi perangkat input virtual. Risikonya ditanggung sendiri, matikan dulu kalau ragu.
- Solusi tuntasnya tetap ganti layar/digitizer yang bagus.

## Build dari source

```bash
pip install ziglang
```
```bash
./build.sh
```

Hasilnya `out/touchfix-universal-<versi>.zip`. Binary dibuat statis (musl) untuk arm64 dan arm, jadi tidak tergantung versi Android.

## Tes

```bash
./build.sh test
```

Menjalankan 78 cek di PC dengan layar sentuh palsu (FIFO), antara lain: sambung putus, tap cepat yang tidak boleh tergabung, dua jari, usapan cepat, filter ghost, tombol darurat, watchdog, cek Android gagal/berhasil, reload pengaturan, dan `SYN_DROPPED`. Tes yang sama bisa dijalankan untuk binary arm64/arm lewat `qemu-user`; lihat variabel `TFB_BIN`, `TFB_PRE`, dan `TFB_KEV32` di `test/harness.py`.

Tes di kernel Linux asli (evdev + uinput) lewat VM qemu:

```bash
KERNEL=/path/ke/vmlinuz ./test/vm/run.sh
```

Di dalam VM dibuat layar sentuh palsu "fts_ts" dan tombol volume memakai uinput. Yang dicek: layar asli benar-benar terkunci selama aktif, sambung putus, usapan cepat, tombol gestur, `kill -9` yang langsung mengembalikan layar, restart otomatis, dan tombol darurat. Butuh `qemu-system-x86_64`, busybox statis, dan kernel dengan `CONFIG_INPUT_UINPUT=y`.

**Sudah dicoba di HP:** v2.0 di Redmi Note 10S (rosemary, FocalTech FT3418), crDroid Android 11. v2.1 baru dites lewat tes di atas.

## Struktur repo

```
src/tfbridge.c          daemon: bridge, penjaga (watchdog + tombol darurat), dan perintah
module/                 isi modul Magisk (binary dibuat oleh build.sh)
  system/bin/touchfix   perintah pengaturan untuk Termux
test/harness.py         tes otomatis dengan layar sentuh palsu
test/fake_dumpsys.sh    "dumpsys input" palsu untuk tes
test/vm/                tes di kernel asli lewat qemu
release/                zip siap pasang
build.sh                build + tes
```

## Hapus

Magisk → Modules → TouchFix Universal → Remove → reboot. File `touchfix-ts.*` di `/data/system/devices/` ikut dihapus. Untuk mematikan seketika tanpa reboot: `su -c 'touchfix off'`.

## Lisensi

[MIT](LICENSE). Bebas dipakai, diubah, dan dibagikan, termasuk untuk keperluan komersial, asal pemberitahuan hak cipta dan teks lisensinya tetap disertakan. Tanpa garansi apa pun.

---

Dibuat oleh Drz.
