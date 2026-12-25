# exFAT engine (`src/engines/exfat`)

The native exFAT engine builds, reads, verifies, extracts and edits the raw
`.exfat` volume images that PS5 homebrew loaders (ShadowMount, etaHEN mount
helpers) mount. It is written in C++ from the public Microsoft *exFAT file
system specification* (2019 release; § numbers below refer to it). It needs no
external tool, no administrator rights and no mounted drive: the legacy
OSFMount + `format.com` + `robocopy` pipeline is gone.

| File | Role |
|---|---|
| `ExfatFormat.*`, `UpcaseData.cpp` | On-disk structures: checksums, timestamps, name rules, up-case table, geometry, boot region |
| `SourceScan.*` | Scans a source folder with the exclusion rules (names, sizes, attributes, times) |
| `ExfatWriter.*` | Plans (names, cluster size, image size, cluster assignment) and writes an image in one sequential pass |
| `ExfatReader.*` | Opens and validates an image, walks it, streams file contents (`ImageFileStream`) |
| `ExfatVerify.*` | Strict image ↔ folder (or ↔ expected tree) comparison, full or structure |
| `ExfatExtract.*` | Image → folder, sequential or parallel, timestamps and attributes kept |
| `ExfatEdit.*` | Add / replace / delete / mkdir on an existing image, in place (undo journal) or by rebuild |
| `ExfatJobs.*`, `Module.*` | Queue jobs and the `exfat.*` settings |
| `Pipeline.h`, `PlatformFs.*` | Reader→writer buffer pool; fsync, folder times, Windows attributes, retrying opens |

## Format decisions

The layout follows what the legacy app produced, so images behave the same on
the console. Legacy references (the Python app of versions 1 to 4, no longer
in this repository): `New-OsfExfatImage.ps1` and `make_image.bat`
(embedded base64 in `exfat_builder.py` as `_PS1_B64` / `_BAT_B64`; decode them
to read), `exfat_builder.py` (`verify_walk_tree`, `_get_cluster_size_arg`,
`set_aside_previous_image`), `ui/tab_advanced.py` (Filesystem layout card).

| Decision | Native engine | Legacy reference |
|---|---|---|
| Container | **Bare volume**: the boot sector is at offset 0, no MBR/GPT. `PartitionOffset` = 0. | PS1 mounts the raw file with `osfmount -a -t file -f <img> -s <size> -m X: -o rw,rem` as a *logical* volume, then `format.com X: /FS:exFAT` formats the whole file. |
| Sector size | 512 bytes (setting `exfat.sectorSize`: 512 or 4096) | `adv_sector`, default 512. The PS1 says 4096 is "honoured by format.com", but `format.com` has no sector option and OSFMount was never told, so legacy images were always 512. 4096 needs the loader configured (`lvd_exfat_sector_size`). |
| Cluster size, automatic | **Always 64 KiB** (`kAutoClusterBytes`). ShadowMount+ 1.7 mounts exFAT through its LVD type-5 / BFS fast path only with 64 KiB clusters (SMP 1.7 `New-OsfExfatImage.ps1`, `mkexfat.sh`). The other sizes stay available as explicit choices, and the log says when one is used. | Legacy `Get-OptimalExfatClusterSizeFromStats` picked 64 KiB when the average file was ≥ 1 MiB, else 32 KiB (its Advanced page said "Auto (64K)"). That rule is obsolete since SMP 1.7. |
| Cluster size, explicit | 16 KB … 1 MB (`exfat.clusterSize`); the writer supports 512 B … 32 MiB | `adv_cluster`: Auto, 32K, 64K, 128K, 256K |
| Image size, automatic | `legacyImageBytes()`: data = Σ ⌈size/cluster⌉·cluster; FAT = 4 B per data cluster; bitmap; 512 B per file and folder; + 64 MiB; spare = 1 % of that, at least 1 GiB, at most 8 GiB; at least raw bytes + 1 GiB; rounded up to 1 MiB. If the exact layout needs more (never seen), the size grows to fit. | `Get-OptimalImageSizeBytesFromStats` |
| Image size, fixed | `exfat.imageSizeGiB` × 1024³, rounded down to 1 MiB; fails with "too small … needs at least X" when the tree does not fit | `adv_img_size_override` and the per-item Build size (`size_override_gb`), both GB × 1 GiB |
| Free space in automatic images | `exfat.spareSpace`: Standard (the legacy rule above) or Fixed (`exfat.spareSpaceMiB`, smallest image that keeps that much free) | Legacy had only the standard rule |
| Label | `OSFIMG` by default; policies Fixed / Title ID / None; job parameter `label` wins | The bat never passes `-Label`, so the PS1 default `OSFIMG` was on every image (the close-time sweep keyed on it) |
| FAT and heap alignment | FAT and cluster heap each start on a multiple of max(1 MiB, cluster size) (FAT at 1 MiB for clusters up to 1 MiB); one FAT (`NumberOfFats` = 1) | `format.com` chose its own alignment; any spec-valid layout mounts. 1 MiB matches exfatprogs' `mkfs.exfat` default. |
| Up-case table | The specification's recommended compressed table (§7.2.5.1, 5836 bytes, checksum `0xE619D30D`) | What Windows `format.com` and `mkfs.exfat` write |
| Allocation | Cluster 2: allocation bitmap, then up-case table, root directory, every sub-directory (depth-first, name order), then file data in the same order. **Every file and folder is one contiguous run marked NoFatChain**; the FAT holds chains only for the bitmap, the up-case table and the root directory (§6.4.2). `exfat.allocation = fatChain` writes chains for everything instead. The bitmap is a prefix of set bits. | Windows writes NoFatChain for files copied onto a fresh volume; the legacy Threads = 1 default existed to avoid fragmentation, which cannot happen here |
| Empty files and folders | Empty file: `AllocationPossible`, cluster 0, size 0. Every folder (even empty) gets one cluster. | As Windows |
| Names | UTF-16, 1–255 code units, the §7.7.3 forbidden characters refused, case-insensitive duplicates refused ("differ only in upper/lower case"), entries sorted by up-cased name | Windows sources cannot have such names; Linux sources can |
| Timestamps | Created, modified, accessed of files **and folders**, local time with its UTC offset (`OffsetValid`), 10 ms resolution (2 s for accessed), clamped to 1980–2107 | robocopy `/COPY:DAT /DCOPY:DAT` onto a Windows-mounted volume |
| Attributes | Windows: read-only, hidden, system, archive copied. Elsewhere: archive (+ read-only when not writable). | robocopy `/COPY:DAT` |
| Exclusions | `exfat.excludePatterns` (default `*.exfat *.ffpkg *.ffpfs *.ffpfsc Thumbs.db desktop.ini .DS_Store`, `System Volume Information/`, `$RECYCLE.BIN/`), `exfat.excludeHidden` (files only), job parameter `excludes`. The verifier applies the same rules. | robocopy `/XF *.exfat /XF *.ffpkg`, `/XA:H` with "Exclude hidden files"; `verify_walk_tree` additionally skipped `.ffpfs/.ffpfsc` (inconsistent, fixed here) |
| Source check | `eboot.bin` must be at the top of the source (`exfat.requireEboot`) | bat `:no_eboot`, PS1 check |
| Free space | Full image size + `storage.freeSpaceMarginMiB` before writing; FAT32 output refused for images ≥ 4 GiB (also for a rebuild edit that grows past 4 GiB, and for extracting a file ≥ 4 GiB onto FAT32) | PS1 preflight: image + 256 MB |
| Links | File links are followed (content copied). Folder links/junctions are followed unless they point back into their own parent chain (skipped with a warning). A broken link stops the build. A Windows shortcut (`.lnk`) is not a link: it is copied as the small file it is, whatever it points at. | robocopy default |

### `.zstd` single files (GitHub #98, experimental)

A `.zstd` game file as Kraken Mount MOD 0.2.5 and later mounts it is a bare
exFAT volume of this engine, nothing more: boot sector at byte 0 (`EXFAT   `
at bytes 3 to 10), 512-byte sectors, 64 KiB clusters, with the game's files
in ampr-emu-ng zstd packs inside (`docs/ZSTD_PACKS.md`, last section). The
app writes one through `image.build.zstd` with format `exfat` and the output
named `.zstd` (Build page tile "ZSTD image"); the sector size is forced to 512
for it. The app sends a `.zstd` to the `image.exfat.*` jobs (verify, extract,
edit), and the integration readers (extract game, convert, compare, Library)
open one, only after its first sector was read
(`engines/integration/ZstdImage.h`): a zstd stream (`28 B5 2F FD` or a
skippable frame at byte 0) and anything that is not an exFAT boot sector are
refused with their own texts. MOCK only; on a console HARDWARE REQUIRED.

## Jobs

| Kind | Parameters | Phases | Notes |
|---|---|---|---|
| `image.exfat.build` | `source` (a folder, or a `.zip`, `.7z` or `.rar` of a dump, built straight from the archive: see *Building from an archive*), `output` (file, or an existing folder → `<source name>.exfat`, without the archive's suffix), optional `label`, optional `excludes[]` | Scanning → Writing image → Verifying | Writes `<output>.part`, verifies the `.part`, then renames (an existing image is replaced by `PartFile` in one step, so its name is never empty; a failed rename leaves it as it was). Verification failure: nothing is renamed, an older image stays. Cancel during verification (GitHub #97): the image is saved exactly as with verification turned off (renamed now, replacing an older one only now), the job ends with an outcome (verification Skipped, "Verification was cancelled, so the image is not verified.", `details.verificationCancelled`), and the source is not deleted; a difference found before the cancel fails the job as any failed verification does. If the rename fails (the old image is mounted or open elsewhere) the finished image is kept as `<name> (new).exfat` and the error says so. |
| `image.exfat.verify` | `image`, optional `source`, optional `excludes[]` | Reading image → Comparing | With `source`: `verification.mode` decides full or structure. Without it the image is checked on its own: structure, and in full mode every file is read back. In both modes a damaged image (boot region and backup boot region included) is a failed verification, not an error. |
| `image.exfat.extract` | `image`, `output` (new or empty folder) | Reading image → Extracting → Verifying | Extracts into `<output>.part` (with a marker file so a stale one can be recognised as ours; an image whose root holds that name in any case is refused), verifies it against the image (unless `verification.verifyAfterBuild` is off for the job: Image tools' "Verify after extracting"), then renames. Cancel during verification keeps every extracted file under the chosen name, as with verification off (Skipped, "…the extracted files are not verified."). A `.part` folder without the marker is never touched. If the rename fails the extracted folder is kept as `<output>.new`. Every output path is checked to stay inside the folder (`core/PathSafety.h`); names exFAT allows but the drive cannot store as they are (on Windows trailing dots or spaces and device names such as `CON`; anywhere names made only of dots and spaces) are changed, reported as "Renamed for this drive" warnings and verified under their image names. |
| `image.exfat.edit` | `image`, `operations[]` of `{op: add\|replace\|delete\|mkdir, imagePath, localPath}` | Planning → Writing → Verifying | See *Editing images*. Always verified (mode from `verification.mode`). |

**Progress.** Build, extract and edit share the bar 5 % (scanning, reading the
image, planning) · 60 % (writing) · 35 % (verifying); a verification of names,
sizes and structure takes 5 % and one that is turned off none (writing takes the
rest), for an archived dump too (it is not unpacked first: the pass through the
archive is the writing). `image.exfat.verify`:
10 % reading, 90 % comparing (an image checked on its own in structure mode:
all of it in Reading image). `phaseWeights()` gives the queue the shares before
the job starts and `run()` adjusts them to the settings before the first stage
begins, so they never change under the bar.

Every job checks `ctx.token` at least every 4 MiB and every 64 files (the
undo journal of an in-place edit included), logs
milestones with `info` and buffer/timing detail with `debug`, and returns
per-file mismatch details in `JobOutcome::details.verification`
(`mismatches[]` of `{path, kind, detail}`, up to 200, plus counts).

**Images from elsewhere** (`ExfatReader`). The reader ends on any input, in
time and memory proportional to the file: a `VolumeLength` whose byte size
overflows is refused, so the cluster count and both bitmaps are bounded by
the real file size; a FAT chain is followed for at most the clusters its
data length needs (256 MiB for the root folder); a folder whose clusters
already belong to something else (for example to one of its own parents) is
reported and not listed again; the walk stops once the entries claim more
clusters than the volume has, at 256 nested folders, or at 10,000,000
entries. All of these are reported as damage.

**Verification** (`ExfatVerify`). Strict (audit H1): any missing, extra,
different-type, different-size file or folder fails, as does any structural
damage (bad boot or backup boot region, up-case checksum, entry-set checksum,
name hash, cluster range, FAT chain, cross-linked clusters, clusters in use
but free in the bitmap). Full mode additionally compares every byte, several
files at once (`performance.workerThreads`), in image order; a mismatch names
the first differing byte. Lost clusters (allocated, unused) are a warning
when the image is compared with its folder: a missing file is named there.
Without a folder they fail the check, unless the volume is marked dirty: a
folder whose list was wiped looks empty, and only the clusters of its files
tell. A whole entry set behind the end of a folder's list is damage too.
A cancel returns `Error::cancelled()` while nothing was found; a problem found
before the cancel returns the partial, failed report (`VerifyReport::cancelled`,
"Verification was cancelled after that, so there may be more."), so a job then
treats its output as not verifying instead of saving it unverified.

**Deleting the source** (`exfat.deleteSourceAfterVerify`, audit C2) happens
only when full byte verification passed, the image got its final name, and
nothing in the source was excluded; otherwise the folder is kept with a
warning. A ZIP source is never deleted. `removeTreeSafely` refuses drive
roots and the home folder.

## Building from an archive (GitHub #37)

A `.zip`, `.7z` or `.rar` source is built **straight from the archive**:
nothing of the game is unpacked to disk, so a 60 GB archive needs no 60 GB of
temporary space (`ExfatArchive.*`, `core/ArchiveStream.h`). The log says
"Building straight from … (one pass through the archive; nothing is unpacked
to disk)".

1. **Plan from the list.** `archive::listArchiveGame()` reads the archive's
   list (ZIP central directory, 7z header, RAR headers; nothing is decoded)
   with every rule of an unpacked source: exactly one game, names that leave
   the game or that Windows cannot store or tell apart refused
   (`checkExtractable`), no password. `treeFromArchive()` turns it into the
   tree scanning the unpacked folder would give: the same names, sizes,
   folders (listed or implied, empty ones too) and exclusion rules, links
   left out (unpacking never creates them), the attributes of a new file
   (archive) and folder, and the unpack path's times: a file keeps the
   modification time the archive lists (whole seconds; the build's time when
   it lists none), its creation and access times and a folder's three times
   are the build's time (unpacking would have set them when it wrote the
   file). `exfat.requireEboot` asks for eboot.bin at the top of the game.
2. **Metadata.** `writeImage()` with `leaveArchiveData` writes the boot
   regions, FAT, bitmap, up-case table and every directory, and any file the
   build made itself (a new `ampr_emu.index` from the temporary folder), and
   leaves the archive's files' clusters as zeros. The dump's own
   `ampr_emu.index` is read out of the archive (`readGameFile`) only when it
   has to be compared with the one the build would write; for the label
   policy Title ID, `sce_sys/param.json` is read the same way. In a solid 7z or
   RAR that decodes what is stored before that file.
3. **One pass through the archive** (`archive::streamGameInto`): every file's
   bytes go to its planned clusters as they are decoded, in whatever order the
   archive stores them (a ZIP, which can be read in any order, is read in the
   image's order). Every entry's checksum is verified while it is decoded
   (ZIP CRC-32, the 7z and RAR checksums); an entry that is damaged, larger or
   smaller than listed, not listed, listed twice or with another time than
   listed fails the job, and the `.fw.part` is removed with nothing renamed.
   Runs of 1 MiB of zeros are not written (the new image reads zeros there).
   Memory: one write buffer of `performance.ioBufferMiB` plus what the
   archive's decoder needs (as when unpacking; RAR 5 dictionaries are
   limited to 64 MiB, a 7z's dictionary is what the archive was made with).
4. **Verification.** There is no folder to compare with: while each file is
   written its bytes are digested (`ContentDigest`, CRC-32 and Adler-32 side
   by side, 64 bits), and the verification reads every file back from the
   finished image and compares the digest (full mode; structure mode checks
   names, sizes and structure as for a folder). `ExpectedFile::hasDigest`.
5. **Free space.** Only the output drive's check (the image plus
   `storage.freeSpaceMarginMiB`); the temporary folder holds at most the new
   `ampr_emu.index`.

The image is byte for byte the image of the same archive unpacked to a folder
(`unpackArchiveSource`) and built from it with the same serial and times
(`tst_archive_stream`: ZIP stored and deflated, 7z solid LZMA2, stored and
PPMd, RAR 4 and RAR 5 samples, archive order unlike image order). The source
archive is never deleted.

### Every build from an archive

What each build does with a `.zip`, `.7z` or `.rar` (5.2 cycle, "extend it";
`tst_archive_stream`, `tst_archive_stream_more`). "Temp" is the job's
temporary folder (Settings › Storage), "work folder" the `.fw-zstd-…` folder
next to the output that every zstd build uses, from a folder as well.

| Output | ZIP | 7z, RAR | Why |
|---|---|---|---|
| exFAT, FFPKG | streams, nothing on disk | streams, nothing on disk | the layout comes from the list; one pass writes the files' data at planned offsets |
| uncompressed PFS (`.ffpfs`, files stored raw) | streams, nothing on disk | streams, nothing on disk | the same (`PFS.md`, "Building from an archive") |
| `.ffpfs` with per-file compression (`pfs.compressFiles`) | unpacks first | unpacks first | a file's place depends on how the files before it compressed |
| compressed PFS (`.ffpfsc`) | streams, nothing on disk | unpacks first | the nested image is compressed front to back: a ZIP gives its files in that order, a solid 7z or RAR only in its own |
| zstd packs: compressed exFAT, ZSTD image, FFPKG and PFS with packs | streams; the work folder holds the packs and loose files (at most the game's size, as from a folder, where the loose files are hard links instead of copies) | streams; as for ZIP, plus up to the packs' stored size in temp while the pass runs | the packer is fed in one pass (`packGameFromArchive`); the image is then built from the work folder exactly as from a folder |
| packed folder (`ampr.pack`) | streams, nothing but the output | streams; up to the packs' stored size in temp while the pass runs | the same packer |
| a game that is itself zstd- or LZ4-packed inside the archive (any zstd build) | unpacks first | unpacks first | its packs are read file by file, in no fixed order |
| FPKG | unpacks first | unpacks first | Sony's tool reads a folder |

The packs of a zstd build from an archive are byte for byte those of the same
build from the unpacked folder (given the same archive id, which is random
for every build): records, chunks, volumes and index. From a ZIP the files
are read in the packs' own order and their chunks go straight into the
volumes; a 7z or RAR gives them in its own order, so each chunk is compressed
as it comes and kept in a spool file in temp (`ZstdPackStream`), and the
volumes are written from it in the packs' order once the pass is done; the
spool is removed. Nothing else in the packed folder differs either: the
loose files are written from the archive with the times it lists (from a
folder they are hard links or copies), the runtime is the bundled one, and
`ampr_emu.index` lists the same rows (the runtime's row carries the time
the build wrote it, as from a folder). The Build page says which of the four
cases applies under the source.

## Editing images

The legacy Edit › exFAT "File Manager" mounted the image read-write with
OSFMount and copied files in place. The native editor works on the file
directly and never loses the original before the edited image has verified
(audit M2):

* **In place**, when provably safe: deleting files or folders (InUse bits
  cleared, clusters freed in the bitmap) and replacing a file with one that
  fits its existing contiguous clusters (data overwritten, tail clusters
  freed, entry set rewritten with the new size, times and attributes).
  Before the first byte changes, everything about to be overwritten is saved
  to `<image>.edit-journal` (written as `.part`, flushed, renamed, so a
  journal under its final name is always complete; FNV-1a checksum). A
  failure, a cancellation or a failed verification rolls the image back from
  the journal: the file is byte-identical to before. A journal left by a crash
  is rolled back by the next edit, verify or extract job on that image (or
  `recoverInterruptedEdit`); a damaged journal is refused rather than applied.
  The journal records the image's size and volume serial and is never applied
  to any other image (a build that replaces the image deletes it). Free space
  for the journal plus the margin is checked first. Writing the journal is
  part of the Writing phase (progress, Cancel). Once the edit has verified the
  journal is deleted; if another program holds it, it is emptied, or, when it
  cannot even be opened, disowned by a marker `<image>.edit-journal.done`
  holding its header and checksum. Recovery removes an empty or disowned
  journal without applying it, so a verified edit is never rolled back.
* **Rebuild** for everything else (adds, mkdir, replacements that need more
  clusters, `exfat.editStrategy = rebuild`): the edited tree is written to
  `<image>.part` — unchanged files are streamed from the original image —
  with the original cluster size, sector size, label and serial; verified
  against the expected tree (unchanged files byte-compared with the
  original); then swapped in, in one step (if the swap fails because the
  original is open elsewhere, the original is untouched and the edited image
  is kept as `<name> (new).exfat`). If the edited contents
  no longer fit, the image grows using the automatic size rule. Free space for
  the whole new image is checked first.

A cancel while the written edit is verified (both ways, GitHub #97) does not
undo it when the verification had found nothing wrong yet: names, sizes and
the structure (unchanged entries still at their clusters, the backup boot
region) are checked instead, from the image's metadata and without the token,
and if that passes the edit is kept (in place: the journal is retired; rebuild:
the `.part` is swapped in) with `EditResult::verificationCancelled` set and
that quick check in `EditResult::verification`. A failed quick check undoes the
edit like a failed verification; a problem the verification found before the
cancel undoes it too.

Operations that cancel each other out (create a folder, then delete it) write
nothing: `EditResult::changed` is false and the job reports no verification.

Paths inside the image are case-insensitive like exFAT itself; `add` into an
existing folder keeps the local name; adding a folder applies the exclusion
rules; `replace` only takes files; parent folders are created as needed.

## Settings

All keys are read by `readSettings()` in `ExfatJobs.cpp`; `perJob` ones may be
overridden for a single job.

| Key | Section | Default | Per job | Legacy key |
|---|---|---|---|---|
| `exfat.clusterSize` | Build | `auto` | yes | `adv_cluster` (`Auto` → `auto`) |
| `exfat.sectorSize` (advanced) | Build | `512` | | `adv_sector` (imported as `512` whatever it says: the old app's images were always 512) |
| `exfat.imageSizeGiB` | Build | 0 (automatic) | yes | `adv_img_size_override` (blank → 0) |
| `exfat.spareSpace` | Build | `legacy` | yes | |
| `exfat.spareSpaceMiB` | Build | 256 | yes | |
| `exfat.labelPolicy` | Build | `fixed` | yes | |
| `exfat.label` | Build | `OSFIMG` | yes | |
| `exfat.requireEboot` | Build | on | yes | |
| `exfat.excludePatterns` | Build | see above | yes | |
| `exfat.excludeHidden` | Build | off | yes | `adv_excl_hidden` |
| `exfat.amprIndex` | Build | `auto` | yes | none (the legacy app always rebuilt the index, in the dump) |
| `exfat.overwriteExisting` | Build | on | yes | |
| `exfat.allocation` (advanced) | Build | `contiguous` | | |
| `exfat.openRetries` (advanced) | Build | 3 | | `adv_retries` (robocopy `/R`) |
| `exfat.retryWaitSeconds` (advanced) | Build | 3 | | `adv_retry_wait` (robocopy `/W`) |
| `exfat.editStrategy` | Build | `auto` | yes | |
| `exfat.extractParallel` (Automatic: on when both drives say they are SSDs; Always; Never) | Storage | automatic | yes | `exfat_extract_robocopy_mt` |
| `exfat.extractThreads` | Storage | 32 | yes | `exfat_extract_mt_threads` |
| `exfat.deleteSourceAfterVerify` (advanced) | Verification | off | yes | `adv_delete_source` |

Shared settings read by this module: `verification.verifyAfterBuild`,
`verification.mode`, `verification.writeFingerprint` (the `.sha256` beside
the image, `ARCHITECTURE.md` "Image fingerprint"), `performance.workerThreads`, `performance.ioBufferMiB`,
`storage.freeSpaceMarginMiB`. The legacy exFAT switches
`adv_skip_verify` → `verification.verifyAfterBuild` (inverted) and
`adv_checksum_verify = true` → `verification.mode = full` (off keeps the new
default, full, instead of downgrading to the legacy size walk) are mapped by
the general module (`engines/general/Module.cpp`), which owns those keys.

Legacy options deliberately not carried over: OSFMount path (no OSFMount),
robocopy threads (`adv_threads`; the writer is sequential by design and cannot
fragment), robocopy log, write benchmark, auto-upload (FTP module), naming
presets (Build page / gameinfo).

### ampr_emu.index (`exfat.amprIndex`)

A game with `fakelib/libSceAmpr.sprx` needs `ampr_emu.index` (the AMPR
emulator's list of the game's files, format in `PFS.md`) at its top folder.
The legacy app wrote one into the dump before every build
(`_maybe_build_ampr_index`). Here the dump folder is never written: the build
decides after the scan (`ExfatAmpr.*`, `pfs::decideAmprIndex`), writes a new
index into the job's temporary folder and puts that file into the scanned tree
as the root's `ampr_emu.index`, in place of the dump's own entry or as a new
entry where the scanner would have listed it. A build that adds or changes
nothing leaves the tree alone, so its image is byte for byte what it was before
the setting existed.

| Value | Label | What the build does when the game has `fakelib/libSceAmpr.sprx` |
|---|---|---|
| `auto` (default) | When the game uses the AMPR emulator | Adds the index when the dump has none; keeps the dump's when it is byte for byte the one the build would write, and rebuilds it otherwise. File times count: the runtime reports a file's time from the index (fstat of a file opened through the emulator), so a dump copied without its times or a file changed in place gets a new index (see `PFS.md`, ampr_emu.index). A game with asset packs (`ampr_zstd.index`, `ampr_assets.index[.runtime]` at the top) keeps its index: it lists the files inside the packs. |
| `missing` | Add when the dump has none | Adds one; a dump's own index is copied as it is. |
| `refresh` | Always rebuild it | Adds or replaces it. |
| `off` | Never add or change it | Nothing. |

The rows are the files the image holds (exclusions applied) by the rules of
the AMPR index tool (`pfs::amprToolRows`), so an index made with
*AMPR index (folder)* is up to date. The job log says what was done:
`ampr_emu.index: added (the dump has none)`, `rebuilt (it did not match the
game's files)`, `kept (up to date)`, `not needed (no
fakelib/libSceAmpr.sprx)`; the outcome details carry `amprIndex` (`added` /
`rebuilt`) when the image differs from the folder. The build's verification
scans the folder again and expects the new index in place of the folder's.
`image.exfat.verify` against a folder accepts an image whose `ampr_emu.index`
is the index of the folder's files when the folder has none or another one;
there, other file times are accepted too (`pfs::amprIndexesDifferOnlyInTimes`:
the image was right for the files when it was built, and verification does
not compare times). `image.compare` (Image tools › Verify against
a folder) lists such an index as the one difference it is and adds a line
saying where it comes from. `image.convert` and the zstd build turn the
setting off for their own builds: the tree they hand over goes in as it is.

## Performance

* One sequential pass: metadata first (a few MiB), then file data in image
  order. A reader thread fills a pool of `bufferCount` (6) × `performance.ioBufferMiB`
  buffers while the job thread writes them, so reading and writing overlap and
  memory stays bounded whatever the image size. File contents are never held
  in memory as a whole.
* Small files are read and written in blocks: files that end up next to each
  other in the image are gathered into 4 MiB writes, and the reader fetches the
  neighbours of a small file with it (1 MiB). The image's bytes do not change
  (`tst_exfat_roundtrip`); a hard disk gets a few long transfers instead of one
  short one per file.
* On SSDs several threads read the source ahead of the writer
  (`general::readersAtOnce`); a hard disk, a network folder or a drive that
  does not say what it is gets one, in image order.
* Zero runs of 1 MiB or more inside file data, and the free space at the end,
  are left as holes (resize + seek): sparse on ext4/btrfs/NTFS-sparse, lazily
  zeroed (valid data length) on NTFS/exFAT. Smaller gaps are written as zeros.
* The image is flushed to the device (`FlushFileBuffers`/`fsync`) before it is
  verified and renamed.
* Full verification compares several files at once on SSDs and reads in image
  order on hard disks; a check without the folder reads in image order too.
  Extraction writes several files at once on SSDs (`exfat.extractParallel`).
* Before a verification reads the image back from an external drive, the
  system's memory of it is dropped (`verification.readFromDrive`,
  `ARCHITECTURE.md` "Reading back from the drive").
* The source scan (build and verification) takes a folder of ordinary files
  and folders from one `FindFirstFileExW` listing (no short names, large
  fetches): attributes, size and times come with it, so no file is opened or
  asked on its own; each sub-folder is asked once for its own times (the
  listing's copy can lag behind). A folder holding a reparse point (link,
  junction, cloud placeholder) or a `.lnk` shortcut is scanned entry by entry
  with QFileInfo, as are folders the listing cannot read. `tst_exfat_scan`
  checks that both ways record the same values.
* Extraction sets each file's times and attributes through the handle it has
  just written (`SetFileInformationByHandle`), instead of opening the file
  again for each; it falls back to the path-based calls when a file system
  refuses.

Measured in the development VM (Linux, 4 vCPU, virtio disk, Release build,
`tst_exfat_bench` with `FW_EXFAT_BENCH_MIB=1024`: 2,005 files, 1,032 MiB of
random data, page cache warm for reads):

| Operation | Throughput |
|---|---|
| `dd` copy of 1 GiB with `conv=fsync` (baseline) | 178–279 MB/s |
| Write image (incl. fsync) | 197–290 MB/s — at disk speed |
| Full verify, 1 thread / 4 threads | 1.4–2.2 GB/s / 1.7–4.5 GB/s |
| Structure verify | 32–60 ms for the whole tree |
| Extract sequential / parallel (16 files) | 0.16–2.4 GB/s / 0.4–4.6 GB/s |

The extraction figures swing because this VM faults guest memory in lazily:
the first large batch of new page-cache pages is slow whichever mode runs
first. Real-world numbers are bounded by the drives.

Not done yet: unbuffered I/O (`FILE_FLAG_NO_BUFFERING`) for very large images
on Windows (the legacy `robocopy /J`), which would keep the system file cache
from filling up during a 100 GB build.

## Limits

* Names up to 255 UTF-16 code units; one folder holds at most 256 MiB of
  directory entries (~400,000 long names) (§6.2).
* Cluster count ≤ 2³² − 11: a 32 KiB cluster allows images up to 128 TiB.
* One FAT; no TexFAT, no volume GUID entry, no partition table option.
* Timestamps have 10 ms resolution (accessed: 2 s); creation time cannot be
  set on Linux when extracting.
* Outside Windows, "hidden" means a name starting with a dot, and only the
  read-only attribute can be restored on extraction.
* The reader accepts any spec-valid image (FAT chains, two FATs, foreign
  layouts, mkfs.exfat volumes); the in-place editor only rewrites files that
  are single NoFatChain runs, otherwise it rebuilds.

## Tests

`native/tests/engines/exfat/` (link only `fw_engine_exfat`):

* `tst_exfat_format` — checksums, up-case table (size, checksum, mappings),
  name hash, boot region round trip and damage, geometry limits, timestamps
  with offsets, names and labels, the legacy cluster and size rules against
  the PowerShell formulas, reading a volume made by `mkfs.exfat` (skipped
  without exfatprogs).
* `tst_exfat_roundtrip` — synthetic trees (nested, Unicode, 255-character
  names, empty files and folders, 1,500 small files, a few MiB of random data)
  written with several sector/cluster/allocation options, `fsck.exfat -n`
  clean (skipped without exfatprogs), read back byte for byte; damaged boot
  sector, backup boot region, directory entry, bitmap, up-case table and
  truncated images detected; strict verification (changed byte, missing,
  extra, size); extraction round trip with timestamps; a sparse 5 GiB file.
* `tst_exfat_jobs` — the jobs through the factory, every setting read, legacy
  import, validation, cancellation while writing (no output, no `.part`,
  previous image kept), cancellation during verification (build and extract:
  the work is saved unverified; a difference found before the cancel still
  fails the build), insufficient space, replacing images, source deletion
  gating, the verify and extract jobs.
* `tst_exfat_ampr` — `exfat.amprIndex`: a missing index is added and an outdated
  one rebuilt in the image only (every file of the dump hashed before and
  after), an up-to-date one kept byte for byte, one with other file times (a
  copied dump, a file changed in place) rebuilt, a packed game's index kept,
  `off` and the other choices, a game without the
  AMPR library builds the bytes it built before, the verify job, source
  deletion.
* `tst_exfat_edit` — in-place deletes and replacements, rebuild and growth,
  cancellation and failed verification leaving the image byte-identical, a
  cancel during verification keeping the edit (in place and rebuilt) unless a
  difference was found before it or the quick check fails, interrupted-edit
  recovery, the edit job.
* `tst_exfat_scan` (Windows) — the scan records for ordinary entries exactly
  what QFileInfo and `GetFileAttributesW` give (size, attributes, all three
  times and their time spec; hidden, system, read-only, no-archive, hidden
  folders, a 4 GiB + 1 file, a path over 400 characters, hidden-file and
  pattern exclusions); folders with junctions and shortcuts (`.lnk` in either
  case) keep their rules and their plain entries the same values; a junction
  whose folder is gone is reported as a link whose target is missing;
  extraction (sequential and parallel) restores all three times and the
  attributes, archive bit cleared included.
* `tst_exfat_bench` — logs MB/s for scan, write, verify and extract, and the
  room the free tail takes in a plain and a sparse file
  (`FW_EXFAT_BENCH_MIB`; `FW_BENCH_MODE`, `FW_BENCH_THREADS`,
  `FW_BENCH_BUFFER_MIB` for the Performance settings). Numbers on the owner's
  PC: `docs/PERFORMANCE.md`.

Independent cross-check (manual, Linux as root): images from the round-trip and
edit tests (`FW_EXFAT_KEEP_SAMPLE=<dir>`, `FW_EXFAT_KEEP_EDIT=<dir>`) mounted
read-only with the FUSE exFAT driver (`mount.exfat-fuse` on a loop device)
and `diff -r` against the expected folders: identical. `fsck.exfat` checks
entry-set checksums, name hashes, chains and the bitmap, so a clean result is
meaningful.
