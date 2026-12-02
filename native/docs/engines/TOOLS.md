# tools — Language Stripper, dump check and repair, problem reports

Target `fw_engine_tools` (`native/src/engines/tools/`). Depends on `gameinfo`
(game roots, `param.json`, `param.sfo`) and, for the dump check, on the
`backport` module's readers (fake-signed SELF, ELF header, SDK table, the
pinned fakelib trio). Job kinds and their parameters are listed in
`Module.h`. This document covers the dump check and its repair, and Make
smaller (an `integration` job built on the Language Stripper); the Language
Stripper and the report bundle are described in their headers.

## Dump check (`tools.dump.check`, `DumpCheck.h`)

"Is this dump fit to build from?": a read-only pass over a game folder that
reports missing or damaged files and what a tool left behind. It is the
*check* half of a "dump fixer"; the repair half is the next section (junk to
the trash here, restoring the originals and backporting again in the Backport
tab).

`tools.dump.check {folder, title?, repair?}` → `JobOutcome::details`:

```
{ folder,
  findings: [ { severity: "error" | "warning" | "info", code, path?, message,
                count?, paths? } ],        // errors first, then warnings, then notes
  counts:   { files, folders, bytes,
              executables: { total, "fake-signed", "encrypted", "compressed", "plain-elf",
                             "truncated", "malformed", "empty", "unknown", "unreadable" },
              errors, warnings, infos, listed, truncated, byCode: { <code>: n } },
  facts:    { platform, gameFolder, titleId, contentId, contentVersion, title,
              paramSdk, requiredFirmware, ebootClass, ebootSdk, executableSdks: { "4.50": n },
              fakelib: { present, files, libraries, names, engineLibraries },
              backportState, backportSummary },
  repair:   { junk: [ every junk file and folder, up to 10,000 ], junkComplete },
  afterRepair? }                           // the `repair` parameter, given back
```

* `path` is relative to the checked folder (`/` separators); it is absent for
  a finding about the dump as a whole.
* A finding about many files (`empty-files`, `junk-files`, …) is one entry
  with `count` and the first 20 `paths`. `repair.junk` keeps every junk path
  (up to `DumpCheckOptions::maxRepairPaths`, 10,000; `junkComplete` is false
  beyond): exactly what a repair moves to the trash.
* `repair` (parameter): the account of the repair this check follows (see
  below). Its steps are written to the job's log first and the object comes
  back as `details.afterRepair`, which the result sheet shows at its top.
* The job **succeeds whenever the walk completed**, whatever it found:
  `verification` is `Passed` with no errors and no warnings, otherwise
  `Inconclusive`. `summary` is "No problems found in 18,442 files" or
  "2 problems and 3 warnings in 18,442 files". The first 20 problems and
  warnings are also in `warnings` and in the log.
* It fails only for a folder that is not there, and ends `Cancelled` when it
  is cancelled (checked at every directory entry; a paused job waits there).
* Progress: one stage, "Checking", without a size (the number of files is not
  known before the walk), counted in files. The walk lists the files and reads
  only the executables' headers, so no byte count and no speed are reported.

### How it reads

* **One walk** of the folder (`QDirIterator` per folder, no recursion by Qt).
  Symbolic links and junctions are reported (`link`) and never entered. A
  folder whose listing comes back empty is asked for with
  `ensureFolderListable()`, so a folder the user may not open is a finding,
  not an empty folder.
* When the folder has no `eboot.bin`, `gameinfo::findGameRoots()` looks for
  the game below it (depth 5, 4,000 folders): one game → checked as that game
  (`game-nested`); several → only the file checks run (`several-games`).
* **Executables** (`eboot.bin`, `*.elf`, `*.self`, `*.prx`, `*.sprx`, anywhere):
  only the header is read. The first 64 KiB; when the SELF entry table or the
  ELF program header table reaches further, one more read of at most 1 MiB
  (a SELF whose entry table alone is larger is `exec-malformed`).
  `backport::selfio::inspect()` parses it and tells encrypted and compressed
  SELFs; the bounds rules of that reader (entry table, ELF header copy, each
  data entry inside the file, an entry no larger than its program header) are
  then applied against the size of the whole file, which the reader did not
  see. A plain ELF goes through `ElfImage::parse(Lenient)` and its `PT_LOAD`
  ranges are checked against the file size.
* **SDK of an executable**: the 24 bytes of its process / module param
  (`SceParam.h`: size, magic, PS5 SDK at +0x14), read where the SELF stores
  that part of the ELF (the data entry whose program header covers the param,
  as `selfio::unwrap()` places it) or straight from a plain ELF. Nothing is
  unwrapped and no file is read whole. A test compares the result with
  `unwrap()` + `elfSdkMajor()`.
* The three pinned fakelib files of the Backport engine (`CanonicalTrio.h`)
  are recognised by size and SHA-256; a file is hashed only when its name and
  size match (the largest is 1.5 MB).

### Finding codes

| Code | Severity | Raised when |
|---|---|---|
| `eboot-missing` | error | no `eboot.bin` in the game folder (and no game below it) |
| `eboot-empty` | error | the game's `eboot.bin` has 0 bytes |
| `param-missing` | error | no `sce_sys/param.json` (and no `param.sfo`) |
| `param-unreadable` | error | `param.json` (or a PS4 dump's `param.sfo`) cannot be parsed |
| `param-incomplete` | error | `param.json` lacks `titleId`, `contentId` or `contentVersion` |
| `ps4-dump` | info | `param.sfo` and no `param.json`: "PS4 dump: only basic checks apply" (no backport state) |
| `icon-missing` | warning | no `sce_sys/icon0.png` |
| `game-nested` | info | the game is in a folder below the checked one (named in `path`) |
| `several-games` | info | several games below the checked folder |
| `exec-encrypted` | error | an encrypted retail SELF: it cannot run from a dump |
| `exec-compressed` | error | a SELF with compressed segments |
| `exec-truncated` | error | the header, the entry table, the ELF header copy or a segment ends after the end of the file |
| `exec-malformed` | error | a SELF or ELF that breaks the format's rules; also a game `eboot.bin` that is neither |
| `exec-empty` | error | an executable of 0 bytes (the game's own `eboot.bin` is `eboot-empty`) |
| `exec-unreadable` | error | the file could not be opened |
| `exec-unknown` | warning | named like an executable but neither a SELF nor an ELF, or an ELF of a kind the console does not load (32-bit, big-endian) |
| `exec-unsigned` | warning | a plain ELF: fine for a build, will not load on a console as it is |
| `exec-fake-signed` | info | how many executables are fake-signed (one entry, `count`) |
| `decrypted-copies` | info | plain ELFs inside a `decrypted` folder (a dump extra; one entry, not a warning each) |
| `fakelib-present` | info | what the game's `fakelib` folder holds (also when it is empty) |
| `backport-state` | info | "Looks original / backported / re-tagged …", see below |
| `fakelib-eboot-not-signed` | warning | `fakelib` holds libraries but `eboot.bin` is not fake-signed |
| `sdk-differs` | info | the SDK in `eboot.bin` is not the `sdkVersion` of `param.json` |
| `backup-files` | info | `*.bak` files (left by a tool that changed files in place) |
| `empty-files` | info | files of 0 bytes that are not executables |
| `case-collision` | error | names in one folder that differ only in letter case, as exFAT compares them: each UTF-16 unit through the recommended up-case table (the Kelvin sign and "k", or letters outside the BMP, are two names there) |
| `bad-name` | error | a name exFAT or Windows cannot store: trailing dot or space, a reserved device name, `< > : " / \ | ? *` or a control character, more than 255 UTF-16 units |
| `junk-files` | info | `Thumbs.db`, `desktop.ini`, `.DS_Store`, `._*` (macOS resource forks), `*.part`, `*.tmp`, and the folders `__MACOSX`, `.Spotlight-V100`, `.fseventsd`, `.Trashes`, `.TemporaryItems`, `.AppleDouble` (one item each, not looked into). A junk file is never counted as an executable, a backup or a fakelib library (`._eboot.bin` is not an executable) |
| `link` | warning | a symbolic link or junction inside the dump (not followed) |
| `folder-unreadable` | error | a folder that cannot be listed |
| `large-files` | info | files over 4 GiB − 1 byte: they need exFAT or PFS, a FAT32 drive cannot hold them |

### Backport state (PS5 games)

Facts first, then one sentence (`facts.backportSummary`, also the
`backport-state` finding). `facts.backportState` is one of:

| State | Meaning |
|---|---|
| `backported` | `fakelib` holds libraries other than the two emulators, or holds a pinned library of the Backport engine, or holds libraries while the executables' SDK differs from `param.json` |
| `emulator-libraries` | `fakelib` holds only `libSceAmpr.sprx` / `libScePlayGo.sprx` and the SDKs agree (a backport's switchable pair, but also what a packed folder carries) |
| `retagged` | no `fakelib` libraries, but `eboot.bin` targets another SDK than `param.json` names (an SDK fix, or a backport whose fakelib was removed) |
| `original` | none of the above and `eboot.bin` is a readable executable |
| `unknown` | `eboot.bin` is missing or could not be read as an executable |

The SDK of the executables comes from `eboot.bin`'s process param (as the
Backport tab reads it); `param.json` gives `sdkVersion` and
`requiredSystemSoftwareVersion` as written. `facts.executableSdks` counts the
executables per SDK (at most 16 different values are kept).

### Bounds

* Listed findings: at most 500, at most 100 of one code, errors before
  warnings before notes; `counts` and `counts.byCode` are exact and
  `counts.truncated` says that something was counted but not listed.
* Per file: one or two header reads (≤ 1 MiB in the worst case, 64 KiB
  normally), 24 bytes for the SDK. `param.json` and `param.sfo` are read by the
  gameinfo readers, which refuse oversized files.
* Memory grows with the largest single folder (its names, for the
  case-collision check) and the number of folders waiting to be walked, not
  with the dump.

### What it deliberately does not do

* **It changes nothing.** No file is written, renamed or deleted, no time
  stamp is set; a test hashes the dump before and after.
* It does not repair, restore or re-sign anything, and it does not delete
  junk files: that is the repair's work, after its own confirmation.
* It does not read file contents: a data file that is the right size but
  holds the wrong bytes is not noticed (there is no list of expected hashes
  for a dump). Verifying an *image* against its source is Image tools › Verify.
* It does not decrypt, and it says nothing about whether a game will run on a
  given firmware; the backport state is a description, not a verdict.
* It does not look inside archives, images or PlayGo chunk files.

Tests: `tests/engines/tools/tst_dumpcheck.cpp` (a clean dump; one crafted
dump per finding code; the dump unchanged after the check; cancel; 10,000
empty files and a flood of one finding kind stay capped with exact counts).
UI: Library › Games › "Check dump…" (`LibraryPage`, `DumpCheckSheet`),
`tests/app/tst_issues_library.cpp`.

## Dump repair (#26; `DumpRepair.h`, `tools.dump.tidy`, `app/services/DumpRepair.h`)

"Clean the dump, put back what a backport changed, backport it for my
firmware, make it ready to convert", in one click: the check result's
**Repair…** button. One confirmation sheet (`DumpRepairSheet`) lists exactly
what will happen; nothing in the dump changes before **Repair** is clicked.
The steps run one after the other; each reports in a log; a step that fails
or is cancelled ends the repair there and the dump stays as the last
finished step left it.

### The plan (`planDumpRepair(details, RepairContext)`)

Made from the check's details alone (no file is read) and what the app knows
of the game folder (`RepairContext`: the PS5 Backport ledger's backup run and
state, read by `repair::contextFor()` under the Backport tab's rule for the
shared files; the console's firmware; the backport switch).

1. **Junk and leftovers**: exactly `details.repair.junk`. When the check kept
   fewer than it counted, only those go and the sheet says so.
2. **Backport state** (PS5 games). A dump that looks `backported`,
   `retagged`, half done (`fakelib-eboot-not-signed`, or an unfinished ledger
   state) or that the ledger records as applied:
   * with the app's backup (an active ledger record whose `APPLY_JOURNAL.json`
     is there) → **restore** the originals from that backup run first;
   * without one → a blocking `backport-no-backup` issue: eboot.bin, the
     other executables and `sce_sys/param.json` have to come again from the
     original dump (and the `fakelib` folder go). Another tool's backport is
     never "undone" by guesswork.

   Then **backport** for the console's firmware F (4 to 13; the default is the
   Backport tab's Target SDK): Target SDK = `repairTargetSdk(F, gameSdk)`, the
   highest SDK that loads on F.xx and is not above the game's own SDK, never
   below 4. No backport when the game already runs on F.xx
   (`runsOnFirmware`: its `requiredSystemSoftwareVersion` is below F.00, or
   F.00 itself), for a PS4 or unknown dump, when the user switches it off, or
   when the dump is **blocked**.
3. **Not repaired here**: `needsCopy`, files to take again from the original
   dump: `eboot-missing`, `eboot-empty`, `param-missing`, `param-unreadable`,
   `param-incomplete`, `exec-encrypted`, `exec-compressed`, `exec-truncated`,
   `exec-malformed`, `exec-empty`, `exec-unreadable` (blocking: no backport of
   a broken dump) and `icon-missing` (not blocking); `byHand`, names and
   folders to put right by hand: `bad-name`, `case-collision`,
   `folder-unreadable` (renaming a game's files could break it; not blocking).
   A restore is still done for a blocked dump: the backup may hold the very
   files that are missing.

A folder of several games is not repaired (each game by itself).

### The steps

| Step | Where | What |
|---|---|---|
| junk | `tools.dump.tidy {folder, paths, title?}` (queue) | `moveJunkToTrash()`: each path, one at a time, only when it is still there, inside the folder without passing a link or junction, not a link itself, and still a junk name; moved with `QFile::moveToTrash`. Never a deletion: on Windows Qt's shell operation stops (`PreDeleteItem` without `TSF_DELETE_RECYCLE_IF_POSSIBLE`) when an item would be deleted rather than recycled (a network drive, a drive without a Recycle Bin, an item too big for it); elsewhere only renames and links are used. What cannot be moved stays and is listed (`left`, verification Inconclusive); a moved item that is still there counts as left. Cancel stops before the next item. |
| restore | Backport tab | the engine's `restore` job with the backup run, as "Restore originals from a backup…" runs it, without asking again (the repair's sheet asked) and without its result sheet; a restore cannot be cancelled once started. The folder is scanned again afterwards. |
| backport | Backport tab | the tab's own run for that one game, with the repair's Target SDK, **Apply to game folders** on and the tab's other options as the sheet showed them (set on the page, so the run shows what it builds). The destination check and its questions run as usual; the apply question does not (the repair's sheet named the backup folder). Cancel on the tab stops it. |
| check | `tools.dump.check {folder, title, repair}` | the dump checked again; the result opens by itself with the repair's account at the top and **Build image…** (the Build page with this game as the source) in place of Repair…. |

After a cancel nothing else runs, not even the check (a toast offers
"Check again"); after a failure the dump is checked again so the result
says what is left. The Backport tab refuses a repair while it runs anything
else (the repair ends with that step and the check).

The account (`repair::newState`, `addStep`) travels with the steps as JSON:
`{plan, options: {proFix, proBuild, offline}, checkFolder, steps: [{step,
status, text, tr, args}]}` (`status`: done, partial, failed, cancelled). Each
step is logged (source `repair`) when it is added; the check that follows
writes them all to its own job log.

### Evidence

MOCK only: `tests/engines/tools/tst_dumprepair.cpp` (the plan for every
state, the Target SDK rule, the check's junk list, the tidy step with a
stand-in trash: exactly the junk, nothing outside the folder or through a
link, refusals left in place, cancel) and `tests/app/tst_dump_repair.cpp`
(the real Library and Backport pages with a stand-in trash and a stand-in
engine that records its jobs: junk only, restore then backport with the
chosen firmware's SDK in that order, a dump without eboot.bin, a cancel in
the junk step and in the backport). The real engine on real games and the
real Recycle Bin / Trash: HARDWARE REQUIRED.

## Make smaller (#101; `image.smaller`, `engines/integration/Smaller.h`)

One queue job for what the #101 reply described as three manual steps
(Image tools › Extract, Library › Languages › Remove, Build with maximum
compression): a `.pkg`, `.exfat`, `.ffpkg`, `.ffpfs`, `.ffpfsc` or a game
folder comes back as the same kind of file without the languages the user
does not keep. A `.zstd` image is refused (its files are in zstd packs).
Parameters and outcome details: `app/services/JobSubmit.h`.

| Step | How | Notes |
|---|---|---|
| Look inside | `scanForSmaller()`: `openGameFiles` (no file is read), the game root (`sce_sys`), `scanLanguageList()` over the listing; a folder: `scanLanguages()` | A `.pkg` cannot be read without Sony's tools: its languages are known after extraction, its extracted size is taken as twice the package (as the FPKG engine reserves) |
| Refuse early | the plan: at least one language kept; a kept language is in the game; something to gain (languages to remove, or a format with compression); the free space per drive (`estimateSmaller()`) with `storage.freeSpaceMarginMiB` | All before anything is written |
| Extracting | `game.extract` into the job's temp folder, packs kept as packs (an image inside a PFS container is opened through; a folder is copied, never changed); `fpkg.extract` for a `.pkg` (the user's Publishing Tools) | A cancel during the extraction's own check stands: it is only the first step |
| Removing languages | `stripLanguages()` on the copy: every item whose code is not kept; the verified ZIP goes into a hidden `.fw-languages-*.part` folder next to the output (or the temp folder when it is not kept) | The scan is run again on the copy (the first look into a package); a package whose languages are all not kept is refused here |
| Building | the same format from the copy "as it is" (the conversion's settings: no exclusions, no game-root search, no `ampr_emu.index` rebuilt, nothing deleted), `pfs.compressionLevel` = the level for FFPFSC; `fpkg.build` with `fpkg.compressionLevel` = the level (9 by default) and `fpkg.outputConflict` = keep both | The build's own verification is the job's; an existing image is replaced only with `replaceExisting`, by the verified image's final rename. Above `fpkg::kSizeClass0Max` (~162.5 GB) the log and the outcome say the package "may fail" (PSVIETHOA #22, #100; unconfirmed) |
| ZIP | renamed to `<output name> (removed languages).zip` next to the output once the build passed; the work folder goes in every case | Library › Languages › Restore puts the files back into an extracted game |

A game folder is built as FFPFSC unless the job names another format
(`format`). `.exfat`, `.ffpkg` and `.ffpfs` have no compression: only the
removed languages make them smaller (the sheet says so).

**Room.** The extracted copy (temp drive), the new file (output drive: at
most the source for a compressed format, the source less the languages
otherwise, a folder's files less the languages) and the ZIP (output drive,
or temp when it is dropped), added up per drive. There is no low-disk mode:
the extraction writes the whole game before the build reads it, and neither
the exFAT/UFS2/PFS builders nor Sony's `img_create` consume their source as
they go, so deleting extracted files while the build runs would need changes
inside every builder. A 200 GB game therefore needs about 200 GB on the temp
drive plus the output.

**UI.** `app/pages/MakeSmallerSheet` (Image tools: "Make smaller…" on the
image strip; Library: "Make smaller…" in the Images and Games selection bars
and the image menu). It looks inside each source on a worker thread, ticks
English and the app's language (every language when the games hold neither),
shows the level only for FFPFSC and FPKG targets, the folder format only for
game folders, the room per drive and the package note, and queues one job
per source (asking before an existing image of that name is replaced).

**Evidence.** `tests/engines/integration/tst_make_smaller.cpp`: every image
format in and the same format out, smaller, verified, the removed files in
the ZIP and nothing else in the output folder; FFPFSC level and no ZIP; a
game folder into FFPFSC with the folder unchanged; the refusals; the early
free-space refusal (nothing extracted); a cancel in each stage (no output, no
ZIP, no work folder, the source unchanged); a `.pkg` through the stand-in
`prospero-pub-cmd` (the project has only the kept language, `img_create` got
`--compression_level 9`) — MOCK. `tests/engines/tools/tst_tools.cpp`: the
listing scan equals the folder scan. `tests/app/tst_make_smaller_ui.cpp`:
the sheet from Image tools and the Library, through to the finished job.
Sony's real tools on a real package, and the smaller game on a console:
HARDWARE REQUIRED.
