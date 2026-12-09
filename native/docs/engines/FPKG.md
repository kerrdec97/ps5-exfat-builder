# FPKG engine (`native/src/engines/fpkg/`)

Builds, verifies and extracts PS5 debug packages (`.pkg`) by driving the user's **own** Sony Publishing Tools
(`prospero-pub-cmd.exe`). Nothing from Sony is bundled or downloaded. The behaviour of the reference app (PSVIETHOA
FPKG Builder 3.1.0, Sony toolkit `sdk-fpkg279-fix15`; FPKG_PARITY §9 lists what changed since 3.0.0) is re-implemented
from `native/docs/FPKG_PARITY.md`; no code or text is copied. There is
no built-in packer (LibProsperoPkg / Kraken / PFS v3) and no online metadata download.

**What has been tested, and how.** Every test in this document runs against our stand-in tool
(`native/tests/engines/fpkg/fake_pubcmd.cpp`), never against Sony's Publishing Tools or a PS5. The stand-in behaves the
way §4 of the parity document describes the real tool; where that description is UNVERIFIED, so is our engine. Byte
formats (GP5, scenario and `param.json`) are checked against goldens written by Python's own `xml.etree.ElementTree` and
`json` (`native/tests/data/fpkg/make_goldens.py`), because the toolkit's script writes them with those modules.

## Files

| File | Responsibility |
|---|---|
| `Module.h/.cpp` | `registerModule`: settings, probes `sony.pubcmd` and `sony.dds2png`, the five job kinds |
| `FpkgSettings.h/.cpp` | `fpkg.*` keys, `FpkgSettings::from(SettingsValues)` (one immutable snapshot per job), legacy key mapping |
| `Toolchain.h/.cpp` | `locatePubTools()` (exe, its folder, or a toolkit root with `toolchain\` / `bin\`; env `SCE_PROSPERO_PUBTOOLS`), `libScePubTools.dll` / `ext\` / VC++ x64 runtime checks, `patch-manifest.json` profile, `locateDds2png()`, exit-code hints, the two probes |
| `ContentNaming.h/.cpp` | Content ID rules, `ContentVersion` (parse, compare, next, name component), package and companion names, `name (n).pkg` |
| `ParamJson.h/.cpp` | tolerant `param.json` reading, the patch (DRM, versionFileUri, attribute3, required firmware, version, title), package size class, Python-style serialisation |
| `DumpRules.h/.cpp` | OS junk, SDK-generated files, AMPR / DLC-emulator / dump leftovers, the Publishing Tools path rule, `dlc_emu.ini` parser |
| `SourceScanner.h/.cpp` | the walk (case-folded order, exclusions with reasons, empty folders, path-rule list, links rejected), update overlay (source over base), mounts (another folder walked in place as a root folder: DLC folders, #95) |
| `DlcInclude.h/.cpp` | DLC folders packed with an App build (#95): reading their `param.json`, the checks, the `addcont<N>` numbering, the packaged `dlc_emu.ini` |
| `PlayGo.h/.cpp` | 31 PlayGo languages, scenario-file rules and default object, layouts A/B/C, language payloads and fillers, `playgo-chunk.dat` / FICM / FLT parsing, the PS5 flat-path hash |
| `InputRepair.h/.cpp` | PNG colour types, DDS → PNG plan, PS4 → PS5 SELF signature copy, UCP digest check and repair |
| `Gp5.h/.cpp` | ElementTree-compatible XML writer, the GP5 model and writer, reader for `.gp5` sources |
| `AsciiAliases.h/.cpp` | junction (Windows) / symlink (elsewhere) per non-ASCII root, list-through check, sweep of links left by dead processes |
| `PubCmd.h/.cpp` | command lines, the `=` bar parser and line classification, friendly error texts, the run wrapper (TEMP/TMP, cwd, priority, CPU-core limit, live limit, file-size poll, suspend/resume of the tool's process tree while the job is paused) |
| `PackageHeader.h/.cpp` | FIH / superblock / plaintext-marker check |
| `PackageInspect.h/.cpp` | reading a built package without keys: kind, the digest at 0x30, its `param.json` and `playgo-chunk.dat` (searched in the last 1 GiB, with a work limit), counting a byte string |
| `BackportUpdate.h/.cpp` | `fpkg.backport`: backport update packages against a base (see `native/docs/PPR_COMPANION.md`), and the tracked work folders (`.ppr-backport-*`, `.ppr-sdkbase-*`, `.fw-stage-*`, `.fw-zstd-*`) with their crash sweep |
| `SourceStager.h/.cpp` | the plug-in interface for image sources and `findAppRoot()` |
| `FpkgBuilder.h/.cpp` | requests (job JSON), `planBuild()` (pure: reads the dump, runs nothing, writes nothing), `runBuild/Addon/Verify/Extract`, output-conflict policy, same-package lock |
| `Jobs.h/.cpp` | `fw::Job` adapters |
| `WineHost.h/.cpp` | Linux and macOS: Wine search, the app's prefix, Z: paths, the wrapped command line, `wineserver -k` on cancel, Rosetta 2 check |
| `WineDownload.h/.cpp` | macOS: the pinned Wine download (`tools.wine.download`), where the copy lives, when it counts as complete, `winePolicy()` |

`CMakeLists.txt` now depends on `fw_engine_general` only (it used to name `fw_engine_gameinfo`; the engine reads
`param.json` itself and depends on no other feature module).

## Job kinds

| Kind | JSON parameters | Phases (weight) |
|---|---|---|
| `fpkg.build` | `source` (folder, `.gp5`, an image with a registered stager, or an archived dump `.zip` / `.7z` / `.rar`, unpacked into the job's temporary folder first, #37), `output`?, `titleAllLanguages`? (bool, default true, #94), `basePackage`?, `baseFolder`?, `exactSource`? (bool), `updateOutput`? (`both` \| `update` \| `full`, default `both`), `contentId`? (must equal `param.json`), `contentVersion`?, `title`?, `dlcFolders`? (list of folders, App builds only, #95) | Preparing the source 8 · Planning 0.5 · Writing project files 0.5 · Pre-reading files 3 · Packing 90 · Checking the package 1 · Verifying with img_verify 8 · Computing SHA-256 6; a stage the build skips takes no share (pre-scan off, img_verify off, no SHA-256) |
| `fpkg.addon` | `payloadFolder`, `output`?, `contentId`?, `entitlementKey` (32 hex), `volumeType`? (`prospero_ac`; `prospero_al` is refused) | as `fpkg.build` (no Preparing the source, no Pre-reading files) |
| `fpkg.backport` | `package`? (the base; empty with `buildBase`), `game`? (the base's game folder; required with `buildBase`), `backport4xx`?, `backport5xx`? (folder or `.zip`, at least one), `version`? (default: base + 1 in the last group), `output`?, `buildBase`? (bool) | Checking the inputs 2 · [Building the base package 40] · Checking the base package 10 · Building the 4.xx update 40 · Building the 5.xx+ update 40 |
| `fpkg.verify` | `package`, `passcode`? (default `fpkg.passcode`), `integrity`? (default true) | Checking the header 1 · Verifying with img_verify 99 |
| `fpkg.extract` | `package`, `destination` (must be empty or absent), `passcode`? | Extracting (indeterminate; bytes written from the free-space change). `img_extract` writes into `<destination>.part` (with a `<destination>.part.extracting` marker), which takes the destination's name once the tool has finished: a crash, failure or cancel never leaves part of a package under that name, and the clean-up removes only the staged folder (a leftover `.part` with the marker is replaced, one without it is refused). A destination that cannot be used then keeps the files as `<destination>.new` |

`output` defaults to `storage.defaultOutputFolder`, else `<source>-pkg` next to the source (for a `.gp5`, next to its
folder). A job's `fpkg.*` settings come from its snapshot, so the UI passes the user's answer to the conflict dialog as
the per-job override `fpkg.outputConflict` (a queue job cannot ask). `busyPaths()` of a build names the source, the
base package and folder, the DLC folders, and the output (the named one, else `<source>-pkg`), so the queue never
runs two jobs on the same files.

**Pause.** The tools cannot reach a checkpoint, so while the job's token is paused `runPubTool` suspends the tool and
every process it started (Windows: a nested job object lists the tree, the processes are suspended and later resumed
through the same handles; elsewhere `SIGSTOP`/`SIGCONT` to the process group) within 250 ms, and the engine waits at
`checkpoint()` between phases. Cancel still ends a suspended tool at once.

## Settings

| Key | Section | Type / default | Effect | Legacy key |
|---|---|---|---|---|
| `fpkg.pubToolsPath` | Tools | path, "" | the exe, its folder or a toolkit root; env `SCE_PROSPERO_PUBTOOLS` when empty | `fpkg_pubtools_path` |
| `fpkg.dds2pngPath` | Tools (advanced) | path, "" | "" = `prospero-dds2png.exe` in the toolkit root or next to the exe | — |
| `fpkg.wineExecutable` | Tools (Linux and macOS only) | path, "" | the wine that runs Sony's tools; "" = search (see "How the Publishing Tools are driven") | — |
| `fpkg.compressionLevel` | FPKG | enum `default`, `9`…`-4` | `--compression_level N`; `default` passes nothing (tool default 7) | `fpkg_compression` ("Tool default" → `default`, "Fast (2)" → `2`, "Standard (4)" → `4`, "Smallest (7)" → `7`, "Maximum (9)" → `9`) |
| `fpkg.passcode` | FPKG (advanced, per job) | 32 printable ASCII, zeros | GP5 `passcode`, `img_verify` / `img_extract --passcode` | — |
| `fpkg.keepIntermediate` | FPKG | bool, false | keep `<stem>.gp5`, `<stem>.playgo-scenario.json`, `.gp5-assets/<stem>/` after success (always kept after a failure). A project built from an image, an extracted base or non-ASCII folders names temporary paths (staged tree, ASCII links) that are gone after the build; `01-create-gp5.log` says so | `fpkg_keep_project` |
| `fpkg.prescan` | FPKG | bool, true | open every game file once in parallel (clamp(2 × threads, 8, 32)) before `img_create`; runs on every OS (it only matters on Windows) | — |
| `fpkg.outputConflict` | FPKG (per job) | enum `keepBoth` (default), `overwrite`, `fail` | keep both: the existing file becomes `name (1).pkg`, the new one takes the name; overwrite: the old file is set aside (`name.pkg.fw-replaced`) and deleted only after `img_verify` passed (or at once when only the header is checked); if verification fails the old file gets its name back and the new package is kept as `name (n).pkg`; a cancelled `img_verify` counts as verification off (GitHub #97): the new package keeps the name, unverified, and the old file is deleted; fail: refused before packing (also in `validate()` for folder sources; an image source is staged first, because its Content ID is not known before). All outputs of a build (an update and its `.remastered.pkg`) are placed as one step: every existing file is set aside first, then every new one is renamed, and any failure restores all old files. Numbered names of one build share their number, so `UPDATE_x (2).pkg` belongs to `x (2).remastered.pkg`. A new package that cannot take its name is never deleted: it is kept as `name (n).pkg` (or as its `.partial.pkg`) and the error says where | — |
| `fpkg.clearVersionFileUri` | FPKG | bool, true | non-empty string → `""` | — |
| `fpkg.clearAttribute3` | FPKG | bool, false | non-zero number → 0 | — |
| `fpkg.lowerRequiredFirmware` | FPKG | bool, true | `requiredSystemSoftwareVersion` > (`sdkVersion` & 0xFFFF000000000000) ≠ 0 → that value as `"0x%016x"`; for full packages with an SDK version read from `eboot.bin` the fix15 rule then raises it again to `sdkVersion` when it ended below it (lower digits of `sdkVersion`), as the reference applies its rule last | — |
| `fpkg.autoSizeClass` | FPKG | bool, true | full builds: `attributePub`, `kernel.addcontMountLevel`, removes `kernel.appSizeInGib` | — |
| `fpkg.keepEmptyFolders` | FPKG | bool, true | `<empty_dir>` for empty or junk-only folders outside `sce_sys` | — |
| `fpkg.keepDlcEmulator` | FPKG | bool, true | on: declares `dlc_emu.ini` mount folders and root `addcont<N>` folders without files, warns about missing mount folders; off: leaves out `dlc_emu.ini` and the three DLC modules in `fakelib`/`fakelib2` | — |
| `fpkg.removeAmprLeftovers` | FPKG | bool, true | leaves out `fakelib/ampr_emu.index` (the root `ampr_emu.index` and `fakelib/libSceAmpr.sprx` are base exclusions: always left out) | — |
| `fpkg.removeDumpLeftovers` | FPKG | bool, true | leaves out root `_DUBLEX_`, `Engine/Saved` (whole `Engine` if `Saved` is its only child), `<project>/Saved` next to `<project>/Content/Paks` | — |
| `fpkg.repairSelf` | FPKG | bool, true | in a copy (`.gp5-assets/<stem>/normalized-self/<rel>`): PS4 SELF signature → PS5 signature, and a `.sceversion` trailer that sits a few bytes too early is moved to where the publisher looks for it (`selfRepairPlan()` / `writeSelfRepairCopy()`, logged as ".sceversion trailer moved by N byte(s)"); off: warning | — |
| `fpkg.repairUcp` | FPKG | bool, **true** (5.0.3) | checks `sce_sys/trophy2/*.ucp`, `sce_sys/uds/*.ucp` (≤ 128 MiB): stale digest → corrected copy in `repaired-ucp/`; an archive that cannot be read is packed as it is, with a warning; a UDS archive that `npbind.dat` names but the dump lacks, that belongs to another game or cannot be used → an empty archive (`emptyUdsUcp`), with a warning | — |
| `fpkg.recoverPngFromDds` | FPKG | bool, true | missing or wrong-mode `sce_sys` PNG with a `.dds` → `prospero-dds2png` in parallel; off: wrong-mode presentation PNG is an error | — |
| `fpkg.playGoFallback` | PlayGo | bool, true | layout B when there is no usable table, else layout A | — |
| `fpkg.playGoChunkCount` | PlayGo (per job) | int 1–800, 100 | chunk count of layout B | `fpkg_chunk_count` |
| `fpkg.fillEmptyChunks` | PlayGo | bool, true | 1 MiB uncompressed `playgo-chunks/NNN.bin` for chunks without data | — |
| `fpkg.playGoAllLanguages` | PlayGo | bool, false | layout B declares all 31 PlayGo languages (one chunk each, at least 32 chunks) instead of the game's own list | — |
| `fpkg.useSourcePlayGoTable` | PlayGo (advanced) | bool, **true** (5.0.3) | layout C from the dump's `playgo-chunk.dat` + FICM + FLT (chunk names, languages and the chunk of every file kept) | — |
| `fpkg.postVerify` | Verification (per job; enabled by `verification.verifyAfterBuild`) | enum `toolFull` (default), `toolFormat`, `headerOnly` | after the header check: `img_verify` with/without integrity; `verification.verifyAfterBuild` off = header only | `fpkg_tool_verify` (false → `headerOnly`, true → `toolFull`) |
| `fpkg.computeSha256` | Verification (per job) | bool, false | SHA-256 of every written package, in the log and `details.sha256` | — |

App-wide settings the engine reads: `performance.workerThreads` and `performance.mode` (the CPU-core limit — 0 or
≥ cores = no limit — and the priority of **every** publisher run: `img_create`, `img_verify`, `img_extract`; plus
pre-scan and DDS parallelism; this replaces the parity document's proposed `fpkg.cpuCores`), `storage.tempFolder`
(the job's temp folder and the SDK's `TEMP`/`TMP`; when it is set and exists, image staging and base extraction go
there too, otherwise they go into a tracked `.fw-stage-<8 hex>` work folder next to the output, because the app data
drive is often the small one; replaces `fpkg.tempFolder`), `storage.defaultOutputFolder` (replaces
`fpkg.outputNextToSource`), `storage.freeSpaceMarginMiB` and `verification.verifyAfterBuild`.
`performance.keepComputerAwake` is applied by the queue (no `fpkg.preventSleep`). The engine has no use for
`performance.ioBufferMiB` (the tools do the reading and writing). There is no setting for the reference's
built-in-engine options. The legacy key `adv_threads` (the old robocopy copy-thread count) is not imported.

**Live CPU limit.** `fw::fpkg::setLiveCpuLimit(jobId, cores)` (PubCmd.h) changes the limit of the publisher run in
progress within 250 ms, and every later run of the same job starts with it; the job's `run()` clears it once, when the
job ends (also a backport job with its several stages). The UI has to call it (for example from a "CPU cores"
control on the running job).

## How the Publishing Tools are driven

* `img_create --oformat nwonly [--compression_level N] [--ref_pkg_path <base>] <stem>.gp5 <stem>.partial.pkg`;
  `img_verify --passcode P --format_check on --integrity_check on|off --no_progress_bar <pkg>`;
  `img_extract --passcode P --no_progress_bar <pkg> <empty folder>`; `prospero-dds2png <in.dds> <out.png> [--preserve-alpha]`.
* Every path given to a tool goes through `AsciiAliases`: a root (source, base folder, output, base package folder, the
  SDK temp folder, a `.gp5`'s folder) with a non-ASCII path gets a junction/symlink under
  `<base>/fw-fpkg-aliases/a<pid hex>-<6 hex>-<tag>`, with the base chosen from the system temp, the job temp,
  `%ProgramData%\fw-fpkg` and the output drive root, never inside a source folder.
* Environment: inherited plus `TEMP` = `TMP` = a private folder under the job's temp folder, for every run
  (`sdk-tmp-<8 hex>` for `img_create` and the `img_verify` after it, `verify-tmp` / `extract-tmp` for the others),
  through its 8.3 alias when the path is longer than the SDK's limit. Working directory: the toolchain folder if ASCII, else the system temp; a `.gp5` with relative paths runs in its folder.
* stdout is parsed byte by byte: the `|____` ruler arms the bar, each following `=` is 1/51 of the "Packing" phase,
  the scale line is dropped; `[Error]` fails the run even with exit 0; routine `[Warn]` lines are info; `[Info]`,
  `[Debug]`, "Creating an image" are logged. The size of `<stem>.partial.pkg` is polled every 500 ms (shown as
  "… written"). Success = exit 0, no `[Error]`, output present (and `.partial.pkg.remastered.pkg` for updates).
  `0xC0000135` / `0xC000007B` become `DependencyMissing` with the VC++ hint.
* Cancel kills the tool's whole process tree (core `ProcessRunner`), removes `.partial.pkg`, its `.remastered.pkg`
  and `.naps_metric.json`, writes `exit_code=cancelled` to `02-img-create.log` and keeps the project and logs.
* **Linux and macOS (Wine)** (`WineHost.h/.cpp`): a tool whose file starts with `MZ` (a Windows program) is run as
  `wine <tool> <args>`; anything else (a native build, the tests' stand-in) is started directly. `locatePublisher()`
  attaches the Wine to the toolchain; `ToolRunOptions::wine` / `runToolProcess()` (prospero-dds2png) use it. Search
  order: `fpkg.wineExecutable` (the program, its folder, a Wine folder or `.app`; a configured place without Wine is
  an error), `FW_WINE`, `wine/bin/wine` in the toolkit folder and four folders above it (PSVIETHOA's `.app` keeps one
  in `Contents/Resources/wine`) and in the app's resource folder, on macOS the copy the app downloaded
  (`<local data>/wine/11.17`, only once complete: `WineDownload.h`), the usual install folders
  (`defaultSystemWineCandidates()`), then `wine` / `wine64` on PATH. A Mac without any Wine is offered the
  download (job `tools.wine.download`, probes' `fixJob`; `native/docs/PLATFORMS.md` "Wine on a Mac"); Linux is told
  to install the distribution's `wine`. The app's own prefix `<local data>/wine-prefix`
  is created once (`wine wineboot.exe --init`, then `wineserver -w`; ready when `system.reg` exists), one creation at
  a time. Every run: `WINEPREFIX`, `WINEDEBUG=-all`, `WINEDLLOVERRIDES=mscoree,mshtml=;winemenubuilder.exe=d`; every
  absolute argument, `TEMP`/`TMP` and every GP5 `src_path` in Z: form (`toWinePath()`, symlinks kept; the ASCII links
  are made first as on Windows). A `wine: …` line of Wine itself (not the prefix notices) is an `[Error]`; `…:err:…`
  lines stay warnings. A cancelled run calls `wineserver -k` when no other run of the app uses the prefix. On Apple
  Silicon a missing `/Library/Apple/usr/libexec/oah/libRosettaRuntime` is a problem ("install Rosetta 2"). The
  toolkit search also accepts PSVIETHOA FPKG Builder's folder, its `app/` folder or its `.app` (`sony-sdk/` with
  `toolchain/` or flat). Probe `sony.wine` (Linux and macOS only): the Wine found, `wine --version`, prefix state.
  Wine probably replaces `TEMP`/`TMP` with the prefix's own temporary folder (TOOLS REQUIRED to confirm).
* Logs (UTF-8, LF) in `<stem>-build-logs/`: `01-create-gp5.log` (project, counts, every exclusion with its reason,
  image/SELF/UCP repairs, empty folders, `param.json` changes, size class, warnings) and `02-img-create.log`
  (`command=`, `started_utc=`, `finished_utc=`, `elapsed=hh:mm:ss.fffffff`, `exit_code=`, then `[Error]`/`[Warn]` lines).

## Build rules implemented (all covered by tests against our goldens / the stand-in)

* GP5 byte format and entry order: scenario sidecar, recovered PNGs, language payloads, fillers, walked files,
  `<empty_dir>`s; `chunk` on every file in layout B, only when > 0 in C, never in A, always on payloads/fillers;
  `pfs_compression="disable"` on payloads/fillers; `param.json` → `.gp5-assets/<stem>/sce_sys/param.json`.
* Walk order (case-folded, then code point), exclusions of §4.5 and §9 (plus our documented extras: root `decrypted/`,
  root image/package files, `sce_sys/lem_notification.dat`, root `sce_sc/` and `playgo-languages/`, root
  `entitlements.txt` / `entitlement_key.dat`, Unreal `…/Saved/Config/<platform>/*.ini`, `fakelib/libScePlayGo.sprx`
  and `.auth_info` files anywhere; `DumpRules.cpp`), links → error, a folder that cannot be listed → error
  (never packaged as an empty folder), two packaged entries of one folder whose names differ only in letter case
  (`Data/` + `data/`, `Readme.TXT` + `readme.txt`) → error naming both (package paths are case-insensitive; the overlay
  of an update over its base is not affected), non-regular files left out, path rule (printable ASCII, no `%`/`;`, no
  empty component, no trailing dot) listed before packing, keystone exactly 96 bytes, AMPR import warning.
* Empty folders: empty or junk-only, outside `sce_sys`; folders emptied by exclusions are not declared; DLC mount
  folders first.
* PlayGo A/B/C as in §4.6 (B: language `i` in chunk min(i, N−1); every scenario lists every chunk; all chunks initial).
* `param.json`: DRM always `standard`, options, size class (thresholds ±1 byte tested, mount level 2 → 1 → 0, lv2 file
  limit, category missing → error, category ≠ 0 → warning and skipped, invalid mount level → error), Python-style
  output with CRLF; updates keep their size class.
* Updates: base checks (`.pkg`, not `.remastered.pkg`, not an output, FIH header present), overlay merge from
  `baseFolder` or from the whole base extracted with `img_extract` (payload folders of the base ignored), `exactSource`,
  same Content ID and higher version (with a suggested next version) when the base's `param.json` is known, "nothing to
  update" refused, outputs per `updateOutput`, header check on the `.remastered.pkg`.
* `.gp5` sources: passed to `img_create` unchanged after checking that every `src_path` exists and is ASCII, the path
  rule, `param.json` (name), the 96-byte keystone and the Content ID, then the "Stop with an error" name check and the
  free-space check (1.1 × the listed files, × 2 for updates); `img_verify` gets the project's own passcode; the user's
  project is never removed.
* Image sources (`.exfat`, `.ffpkg`, `.ffpfs`, `.ffpfsc`): `fw::fpkg::registerSourceStager(std::shared_ptr<SourceStager>)`
  (SourceStager.h). The stager copies the image's tree into `<output>\.fw-stage-<8 hex>\stage` (or `<job temp>/stage`
  when a temporary folder is set); the engine then finds the app root (first folder with `sce_sys`, breadth-first,
  depth ≤ 3). The work folder is tracked and removed when the build ends, or by the next sweep after a crash. Without a
  registered stager `validate()` reports that images are not available yet.
* Archived dumps (GitHub #37): `validate()` checks the archive (`archive::checkArchiveSource`); `run()` unpacks it
  with `archive::unpackArchiveSource` into the job's temporary folder (free space on that drive checked first) and
  builds from that folder exactly as from a folder; the package goes where it would go for the archive
  (`<archive name>-pkg` next to it by default), never into the temporary folder, which the queue removes afterwards.
  Add-ons are still made from their own folder.
* Title (GitHub #94): `titleAllLanguages` (Build page "Title for all languages", default on) writes a changed title
  into every `localizedParameters.<lang>.titleName`, not only the default language's. Only a real rename counts:
  the default language must have had a title of its own that differs (a fallback the page shows is no rename). Off:
  the default language only, as the reference toolkit does, and the log names the languages that keep their own title.
* DLC folders (GitHub #95, Build page › Package › **DLC to include**, App builds): `dlcFolders` names folders that
  each hold one DLC's extracted content with its own `sce_sys/param.json` (as Image tools extracts a DLC `.pkg`).
  Each is packed as the next free `addcont<N>` after every `addcont<N>` the game has (a root folder or file of that
  name, or a `mount_point` of its `dlc_emu.ini`; at most `addcont99`, dlc_emu's 15-character limit), read in place
  (`ScanOptions::mounts`: the folder is walked with the rules a folder of that name inside the game gets, so the
  result equals copying it into the game; nothing is copied or linked). The packaged `dlc_emu.ini` is a generated
  input in `.gp5-assets/<stem>/dlc_emu.ini`: the game's own bytes unchanged, then one entry per DLC in the DLC
  emulator editor's format (`[PSAC]`, `content_id`, `download_status=INSTALLED`, `mount_point=/app0/addcont<N>`,
  a blank line between entries, the game file's line ending, CRLF for a new file); at most 32 KiB. The game folder
  and the DLC folders are never written. `validate()` refuses (a game folder fully; an image or archive once it is
  staged): a folder without `sce_sys/param.json` or without a valid Content ID, a folder twice or two nested, two
  folders with one Content ID, the game's own Content ID, a Content ID the game's `dlc_emu.ini` already lists, a DLC
  folder inside the game folder (it is packed with the game already) or containing it, the output inside a DLC folder,
  no `libSceAppContent.sprx`/`.prx` in `fakelib`/`fakelib2` (the message points to the Backport tab's Add DLC, which
  adds the dlc_emu libraries, or the dump's own files), `fpkg.keepDlcEmulator` off for the job (a conflict that is
  reported, never overridden), updates and `.gp5` projects. A DLC whose title ID is not the game's is a warning. The
  `01-create-gp5.log` has a `dlc=` line and a `dlc folder:` line per DLC, and the existing `dlc_emu.ini: <id> mounts
  addcont<N> (<files>, <size>); packaged with the game` line names them; the job log says where each DLC went, and
  the outcome's `details.dlc` lists them. The free-space checks count the DLC bytes (they are in the plan's data).
  Images (exFAT, FFPKG, PFS) do not take DLC folders: their builders have no such staging step.
* Add-ons: `prospero_ac` project with the entitlement key and no `chunk_info`; the add-on's own `param.json` is packaged
  unchanged; `prospero_al` refused. `addonsFromDlcEmu(gameFolder)` lists `dlc_emu.ini` entries for the dialog.
* Two builds of the same Content ID into the same folder never pack at the same time (the second waits).
* Free space: output ≈ 1.1 × data (× 2 for updates) + generated files + the reserve; staging 1.02 × image, plus the
  package's share when the staged tree and the package are on the same drive; an extracted base 2 × the base package;
  a FAT32 output warns (the compressed size is not known before packing).
* A new output folder that a failed build left empty is removed again.

## Not implemented / differences

| Item | Status |
|---|---|
| Built-in engine, Kraken, PFS v3, Native image mode, Homebrew/DLC kinds via LibProsperoPkg | out of scope (decision) |
| Online metadata restore | out of scope (decision) |
| Deleting OS junk from the source | out: the source is never modified; junk is left out and logged |
| Legacy (non-plaintext) post-conversion | out: a package without the plaintext marker is a failure |
| Confirming DLC-emulator items inside the built package; logging the tool's `sdkVersion` rewrite | not implemented (`img_file_list` / `img_info` output formats UNVERIFIED) |
| "Base built by the Publishing Tools" probe | not implemented (needs keys or LibProsperoPkg); logged as a requirement |
| Selective extraction of an update's base | not possible with `img_extract`: the whole base is extracted unless `baseFolder` is given |
| SDK version 0 with only the header checked | `img_verify` does not run, so the SDK version is not read back: a toolkit whose files match an older SDK Fix release (fix12, fix13: they write SDK version 0) gets the same warning after the build; an unknown toolkit gets none. A backport job leaves it out (its note on the older release says it) |
| Cancel during `img_verify` or the SHA-256 | the package is kept and the job ends with its outcome. Cancelled while `img_verify` runs: *Skipped* ("not verified"), unless the tool had already reported a problem (then *Inconclusive*, as for a finished run); under "Overwrite" the old package gets its name back and the new one is kept as `name (n).pkg`, as when verification does not pass. Cancelled while the placed package is hashed: no `sha256` detail; the project is cleaned up as after any finished build |
| A `<stem>.partial.pkg` already in the output folder | left alone (an earlier build may have kept its finished package there, or another program wrote it): the build packs into `<stem>.partial-2.pkg` (the first free number) and logs it. A failure that kept a finished package is reported as `permission-denied`, not as an I/O error, so the queue does not retry it (that would pack it all again) |
| `img_verify` messages every dump package gets | fake-signed executables ("Format of the SELF file is not valid") are counted, not reported; the two SDK version messages too while the package carries SDK version 0 (toolkits before fix15, or no "param.json: SDK Version = …" line). A package that carries a real SDK version gets them as problems (*Inconclusive*): there they mean `sdkVersion` does not match `eboot.bin` or the required version is below it |
| `img_verify`: "Required System Software version < 05.00 (VRR flag requirement)" | a rule for store submissions: `param.json` has the VRR flag and requires a firmware below 5.00, as a backported dump does (or after `fpkg.lowerRequiredFirmware` lowered it). It is counted on its own (`ImgVerifyFindings::vrrFirmwareRule`), never a problem: verification stays *Passed* and the detail text explains it, whatever SDK version the package carries. What a console does with such a package is HARDWARE REQUIRED |
| `img_verify` failure after a build | reported as verification *Inconclusive* with a warning, package kept (the parity document calls it a warning; whether `img_verify` accepts plaintext debug packages is UNVERIFIED). `fpkg.verify` jobs report it as *Failed*, and sort the messages as a build does: only the usual ones (and the VRR rule) is *Passed* ("found nothing beyond …", with the SDK version 0 warning when the package carries 0), anything else is *Failed* and the detail names those problems, not the first fake-signed executables (`usualImgVerifyMessages`, test `verifyJobSortsImgVerifyMessages`). |
| Verification value with `img_verify` off | still *Passed* after the header check alone (the detail text says the content was not read); other code and the history depend on the value |
| `storage.deleteSourceAfterVerifiedBuild` | not read by this engine (nor by any other: the per-engine switches are used) |
| Pre-scan | runs on every OS when on (the reference: Windows only) |
| Numbers in `param.json` | kept as written (core `OrderedJson`); Python would print `1.50` as `1.5` |
| Non-presentation PNGs | only checked when a `.dds` of the same name exists |

## UNVERIFIED (only tested against the stand-in or our own fixtures)

* Everything about the real tool: argument order, the `=` bar through a pipe, `[Error]` texts, exit codes, the delta
  having no FIH header, `img_verify` / `img_extract` behaviour and output layout.
* Layout C: the `plgx` section layout inside chunk/scenario records (PS4-style offsets assumed: language mask at +0x10,
  label offset at +0x1C, scenario chunk count at +0x16, chunk list offset at +0x18), the FICM/FLT pairing, the PlayGo
  language id order (system-parameter numbering) and that the hash table uses the PS5 flat-path hash. The hash is ported
  from LibProsperoPkg (`ProsperoPs5FlatPathTable.HashBytes`, Copyright (C) 2026 SvenGDK, GPL-3.0-or-later,
  github.com/drakmor/LibProsperoPKG) and checked against a second port in `make_goldens.py`.
* UCP layout and digest coverage (format facts from LibProsperoPkg `ProsperoUcp`, GPL-3.0-or-later).
* Console results of every PlayGo, empty-folder and DLC-mount rule; `prospero_ac` add-ons; whether a game sees a DLC
  packed from a DLC folder (#95) through dlc_emu.

## Tests

`native/tests/engines/fpkg/` (link only `fw_engine_fpkg` + core test support):

* `tst_fpkg_rules` — naming, `param.json` patch, size class, exclusion/leftover rules, scanner order/empty
  folders/overlay/links/cancellation, `dlc_emu.ini`, scenario rules, payloads/fillers, `plgx`/FICM/FLT parsing, hash
  vectors, GP5 escaping, goldens for layouts A/B/C + scenario + `param.json`, planning errors, PNG/DDS/SELF/UCP,
  output parser across random chunk splits, header check, conflict policies, all-or-nothing placement of several
  outputs (a rename that fails while setting aside, while placing the second output, or always), case-only name
  clashes in the scanner, settings and legacy keys, toolchain lookup and probes, stagers, scanner mounts and the
  `dlc_emu.ini` entries DLC folders add (#95).
* `tst_fpkg_build` — jobs end to end against the stand-in: full build (argv, TEMP/TMP, cwd, logs, cleanup, progress),
  DLC folders (#95: packed as `addcont<N>` from their own folders, the packaged `dlc_emu.ini`, the user's folders
  unchanged byte for byte, numbering after the game's `addcont`, every refusal in `validate()`, an image source),
  project contents and compression level, stock/`[Error]`/crash/no-output failures (the `0xC0000135`/`0xC000007B`
  rows exist only on Windows, where the stand-in can return such exit codes), bar
  variants, `img_verify` failure, conflict policies, a placement failure keeps the new package(s) and the old ones
  (full build and update pair), cancellation (process tree incl. a grandchild, no partials),
  CPU-core limit and live change (affinity observed in the stand-in), priority / core limit / live limit / private
  TEMP on every run (create, verify, extract), pause (the tool and its child stop counting until resume; a paused
  job waits before the next phase), "Overwrite" with a failing `img_verify` (old package back, new one kept), the
  required integrity pass failing on an `[Error]` line, busy paths, updates (base folder, extracted base, exact
  source, outputs, version/ID/nothing checks), add-ons, verify/extract jobs, non-ASCII folders through links, `.gp5`
  and image sources, DDS and SELF repairs, same-package serialisation, job factory and `validate()`.
* `tst_backport_update` — backport rules (versions, names, wrapper folders, firmware groups, request checks, the
  settings an update is built with), the package inspector (kind, digest, `param.json`, several copies, a crafted tail
  that hits the work limit, cancel), the work-folder sweep (dead owner, reused process id, a drive that is not
  connected), the SDK Fix check; the end-to-end run needs the real toolkit (`FW_BACKPORT_E2E_TOOLKIT`,
  `FW_BACKPORT_E2E_GAME`) and is skipped otherwise.
* `tst_fpkg_wine` — Wine (MOCK, against `fw_fake_wine`): Z: conversion, Windows-program detection, the wrapped
  command line and environment, candidate lists, Wine failure lines, the prefix made once (several callers), a
  failed and a cancelled prefix creation, `wineserver -k` only when idle; off Windows also the search order, the
  setting and probes, PSVIETHOA layouts, and build / cancel / failure-line runs through the fake wine (a source with
  a space and non-ASCII characters reached through a symlink; GP5 `src_path` values in Z: form).
* `tst_wine_download` — the Mac's Wine download (MOCK, a local HTTP server and a 7z the test makes): the pin, a
  downloaded copy counted only when complete, the search order (off Windows), the offer only where the policy
  downloads, the job's success (links and execute bits kept off Windows), wrong checksum, too long an answer,
  cancel, a good copy never replaced, an incomplete one replaced, FW_OFFLINE and other systems refused, and the link
  rules of `extractProgramArchive()`. `tests/app/tst_wine_download_ui` covers the button and the re-check.
* `extra.cmake` builds `fw_fake_pubcmd` and `fw_fake_wine` and passes their paths as `FW_FAKE_PUBCMD` / `FW_FAKE_WINE`; regenerate goldens with
  `python3 native/tests/data/fpkg/make_goldens.py`.
