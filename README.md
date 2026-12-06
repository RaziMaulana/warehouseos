# WarehouseOS

Mini operating system 32-bit (x86) untuk manajemen inventaris gudang berbasis CLI.
Dibangun dari nol dalam C + assembly, di-boot dengan GRUB (Multiboot) dan dijalankan di QEMU.

## Kebutuhan
`gcc` (dengan dukungan `-m32`) atau cross-compiler `i686-elf-gcc`, `ld`, `make`, `qemu-system-i386`,
dan untuk membuat ISO: `grub-mkrescue`, `xorriso`, `grub-pc-bin`, `mtools`.
Ubuntu/Debian: `sudo apt install build-essential qemu-system-x86 grub-pc-bin xorriso mtools`

## Build & jalankan
```
make                 # build/kernel.elf
make run             # ISO GRUB + disk.img persisten + QEMU (jendela VGA)
make run-kernel      # boot cepat tanpa ISO (loader Multiboot QEMU)
make run-nographic   # semua I/O lewat terminal (keluar: Ctrl-A lalu X)
make iso             # hanya membuat warehouseos.iso
make clean
```
`disk.img` (4 MiB) dibuat otomatis. **Data inventaris tersimpan di file ini**; hapus file untuk mulai dari nol.
Tanpa disk ATA, OS memakai RAM disk (data hilang saat restart; ada peringatan saat boot).
**Scroll layar**: `PageUp`/`PageDown` (12 baris), panah atas/bawah (1 baris), `Home` (paling atas), `End` (kembali ke bawah); menyimpan 500 baris terakhir. Mengetik atau output baru otomatis kembali ke bawah.
Input dapat lewat keyboard jendela QEMU maupun terminal (serial `-serial stdio`).

## Perintah
| Perintah | Fungsi |
|---|---|
| `help`, `clear`, `about` | bantuan, bersihkan layar (logo ditampilkan ulang), info sistem/memori/scheduler/disk |
| `item add <nama> <kategori> <stok> [min]` | tambah barang (ID unik otomatis; min default 5) |
| `item list` / `item find <kata>` | daftar / cari (ID, nama, kategori) |
| `item edit <id> <name\|category\|min> <nilai>` | ubah data |
| `item delete <id>` | hapus barang |
| `stock view [id]` | stok semua barang / detail satu barang |
| `stock in\|out <id> <jumlah> [catatan]` | barang masuk / keluar (stok negatif ditolak) |
| `stock adjust <id> <stok_baru> [catatan]` | koreksi stok (opname) |
| `stock low [ambang]` | barang di/bawah minimum (atau ambang manual) |
| `history [n]` | n transaksi terakhir (maks 50) |
| `stress_stock [thread 2-8] [op 10-2000]` | stress test transaksi stok bersamaan + verifikasi (hanya admin) |
| `reboot` | simpan data lalu mulai ulang sistem (logo tampil lagi) |
| `ps [on\|off\|once\|sort <k>\|<ms>]` | window monitor thread **live** di sisi kanan layar OS (seperti Task Manager: CPU%, memori, status tiap thread), diperbarui terus oleh thread `ps-pane` selagi shell dipakai. `ps off` menutup, `ps sort cpu\|tid\|name\|state` mengganti urutan, `ps <ms>` mengatur refresh, `ps once` mencetak sekali (bisa dengan `&`, juga di serial). Thread yang sudah selesai tetap tampil di baris bawah window (tanda `END`, CPU dalam ms) |
| `ps history [tid\|nama\|full\|clear]` | **riwayat status** semua thread, termasuk yang sudah TERMINATED dan hilang dari `ps`. Tanpa argumen: ringkasan tiap thread (umur, CPU, total ms di NEW/RDY/RUN/BLK/SLP). `ps history <tid\|nama>`: rincian urut waktu, tiap status yang dijalani + waktu mulai + **lama** (ms); `full` = rincian semua thread; `clear` = hapus catatan thread yang sudah selesai |
| `perintah1 ; perintah2` | jalankan **berurutan** dalam satu baris |
| `perintah1 & perintah2` | jalankan **bersamaan**: `perintah1` menjadi job latar belakang (kernel thread) |
| `demo_thread_wos` | **(admin)** 4 thread yang menjalankan fungsi WarehouseOS **asli** (`inv_add`, `inv_stock` in/out/adjust, `inv_edit`, `inv_snapshot/stats/history`) bersamaan: log **semua** transisi status tiap thread, **semua** giliran CPU Round Robin, lalu verifikasi stok akhir, riwayat, konsistensi disk & kebocoran memori. Data uji dihapus otomatis |
| `demo_deadlock_wos` | **(admin)** deadlock **nyata** pada mutex kernel asli: `inv_stock` (inventaris -> fs) vs thread yang memegang mutex fs lalu memanggil `inv_get` (fs -> inventaris). Menampilkan wait-for graph dari state kernel, recovery (`thread_abort_wait`; `inv_get` mengembalikan `INV_E_DEADLOCK`), pencegahan dengan urutan lock, semua transisi thread, dan verifikasi stok/riwayat/disk |
| `memtest` | alokator memori: pakai/tersedia, pelepasan, Out of Memory aman, free tidak valid |
| `file list\|create\|read\|write\|append\|delete\|chmod` | CRUD berkas teks di `/home` dengan izin pemilik/lainnya |
| `login <user> <sandi>`, `logout`, `whoami` | autentikasi; akun: `admin/admin123`, `staff/staff123`, `guest/guest` (default boot: guest) |
| `demo_access` | demo proteksi: akses sah diterima, akses terlarang ditolak (15 kasus) |

Nama berspasi memakai tanda kutip: `item add "Kabel LAN" jaringan 40 10`

## Beberapa perintah dalam satu baris
```
item list ; stock view ; history 5          # berurutan: tiap perintah menunggu yang sebelumnya
item list & stock view & history 5         # bersamaan: dua job latar belakang + history di depan
stock in 1 10 & stock out 2 3 & stock view # tiga perintah bersamaan
```
- `;` memisahkan perintah yang dijalankan satu per satu. `&` di akhir sebuah perintah menjalankannya sebagai **job latar belakang**
  (thread kernel sendiri yang dijadwalkan Round Robin bersama thread lain); shell langsung lanjut ke perintah berikutnya.
- Maksimum **4 job** latar belakang sekaligus dan 8 perintah per baris (baris maks 200 karakter). Tanda kutip melindungi `;` dan `&`
  (`item add "Kabel & LAN" ...`); tanpa kutip, keduanya dianggap pemisah. `&&` dan `||` tidak didukung.
- Output job latar belakang **ditampung lalu dicetak utuh** saat job selesai (diberi judul `[n] selesai: <perintah>`), sehingga baris
  dua job tidak bercampur. Bila Anda sedang mengetik di prompt, baris yang diketik dihapus lalu digambar ulang.
- Perintah yang mengubah state shell/sistem hanya boleh di depan (tidak bisa `&`): `clear`, `login`, `logout`, `reboot`,
  `demo_thread_wos`, `demo_deadlock_wos`, `memtest`, `stress_stock`, `demo_access`. Selain itu, `login`, `logout`, `reboot` dan semua perintah
  demo/uji **menunggu job latar belakang selesai dulu** (`memtest` sengaja menghabiskan heap dan `stress_stock` mengukur kebocoran
  memori, sehingga tidak boleh berbarengan dengan job lain). Perintah data biasa (`item`, `stock`, `history`, `file`, `ps once`, `about`)
  aman dijalankan bersamaan: akses inventaris dan filesystem dilindungi `inv_mutex`/`fs_mutex`.

## Pemetaan milestone
| # | Milestone | Implementasi |
|---|---|---|
| 1 | Foundation & Bootloader | `boot/boot.S` (Multiboot), `linker.ld`, `Makefile`, `console.c` (VGA+serial), keyboard PS/2, `shell.c` |
| 2 | Memory Management | `mem.c`: PMM bitmap (frame 4 KB), heap first-fit + split + koalesensi, statistik, `mem_selftest` |
| 3 | Interrupt & Thread | `cpu.c` (GDT, IDT, PIC, PIT 1000 Hz), `sched.c` (TCB, context switch, Round Robin preemptive, quantum 10 ms), `sched_selftest` |
| 4 | Sinkronisasi | `sched.c`: mutex (handoff, deteksi deadlock via wait-for graph), semaphore; `tests.c`: `demo_deadlock_wos` |
| 5 | Filesystem | `fs.c`: driver ATA PIO + filesystem WFS1 (direktori, file, read/write, inode, cek integritas) |
| 6 | Inventory System | `inventory.c`: item ber-ID unik, transaksi, riwayat, write-through ke FS, `inv_mutex` |
| 7 | Auto-Auditor | `inventory.c`: thread latar belakang, pemindaian berkala, peringatan stok rendah, lock sangat singkat |
| 8 | Integrasi & Stress | `main.c` (urutan boot + self-test), `tests.c`: `stress_stock` (9 pemeriksaan otomatis) |

## Arsitektur singkat
- **Context switch** lewat jalur interrupt: frame register tiap thread disimpan di stack-nya; `isr_dispatch` mengembalikan ESP thread berikutnya. `yield`/blocking memakai `int 0x81`.
- **Scheduler**: Round Robin preemptive, tick 1 ms, quantum 10 ms; idle thread hanya jalan jika tidak ada thread siap; thread selesai (zombie) di-reap otomatis.
- **Sinkronisasi** single-core: critical section pendek memakai `irq_save/irq_restore`; mutex dan semaphore memblokir thread (tidak busy-wait). Urutan lock: `inv_mutex` -> `fs_mutex`.
- **Filesystem WFS1**: sektor 0 superblock, 1-4 tabel inode (32 inode), data mulai sektor 8, file berkapasitas tetap & kontigu. File inventaris: `/inv/items.dat`, `/inv/history.dat` (maks 4096 transaksi, separuh tertua dibuang otomatis saat penuh), `/inv/meta.dat`.
- **Job latar belakang** (`shell.c`): tiap `perintah &` dibuat sebagai thread kernel `job-N` dengan buffer kerja sendiri (`ctx_t`) dan output
  yang ditangkap per-thread (`console_capture_*` di `console.c`), lalu dicetak sebagai satu blok saat selesai.
- **Auto-Auditor** memberi peringatan hanya saat item *baru masuk* kondisi stok rendah (bukan berulang tiap siklus), dan menggambar ulang baris prompt yang sedang diketik.

## Batasan yang disengaja
Hanya ring 0 (tanpa user mode & paging), satu CPU, filesystem tanpa journaling (flush cache disk dilakukan setelah tiap perintah),
kapasitas 128 barang, nama barang maks 23 karakter, kategori maks 15 karakter.

## Proteksi & hak akses (ketentuan minimum 8)
Mekanisme yang dipilih: **kontrol hak akses** (bukan pemisahan user/kernel mode). Seluruh kode tetap berjalan di ring 0.
- Tiga peran: GUEST (hanya baca), STAFF (item add/edit, stock in/out, berkas), ADMIN (penuh: item delete, stock adjust, stress_stock).
- Sandi disimpan sebagai hash FNV-1a. Berkas di `/home` punya pemilik + izin (pemilik baca/tulis, lainnya baca/tulis); admin selalu boleh.
- Pembatasan: perlindungan ini ada di level shell/VFS; kode kernel tidak terlindung dari kode kernel lain (tidak ada ring 3).

## Dokumen pendukung
- `PANDUAN_DEMO.md`: skenario demo per ketentuan umum & minimum, plus bahan penjelasan lisan.
- `DOKUMENTASI_AI.md`: catatan penggunaan Generative AI (wajib diisi/dilengkapi kelompok).

## Catatan
Format disk tetap kompatibel dengan versi sebelumnya; `/home` dibuat otomatis jika belum ada.
Berkas teks di `/home` berkapasitas tetap 1024 byte; sektor berkas yang dihapus dipakai ulang.
