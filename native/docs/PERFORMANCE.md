# Performance summary

What each engine does to be fast, what was measured, and where. The numbers
come from two machines: the owner's PC (5.5.0 and 5.0.3, below) and, for the
older rows, the cloud development VM (Linux, 4 vCPUs shared with other builds,
virtio disk). Real-world speed is bounded by the drives and by Windows
Defender. Details are in each engine's document.

## Principles (all engines)

* **Correctness first.** Every build is read back and compared before it is
  renamed from `.part`; no speed setting skips that unless the user turns
  verification off (`verification.verifyAfterBuild`).
* **Streaming.** Sources are read in image order with bounded buffers
  (`performance.ioBufferMiB`); no engine holds a whole file, let alone a whole
  game, in memory.
* **One pass.** Folder → `.ffpfsc` builds the nested PFS image on the fly
  instead of writing and re-reading a full-size intermediate (Lazy_MkPFS and
  the legacy app wrote `pfs_image.dat`).
* **Parallel where the work is CPU-bound** — compression, decompression,
  hashing, full verification — sized by `performance.workerThreads`.
* **The drive decides how many files are open at a time** (`core/DriveKind`).
  An SSD: several, because the wait is for the virus scanner at each open
  (3 to 4 ms for a file that is new to it) and not for the drive. A hard disk,
  a network folder or a drive that does not say what it is: one, in the order
  of the image. The same holds for jobs: one per hard disk
  (`performance.jobsPerDrive`).
* **Small files travel together.** exFAT writes them in 4 MiB blocks and reads
  neighbours with one request: on a hard disk a comparison then takes less than
  half the time.
* **No call per file that can be avoided.** The exFAT source scan takes
  ordinary folders from one directory listing; extraction sets times and
  attributes through the handle it has just written.
* **The UI never waits.** Everything runs on the queue's thread pool; progress
  is coalesced (≤ 10 updates/s per job) so a 3,000-file build does not flood
  the event loop.
* **Holes.** exFAT zero runs ≥ 1 MiB and the free tail are not written. The
  image file is not marked sparse, so on NTFS they still take their room on
  the drive (measured below; an owner decision).

* **No detour.** A conversion moves the files from one image into the other;
  nothing is unpacked to a temporary folder first (exceptions: names that
  differ only in upper and lower case, names the system cannot store, PFS
  images compressed per file).

## Whole jobs on the owner's PC (5.5.0 against 5.4.0)

`tst_pipeline_bench` runs the jobs the app runs, with the app's default
settings, one process per case, the old and the new build taking turns.
Synthetic game: 2,072 MiB in 6,031 files, half of it in four large files.
Ryzen 7 7800X3D, 31 GB RAM, NVMe, Windows 11, Defender on. Median; time is
the whole job including its check. "CPU" is processor time.

**A game that was just copied to the SSD** (its files are new to the virus scanner: the usual first build; 2 runs each):

| Job | 5.4.0 | 5.5.0 | Gain | CPU | Peak memory |
|---|---|---|---|---|---|
| Build exFAT | 20.5 s (20.5–20.5) | 4.53 s (4.52–4.53) | 4.5× | 5 → 5 s | 157 → 163 MiB |
| Build FFPKG | 21.4 s (21.0–21.8) | 5.62 s (4.48–6.75) | 3.8× | 3 → 4 s | 32 → 152 MiB |
| Build FFPFSC, level 9 (default) | 29.2 s (29.1–29.4) | 5.89 s (5.85–5.94) | 5.0× | 114 → 39 s | 101 → 241 MiB |

**Files the PC has read before**, plain builds (3 runs each, with pauses, because the SSD's fast write buffer otherwise decides the result):

| Job | 5.4.0 | 5.5.0 | Gain | CPU | Peak memory |
|---|---|---|---|---|---|
| Build exFAT | 1.78 s (1.74–1.78) | 1.81 s (1.78–1.87) | same | 4 → 4 s | 157 → 157 MiB |
| Build FFPKG | 2.01 s (1.98–2.06) | 1.85 s (1.84–1.85) | same | 2 → 3 s | 32 → 152 MiB |
| Build FFPFS | 2.43 s (2.37–2.49) | 1.98 s (1.94–2.01) | 1.2× | 2 → 5 s | 33 → 151 MiB |

**Files the PC has read before**, everything else (2 to 4 runs each):

| Job | 5.4.0 | 5.5.0 | Gain | CPU | Peak memory |
|---|---|---|---|---|---|
| Build FFPFSC, level 9 (default) | 10.5 s (10.4–10.6) | 3.16 s (3.14–3.19) | 3.3× | 116 → 38 s | 103 → 245 MiB |
| Build FFPFSC, level 6 | 6.71 s (6.69–6.85) | 3.38 s (3.37–3.41) | 2.0× | 57 → 43 s | 100 → 236 MiB |
| Build FFPFSC, level 1 | 5.25 s (5.15–5.48) | 2.36 s (2.33–2.38) | 2.2× | 33 → 24 s | 110 → 242 MiB |
| Build exFAT with its SHA-256 file | 16.4 s (16.3–16.6) | 3.62 s (3.59–3.65) | 4.5× | 18 → 6 s | 159 → 158 MiB |
| Build exFAT from a ZIP | 7.10 s (6.20–9.37) | 3.87 s (3.77–4.84) | 1.8× | 8 → 7 s | 154 → 165 MiB |
| Build FFPFSC from a ZIP | 9.45 s (9.32–9.68) | 4.55 s (4.45–4.68) | 2.1× | 60 → 47 s | 94 → 263 MiB |
| Build exFAT from a 7z | 24.0 s (23.9–24.0) | 24.2 s (24.1–24.2) | same | 25 → 25 s | 155 → 168 MiB |
| Convert exFAT to FFPFSC | 8.75 s (8.41–8.97) | 3.32 s (3.31–3.71) | 2.6× | 63 → 43 s | 98 → 132 MiB |
| Convert FFPFSC to exFAT | 9.76 s (9.57–9.96) | 4.77 s (4.43–4.97) | 2.0× | 11 → 12 s | 158 → 315 MiB |
| Convert FFPKG to exFAT | 31.4 s (31.1–31.7) | 4.44 s (4.20–4.68) | 7.1× | 9 → 6 s | 158 → 222 MiB |
| Extract exFAT | 3.25 s (3.24–3.32) | 3.16 s (3.12–3.21) | same | 6 → 8 s | 159 → 161 MiB |
| Extract FFPKG | 25.6 s (25.6–25.6) | 3.30 s (3.30–3.30) | 7.7× | 5 → 6 s | 25 → 147 MiB |
| Extract FFPFS | 4.63 s (4.53–5.29) | 2.69 s (2.62–2.75) | 1.7× | 4 → 5 s | 22 → 86 MiB |
| Extract FFPFSC | 6.39 s (6.31–6.52) | 2.85 s (2.83–2.86) | 2.2× | 6 → 8 s | 22 → 172 MiB |
| Compare exFAT with the game | 0.24 s (0.23–0.25) | 0.25 s (0.25–0.26) | same | 0 → 0 s | 26 → 29 MiB |
| Compare FFPKG with the game | 0.27 s (0.26–0.28) | 0.34 s (0.33–0.34) | 0.79× | 0 → 0 s | 22 → 81 MiB |
| Compare FFPFS with the game | 0.26 s (0.25–0.28) | 0.17 s (0.17–0.18) | 1.5× | 0 → 1 s | 21 → 84 MiB |
| Compare FFPFSC with the game | 2.14 s (2.12–2.16) | 0.25 s (0.24–0.25) | 8.7× | 2 → 3 s | 24 → 104 MiB |
| Pack into zstd packs | 2.37 s (2.26–2.67) | 2.30 s (2.22–2.36) | same | 18 → 17 s | 124 → 129 MiB |
| Unpack zstd packs | 6.32 s (6.26–6.58) | 3.79 s (3.56–3.93) | 1.7× | 6 → 9 s | 29 → 131 MiB |

**A USB hard disk** (768 MiB with 1,500 small files, game and image on the same disk, file cache emptied first, 2 runs each):

| Job | 5.4.0 | 5.5.0 | Gain | CPU | Peak memory |
|---|---|---|---|---|---|
| Build exFAT | 30.8 s (28.5–33.1) | 42.5 s (39.7–45.4) | 0.72× | 2 → 1 s | 147 → 44 MiB |
| Compare exFAT with the game | 58.7 s (58.2–59.2) | 22.9 s (22.5–23.4) | 2.6× | 0 → 0 s | 20 → 22 MiB |
| Extract exFAT | 69.6 s (59.8–79.4) | 42.3 s (40.0–44.7) | 1.6× | 2 → 1 s | 150 → 42 MiB |

On the USB disk the writing itself takes as long as before (27 to 33 s in both
builds). The rest of the build's time is the check: 5.4.0 compared the image in
the computer's memory (0.1 s), 5.5.0 reads it from the disk (12 to 13 s).
`verification.readFromDrive` decides that. Comparing FFPKG on the SSD is 0.07 s
slower. Peak memory of the parallel readers is higher, at most 315 MiB here.

Same outputs: the bytes of every image are the same in both columns (golden
images). What changed, by cause:

* Files are opened ahead of the writer (`core/FileReadAhead`, `core/ZipAhead`)
  and several are checked or extracted at a time (`core/ParallelWork`).
* `pfs/BlockDeflate`: an altered version of zlib 1.4's deflate for the only
  block size the format has (64 KiB, each block on its own). It writes the
  bytes zlib writes at every level (`tst_pfs_deflate` compares them) and leaves
  out what only a general stream needs.
* `pfs/PfscSource`: blocks are decoded by several threads ahead of the reader.
* `integration/ImageFeed`: conversions without a temporary copy. The new image
  is compared with the old one, which is read a second time.
* `core/Sha256`: the system's implementation, which uses the processor's own
  instructions.

## Measurements on the owner's PC (5.0.3)

AMD Ryzen 7 7800X3D (8 cores / 16 logical CPUs), 31 GB RAM, NVMe, Windows 11,
Defender on; Release build; every data set fits the page cache. Median of 3
runs (range in brackets), MB/s = MiB/s. "Before" is the 5.0.3 candidate
without the three changes below (the same engine code as 5.0.2), "after" is
5.0.3.

| Engine | Operation | Before | After |
|---|---|---|---|
| exFAT | Scan 2,027 files and folders | 150–163 ms | **15.5 ms** (10×) |
| exFAT | Structure verify, whole tree | 159–164 ms | **19–20 ms** |
| exFAT | Full verify, 1 thread / 16 threads (1 GiB, 2,005 files) | 2,143 / 4,003 MB/s | **3,020 / 8,329 MB/s** |
| exFAT | Write image incl. flush (1 GiB, 2,005 files) | 1,166–1,436 MB/s | 1,301–1,373 MB/s (unchanged) |
| exFAT | Extract, one file at a time (default) | 956–1,023 MB/s | **1,221–1,224 MB/s** (+20–28 %) |
| exFAT | Extract, 16 files at once (round 2) | 1,759–1,790 MB/s | 1,905–1,923 MB/s |
| exFAT | Extract 2,005 small files (9 MiB), one / 16 at once | 12 / 17 MB/s | **16 / 19 MB/s** |
| PFS | image → .ffpfsc 512 MiB, level 6, 16 threads | 534 (456–581) MB/s | 580 (579–582) MB/s |
| PFS | image → .ffpfsc 256 MiB, level 9, 16 threads | 156 MB/s | 160 MB/s |
| PFS | image → .ffpfsc 512 MiB, level 1, 16 threads | 1,012 MB/s | 1,030 MB/s |
| PFS | Extract / full verify of the image just built | 1,150–1,250 / 1,280–1,400 MB/s | same |
| UFS2 | Write / full compare, 1,033 MiB, 2,006 files | 1,485 / 4,306 MB/s | same (no change made) |
| zstd | 206 MB synthetic game: pack, exFAT + FFPKG + FFPFS, verify, read back | 3.6 s | same (no change made) |

What changed:

* **Scan** (exFAT build and verification): a folder of ordinary files is
  taken from one `FindFirstFileExW` listing; before, every entry cost two
  path lookups (QFileInfo asking again, then `GetFileAttributesW`), about
  74 µs each with Defender on. Folders holding links or shortcuts are scanned
  as before. Full verification gains because it scans the source too.
* **Extraction**: times and attributes are set through the handle just
  written instead of opening each file twice more (≈ 90 µs less per file).
* **PFS**: the input is read ahead on a thread of its own when there are
  compression workers. No measurable change here: with the source in the page
  cache the 16-worker pool (about 1 GB/s at level 1) is the limit, not the
  writing thread. It can only help when reading is slow (cold cache, hard
  disk, network) at levels 1–4. Output bytes are identical.

### Performance modes

A mode sets two things: the worker threads (Low impact ½, Balanced ¾,
Maximum all logical CPUs: 8 / 12 / 16 here) and, from 5.3.1, the CPU and disk
priority of every thread that works for the job (`core/WorkLoad.h`). Before
5.3.1 the priorities applied only to Sony's publisher, the DLC engine and the
Backport engine (child processes, `applyProcessPriority`); the app's own
builds ran at normal priority in every mode, so Low impact was only "half the
cores".

| Mode | Windows | Linux | macOS |
|---|---|---|---|
| Low impact | background mode: lowest CPU priority, very low disk priority, low memory priority | nice 19, idle disk class | background QoS, throttled disk |
| Balanced | below-normal CPU priority, low disk priority | nice 10, lowest best-effort disk level | utility QoS, utility disk |
| Maximum | unchanged | unchanged | unchanged |

How it gets to the threads: the queue puts the job's thread into the mode of
the job's settings (`WorkLoadScope` in `JobQueue::startEntry`; a job in a
lower mode runs on a thread of its own, which ends with the job, because Linux
does not let a thread raise its priority again), and every thread an engine
starts takes the mode of the thread that started it (reader, writer and
compression threads of the exFAT, UFS2, PFS, zstd-pack and FPKG code). On
Windows the output file also carries the disk priority
(`hintFileForWorkLoad`), which covers the write-behind from the file cache.
A new engine thread must do the same:

```cpp
std::thread t([load = fw::currentWorkLoad()] { fw::WorkLoadScope scope(load); ... });
```

Limits. A priority gives way to other programs; it is not a cap: on an idle
computer a Low impact build still uses its threads fully and is about as fast
as the table below says. On Linux the disk classes act only under a disk
scheduler that knows them (BFQ); `mq-deadline`, `kyber` and `none` ignore
them. Work on Qt's shared thread pool (`QtConcurrent`, used for short
scans) is not lowered. `tst_workload` checks what the system reports for the
threads, that a Low impact thread sharing one core with a normal thread gets
less than a fifth of it (measured here: under 1 %), and that real exFAT,
FFPKG and FFPFSC builds run their threads in the mode.

| Operation | Low impact (8) | Balanced (12) | Maximum (16) |
|---|---|---|---|
| PFS level 6, image 512 MiB | 363 MB/s (0.63) | 492 MB/s (0.85) | 580 MB/s |
| PFS level 9, image 256 MiB | 92 MB/s (0.57) | 129 MB/s (0.80) | 160 MB/s |
| exFAT full verify, cached 1 GiB | 9.1 GB/s | 8.9 GB/s | 8.3 GB/s |
| Peak memory of the exFAT benchmark | 82 MiB | 113 MiB | 146 MiB |

(The PFS rows were measured with zlib itself, before 5.5.0.) exFAT writing
does not depend on the mode; how many files are open at a time depends on the
drive. exFAT verification works one file per thread, so a
game of a few huge files gains little from more threads.

### Numbers behind open decisions

* **Compression level** (default 9), 16 threads, half-random synthetic data:
  level 9 159 MB/s → image 56.5 % of the source; level 6 558 MB/s → 56.9 %;
  level 1 993 MB/s → 59.5 % (5.0.3, zlib). The table of 5.5.0 above has the
  whole job at the three levels: the level now costs little time.
* **Parallel extraction** (`exfat.extractParallel`): Automatic since 5.5.0:
  several files at a time on SSDs, one on hard disks, where reading the image
  in order wins.
* **Sparse images**: 1 GiB of files with the default spare rule gives a
  2,239 MiB image. A plain file takes 2,239 MiB on the drive; the same image
  in a file marked sparse takes 1,152 MiB and was written 9 % faster.

## Measurements on the development VM (5.0.0)

| Engine | Operation | Native | Reference on the same VM |
|---|---|---|---|
| exFAT | Write 1 GiB image, 2,005 files, incl. fsync | 197–290 MB/s | `dd conv=fsync` of 1 GiB: 178–279 MB/s (disk speed) |
| exFAT | Full verify, 1 / 4 threads | 1.4–2.2 / 1.7–4.5 GB/s | — |
| exFAT | Structure verify, whole tree | 32–60 ms | — |
| UFS2 (FFPKG) | Build 301 MiB, 3,008 files | 231–2,260 MiB/s | UFS2Tool 4.0.0: 439–627 MiB/s (native faster in 4 of 6 runs; write-back noise dominates) |
| PFS | image → .ffpfsc 320 MiB, level 9, 4 threads | 18.4 MB/s | Lazy_MkPFS `--cpu-count 4`: 12.8 MB/s |
| PFS | folder → .ffpfsc 320 MiB, level 9, 4 threads | 11.6 MB/s | Lazy_MkPFS: 8.4 MB/s |
| PFS | image → .ffpfsc 320 MiB, level 6, 4 threads | 41.6 MB/s | Lazy_MkPFS: 48.0 MB/s |
| PFS | folder → .ffpfsc 320 MiB, level 6, 4 threads | 51.5 MB/s | Lazy_MkPFS: 42.8 MB/s |
| PFS | image → .ffpfsc < 256 MiB, level 9 | uses every thread | Lazy compresses a single file below 256 MiB on one core |

Outputs of the UFS2 and PFS engines were byte-identical to UFS2Tool and
Lazy_MkPFS in every benchmark run. The exFAT legacy path (OSFMount + format +
robocopy, administrator) cannot run on Linux, so there is no like-for-like
legacy exFAT number; the native writer runs at the speed of the disk.

FPKG speed is the speed of the user's Publishing Tools (`prospero-pub-cmd`);
the app adds staging (hard links when source and work folder share a volume,
otherwise a copy), the live CPU limit, and a read-back verification.

## Reproduce

Release build, test programs in `<build>/tests`. Every benchmark takes the
Performance settings from the environment, resolved as the app resolves
them (`tests/engines/BenchSettings.h`): `FW_BENCH_MODE` (`lowImpact`,
`balanced`, `maximum`), `FW_BENCH_THREADS` (`performance.workerThreads`, 0 =
from the mode) and `FW_BENCH_BUFFER_MIB` (`performance.ioBufferMiB`); unset
means the app's defaults. Run them with `FW_OFFLINE=1` and the `FW_DATA_DIR` /
`D97BETA_*` folders pointed at a temporary folder.

| Benchmark | Command |
|---|---|
| Whole jobs | `FW_PIPE_WORK=<folder> FW_PIPE_MIB=2048 FW_PIPE_SMALL=6000 FW_PIPE_REPEAT=3 FW_PIPE_CASES=exfat-build,ffpfsc9-build FW_PIPE_LABEL=<name> FW_PIPE_OUT=<file> tst_pipeline_bench` (one JSON line per run: time, processor time, peak memory, bytes read and written, phases; `FW_PIPE_COLD=1` empties the file cache of the inputs first; without variables a quick check of every case) |
| exFAT | `FW_EXFAT_BENCH_MIB=1024 tst_exfat_bench` (scan ×9, write, verify, free tail, extract) |
| UFS2 | `FW_UFS2_BENCH_MIB=1024 tst_ufs2_roundtrip benchmark` (+ `FW_UFS2TOOL_DLL` for the comparison) |
| PFS | `QTEST_FUNCTION_TIMEOUT=3600000 FW_PFS_BENCH_MIB=512 FW_PFS_BENCH_LEVEL=6 tst_pfs_benchmark` (`FW_PFS_BENCH_SINGLE=0` leaves the one-thread build out, `FW_PFS_BENCH_REPEAT=3` keeps the best of three) |
| zstd packs | `FW_ZSTD_E2E_GAME=<a synthetic game folder> tst_zstd_games realGameEndToEnd` (packs it into exFAT, FFPKG and FFPFS images and reads them back; the time is in the test log) |

## Not done yet

* Unbuffered writing (`FILE_FLAG_NO_BUFFERING`) for very large images on
  Windows (the legacy `robocopy /J`), to keep the system file cache from
  filling up during a 100 GB build.
* zlib-ng / ISA-L compression back-ends: they would write other bytes than
  zlib, and `BlockDeflate` already uses every thread.
* exFAT verification splits work by file, so a game made of one or two huge
  files verifies on one or two threads.
* Sparse output on NTFS and the definition of Balanced are owner decisions;
  the numbers above are what they are decided on.
