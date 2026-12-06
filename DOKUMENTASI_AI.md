# Dokumentasi Penggunaan Generative AI

> Berkas ini wajib dilengkapi kelompok sebelum dikumpulkan (nama anggota, tanggal, bagian yang dipelajari/diubah).

## Alat yang digunakan
- Claude (Anthropic) melalui antarmuka chat, sebagai asisten penulisan kode dan pengujian.

## Ringkasan penggunaan
| Aspek | Keterangan |
|---|---|
| Masukan ke AI | Roadmap 8 milestone WarehouseOS, daftar 17 perintah, ketentuan umum & minimum tugas |
| Keluaran AI | Seluruh kode awal (boot, kernel, scheduler, sinkronisasi, filesystem, inventaris, shell, uji) serta dokumentasi |
| Iterasi | (1) pembuatan sesuai roadmap; (2) audit terhadap ketentuan minimum; (3) perbaikan: status NEW, deadlock nyata, uji OOM, hapus berkas, hak akses, logo |
| Verifikasi | Kompilasi tanpa warning; boot di QEMU (GRUB ISO dan `-kernel`); skenario uji otomatis lewat serial; uji keyboard PS/2 lewat monitor QEMU |
| Hasil uji | Self-test boot, `demo_deadlock_wos`, `demo_thread_wos`, `memtest`, `demo_access` (15/15), `stress_stock` (9 pemeriksaan) lulus |

## Perubahan lanjutan: banyak perintah dalam satu baris
Atas permintaan menjalankan lebih dari satu perintah sekaligus, AI menambahkan pemisah `;` (berurutan) dan `&` (job latar belakang berupa
kernel thread), buffer kerja per-job, dan penangkapan output per-thread. Berkas yang berubah: `kernel/shell.c`,
`kernel/console.c`, `kernel/kernel.h`, serta `README.md` dan `PANDUAN_DEMO.md`. Diverifikasi dengan kompilasi tanpa warning dan boot di
QEMU (urutan, job bersamaan, batas 4 job, balapan `file create`, `memtest`/`demo_*`/`stress_stock` tetap lulus, tanpa kebocoran heap).

## Perubahan lanjutan: `ps` sebagai window monitor thread live
Atas permintaan agar `ps` berjalan terus seperti Task Manager dan tampil di window OS yang sama, `ps` kini membuka *window samping*
(30 kolom di sisi kanan layar VGA) yang diperbarui berkala oleh thread `ps-pane` selagi shell tetap dipakai di sebelah kirinya.
Isi window: CPU% total, pemakaian heap, jumlah thread per status, laju context switch, dan tabel thread (TID, nama, status, CPU%
dari selisih `run_ticks` per interval). Konsol disesuaikan agar teks shell, scroll, dan scrollback hanya memakai kolom di luar window.
Perintah: `ps`/`ps on`/`ps <ms>`, `ps off`, `ps sort <cpu|tid|name|state>`, `ps once` (cetak sekali, lama). Window hanya di VGA, tidak
di serial. TID yang ditampilkan adalah nomor slot tabel thread (1..32) yang dipakai ulang, bukan penghitung yang terus bertambah: thread
baru mengisi slot kosong terendah. Pengenal internal `id` tetap unik dan tidak ditampilkan (dipakai `thread_join`/`thread_alive`,
penelusuran status, dan baseline CPU%) agar nomor yang didaur ulang tidak tertukar. Fungsi `thread_display_tid()` menerjemahkan
`id` ke TID tampilan. Berkas yang berubah: `kernel/shell.c`, `kernel/console.c` (`console_pane_*`), `kernel/sched.c` (`thread_snapshot`),
`kernel/kernel.h`. Diverifikasi di QEMU: window tetap utuh saat shell menggulung, `memtest` lulus dengan window terbuka, `ps off`
memulihkan lebar layar.

## Perubahan lanjutan: `demo_thread` memperlihatkan efek time quantum
Demo lama hanya punya satu thread CPU-bound dengan burst (~10 ms) di bawah quantum, sehingga quantum 10 vs 20 ms hampir tak berbeda.
Kini `demo_thread` menjalankan 3 thread CPU-bound (prime-A/B/C) yang dibuka bersamaan lewat semaphore sebagai gerbang start, ditambah
`logger-worker` periodik. Jatah CPU tiap prime-worker berdasarkan waktu CPU (`run_ticks`, 95 ms), bukan jumlah iterasi, sehingga hasil
tidak bergantung kecepatan komputer. Demo mencetak urutan giliran CPU hasil rekonstruksi log transisi, jumlah giliran/preempt per thread
(≈ ceil(95/quantum)), dan total waktu selesai. Pada uji: Q=10 -> 10 giliran/thread, Q=20 -> 5, Q=50 -> 2; total tetap ≈285 ms
(quantum memengaruhi jumlah context switch dan keadilan/latensi, bukan total throughput). Perubahan lain: buffer log transisi 512 -> 2048
entri, label tes scheduler di log boot mengikuti `QUANTUM_MS` (sebelumnya teks tetap "10 ms"), dan ambang selftest scheduler kini
relatif terhadap `QUANTUM_MS`.

## Perubahan lanjutan: hapus demo biasa, tambah riwayat status thread (`ps history`)
1. `demo_deadlock` dan `demo_thread` (versi non-`_wos`) dihapus beserta fungsi bantunya di `kernel/tests.c`, entri `help`, dispatch, dan tabel
   flag di `kernel/shell.c`, serta deklarasi di `kernel/kernel.h`. Versi `demo_thread_wos` dan `demo_deadlock_wos` tidak berubah (helper
   `print_lifecycle`, `rr_report`, `join_timeout` tetap dipakai).
2. Thread yang cepat TERMINATED tidak sempat tampil di `ps`. Kini `sched.c` mencatat **riwayat status** setiap thread secara permanen (bukan
   hanya saat demo), tiap kali `tstate()` memindahkan status: urutan status, waktu mulai, dan **lama** di tiap status (ms), serta total ms
   dan jumlah masuk per status, umur, total CPU, dan jumlah preempt. Catatan bertahan setelah thread di-reap (48 catatan; yang penuh
   membuang thread selesai tertua). Rincian per thread dibatasi 64 status terakhir; total per status tetap akurat walau ada yang terpotong.
   Perpindahan RUNNING→READY→RUNNING di tick yang sama (mis. idle thread) digabung agar tidak membanjiri catatan.
3. Perintah baru: `ps history` (ringkasan), `ps history <tid|nama>` (rincian), `ps history full`, `ps history clear`. `ps once` kini
   menambahkan daftar thread selesai terbaru, dan window `ps` menampilkan thread selesai (tanda `END`) pada baris yang masih kosong.
   Berkas yang berubah: `kernel/sched.c`, `kernel/kernel.h`, `kernel/shell.c`, `kernel/tests.c`, `README.md`, `PANDUAN_DEMO.md`.
   Diverifikasi: kompilasi tanpa warning dan uji logika pencatatan di host (jumlah lama per status = umur thread). Belum diuji di QEMU.

## Pembagian tanggung jawab anggota (isi oleh kelompok)
| Nama | NIM | Bagian yang dipelajari/dikembangkan/diubah | Pertanyaan yang siap dijelaskan |
|---|---|---|---|
|  |  |  |  |

## Catatan integritas
Kode dihasilkan dengan bantuan AI dan wajib dipahami penuh oleh setiap anggota (lihat bahan penjelasan di `PANDUAN_DEMO.md`).
Perubahan yang dilakukan kelompok sendiri setelah menerima kode ini harus dicatat di tabel di atas.
