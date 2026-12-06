# Panduan Demo WarehouseOS terhadap Ketentuan Umum & Minimum

Jalankan: `make run` (GRUB) atau `make run-kernel`. Gulir layar: PageUp/PageDown, panah, Home/End. `clear` menampilkan logo lagi; `reboot` mem-boot ulang. Akun: `admin/admin123`, `staff/staff123`, `guest/guest`.

## Ketentuan umum
| # | Ketentuan | Bukti |
|---|---|---|
| 1 | Kernel nyata di QEMU | `make run`: GRUB memuat `kernel.elf`; GDT/IDT/PIC/PIT, context switch, driver ATA/keyboard ditulis sendiri |
| 2 | Bahasa bebas + AI didokumentasikan | C + Assembly (GAS); lihat `DOKUMENTASI_AI.md` |
| 3 | Shell unik + logo ASCII | Shell **WSH** (prompt `user@wsh>`), logo kardus ASCII muncul saat boot |
| 4 | Demo, uji fungsional, verifikasi pemahaman | tabel di bawah + bahan penjelasan |
| 5 | Anggota memahami arsitektur | lihat "Bahan penjelasan" per bagian |

## Ketentuan minimum
| # | Ketentuan | Perintah demo | Hasil yang harus terlihat |
|---|---|---|---|
| 1 | Bootstrapping & CLI | `help`, `clear`, `about` (+ 14 perintah lain) | boot di QEMU; >3 perintah buatan sendiri; input keyboard & serial |
| 2 | Thread & status | `demo_thread_wos`, `ps` (window live di kanan layar; `ps off` menutup), `ps history` | 4 thread yang menjalankan fungsi inventaris asli (wh-receiver/shipper/editor/reporter); log transisi NEW→READY→RUNNING→WAITING→TERMINATED per thread; setelah demo, `ps history wh-` menampilkan tiap status & lamanya walau thread sudah TERMINATED |
| 3 | Preemptive scheduler | log boot "Tes scheduler"; `demo_thread_wos` | `demo_thread_wos` menampilkan giliran CPU Round Robin antar thread wh-* sesuai quantum (mis. 20 ms); log boot menampilkan jumlah context switch/300 ms (mis. 27 pada 20 ms, 42 pada 10 ms); bukan printf semu |
| 4 | Sinkronisasi | `stress_stock`, `demo_thread_wos` | transaksi stok bersamaan tetap konsisten berkat `inv_mutex`/`fs_mutex` |
| 5 | Deadlock | `demo_deadlock_wos` | kedua thread WAITING(sync) permanen; siklus wait-for; recovery; pencegahan dgn urutan lock |
| 6 | Alokator memori | `memtest` | terpakai/tersedia berubah; dilepas kembali penuh; OOM → NULL tanpa crash |
| 7 | VFS | `file create/read/write/append/delete` (login staff dulu) | CRUD berkas teks; data bertahan setelah restart (disk.img) |
| 8 | Proteksi & hak akses | `demo_access`, atau manual: sebagai guest `item add` → ditolak | akses sah berhasil, terlarang ditolak (15/15) |

Demo tambahan yang memakai **fungsi WarehouseOS asli** (login admin dulu; keduanya membuat lalu menghapus barang uji `DT-*` / `DW-BARANG`):
```
login admin admin123
demo_thread_wos       # 4 thread: stock in/out, item add/edit, adjust, snapshot/history; semua transisi & giliran CPU ditampilkan
ps history            # ringkasan SEMUA thread, termasuk wh-* yang sudah TERMINATED (umur, CPU, total ms per status)
ps history wh-shipper # rincian: tiap status yang dijalani + waktu mulai + lamanya (ms)
demo_deadlock_wos     # deadlock nyata inv_stock <-> mutex fs, recovery, pencegahan urutan lock
```
`demo_thread_wos` menampilkan **semua** transisi status (tidak ada yang diringkas menjadi "... transisi lain"). Output panjang: gunakan PageUp/PageDown, atau jalankan `make run-nographic` agar tercatat di terminal.

Demo menjalankan beberapa perintah sekaligus (bonus, mendukung bukti thread/scheduler/sinkronisasi):
```
login admin admin123
item add "Kabel LAN" jaringan 40 10 ; item add Mouse periferal 20 5     (berurutan)
stock out 2 5 & stock out 2 5 & stock out 2 5 & stock out 2 5
stock view 2                                                           (setelah keempat job selesai)
ps once & ps once & ps once                                                         (lihat thread job-N: NEW/READY/RUNNING/TERMINATED)
```
Empat `stock out` berjalan di thread berbeda; `inv_mutex` menjaga stok akhir tetap konsisten (20 - 4x5 = 0) dan riwayat mencatat keempatnya.

Skenario manual singkat untuk proteksi:
```
whoami                      (guest)
item add X y 1              -> DITOLAK
file read readme.txt        -> berhasil (publik-baca)
login staff staff123
file create a.txt ; file write a.txt "halo" ; file chmod a.txt private
login guest guest ; file read a.txt   -> DITOLAK
login admin admin123 ; file read a.txt -> berhasil (override admin)
```

## Bahan penjelasan lisan (verifikasi pemahaman)
- **Context switch**: tiap interrupt menyimpan register thread di stack-nya; `isr_dispatch` mengembalikan ESP thread berikutnya, lalu `popa; iret` melanjutkan thread itu. `int 0x81` = yield sukarela. Lihat `boot/isr.S`, `kernel/sched.c`.
- **Status thread**: NEW (dibuat) → READY (diadmisi scheduler) → RUNNING → WAITING (BLOCKED di mutex/semaphore atau SLEEPING menunggu timer) → TERMINATED (zombie, di-reap thread idle).
- **Round Robin**: PIT 1000 Hz, quantum 10 tick = 10 ms; thread idle hanya jalan bila tidak ada thread siap.
- **Race condition**: read-modify-write counter yang disela yield; mutex membuat bagian itu atomik.
- **Deadlock**: 4 syarat (mutual exclusion, hold & wait, no preemption, circular wait). Demo memutus *circular wait* dengan urutan A→B. Deteksi: graf wait-for (`deadlock_scan`, `would_deadlock`). Recovery: `thread_abort_wait` membatalkan tunggu korban.
- **Alokator**: heap first-fit dengan header 24 byte, split saat alokasi, koalesensi dua arah saat free; `kfree` memvalidasi magic & double free.
- **Filesystem WFS1**: superblock, tabel 32 inode, file kontigu berkapasitas tetap; driver ATA PIO; RAM disk jika tak ada disk.
- **Job latar belakang**: `perintah &` memanggil `thread_create` (thread `job-N`); thread itu menjalankan `execute()` yang sama dengan shell. Buffer kerja (`snap`/`hist`/`ls`) dulu `static` bersama, kini per-job (`ctx_t`) agar tidak saling menimpa. Output per-thread ditangkap di `console.c` agar baris tidak bercampur. Perintah uji (mis. `memtest` yang menghabiskan heap) dibuat eksklusif: menunggu semua job selesai.
- **Proteksi**: RBAC 3 peran + izin berkas pemilik/lainnya; hash sandi FNV-1a. Batasan: tanpa ring 3 (jelaskan jujur bila ditanya).
