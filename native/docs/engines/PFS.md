# PFS / FFPFSC engine (`fw_engine_pfs`)

Native C++ port of **Lazy_MkPFS** (Nazky, <https://github.com/Nazky/Lazy_MkPFS>,
upstream commit `78bdd00c5645b1170420df051c586dd0ca4f918d`), which is itself
derived from **MkPFS** by PSBrew (<https://github.com/PSBrew/MkPFS>). Both are
GPL-3.0; their terms still apply to the ported parts (see
`packaging/THIRD_PARTY_NOTICES-native.md`), and every source file names what
it was ported from.

For the same input and options the engine writes **byte-identical** images to
Lazy_MkPFS (see [Compatibility](#compatibility)), except that no directory
entry crosses a block (see [Directory entry](#directory-entry)), which changes
the bytes only of folders with more than one block of entries; it is multithreaded,
streaming (no file is held in memory, the nested image of a folder build is
never written to disk), deterministic for any number of threads, and it
verifies what it wrote before the image gets its final name.

## Contents

| File | What it does | Ported from |
|---|---|---|
| `PfsFormat.*` | constants, little-endian helpers, D32 inode, dirent, header block, FPT hash, PFSC header | `consts.py`, `types.py`, `build.py` (`_pack_pfs_header_block`, `build_inode_block_sig_s64`), `inspect.py` (`fpt_hash`), `compression.py` |
| `PfsSource.*` | source scan → `SourcePlan` (order, ASCII rule, exclusions, `.pfskeep`, AMPR) | `build.py` `scan_source_tree`, `ampr_index.py` `ensure_ampr_index` |
| `AmprIndex.*` | `ampr_emu.index` (AMPRIDX3) | `ampr_index.py` |
| `PfsLayout.*` | inode numbering, dirents, flat_path_table, collision_resolver, block allocation | `build.py` `build_pfs` (unsigned branch), `build_pfs_stream_single_file`; `inspect.py` `make_fpt_and_collision_blob` |
| `PfscCodec.*` | bounded deflate worker pool, inflater | `compression.py` |
| `PfsIo.*` | sequential sources (file, memory, virtual folder image), buffered output writer | — |
| `PfsBuilder.*` | ordered compression pipeline; folder image, per-file compression, single-file container, nested container | `build.py`, `compression.py` (`_encode_pfsc_into_handle`) |
| `PfsReader.*` | open + validate an image, tree, streaming decode, random access into a compressed file | `inspect.py` (`inspect_pfs_image`, `iter_inode_logical_blocks`, …) |
| `PfsVerify.*` | strict verification, extraction | `inspect.py` (`validate_source_match`, `extract_pfs_image`) |
| `PfsJobs.*`, `Module.*` | queue jobs, settings, legacy keys | — |
| `AmprIndex.*`, `AmprJobs.*` | `ampr_emu.index` (AMPRIDX3) and the job `ampr.index.local`, registered by this module | `ampr_index.py`; drakmor `build_ampr_index.py` |
| `FolderAccess.*` | "can this folder be listed?" and a folder's identity across links, shared with the pack engine and the compare reader | — |

## What it builds

| Output | Source | Equivalent | Notes |
|---|---|---|---|
| **.ffpfsc** (container) | game folder | legacy PFS tab: `mkpfs pack folder --no-compress … pfs_image.dat` then `mkpfs pack file pfs_image.dat out.ffpfsc` | The nested uncompressed folder image `pfs_image.dat` (the name ShadowMount+ requires) is generated on the fly from the source files and compressed directly — never written to disk. |
| **.ffpfsc** (container) | image file (`.exfat`, `.ffpkg`, …) | Lazy `main_file.py SRC OUT` (the path the legacy app drives Lazy through), MkPFS `pack file` | The file keeps its name inside the container. |
| **.ffpfs** (folder image) | game folder | MkPFS `pack folder --no-compress` | Default: files stored raw. |
| **.ffpfs** with per-file compression | game folder | Lazy `main_folder.py --no-exfat` | Off by default (`pfs.compressFiles`): compressed files grow to whole blocks (see below), and MkPFS 1.1.0 reports that the console reads such files incorrectly although the image verifies. |
| .ffpfs (single file, raw) | image file | Lazy `main_file.py --no-compress` | Rarely useful; supported because Lazy offers it. |

Lazy's default `main_folder.py` mode (folder → temporary exFAT image via
mkfs/OSFMount → container), which version 4.0.2 also used for a folder
(`pfs_intermediate_via`: an `.exfat` or `.ffpkg` first, then that file packed),
is not reproduced: a folder becomes a container that holds the nested PFS image
`pfs_image.dat` (first row), and no job is chained. A container that holds an
`.exfat` is made in two steps by hand: build the `.exfat`, then pack that image
(second row: Image tools › Convert to `.ffpfsc`, which packs the file as it is).
Whether ShadowMount+ and MicroMount mount both forms alike on every firmware
has not been checked on a console.

## On-disk format

All integers are little-endian. "bs" is the PFS block size (64 KiB by default;
4–64 KiB supported). Unsigned, unencrypted images only.

### Block order of a folder image

```
block 0            header
block 1 … ibc      inode table: D32 inodes (0xA8 bytes), floor(bs / 0xA8) per block, never split
block 1+ibc        super root: dirents flat_path_table, [collision_resolver], uroot (no "." / "..")
next               flat_path_table (fpt.blocks = max(1, ceil(len / bs)))
next               collision_resolver (if any FPT hash collides) — otherwise ONE reserved zero block
next               uroot directory, then every other directory in case-insensitive path order
next               file payloads in case-insensitive path order, each starting on a block
ndblock            = end; image size = ndblock × bs
```

`ibc = ceil(inode_count / floor(bs / 0xA8))`. A payload occupies
`max(1, ceil(stored / bs))` blocks (an empty file still takes one block).

### Header (block 0)

| Offset | Type | Value |
|---|---|---|
| 0x00 | i64 | version: 2 (PS5) or 1 (PS4) |
| 0x08 | i64 | magic 20130315 |
| 0x10 | i64 | 0 |
| 0x18 | u8 ×4 | 0, 0, **1 (read-only)**, 0 |
| 0x1C | u16 | mode: 0x8 case-insensitive (0x1 signed, 0x2 64-bit inodes, 0x4 encrypted — never set) |
| 0x20 | u32 | block size |
| 0x28 | i64 | nblock = 1 |
| 0x30 | i64 | inode count |
| 0x38 | i64 | ndblock |
| 0x40 | i64 | inode-table block count (ibc) |
| 0x50 … 0x35F | S64 inode | the inode table described as an inode: nlink 1, flags 0x10, size = ibc × bs (twice), four times = build time, blocks = ibc, `db[i] = 1 + i` (i < min(ibc, 12)) at 0x68 + 40·i + 32 |
| 0x368 | u32 | 1 (unsigned/unencrypted marker) |

### Inode (D32, 0xA8 bytes)

| Offset | Type | Field |
|---|---|---|
| 0x00 | u16 / u16 / u32 | mode, nlink, flags |
| 0x08 | i64 | `size` — **stored** payload size (the PFSC stream for compressed files) |
| 0x10 | i64 | `size_compressed` — **logical** size; for compressed files `ceil(raw / bs) × bs` |
| 0x18 | i64 ×4 | atime, mtime, ctime, birthtime = build time (seconds) |
| 0x38 | u32 ×4 | nanoseconds = 0 |
| 0x48 | u32, u32, u64, u64 | uid, gid, two unknown = 0 |
| 0x60 | u32 | blocks |
| 0x64 | i32 ×12 | direct blocks: `db[0]` = first block, `db[1…11] = −1` (super root: 0) |
| 0x94 | i32 ×5 | indirect blocks = 0 |

Modes: directories 0x4000|0x16D, files 0x8000|0x16D (r-x for all). Flags:
0x10 read-only on every inode, 0x20000 internal (super root, FPT, collision
resolver), 0x1 compressed. nlink: super root 1, uroot 3 + subfolders, other
folders 2 + subfolders, files 1.

Inode numbers: 0 super root, 1 flat_path_table, 2 uroot, then folders, then
files (both in case-insensitive path order). If the FPT has a collision the
collision_resolver becomes inode 2 and everything from uroot on moves up by one.

### Directory entry

`u32 inode, i32 type, i32 name_len, i32 ent_size, name, zero padding` with
`ent_size = align8(name_len + 17)`. Types: 2 file, 3 folder, 4 ".", 5 "..".
Every folder starts with "." and ".." (uroot's ".." is itself), then
subfolders, then files, each group in case-insensitive name order. Names are
ASCII only. A folder's inode size is its block count × bs.

No entry crosses a block (`appendDirentInBlock`, since the 5.2 cycle): when
the next entry would not fit in what is left of the current block, the last
entry of that block is padded to the block's end (its `ent_size` grows by the
gap, the gap is zero bytes) and the next entry starts the next block. Readers
that parse each directory block from its start need this: UltraPack 2.7.0
reports that the LibProsperoPkg-based package builders (and so "build a
`.pkg` from an `.ffpfsc`" in PSVIETHOA and UltraPack) find half an entry at
the start of a block and stop. Lazy_MkPFS and MkPFS 1.1.0 join the entries
with no alignment, so this departs from them for folders over one block of
entries (about 1,500–3,000 files in one folder at 64 KiB); every smaller
folder gets the same bytes as before. Our reader accepts both layouts (it
parses a folder's whole payload and allows an `ent_size` larger than
`align8(name_len + 17)`), so images made by 5.0.3 and earlier still read and
verify. Whether the console's own PFS driver needs the alignment is
**UNVERIFIED, HARDWARE REQUIRED**. The super root, the uroot of a container
and the collision_resolver (entries reached by offset) keep the plain layout.
`LayoutOptions::lazyDirents` writes the Lazy_MkPFS layout; only the golden
test sets it, to show that nothing else differs from Lazy_MkPFS.

### flat_path_table and collision_resolver

For every folder (except uroot) and file, `h = fpt_hash("/" + path)` with
`h = (c + 31·h) mod 2³²` over the characters, upper-cased ASCII when the image
is case-insensitive. Entries `u32 hash, u32 value` sorted by hash;
`value = inode | 0x20000000` for folders, or `0x80000000 | offset` into the
collision_resolver when several paths share the hash. The resolver lists, per
colliding hash in hash order, a dirent per path (name = full path, type 3/2)
followed by 0x18 zero bytes.

### PFSC (compressed file payload)

| Offset | Type | Value |
|---|---|---|
| 0x00 | i32 | magic 0x43534650 ("PFSC") |
| 0x04 | i32 | 0 |
| 0x08 | i32 | 6 |
| 0x0C | i32 | logical block 0x10000 |
| 0x10 | i64 | 0x10000 |
| 0x18 | i64 | offset of the offset table: 0x400 |
| 0x20 | u64 | data offset = header size |
| 0x28 | i64 | logical length = blocks × 64 KiB |
| 0x400 | u64 × (n+1) | offset of each stored block (relative to the payload), plus the end |

`n = ceil(raw / 64 KiB)`; header size = 0x10000 plus 64 KiB for every 8 192
blocks the offset table needs beyond 0xFC00 bytes. Each 64 KiB block (the last
one zero-padded) is compressed on its own with zlib (`zlib.compress` = window
15, memLevel 8, default strategy) and stored compressed **only if** the result
is smaller than 64 KiB **and** saves at least the block threshold
(`(65536 − len) / 65536 × 100 ≥ threshold`, evaluated in IEEE doubles exactly
like Python); otherwise the padded raw block is stored (stored length 65 536
means "raw"). The whole file is stored compressed only if at least one block
compressed, the PFSC stream is smaller than the file, and the file saves at
least the minimum file gain; otherwise it is stored raw. The PFSC logical block
is always 64 KiB, whatever the PFS block size.

A compressed file's logical size is `ceil(raw / bs) × bs`: **the PFS format
loses the exact size** of a compressed file and the console sees zero bytes up
to the block boundary. That is why per-file compression is off by default and
why the container stores a whole image file (whose own size is block-aligned).

### Container (single-file image)

Inodes: 0 super root, 1 flat_path_table (one entry, 8 bytes), 2 uroot (`.`,
`..`, the file), 3 the file. Blocks: 0 header, 1 inode table, 2 super root,
3 flat_path_table, 4 reserved (zero), 5 uroot, 6… payload.

Lazy writes the compressed attempt first and, if the file does not shrink,
writes the raw file over it: bytes of the attempt beyond the end of the file
stay in the file's last block (inside the image, outside the file). The port
reproduces this exactly (golden case `file_container_random_fallback`).

### ampr_emu.index (AMPRIDX3)

Generated when the dump has `fakelib/libSceAmpr.sprx` (and, by default, no
index yet). `decideAmprIndex` in `AmprIndex.*` is the one rule behind
`pfs.amprIndex`, `exfat.amprIndex` and `ufs2.amprIndex`; the build logs its
outcome as `ampr_emu.index: added (the dump has none)` and so on. With "add when
missing" the dump's index is kept whatever it lists; when it no longer lists the
game's files (a path or size differs; other file times alone do not count) the
job ends with a warning that names the setting (`AmprIndexDecision::stale`).
Header `"AMPRIDX3", u32 3, u32 24, u64 rows, u64 path blob
length, u64 hash offset, u32 16, u32 slots`; records `u32 path offset, u32 path
length, u64 size, i64 mtime (s)` for every packed file as `/app0/<path>`,
sorted by lower-cased path (case-insensitive duplicates: first kept); NUL-
terminated path blob; padding to 16; open-addressed hash slots (FNV-1a 64 of
the lower-cased path, 0 → 1; linear probing; 2ⁿ ≥ 2 × rows slots; `u64 hash,
u32 row + 1, u32 flags`, bit 0 set on the earlier slot when a later row has
the same 64-bit hash).

What the bundled runtime (ampr-emu-ng 0.5.0; these checks were read from the 0.3.3 loader, and upstream documents the index format as unchanged up to 0.5.0) reads, from its loader in
`libSceAmpr.sprx` (`AmprIndex.h` has the details; `tst_pfs_ampr_index` holds a
port of its checks):

| Part | Read | What depends on it |
|---|---|---|
| Header | every field | checked: magic, version 3, record size 24, slot size 16, 1 to 2,000,000 rows, a power-of-two slot count ≥ rows, a path blob ≤ 256 MiB, the hash table at an 8-byte boundary after the blob and inside the file |
| Records | every field | the row number is the file's ID for the game; path offset and length locate the path; the size is what the resolve-with-sizes calls and `fstat` report; the time is `st_atime`, `st_mtime` and `st_ctime` in the `fstat` of a file opened through the emulator |
| Path blob | each row's path | checked (NUL-terminated, `/app0/` then components that are not empty, `.` or `..`, no backslash, ≤ 255 bytes each, ≤ 1023 in all); the lookup compares it in full, ASCII case folded |
| Slots | every field | checked (an empty slot all zero, flags 0 or 1, the hash of its row's path, every row found at its own slot); the lookup ignores the flags |
| Padding before the hash table, bytes after it | no | nothing |

One failed check sets the whole index aside, and the runtime then builds its
own from `/app0` when it may. With `auto` a build keeps the dump's index only
when it is byte for byte the one it would write: every field the runtime reads
then matches, and the builder writes the same bytes for the same files. Two
indexes can differ only in bytes the runtime does not read (padding or a tail,
from another writer); such a dump index is rebuilt too, which changes nothing
the game sees, and the dump itself is never written. Version 4.0.2's
`build_ampr_index.py` wrote the same bytes for a game with plain ASCII names;
it also listed `ampr_commands.bin`, `apr_emu.log` and `ampr_emu.index.bak` and
hashed other names by Unicode code point (the runtime hashes the UTF-8 bytes
and sets such an index aside), so its index of such a game is rebuilt.

Every build (PFS, exFAT, FFPKG) and the index tool write the rows of
`amprToolRows`: the files below `/app0` without the index, its temporaries and
the emulator's own files, and for a PFS build without the `.pfskeep` markers
of empty folders (they are the image's, not the game's), so Auto keeps an
index the tool made for the folder. A file whose path the runtime would refuse
(`amprRuntimeAccepts`: a name over 255 bytes, which 100 CJK letters already
are in UTF-8, a path over 1023 bytes, a backslash) is left out, as one such
row would set the whole index aside; the build log warns (`ampr_emu.index: 1
file(s) left out (the AMPR runtime cannot list ...)`), the tool's outcome too.
The runtime opens `/app0/ampr_emu.index` by that name: a dump's own index
spelt in other letters (`AMPR_EMU.INDEX`, which Windows finds) goes into a
PFS or FFPKG image under the exact name whenever it is kept and the game has
`fakelib/libSceAmpr.sprx`, with `off` too (its content is not changed; a
conversion builds that way, and an exFAT image, which does not tell letter
case apart, may hold that spelling). A verification against the folder
accepts an image made before this with the folder's spelling.

## Settings (`pfs.*`)

All are read by `buildOptionsFrom` / `planOptionsFrom` / `threadsFrom` /
`verifyDepthFrom` or the jobs (test `settingsAreRead`), all may be overridden
per job.

| Key | Section · group | Default | Lazy / MkPFS / legacy equivalent |
|---|---|---|---|
| `pfs.compressionLevel` | PFS · Compression | 9 | `--zlib-level` / `--compression-level`; legacy `pfs_compression_level` (default 9) |
| `pfs.threads` | PFS · Compression (adv.) | 0 = `performance.workerThreads` | `--cpu-count`; legacy `pfs_lazy_cpu_count`. Never more than the machine has cores |
| `pfs.containerMinCompressMiB` | PFS · Compression (adv.) | 1.0 | `main_file.py --min-compress-size` |
| `pfs.containerBlockGain` | PFS · Compression (adv.) | 1 % | `threshold_gain=1` in `pack_file` |
| `pfs.compressFiles` | PFS · Folder images (.ffpfs) | off | `main_folder.py --no-exfat` (on) vs MkPFS `--no-compress` (off, legacy) |
| `pfs.fileMinCompressMiB` | PFS · Folder images (.ffpfs) | 5.0 | `main_folder.py --min-compress-size` |
| `pfs.fileBlockGain` | PFS · Folder images (.ffpfs) (adv.) | 5 % | `threshold_gain=5` in `pack_folder` |
| `pfs.fileMinGain` | PFS · Folder images (.ffpfs) (adv.) | 0 % | `min_file_gain` |
| `pfs.skipExecutables` | PFS · Folder images (.ffpfs) (adv.) | on | `skip_executable_compression` |
| `pfs.blockSize` | PFS · Image format (adv.) | 65536 | `block_size` |
| `pfs.caseInsensitive` | PFS · Image format (adv.) | on | `case_insensitive` |
| `pfs.imageVersion` | PFS · Image format (adv.) | PS5 | `pfs_version`; MkPFS `--version PS5` |
| `pfs.excludes` | PFS · Source folder | `*.exfat *.ffpkg *.ffpfs *.ffpfsc` | none in Lazy; the legacy PFS tab refused dumps with stray images, the exFAT build excluded them |
| `pfs.keepEmptyFolders` | PFS · Source folder | on | legacy PFS tab `_seed_empty_dir_markers` (`.pfskeep`) |
| `pfs.amprIndex` | PFS · Source folder | add when missing | Lazy `ensure_ampr_index`; "refresh" = legacy Build page `_maybe_build_ampr_index`; "auto" (When the game uses the AMPR emulator) = add when missing, rebuild unless the dump's index is byte for byte the fresh one (file times included), leave a game with asset packs alone (the default of `exfat.amprIndex` and `ufs2.amprIndex`) |
| `pfs.deleteSourceAfterConvert` | PFS · After converting | off | legacy `pfs_delete_source_after_convert` |

Legacy keys imported (`addLegacyKey`): `pfs_compression_level` (clamped to
1–9; ISA-L levels 0–3 become zlib levels), `pfs_lazy_cpu_count`,
`pfs_delete_source_after_convert`. Not mapped, with reason:
`pfs_lazy_zlib_backend` (ISA-L is not ported, see below), `pfs_backend` and
`experimental_mkpfs_folder` (one native engine replaces Lazy and stock MkPFS),
`pfs_intermediate_via` / `pipeline_to_pfs` (Build-page pipeline choices, owned
by the app), `temp_dir` (general `storage.tempFolder`; the engine needs no
temporary files).

Also read: `performance.workerThreads` (through `general::workerThreads`) and
`storage.freeSpaceMarginMiB` (free-space reserve, as ARCHITECTURE.md requires).
Verification has no `pfs.*` setting: `verifyDepthFrom` reads the general
module's app-wide switches (Settings › Verification, one for every image
format), `verification.verifyAfterBuild` (on / off) and `verification.mode`
(`full` | `structure`, see Verification below); both may be overridden per
job. They take the place of MkPFS `--verify` and Lazy `main_verify.py`.
`verification.writeFingerprint` adds the `.sha256` beside the image
(`ARCHITECTURE.md` "Image fingerprint").

The builder never writes into the source folder: `ampr_emu.index` and
`.pfskeep` markers exist only in the image (Lazy and the legacy app wrote them
into the dump).

## Jobs

| Kind | Parameters | Phases |
|---|---|---|
| `image.pfs.build` | `source` (folder, image file, or an archived dump `.zip` / `.7z` / `.rar`: an `.ffpfs` with files stored raw is built straight from any of them and an `.ffpfsc` straight from a ZIP, with no copy of the game on disk; an `.ffpfsc` from a 7z or RAR and an `.ffpfs` with per-file compression unpack it to the job's temp folder first; see [Building from an archive](#building-from-an-archive-github-37); the log says which), `output`, `format` (`ffpfsc` \| `ffpfs`; default from the extension, `.ffpfs` → folder image), `replaceExisting` (false), `timestamp` (seconds; default now), `title`, `findGameRoot` (true), `innerName` (file source: its plain ASCII name inside the container; default the file's own name) | Scanning → Compressing and writing → Verifying |
| `image.pfs.verify` | `image`, `source` (folder or file, optional), `depth` (`full` \| `structure`; default full with a source, structure without), `findGameRoot` (true), `innerName` (as for the build) | Verifying |
| `image.pfs.extract` | `image`, `output` (folder), `deep` (true: unpack the nested `pfs_image.dat`, MkPFS `unpack --deep`), `overwrite` (false) | Extracting |

`findGameRoot`: a folder without `eboot.bin` (or `sce_sys/param.json`) at its
top is searched for the first sub-folder holding `eboot.bin`, as Lazy's
`pack_folder` (`find_game_root`) does; the detected root is logged and stored
in the outcome details (`gameRoot`).

A standalone verification regenerates `ampr_emu.index` from the folder as it
is now. The index stores every file's modification time, so a dump that was
copied or touched since the build gives other bytes: when the two indexes
differ only in those times the job passes with a warning.

`image.pfs.extract` fills a new or empty output through `<output>.part` and
renames it at the end; the marker that says a leftover is the app's is the
file `<output>.part.extracting` next to it (not inside it: an image may hold a
file of any name). A finished extraction whose folder cannot take its name (the
empty folder chosen is open in another program) is kept as `<output>.new` (or,
if even that fails, as `<output>.part` without its marker, so it is never
removed later) and the error says where. Each file is written as
`<file>.fw.part` (`PartFile`); a file called `<file>.part` already there (with
"overwrite", the user's folder) is never written over. A file of the image
whose working name another extracted entry already has (`A.BIN.FW.PART` before
`a.bin` on Windows, which ignores letter case) gets a free name (`a.bin (2)`,
listed in `renamed`), so that entry is not taken for a leftover.

Build: cheap `validate()` (source exists, output not inside the source folder,
no existing output unless `replaceExisting`, ASCII file name); scan; free-space
check for the worst case (nothing compresses) plus the reserve; write
`<output>.part` (the writer flushes it to the drive when it closes it,
`ImageWriter::close`); verify the `.part`; rename. Engine
errors and a cancel before the image is written remove the `.part`; a cancel
during verification (GitHub #97) saves the image as with verification turned
off (Skipped, "Verification was cancelled, so the image is not verified.", as a
warning too); a difference found before the cancel fails the build. A finished image that cannot replace the old one (open
elsewhere) is kept as `<name> (new).ffpfsc` and the error says so. A failed
verification returns `Verification::Failed` (the
queue fails the job, audit M1/C1) and removes the image; the source is never
deleted then. `pfs.deleteSourceAfterConvert` deletes an image source only after
**full** verification passed; folders are never deleted. Outcome details carry
the statistics (files, compressed files, source/stored/image bytes, MB/s,
threads, timestamp).

### Building from an archive (GitHub #37)

An archived dump is planned from the archive's list alone: `planArchive()`
gives the plan `planFolder()` makes of the game unpacked to a folder
(`unpackArchiveSource`): the same walk (exclusions, the ASCII rule, empty
folders and their `.pfskeep` markers), the same order and the same AMPR
index decision. A file keeps the time the archive lists (the build's time
when it lists none, where unpacking would give it the time it was
unpacked); the dump's own `ampr_emu.index` is read out of the archive only
when the decision needs its bytes (in a solid 7z or RAR that decodes what is
stored before it). Links are left out, as unpacking leaves them out.

* **`.ffpfs`, files stored raw (the default), from a ZIP, 7z or RAR:**
  `writeFolderImageFromArchive()` lays the image out as `writeImage()` does
  for that plan, writes everything but the archive's files (header, inode
  table, super root, FPT, collision resolver, directories, generated files)
  at the offsets of the folder image, sets the image's length, and then one
  pass through the archive (`archive::streamGameInto`, as exFAT) writes each
  file into its blocks in the archive's order (a ZIP in the image's). The
  bytes not written read as zeros, which is what the format pads with. No
  hash or signature covers the blocks (unsigned images only: see the
  header's 0x368 marker), so there is nothing to compute in a second pass.
  Verification compares each file read back from the image with the digest
  taken while it was written (`SourceFile::hasDigest`; full mode) and
  checks that the padding after it is zero.
* **`.ffpfsc` from a ZIP:** the nested folder image is compressed front to
  back as for a folder; its files are read out of the ZIP in the image's
  order (`zip::EntryReader`, decoded as they are read, the CRC-32 checked
  once a file's last byte is read). A container that does not shrink is
  written raw over the attempt, as Lazy does, by reading the ZIP a second
  time. Verification reads each file out of the ZIP again and compares it
  byte for byte, as with a folder.
* **Unpacked first:** an `.ffpfsc` from a 7z or RAR (the nested image is
  compressed front to back, and a solid archive gives its files only in its
  own order), and an `.ffpfs` with per-file compression (a file's place in
  the image depends on how the files before it compressed). The log says
  so (`unpackFirstLogLine`).

Every entry's checksum is verified while it is decoded; an entry that is
damaged, larger or smaller than listed, missing or listed twice fails the
job and removes the `.fw.part`; a cancel does too. The image is byte for
byte the image the same build makes of the unpacked folder (`tst_archive_stream_more`:
ZIP stored and deflated, solid 7z LZMA2, stored and PPMd, the RAR 4 and RAR 5
samples of libarchive, contents and game-folder archives, exclusions, no
markers, 16 KiB blocks, archive order unlike image order). The archive is
never deleted (`pfs.deleteSourceAfterConvert` deletes only an image source).

Not done: an `.ffpfsc` straight from a 7z or RAR. A correct way exists: each
64 KiB block of the nested image is compressed on its own, so the blocks
could be compressed in the archive's order into a spool in the temporary
folder (about the compressed size) and the container written from it in the
image's order; with PFS blocks under 64 KiB a compressed block can span files
that arrive far apart, which needs those blocks held until complete. It is
not implemented; such a build unpacks first.

### Verification

Strict: every packed file must be in the image with the same bytes, nothing
else may be there (files or folders), and sizes must match. It compares with
the **same source plan the build used** — exclusions, generated
`ampr_emu.index` and `.pfskeep` — so files the build left out never cause a
failure (audit H2: the legacy native `mkpfs verify --source-dir` ignored the
build's exclusions). A standalone verify job rebuilds that plan from the
settings and the image's own build time (the generated files carry it). The
only tolerated difference is the format's: a compressed file whose logical
size is the source size rounded up to the block with zero bytes (counted as
"zero-padded"). Containers built from a folder are verified through the
nested image, without extracting it. A cancel returns `Error::cancelled()`
while nothing was found; a problem found before the cancel returns the
partial, failed report (`VerifyReport::cancelled`, "N problem(s) found before
verification was cancelled; …"), so the build removes the image as after any
failed verification instead of saving it unverified.

* **full** — decodes every file and compares it byte for byte with the source.
* **structure** — validates the whole layout (header, inode ranges and
  overlaps, super root, FPT and collision resolver, tree, orphans) of the
  image and of a nested image, decompresses every block (zlib's Adler-32
  catches damaged compressed blocks), and compares names and sizes with the
  plan. Raw blocks have no checksum in PFS, so a changed byte in an
  uncompressed block is only found by full verification. With a conversion or
  an unwrapped container the source is an image, not a folder; it is read a
  second time for the comparison.

**Read-back of what was written (5.3.1).** PFS readers use little of an
inode: of the twelve block pointers only the first (files are contiguous),
and no times; the header's copy of the inode-table inode is not read at all.
Three quarters of the non-zero bytes in front of the first file could be
damaged without a full verification noticing. A build therefore notes the
SHA-256 of everything in front of the first file's data as it wrote it
(`BuildStats::metadata`: header, inode table, super root, flat path table,
collision resolver, folders, with the zeros between them; for a container
everything before the payload) and reads those bytes back before anything else
in the Verifying stage (`verifyWrittenMetadata`), with verification turned off
too and also when the verification is cancelled. A difference is
`Verification::Failed`, "The image does not read back from the drive as it was
written (its header, inode table or folders differ) …"; the image is removed.
The nested image of a folder-built `.ffpfsc` lies inside the compressed
payload, whose blocks carry zlib checksums; what is left uncovered there is
padding behind a file's end inside the nested image, which no reader uses (the
sweep sees about one such place in eighty). The standalone verify job has no
written bytes to compare with and is unchanged. Tests:
`tst_writer_edges::damagedWhileBuildingIsNeverSaved` and `damageIsCaught`.

Structural damage and blocks that do not decompress are `ErrorCode::CorruptData`;
content differences are listed (first 50) as "Missing from the image",
"Not in the source", "Folder not in the source", "Different size",
"Different content (first difference at byte N)".

### Untrusted images

An image is read as untrusted input. Beyond Lazy's checks the reader treats as
damage: an entry name that is empty, "." or "..", or holds `/`, `\` or NUL;
an inode whose size does not fit its blocks (data but no blocks included); and
metadata (inode table, super root, directories, FPT, collision resolver) or a
PFSC header, block offset table or stored blocks lying past the bytes the file
really holds. Only file contents in the missing tail of a short (RAM-mode)
image read as zeros, so a crafted header cannot make the reader allocate or
zero-fill a huge table. Extraction builds every output path from names that
pass `isSafeEntryName()` and checks it stays inside the output folder
(`core/PathSafety.h`); names the drive cannot store (on Windows: `<>:"|?*`,
control characters, trailing dots or spaces, device names such as `CON` or
`LPT1`; on any system: names made only of dots and spaces) are changed, names
that then collide get " (2)", and the job lists every change as a warning
("Renamed for this drive: …").

## Compatibility

### Golden tests

`native/tests/data/pfs/golden_cases.json` describes synthetic trees (a
SplitMix64 generator implemented identically in `make_golden.py` and
`PfsTestUtil.h`) and 20 cases. `make_golden.py` builds each with the vendored
Lazy_MkPFS exactly as its CLIs / the legacy app do (`main_folder.py --no-exfat
--no-ram`, `main_file.py`, `build_pfs(compress=False)` for the MkPFS
`--no-compress` image, and the two-step container) with `time.time` pinned,
and stores SHA-256 + size in `golden.json`. `tst_pfs_golden` regenerates the
trees and requires identical bytes:

| Case group | What it covers |
|---|---|
| `folder_raw_*` (8) | 64/32/4 KiB blocks, multi-block directories (180 long names in one folder), case-sensitive mode, an FPT collision (`A_` / `B@`) with the collision resolver, AMPR index, empty folders dropped (Lazy) and kept via markers (legacy PFS tab) |
| `folder_compressed_*` (4) | per-file compression at levels 1/6/9, thresholds, executables kept raw, files that do not shrink (raw fallback), empty files |
| `file_container_*` (6) | mixed / text / incompressible images, levels 1/6/9, below and above the 1 MiB minimum, the raw fallback with Lazy's leftover bytes |
| `folder_container_*` (2) | the nested `pfs_image.dat` method, with and without AMPR |

Result: **all 20 byte-identical** (Linux, zlib 1.3, Python 3.13.18). The
benchmark additionally checks identity on 24–320 MiB inputs.

To regenerate: `python3 -I native/tests/data/pfs/make_golden.py <scratch> --write`
(needs only the `cryptography` package that Lazy imports).

### zlib

Identity was verified with madler zlib 1.3 on both sides (Python's `zlib`
module and the native build; on Windows the native build uses a system/vcpkg
zlib or zlib 1.4 from FetchContent, and CPython 3.11 — the legacy release
build — bundles madler zlib). madler zlib's deflate has produced the same
output at default parameters for many releases, but nothing guarantees it: if
a zlib update ever changes it, `tst_pfs_golden` fails and the references must
be regenerated with a Python that links the same zlib. Lazy's optional
**zlib-ng** and **ISA-L** backends (and stock MkPFS, which always uses zlib-ng)
produce different, equally valid deflate streams. They are not ported: images
built with `--zlib-ng` / `--zlib-isa` (legacy "zlib-isa — experimental") are
not reproduced bit for bit, but they read and verify normally.

### Stock MkPFS 0.0.9 (the legacy fallback backend)

Checked against `mkpfs==0.0.9` from PyPI in a scratch virtual environment (not
part of the tests):

* `pack folder --raw --no-compress` produces **the same bytes** as Lazy's
  `build_pfs(compress=False)` and the native folder image for every 64 KiB and
  32 KiB golden case (collisions, AMPR, empty folders included). With 4 KiB
  blocks one header byte differs: stock lists only the first inode-table block
  in the header's inode-table record (offset 0x100 when the table spans two
  blocks); Lazy and the port list every block.
* `pack file` output differs (zlib-ng deflate streams; stock also compresses
  files below 1 MiB), except where nothing compresses.
* **Legacy app note:** since 0.0.9, `pack folder` without `--raw` wraps the
  folder in an exFAT image and compresses it, even with `--no-compress`. The
  legacy PFS tab (`ui/tab_pfs.py`, step 1) passes `--no-compress` without
  `--raw`, so with the bundled 0.0.9 its ".ffpfs" output and its nested
  `pfs_image.dat` are compressed PFS containers holding `<folder>.exfat`
  (verified: one compressed file whose first sector carries the "EXFAT"
  signature), not the uncompressed folder PFS its comments describe; the
  .ffpfsc is then compressed twice. The native engine builds what the
  comments describe (MkPFS `--raw --no-compress`).

### Deliberate differences from Lazy_MkPFS

1. **Image length.** Lazy's default RAM mode (image ≤ 80 % of free RAM) does not
   pad the last block: the file ends at the last byte written. Measured: the
   RAM-mode image is exactly the disk-mode image minus its all-zero tail. The
   native builder always writes `ndblock × bs` bytes (Lazy's disk mode,
   `--no-ram`), which the golden tests use. The reader accepts short images
   (missing tail reads as zeros, with a warning). An image that lacks bytes of
   a file, and not only padding, was cut off: Verify fails it, a conversion
   refuses it, and a plain extraction saves what is there and says so.
2. **Per-file compression with one worker.** Lazy's `build_pfs` crashes
   (`UnboundLocalError: displayed_progress_units`) when it compresses with one
   worker or when exactly one file is eligible (reproduced with the vendored
   code). The native engine produces the multi-worker result for any thread
   count (`threadDeterminism`).
3. **Lazy's own verifier** (`inspect_pfs_image(source=…)`) reports "content
   mismatch" for every compressed file of its own per-file-compressed images
   (zero padding, reproduced). Native verification accepts exactly that
   padding and nothing else.
4. **The source folder is never modified** (Lazy and the legacy app wrote
   `ampr_emu.index` and `.pfskeep` into the dump); the image is identical to
   what they produced from the modified dump.
5. **Signed and encrypted images** are rejected with `Unsupported`. Lazy's
   signed build path fails (`TypeError` in `read_image_bytes`), no app path
   uses either, and nothing available here produces such an image to test
   against.
6. **Errors instead of silent skips**: a folder that cannot be listed fails
   the scan (Lazy skipped it). The listing error itself is checked
   (`FolderAccess.*`): on Windows `QFileInfo::isReadable()` does not look at
   NTFS permissions and such a folder would otherwise pass for an empty one.
   A source file whose size changes during the build fails the job (Lazy
   silently copied the old length).
7. **Order ties.** Two names equal ignoring case (possible only on
   case-sensitive file systems) are ordered by their bytes; Lazy keeps the
   file system's listing order. Such dumps collide in a case-insensitive
   image anyway.
8. **Links.** Symbolic links and NTFS junctions to files and folders are
   followed (as `os.scandir().is_file()` / `is_dir()` do), so a dump whose
   folder is a junction to another drive is packed whole. A folder already
   packed through another symbolic link is packed once, and a link or
   junction that leads back into the folders above it is left out; a link
   whose target is missing is skipped, as in Lazy. The build names them in one
   warning. (The zstd pack path follows links the same way and lists loops
   and dead links as warnings, see `ZSTD_PACKS.md`.) A Windows shortcut
   (`.lnk`) is packed as the small file it is.
9. **Exclusions and markers** (`pfs.excludes`, `pfs.keepEmptyFolders`) have no
   Lazy equivalent; with the default excludes a dump without stray images is
   packed exactly like Lazy would.

## Performance

**The compressor** (`BlockDeflate.*`, from 5.5.0). Every PFSC block is 64 KiB
and compressed on its own, so a general stream compressor does work nobody
needs. `BlockDeflate` is zlib's own algorithm with every decision left as it
is (an altered version of parts of zlib 1.4, zlib licence), so its bytes are
zlib's at levels 1 to 9. It is faster because the block is known whole (no
window to fill or slide), matches are compared eight bytes at a time, and
codes are written through a 64-bit buffer. `tst_pfs_deflate` compares it with
zlib over 17 kinds of block at every level, including the exact limits (a full
symbol buffer, the longest distances), and `tst_pfs_golden` compares whole
images with Lazy_MkPFS's.

Pipeline: the source is read in 1 MiB chunks (16 PFSC blocks) in image order
and submitted to a bounded pool of `pfs.threads` deflate workers; the job thread consumes results
strictly in submission order and writes them through an 8 MiB write buffer.
With two or more workers a reader thread of its own reads and submits the
chunks, so reading no longer waits for writing (it was the limit at levels
1–4: 0.2 s read + 0.1 s write per 512 MiB on the job thread); with one thread
the job thread does everything, as before. The order of chunks, and so every
byte written, is the same either way (`tst_pfs_golden`, `tst_pfs_roundtrip`,
`tst_pfs_pipeline`). At most `3 × threads` chunks (+ 1) are in flight (≈ 6 MiB
per thread). The
nested image of a folder container is produced on the fly
(`FolderImageSource`), so a folder → .ffpfsc build reads the dump once and
writes only the compressed image — Lazy/MkPFS write and re-read a full-size
`pfs_image.dat`. Per-file compression writes each file's PFSC stream straight
into its final place (no spool files); a file that does not shrink is
rewritten raw, the only extra I/O.

Benchmark (`tst_pfs_benchmark`, Release build, synthetic game-like data: 64 KiB
blocks alternately text and random, level 9 unless noted; MB/s = source MiB
per second; best of 3 alternating runs; outputs byte-identical to Lazy in
every run). Measured on this development VM (4 vCPUs shared with other
builds; four independent single-threaded zlib processes reach only ≈ 1.6× the
throughput of one, so absolute numbers and scaling are pessimistic):

| Input | Level | Native, 1 thread | Native, 4 threads | Lazy_MkPFS `--cpu-count 4` |
|---|---|---|---|---|
| image → .ffpfsc, 320 MiB | 9 | 6.2 MB/s | **18.4 MB/s** | 12.8 MB/s |
| folder → .ffpfsc, 320 MiB (8 files) | 9 | 6.2 MB/s | **11.6 MB/s** | 8.4 MB/s |
| image → .ffpfsc, 320 MiB | 6 | 30.2 MB/s | 41.6 MB/s | **48.0 MB/s** |
| folder → .ffpfsc, 320 MiB (8 files) | 6 | 30.9 MB/s | **51.5 MB/s** | 42.8 MB/s |
| image → .ffpfsc, 24 MiB (ctest default, Debug build, 1 run) | 9 | 5.9 MB/s | **10.9 MB/s** | 5.7 MB/s (one core) |
| folder → .ffpfsc, 24 MiB (ctest default, Debug build, 1 run) | 9 | 5.8 MB/s | **8.3 MB/s** | 5.6 MB/s (one core) |

Single-threaded, native and Lazy run at the same speed (both are zlib-bound:
6.0 vs 6.0 MB/s at level 9 on 64 MiB). With four threads the two are within
the noise of this machine for large single images (the same native case
measured 15.9–18.4 MB/s across runs); the native engine is clearly faster
when Lazy runs single-threaded (one image below 256 MiB) and for folder builds,
where Lazy also writes and re-reads the full-size `pfs_image.dat` (here
320 MiB; for a real game tens of GB of extra disk traffic that the
measurement on a RAM-cached scratch disk understates). Reproduce with
`QTEST_FUNCTION_TIMEOUT=3600000 FW_PFS_BENCH_MIB=320 FW_PFS_BENCH_LEVEL=9
FW_PFS_BENCH_REPEAT=3 tst_pfs_benchmark` on a Release build.

Notes: Lazy compresses a single file on one core below 256 MiB
(`PFSC_SINGLE_FILE_PARALLEL_MIN_SIZE`); the native engine always uses every
thread. In every run the job thread spent 75–98 % of its time waiting for the
compressor pool and under 0.1 s reading (the rest writing), i.e. the build is
CPU-bound in zlib. On this data level 6 is ≈ 5× faster than level 9 single-
threaded (30 vs 6 MB/s); level 9 is the legacy default.

## Tests

| Test | Covers |
|---|---|
| `tst_pfs_golden` | 20 golden cases against Lazy_MkPFS: with `lazyDirents` all 20 byte-identical; with the default layout byte-identical for every case whose directory entries stay inside their blocks, and for any other case different, parsed block by block and verified |
| `tst_pfs_roundtrip` | build → read → compare for all four modes; verify finds changed / missing / extra / resized files; exclusions do not fail verification (H2); damaged compressed block, inode, dirent, PFSC and PFS headers, truncation → `CorruptData`; short (RAM-mode) images; extract (plain, deep, nested file, overwrite); cancelled extract leaves nothing; 1/4/7 threads → identical bytes; ASCII rule, empty source, AMPR modes; a folder of 3,000 files at 16 and 64 KiB blocks: every directory block parses from its start, every name once (the Lazy layout fails that parse and still reads and verifies) |
| `tst_pfs_jobs` | settings declared and read, legacy import, the three jobs, queue integration, validation, cancellation while writing leaves no output or `.part`, cancellation while verifying saves the image unverified (the source image kept), a finished image is kept when the old one is in use, `ampr.index.local` checks the folder again and reads its index back before it replaces the old one, failed verification removes the image and keeps the source (C1), delete-source rules, standalone verify with the build's exclusions (H2), game-root detection in a wrapper folder, extract job |
| `tst_pfs_ampr_index` | `ampr_emu.index` as the runtime sees it: a port of the ampr-emu-ng 0.3.3 loader accepts every index the builder writes (case-only variants, deep and 255-byte names, 5,000 rows) and sets damaged ones aside; version 4.0.2's script output (bytes kept in the test) equals ours for ASCII names and is set aside for others; `decideAmprIndex` in all four modes for a missing, current, stale (file added, removed, renamed, case-renamed, resized, changed in place, copied with other times), unusable and equivalent-but-other-bytes index, asset packs and no library; the verification's times-only tolerance |
| `tst_pfs_hostile` | crafted images: separator / NUL / dot entry names → `CorruptData` and nothing extracted; names a drive cannot store renamed on extraction and reported, nothing written outside the folder; size without blocks and size beyond the blocks → `CorruptData` (verification and extraction fail); a PFSC header declaring a 16 GiB block table in a small file is refused without allocating it; the path-safety helpers |
| `tst_pfs_pipeline` | the read-ahead pipeline: a source cut short after planning is an `IoError` and a cancel from the progress callback stops the build, with 1 and 4 threads, folder image and container; repeated builds with 1, 2, 3, 8 and 16 threads give the same bytes |
| `tst_pfs_benchmark` | MB/s native (1 and N threads) vs Lazy_MkPFS on the same input; outputs identical; then extraction (decompression) and full verification of the image just built |
| `tst_archive_stream_more` (integration) | `.ffpfs` from ZIP, 7z and RAR and `.ffpfsc` from ZIP byte for byte the unpacked folder's image; the jobs stream or unpack first as documented above, with no game-sized data in the temp folder when they stream; damaged entries, a size unlike the list, a cancel in the pass; the digest check finding a changed byte |

The benchmark honours `FW_PFS_BENCH_MIB`, `FW_PFS_BENCH_LEVEL`, `FW_PFS_BENCH_REPEAT`,
`FW_PFS_BENCH_SINGLE=0` (no one-thread build) and the Performance settings
`FW_BENCH_MODE` / `FW_BENCH_THREADS` (`tests/engines/BenchSettings.h`, resolved as the app
does), and skips the Python half when `python3` with `cryptography` is missing.
Numbers on the owner's PC: `docs/PERFORMANCE.md`.
