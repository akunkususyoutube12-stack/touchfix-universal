# TouchFix Universal

Modul Magisk untuk layar sentuh yang **suka putus-putus** (sentuhan hilang sesaat walau jari masih menempel) dan **ghost touch**. Berlaku di semua aplikasi dan game. Modul ini tidak mengutak-atik register chip touch, jadi bisa dipakai di HP Android root mana pun yang kernelnya punya `/dev/uinput`.

> **English TL;DR.** A Magisk module that sits between the touchscreen and Android. It grabs the real touchscreen (`EVIOCGRAB`) and re-emits every touch through a virtual uinput touchscreen. On the way it stitches short false lifts (touch dropouts) into one continuous touch and filters ghost blips. It is device-agnostic: no vendor registers, only evdev and uinput.

**Versi terbaru: v2.3.** Download: [`release/touchfix-universal-v2.3.zip`](release/touchfix-universal-v2.3.zip)

---

## Masalah yang diatasi

| Gejala | Yang dilakukan TouchFix |
|---|---|
| Analog game tiba-tiba lepas saat jari bergerak cepat, lalu berubah jadi swipe kamera | Putus sesaat disambung, jadi analog tetap "ditekan" |
| Garis di *Pointer location* terputus walau layar ditekan ringan | Putus yang tidak lebih lama dari jeda (bawaan 80 ms) disambung jadi satu garis |
| Ghost touch: sentuhan muncul sendiri (super singkat, loncat-loncat, atau zig-zag) | Disaring. Mode bawaan menyala otomatis kalau ghost terdeteksi berulang, atau nyalakan selalu dengan `touchfix ghost on` |
| Ghost touch atau posisi loncat-loncat saat HP dipakai sambil dicas | Mode cas (v2.2): selama charger terhubung, filter ghost otomatis lebih kuat dan loncatan posisi diredam |
| Sentuhan "nyangkut" dan tidak mau lepas | Opsional: dilepas paksa setelah diam sekian detik |

Penyebab aslinya biasanya hardware: layar pengganti yang kualitasnya kurang, flex, atau firmware chip touch. Modul ini **menyamarkan gejalanya**, bukan memperbaiki hardware.

## Cara kerja

```
 jari -> chip touch -> /dev/input/eventX  (layar asli, misalnya "fts_ts")
                            |  diambil alih (EVIOCGRAB): Android tidak membacanya langsung lagi
                            v
                      tfbridge (daemon)
                        - sambung putus   - filter ghost   - usapan cepat dilepas cepat
                        - mode cas: filter lebih kuat selama HP dicas
                            |  uinput
                            v
                layar sentuh virtual "touchfix-ts"  ->  Android (semua aplikasi)
```

- **Sambung putus.** Saat chip melapor "jari diangkat", laporan itu ditahan sebentar (*jeda*). Kalau selama jeda jari muncul lagi di dekat posisi terakhir, atau di posisi yang diperkirakan dari kecepatan geraknya, Android tetap melihat satu sentuhan utuh dengan ID yang sama.
  - Tahan/geser (≥ 120 ms atau bergerak ≥ 4% lebar layar) memakai jeda penuh `HOLD`, bawaan 80 ms.
  - Tap singkat memakai jeda pendek `TAP`, bawaan 20 ms.
- **Usapan cepat (v2.1).** Ini usapan singkat (≤ 300 ms), cukup jauh dan lurus, yang jarinya masih bergerak cepat saat diangkat: scroll, swipe halaman, gestur home. Usapan seperti ini dilepas memakai jeda `TAP`, supaya scroll tidak tertahan dulu sebelum meluncur. Analog game ditahan lama atau bergerak di area kecil, jadi tetap memakai jeda penuh.
- **Filter ghost.** Sentuhan baru ditahan sebentar (`GHOSTMS`, bawaan 12 ms) sampai terbukti nyata, yaitu bertahan atau bergerak. Sentuhan yang sudah hilang sebelum itu dibuang. Sejak v2.2:
  - Gerak baru dihitung sebagai bukti kalau wajar: searah dan tanpa loncatan. Ghost yang melompat-lompat tidak bisa lolos lewat jalur ini.
  - Sentuhan yang bergerak bolak-balik (zig-zag) diberi waktu cek tambahan sampai 3× `GHOSTMS`.
  - Posisi jari yang tiba-tiba meloncat jauh (lebih dari 8% lebar layar dalam satu frame) lalu kembali lagi dibuang. Kalau jari memang pindah ke sana, posisinya tetap dikirim, paling lambat 25 ms.

  Mode `auto` menyala setelah 6 ghost terdeteksi dalam 10 menit: sentuhan di bawah 12 ms, atau sentuhan singkat yang bergerak zig-zag.
- **Mode cas (v2.2).** Charger yang kurang bagus, apalagi dipadu layar pengganti, membawa derau listrik yang terbaca sebagai sentuhan, terutama saat jari sedang menempel di layar. Selama charger, USB, atau wireless charger terhubung (dibaca dari `/sys/class/power_supply`, sama seperti Android), filter ghost di atas dipaksa menyala dengan kekuatan minimal `CASMS` (bawaan 30 ms), walaupun pengaturannya `auto` atau `off`. Paling lambat 3 detik setelah charger dicabut, pengaturan biasa dipakai lagi.

  Di HP dengan chip FocalTech, `touchfix status` juga menampilkan mode charger milik chip (`fts_charger_mode`), yang dinyalakan sendiri oleh kernel saat dicas. Nilai ini hanya dibaca, tidak pernah diubah.
- **Lepas paksa (opsional).** Sentuhan yang diam tanpa perubahan selama `STUCK` detik dilepas.

Semua jarak dihitung relatif terhadap ukuran layar, jadi tidak tergantung resolusi. Tombol dari layar sentuh, misalnya gestur saat layar mati, tetap diteruskan. File IDC/KL milik layar asli ikut disalin untuk layar virtual.

## Pengaman

TouchFix mengambil alih layar sentuh, jadi pengamannya dibuat berlapis:

1. **Crash tetap aman.** Kalau proses mati dengan cara apa pun, kernel otomatis melepas layar asli dan menghapus layar virtual, jadi layar langsung normal lagi.
2. **Cek 1 sebelum mengambil alih.** Lewat `dumpsys input`, Android harus mengenali layar virtual sebagai layar sentuh dengan viewport, skala, dan orientasi yang **sama persis** dengan layar asli. Kalau beda, layar asli tidak disentuh sama sekali.
3. **Hanya mengambil alih saat tidak ada jari di layar.**
4. **Cek 2 setelah sentuhan pertama.** Memastikan sentuhan dari layar virtual benar-benar diterima Android. Kalau tidak, TouchFix mati sendiri dan tetap mati.
5. **Watchdog.** Proses penjaga terpisah mematikan bridge yang tidak merespons lebih dari 3 detik.
6. **Terlalu sering error** (5 kali dalam 10 menit) membuat TouchFix berhenti sampai reboot.

Sejak v2.3 tidak ada lagi tombol darurat. Tombol volume tidak dibaca sama sekali, jadi TouchFix tidak bisa mati sendiri karena volume tertekan. Untuk mematikan: `su -c 'touchfix off'`. Kalau suatu saat layar sama sekali tidak bisa disentuh dan TouchFix tidak mati sendiri, pakai Safe Mode Magisk: semua modul dimatikan, lalu bisa dinyalakan lagi dari aplikasi Magisk. Caranya ada di [FAQ Magisk](https://topjohnwu.github.io/Magisk/faq.html).

## Pasang

Syarat:
- Root Magisk v20.4 atau lebih baru
- Kernel dengan `/dev/uinput` (dicek otomatis saat pasang)
- Layar sentuh multi-touch protokol B, yang dipakai hampir semua HP modern (dicek otomatis)
- CPU arm64 atau arm 32-bit

Langkah:
1. Download [`touchfix-universal-v2.3.zip`](release/touchfix-universal-v2.3.zip).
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
| `su -c 'touchfix ghost on 30'` | Filter lebih kuat dan selalu nyala: buang sentuhan di bawah 30 ms (5–60). Makin besar makin kuat, tapi tap makin lambat muncul |
| `su -c 'touchfix cas on'` | Mode cas: saat dicas, filter ghost otomatis lebih kuat dan loncatan posisi diredam (bawaan). `off` = mati |
| `su -c 'touchfix cas 50'` | Kekuatan filter saat dicas (10–80 ms, bawaan 30). Naikkan kalau masih ada ghost saat dicas, turunkan kalau tap terasa telat saat dicas |
| `su -c 'touchfix macet 10'` | Lepas paksa sentuhan yang diam 10 detik (0 = mati). Jangan dipakai kalau sering menahan tombol lama tanpa gerak |
| `su -c 'touchfix stat'` | Statistik sejak boot + saran pengaturan |
| `su -c 'touchfix live 300'` | Pantau langsung selama 300 detik (maks. 600): setiap sentuhan, sambungan, dan ghost dicatat |
| `su -c 'touchfix log'` | Lihat catatan |
| `su -c 'touchfix cek'` | Cek layar sentuh dan dukungan HP |
| `su -c 'touchfix reset'` | Kembalikan pengaturan bawaan |

`touchfix stat` menampilkan berapa sentuhan yang disambung, histogram lama putusnya, dan putus yang terlalu lama untuk disambung. Saran jedanya diambil dari angka-angka itu.

### Kalau masih ada ghost touch

1. Nyalakan filter yang selalu aktif: `su -c 'touchfix ghost on 30'`. Kalau masih ada ghost, naikkan ke 40 atau 50. Kalau tap terasa telat, turunkan ke 20.
2. Ghost hanya muncul saat dicas: perkuat mode cas, misalnya `su -c 'touchfix cas 50'`.
3. Ghost berupa sentuhan yang nyangkut dan tidak mau lepas: `su -c 'touchfix macet 10'`.
4. Untuk melihat bentuk ghost-nya, jalankan `su -c 'touchfix live 300'`, pakai HP seperti biasa, lalu begitu ghost muncul buka `su -c 'touchfix log 40'`. Setiap sentuhan tercatat dengan lama, posisi awal dan akhir, serta panjang geraknya.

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
| `CAS` | `1` | `1` = mode cas aktif selama charger terhubung |
| `CASMS` | `30` | Lama pengecekan sentuhan baru saat dicas (ms, 10–80) |
| `STUCK` | `0` | Detik sebelum sentuhan diam dilepas paksa (`0` = mati) |
| `DEV` | kosong | Paksa nama/path layar sentuh tertentu. Kosong = otomatis |

Log ada di `/data/adb/modules/touchfix_universal/log.txt`.

## Batasan

- **Bukan perbaikan hardware.** Putus yang lebih lama dari jeda tetap putus. Ghost touch yang mirip sentuhan asli (tap atau geser panjang) tidak bisa dibedakan.
- **Lepas jari sedikit telat:** 80 ms untuk tahan/geser, 20 ms untuk tap dan usapan cepat. Saat menyentuh tidak ada jeda, kecuali filter ghost aktif (+12 ms) atau HP sedang dicas (+30 ms; sentuhan yang langsung digeser tetap seketika).
- **Ghost karena charger** yang bertahan lebih lama dari `CASMS`, atau yang mirip sentuhan asli, tetap lolos. Cara paling ampuh: pakai charger dan kabel original atau yang bermerek, atau isi daya dari power bank.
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

Menjalankan 111 cek di PC dengan layar sentuh palsu (FIFO), antara lain: sambung putus, tap cepat yang tidak boleh tergabung, dua jari, usapan cepat, filter ghost (termasuk ghost yang melompat dan zig-zag), peredam loncatan posisi, mode cas (charger palsu dicolok dan dicabut), tombol volume yang ditahan lama tidak mematikan TouchFix, watchdog, cek Android gagal/berhasil, reload pengaturan, dan `SYN_DROPPED`. Tes yang sama bisa dijalankan untuk binary arm64/arm lewat `qemu-user`; lihat variabel `TFB_BIN`, `TFB_PRE`, dan `TFB_KEV32` di `test/harness.py`.

Tes di kernel Linux asli (evdev + uinput) lewat VM qemu:

```bash
KERNEL=/path/ke/vmlinuz ./test/vm/run.sh
```

Di dalam VM dibuat layar sentuh palsu "fts_ts" dan tombol volume memakai uinput. Yang dicek: layar asli benar-benar terkunci selama aktif, sambung putus, usapan cepat, tombol gestur, mode cas (ghost singkat, ghost yang melompat, swipe asli, loncatan posisi, lalu charger dicabut), `kill -9` yang langsung mengembalikan layar, restart otomatis, dan Vol+ & Vol- yang ditahan 4 detik tidak mematikan TouchFix. Butuh `qemu-system-x86_64`, busybox statis, dan kernel dengan `CONFIG_INPUT_UINPUT=y`.

**Sudah dicoba di HP:** v2.0 dan v2.1 di Redmi Note 10S (rosemary, FocalTech FT3418), crDroid Android 11. v2.2 dan v2.3 baru dites lewat tes di atas.

## Struktur repo

```
src/tfbridge.c          daemon: bridge, penjaga (watchdog), dan perintah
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

## Riwayat versi

- **v2.3** Tombol darurat Vol+ & Vol- dihapus. Tombol volume tidak dibaca sama sekali, jadi TouchFix tidak lagi bisa mati sendiri saat tombol volume tertekan, misalnya waktu main game.
- **v2.2** Filter ghost lebih pintar: ghost yang melompat-lompat atau zig-zag tidak lolos, loncatan posisi diredam, dan mode `auto` juga mengenali ghost zig-zag. Mode cas: selama HP dicas, filter ghost otomatis menyala dan lebih kuat (perintah baru `touchfix cas`). `touchfix live` mencatat setiap sentuhan dan bisa sampai 10 menit.
- **v2.1** Usapan cepat (scroll, swipe) dilepas memakai jeda tap supaya layar tidak terasa tersendat. Perintah baru `touchfix scroll`.
- **v2.0** Versi pertama TouchFix Universal: bridge uinput, sambung putus, filter ghost, dan pengaman berlapis.

## Lisensi

[MIT](LICENSE). Bebas dipakai, diubah, dan dibagikan, termasuk untuk keperluan komersial, asal pemberitahuan hak cipta dan teks lisensinya tetap disertakan. Tanpa garansi apa pun.

---

Dibuat oleh Drz.
