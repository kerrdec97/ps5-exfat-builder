# Backport (`native/src/app/backport/`, `native/src/engines/backport/`)

The app does **not** contain a backport engine of its own. The Backport tab drives the bundled
**PS5 Backport engine** (the owner's PS5 Backport GUI) as a separate process, on Windows, Linux and
macOS. Every build, SDK rebuild, PS5 Pro build, AMPR / PlayGo switch, Add DLC and restore runs in
that program's worker, so the results are the ones the standalone program produces.

**Which engine is bundled.** By default the owner's published **testing build 0.3.5-test7**
(GitHub `testing-0.3.5-test7`, built 29 Nov 2026, published 2 Dec, backend `3e08eda5-69525da297`),
which ships one build per platform:

| Platform | Release file | SHA-256 | Bundled as (below `engines/backport/`) |
|---|---|---|---|
| Windows | `PS5BackportGUI-0.3.5-test7.exe` (126,658,720 B, one-file) | `a629787b…3ff4` | `PS5BackportGUI.exe` |
| Linux x86_64 | `PS5BackportGUI-0.3.5-test7-linux-x86_64.tar.gz` (PyInstaller folder) | `bcc424fa…b2b5` | `Deckerr97BackportGuiBeta/Deckerr97BackportGuiBeta` (+ `_internal/`), `BUILD_INFO.json`, `THIRD_PARTY_NOTICES.txt`, `licenses/` |
| macOS arm64 | `PS5BackportGUI-0.3.5-test7-macos-arm64.zip` (`.app`, ad-hoc signed) | `445af761…db9a` | `Deckerr97BackportGuiBeta.app` |
| macOS x86_64 | `PS5BackportGUI-0.3.5-test7-macos-x86_64.zip` | `52387fa6…2b72` | `Deckerr97BackportGuiBeta.app` |

test7 is test6 plus two engine fixes: data files in an executable format without PS5 module
information are left out of a build and named in the log (#41), and libkernel's low-energy CPU
mask function gets a stand-in below FW 12.70 (#39). test6 itself left the dump_runner launchers
out of a build (#40) and added "Allow a Target SDK above a game's own SDK" (#34, #39). The
previous default, **0.3.5-test5** (`testing-0.3.5-test5`, 27 Nov 2026, backend
`3e08eda5-19422409a6`, the same four platforms: `f6bdf991…abc04`, `3698b7e6…086c`,
`56839d27…7b11`, `dd80b284…abc3`), stays buildable with
`-DFW_BACKPORT_ENGINE_VERSION=0.3.5-test5`.

Every platform also gets `engines/backport/.fw-engine-sha256` (the checked hash, one line, for the
release scripts). The Linux `.tar.gz` is used rather than the AppImage (which needs FUSE); its
unpacking keeps the symbolic links and executable bits (`cmake/BackportEngineUnpack.cmake`); the
macOS `.zip` is unpacked with `ditto`, which keeps the bundle's links, modes and signature. The mac
packaging moves `bin/engines` into `Contents/Resources` (code signing allows no data next to the
executable); `engineExecutable()` looks below `Paths::resourceDir()`.

The app says it is a testing build wherever it names the engine (About, the engine line in Backups &
support, the Activity log). On Windows two more older pins stay buildable with one option:
**0.3.5-test4** (`v0.3.5-test4`, `68d09ea5…e6f4`) and the last regular release **0.3.4**
(`early-testing-beta-0.3.4`, `cf8eaa88…cf42`, backend `3e08eda5-914d90065d`):

    cmake -DFW_BACKPORT_ENGINE_VERSION=0.3.4 -DFW_BACKPORT_ENGINE_EXE=<PS5BackportGUI-0.3.4.exe> ...

`FW_BACKPORT_ENGINE_EXE` is this platform's release file (the exe, the `.tar.gz` or the `.zip`);
`FW_FETCH_BACKPORT_ENGINE=ON` downloads it once instead. The option picks version, URL, SHA-256 and
backend revision together in `cmake/BackportEngine.cmake` and reaches the code as
`bp::kEngineVersion`, `bp::kEngineRevision` and `bp::kEngineIsTestingBuild` (the one source of every
version text). With 0.3.4 the Offline mode tick is hidden; with 0.3.4 or test4, Add DLC and the
test5 job keys are (`BackportPage::engineHasDlc()`); with any pin before test7 the "Allow a Target
SDK above a game's own SDK" switch is (`BackportPage::engineHasSdkRaise()`).
`packaging/make-release.ps1` checks the bundled file against the first SHA-256 line of that file,
which is the default version's Windows exe.

test4 and test5 were built from uncommitted trees. What this app reads from test4 (job and result
keys, ledger states, space rules, texts) was taken from GUI commit `8b6b031e` plus the patch saved at
build time; what it reads from test5 (the `dlc` job, `omit_appcontent`, `game_dir` for a ZIP source,
`title_recipe`, the per-platform folders, the Add DLC window logic) from the Linux-port worktree the
test5 builds were made from (`beta_gui` of branch `linux/port-0.3.5`, its uncommitted state).

**How test7 was compared with test5 (2 Dec 2026).** The Linux-port worktree has moved on past
test7 (its change log already lists four later tools: crash explanation, test-result report,
ShadowMountPlus package, extra builds), so the two released Linux builds were compared instead:
the window and worker modules inside each PyInstaller program were read as data (their string
constants and names, nothing run). Of the program's own modules only `appinfo` (the version),
`worker`, `gui` and `dlc` differ; `settings`, `ledger`, `exporter`, `osutil`, `scanner`,
`provenance`, `title_recipes` and the rest are unchanged, and no worker command was added. The
differences and what the app does with each are in "What the host does for 0.3.5-test7" below; the
behaviour was then read from the worktree's `worker.py`, `gui.py` and `dlc.py` (read only).

A native C++ backport pipeline existed in the v5.0 previews (planner, SELF writer, backup archive,
apply journal, restore, SDK Fixer, detectors, `backport.*` settings and job kinds). It was removed on
purpose before 5.0.1. What is left of it in `src/engines/backport/` is a handful of small, read-only
helpers the tab uses for its game list; they are listed under "Native helpers" below.
[`../BACKPORT_PARITY.md`](../BACKPORT_PARITY.md) is the specification that pipeline was written from.
It is kept as a description of the formats and of the original program's behaviour, not as a
description of code in this repository.

## Where things are

| Part | Files | What it does |
|---|---|---|
| The page | `src/app/pages/BackportPage.*` | A native replacement for the original program's window, one-to-one: game library (scan folders, search, tick games), progress and activity, Save to (backport ZIPs, originals backup ZIPs), options (Target SDK, Apply, PS5 Pro fix, PS5 Pro console), Backups & support, Start Backport / Cancel, "Add DLC…", "Switch AMPR / PlayGo…". |
| Engine host | `src/app/backport/BackportHost.*` (`fw::bp`) | Finds the engine executable, starts one worker process per job, speaks its protocol, cancels it; the engine's per-user folders and the standalone-program check, per platform. |
| Window-side logic | `src/app/backport/BackportCore.*` (`fw::bp`) | What ran in the original program's window process and therefore runs natively: game discovery and metadata, the already-backported check, reads of the applied-backports ledger, the per-user settings file, the pre-run destination and free-space checks, the AMPR / PlayGo variant list and user-library checks, the support-logs ZIP. Rules and texts follow the original program. |
| Add DLC | `src/app/backport/BackportDlc.*` (`fw::bp::dlc`) | test5's `dlc.py` window part: finding a game's DLC (next section but one); the worker writes the package. |
| Native helpers | `src/engines/backport/*` (`fw::backport`, library `fw_engine_backport`) | Read-only readers used by `BackportCore.cpp` (next section). |
| Packaging | `cmake/BackportEngine.cmake`, `cmake/BackportEngineUnpack.cmake` | Bundles this platform's engine below `engines/backport/` next to the app, pinned by SHA-256 (table above). The engine is a separate, closed-source program by the same author. |

The module `fw_engine_backport` registers **no settings, no dependencies and no job kinds**
(`Module.cpp`). The tab's runs are not jobs of the app's queue; the page owns its worker. One queue
job does run the engine: `backport.export` (`src/app/backport/BackportJobs.*`, registered by
`AppContext` after `registerAllModules()`), one `backport` job with Apply off for One Shot
([`ONESHOT.md`](ONESHOT.md)). **One worker at a time in the whole app**: the tab and that job share
the engine lock (`src/app/backport/EngineLock.*`). The tab holds it from leaving Idle (its
destination check included) until it is Idle again, and for its selftest; while a queue job holds
it, the tab refuses to start a worker ("The backport engine is busy with a job in the queue …") and
its selftest waits; a queue job waits for the tab.

## The engine process

From `BackportHost.h` (the authority for the protocol):

* Executable: `FW_BACKPORT_ENGINE` (environment), then `<Paths::resourceDir()>/engines/backport/`
  plus `PS5BackportGUI.exe` (Windows), `Deckerr97BackportGuiBeta/Deckerr97BackportGuiBeta` (Linux) or
  `Deckerr97BackportGuiBeta.app/Contents/MacOS/Deckerr97BackportGuiBeta` (macOS)
  (`bp::engineRelativePath()`), then the same under its parent folders (developer builds). Not
  found: the page says so and nothing runs.
* One process per job: `<engine> --worker <job.json>`. The job file is written to `<DATA_DIR>/jobs`
  as UTF-8 without a BOM and deleted afterwards (one left by a killed app is swept once its writer is
  gone: `processAlive()`, OpenProcess on Windows, `kill(pid, 0)` elsewhere). Working directory =
  `DATA_DIR`, every `PYTHON*` variable removed; no console window on Windows; on Linux and macOS the
  worker leads a session of its own (`setsid()` in the child), as the standalone program starts its
  workers, so its process group holds everything its pipeline starts.
* stdout: one JSON object per line; `progress` and `result` events are used, anything else is ignored.
  stderr is drained continuously (the last 200 lines are kept for the failure text).
* stdin stays open for the worker's whole life (end of file means cancel). Cancel = `cancel\n`; after
  1.5 s the process tree is killed, but only while the last progress phase is `engine` (export and
  apply finish or roll back their current step themselves). Windows: `taskkill /PID … /T /F`
  (Windows' own). Linux and macOS: SIGTERM to the worker's process group, then SIGKILL 2 s later
  (`kKillGraceMs`) to whatever of the group is left; when the app is closing, SIGKILL at once after a
  2 s wait.
* No result line: `CANCELLED` when cancel was asked, otherwise `FAILED` ("The backport worker stopped
  unexpectedly") with the stderr tail.
* The engine's `selftest` job reports its revision and engine root (`EngineInfo`).

Per-user folders are the original program's, so a backport applied by the standalone PS5 Backport GUI
is recognised here and the other way round:

| Folder | Windows | Linux | macOS | Holds |
|---|---|---|---|---|
| `CONFIG_DIR` | `%APPDATA%\Deckerr97BackportGuiBeta` | `$XDG_CONFIG_HOME/Deckerr97BackportGuiBeta` (`~/.config/…`) | `~/Library/Application Support/Deckerr97BackportGuiBeta` | `settings.json`, `applied_backports.json` (the ledger, written by the worker) |
| `DATA_DIR` | `%LOCALAPPDATA%\Deckerr97BackportGuiBeta` | `$XDG_DATA_HOME/Deckerr97BackportGuiBeta` (`~/.local/share/…`) | the same folder as `CONFIG_DIR` | `jobs`, `logs`, `logs/runs` |
| engine home | `%SystemDrive%\D97B` or `%LOCALAPPDATA%\D97B` (below) | `$XDG_DATA_HOME/D97B` | `~/Library/Application Support/D97B` | the engine's unpacked copy |

These are test5's `osutil.user_dirs` exactly (an XDG variable counts only when it is an absolute
path). They are the engine's folders, not the app's own (`~/.config/exfat-image-builder` …).
`D97BETA_CONFIG_DIR`, `D97BETA_DATA_DIR` and `D97BETA_ENGINE_HOME` override them, as in the original
program. **Tests must set all three** (to temporary folders) so the user's real settings and ledger
are never touched; CTest also points them into the build folder for every test
(`tests/CMakeLists.txt`).

**The standalone program running** (`foreignEngineRunning()`): a process named `PS5BackportGUI*.exe`
(Windows, Toolhelp), or `Deckerr97BackportGuiBeta` / `PS5BackportGUI*` (the AppImage) on Linux
(`/proc`: the exe link, or `comm` for another account's process) and macOS (`libproc`), that is not
a descendant of this app (8 generations, through the parent IDs).

Because the files are shared: `settings.json` is merged per key and is not overwritten when it cannot
be read; folders are written with native separators; an unfinished apply is not offered for restore
while a PS5 Backport GUI that this app did not start is running, or while the journal was written in
the last five minutes (`kApplyQuietSeconds`), and no restore (offered or chosen by hand) starts while
that program runs. A run keeps the output and backup folders its preflight checked for all of its
games; the two folder fields are locked while it runs, and a change the standalone program makes to
`settings.json` meanwhile applies to the next run only.

**Engine home and the standalone program.** Both programs extract their engine to the same home
(`%SystemDrive%\D97B` while Windows long paths are off, otherwise `%LOCALAPPDATA%\D97B`; Linux and
macOS in the table above, kept private to the user by the engine; `D97BETA_ENGINE_HOME` overrides
it). Every worker job clears the engine's work folders first, and a
0.3.4 window started while another revision's worker runs removes the other revision folders. The
app does not give its worker a home of its own (that would extract a second 120 MB copy); instead no
job of any kind starts while a PS5 Backport GUI that this app did not start is running (Start
Backport, SDK rebuild, Pro build, AMPR / PlayGo switch, restore), and a run whose next game would
start while that program runs stops there, as after a cancel ("Run stopped: PS5 Backport GUI was
started meanwhile"). A standalone window opened in the middle of one job is not detected until that
job ends. test4 may also choose `D97C`…`D97F` when another Windows account owns `D97B`; the app's
free-space check looks at `D97B` only.

**What the host does for a 0.3.5 engine** (all of it harmless with 0.3.4):

* Ledger: `ROLLBACK_INCOMPLETE` and `RESTORING` (record or journal; the journal has the last word)
  are active and unfinished: the row says "Restore needed" and the restore is offered; an undo that
  left none of the backport's files (`backport_files_left: false`) is finished; rows that are not
  objects are ignored; a game folder that no longer exists is not offered for a restore.
* Before a run: the worker's own Target SDK rule (no build above the game's own SDK, Target SDK 4
  always allowed) marks the row "Needs SDK ≤ N" and is said before the run, which then builds the
  others only if the user agrees; the same rule disables "Rebuild … with SDK N" for such games.
  From test7 the user can lift the rule (next section but one).
  Space: the backup folder needs 1.6× the executables + 20 MB (0.3.4 asked 1.1×), and output and
  backup on one drive must fit together.
* SDK rebuild of the row's own ZIP sends `game_dir`, `unchanged` (the run's
  `unchanged_not_exported`) and `source_files` (its `source.files_read_by_engine`), so 0.3.5 rebuilds
  the executables the first build left unchanged. A ZIP chosen in the file dialog sends neither.
* Results: functions without a replacement (`engine.missing_functions`), Offline mode
  (`offline_mode.note`), `no_sdk_field_note`, `sdk_ceiling_note`, a restore's `notes` (or its
  `left_in_place` / `kept_newer_files` / `derived_kept` lists) and `leftover_dirs` are shown in the
  game's details and the Activity log.
* **Offline mode (skip PSN sign-in)**: a tick in Options, off at every start and never saved, as in
  that program; sent as `options.offline_mode: true` only when ticked. Its texts are test4's.

**What the host does for 0.3.5-test5** (`engineHasDlc()`; hidden for test4 and 0.3.4):

* **PS5 Pro console (Pro FW 9.00+)**: test5's name and texts for the same option (`options.pssr2`).
  For GTA VI (PPSA38500, 01.002.001) test5 makes its proven package instead of running the engine
  (`title_recipes`): with the option the PS5 Pro package (V24 PRO), without it the base one (V24);
  Target SDK, Offline mode and the GPU fix do not change it. The result's `title_recipe` (label,
  firmware, evidence, or the note why it was not used) is shown as "Proven title package".
* **Add DLC…** (header button; "Add DLC to its backport…" and "Add DLC to a backport ZIP or folder…"
  in the row menu): the ticked games' backport ZIPs from this session or backported folders, else a
  chosen ZIP or folder. One dialog per package: the game's ID (from the package, the row, typed, or
  "Read a game folder…"), Find DLC (started at once when the ID is known), the found DLC as tick
  boxes (DLC ticked; editions, bundles, season passes, currency listed and unticked with the reason),
  Tick all DLC / Untick all, "Leave out libSceAppContent.sprx" (off; not allowed when a DLC data
  folder is mounted), Skip this game, Make the package. The worker's job:
  `{"cmd": "dlc", "package", "output_root", "entries": [{"content_id", "name", "mount_point"}],
  "appcontent", "title_id", "title", "version"}`; the worker adds the dlc_emu 0.3 libraries and a
  `dlc_emu.ini` and writes a new ZIP (a folder source gives a ZIP of just those files).
  The search (`BackportDlc`) reads the package (and the row's game folder): an existing
  `dlc_emu.ini`, `addcont*` / `dlc*` folders with their own `sce_sys/param.json`, and this title's
  content IDs in the first GiB of `eboot.bin`; online, ProsperoPatches' add-on list (title page, then
  `api/internal/loadac`) and the PlayStation Store product page of the game's region. Only the
  title ID and content ID are sent. The web is never asked while `FW_OFFLINE` is set, in screenshot
  mode, in a `tst_` program, or while the app's "Find regional releases online" setting
  (`dlc.onlineLookup`) is off; the dialog then says the list is from the game's own files only.
* **Switch AMPR / PlayGo**: "Leave libSceAppContent.sprx out of the new ZIP" (GitHub #17, off;
  sent as `omit_appcontent: true` only when ticked, and only for a ZIP), and the row's own ZIP names
  its `game_dir`, so a restore after that ZIP was copied over the applied folder still knows the files.

**What the host does for 0.3.5-test7** (`engineHasSdkRaise()`; hidden for test5, test4 and 0.3.4):

* **Allow a Target SDK above a game's own SDK (untested)**: the standalone program's Settings ›
  Troubleshooting tick (test6, GitHub #34, #39), here a switch in Options under Offline mode, with
  that program's texts. Off at every start and never saved; locked while a job runs, so it applies
  from the next run. While it is on, `bp::sdkCeiling(sdk, target, true)` allows every target: rows
  that said "Needs SDK ≤ N" are Ready again, Start Backport asks nothing about them, and "Rebuild
  its backport ZIP with SDK N…" is enabled. A backport job then carries `options.allow_sdk_raise:
  true` and an SDK rebuild `allow_sdk_raise: true` at its top level (both only when on, so a job
  without the key is refused as before). Turning it on logs the program's WARN line "Target SDK
  above a game's own SDK: allowed until the program is closed (untested builds)", off its INFO
  line; the next-run line and the run's first log line say it too. The worker labels every
  executable with the Target SDK, so such a build loads on FW N.00 and later only; its progress note
  (stage PREPARE) reaches the Activity log like any progress detail, and its result key
  `sdk_raised_above_own: {own, target}` is shown as "Target SDK above the game's own" in the details
  and the log. test6's console report (#39: It Takes Two, SDK 2.00 built as SDK 6, does not start
  on FW 6.02) is why the option says untested. A dump repair builds with the switch as the tab has
  it.
* **Dump notes**: the engine's dump profile can carry `sdk_raise_note` (a game whose own SDK is
  below 4 is labelled higher by every build), `decrypted_note` and `other_tool_note`; the standalone
  window has logged them since test5, the tab now does too (Activity log, and "Dump" in the details).
* **Left-out files** (#40, #41): the engine names the dump launchers and the data files in an
  executable format it leaves out in its BASELINE progress ("Ignored …"); those details are logged
  like every other progress detail. No result key was added for them.
* **Add DLC**: test6's wording when a site does not list the game: "ProsperoPatches has no page for
  PPSA…" for its 404 page, "The PlayStation Store has no product page for <content ID> (<locale>
  store)" when the page has no product at all, and "The PlayStation Store lists the game but no
  add-ons for it" when only the game is on it.
* Not ported: the post-test7 additions in the engine's source tree (crash explanation, test-result
  report, ShadowMountPlus package, "Extra builds"): no released engine has them yet.

**Closing.** The destination check before a run counts as busy, so closing the window or the power
action after the queue waits for it, and a run whose check finishes during the close is not started
("Run not started: the app is closing"). A worker that is still exporting or applying when the app
exits loses the reader of its output: its next progress line fails at once (settled with a stand-in,
`tst_backport_engine::anOrphanedWorkersNextLineFails`), and the engine's `emit()` (0.3.4 and test4
alike) does not catch that error, so the step it was in stops with an exception. Only the engine can
make that safe; the host waits for the worker when the window is closed (MainWindow).

**From the dump check (#26).** Library › Check dump › "Backport…" opens the Backport tab with that
game listed, ticked and selected (`navigateWith{folder, select}`). When the dump looks backported or
half-restored and the ledger has its apply with a backup journal, the button is "Restore originals…"
and the tab offers that game's restore (`restore: true`), asking first as by hand.

**Dump repair (#26).** Check dump › "Repair…" (`docs/engines/TOOLS.md`, "Dump repair") hands its
restore and backport steps to this tab: `navigateWith{folder, select, repair: <account>}`. The game is
listed and selected, then the tab runs the engine's `restore` job from the app's backup (no second
question, no result sheet), scans again, and starts its usual run for that game with the repair's
Target SDK and Apply on (the destination check runs as always; the apply question does not). The result
goes into the repair's account and the dump is checked again; a cancel ends the repair without a check.
A repair that arrives while the tab is busy is refused at once. MOCK evidence: `tst_dump_repair`.

### Worker protocol proof with the real test4 exe

Run on 23 Nov 2026 with the bundled file (SHA-256 `68d09ea5…e6f4`), isolated `FW_DATA_DIR`,
`D97BETA_CONFIG_DIR`, `D97BETA_DATA_DIR`, `D97BETA_ENGINE_HOME` (the test's temporary folders),
`FW_OFFLINE=1`, `FW_NO_POWER_ACTIONS=1`:
`FW_BACKPORT_ENGINE=<build>\bin\engines\backport\PS5BackportGUI.exe tst_backport_engine engineSelftest
engineProtocolOnASyntheticGame engineRefusesNonGame`. Selftest: revision `3e08eda5-19422409a6`. A
`backport` job on a synthetic stand-in game with every key the host sends plus `offline_mode`: five
progress lines (stage, pct, phase), one result line, status `FAILED` (the stand-in `eboot.bin` is not
a real executable: "BuildRefused … use a fully decrypted game dump"), the engine recorded the options
as sent (`offline_mode: true`), the game folder unchanged. The user's own engine homes and settings
were not touched. This proves the protocol, not a backport: no game was built and nothing ran on a
console.

### The same with the real test5 builds (28 Nov 2026)

Windows (`PS5BackportGUI-0.3.5-test5.exe`, `f6bdf991…abc04`) and Linux (the unpacked
`-linux-x86_64.tar.gz`, `3698b7e6…086c`, WSL Ubuntu 22.04, run as a normal user), with the same
isolation and `FW_BACKPORT_ENGINE` pointing at the bundled program: `tst_backport_engine` passes
`engineSelftest` (revision `3e08eda5-19422409a6`), `engineProtocolOnASyntheticGame` (five progress
lines, one result, `FAILED` "BuildRefused … use a fully decrypted game dump" on the stand-in, options
recorded as sent) and `engineRefusesNonGame`. The macOS builds were not run (no Mac here). No game
was built and nothing ran on a console.

### The real test7 builds (2 Dec 2026)

Windows (`PS5BackportGUI-0.3.5-test7.exe`, `a629787b…3ff4`, as bundled by the build), with the same
isolation and `FW_BACKPORT_ENGINE` pointing at it: `tst_backport_engine engineSelftest` passes and
reports revision `3e08eda5-69525da297`, which the test now compares with the pin; the same on Linux
(the unpacked `-linux-x86_64.tar.gz`, `bcc424fa…b2b5`, WSL Ubuntu 22.04, run as a normal user). Only the selftest
job was run against the real program this time; the protocol tests on a synthetic game were not.
`allow_sdk_raise` and `sdk_raised_above_own` are covered by the stand-in engine only (MOCK).

## Native helpers (`src/engines/backport/`)

All of them only read. None writes into a game folder.

| Helper | Files | Used for |
|---|---|---|
| `selfio::hasSelfMagic`, `selfio::inspect`, `selfio::unwrap` | `SelfReader.*`, `SelfFormat.h`, `ElfImage.*` | Rebuilds the ELF from a fake-signed (unencrypted, uncompressed) SELF so the SDK of an `eboot.bin` can be read. Encrypted, compressed and malformed files are refused with a reason. |
| `findParams`, `elfSdkMajor` | `SceParam.*` | Reads the PS5 / PS4 SDK values from the process or module param of an ELF (`PT_SCE_PROCPARAM` / `PT_SCE_MODULE_PARAM`: size at +0x00, magic at +0x08, PS4 SDK at +0x10, PS5 SDK at +0x14). |
| `bcdMajor`, `bcdMinor`, `sdkVersionText` | `SdkTable.*` | SDK value → "4.50" text (top byte major, second byte minor, both BCD). |
| `parsePs5VersionField` | `GameMetadata.*` | `sdkVersion` / `requiredSystemSoftwareVersion` of a `param.json` → major, minor. |
| `kCanonicalTrio` | `CanonicalTrio.h` | Names, sizes and SHA-256 of the three fakelib files every package of the engine ships (data only, no files): one match in `fakelib/` marks a game as already backported. |
| `Code`, `makeError`, `codeOf`, `kMaxExecBytes` | `Common.*` | The readers' error codes (carried as a `[Code]` prefix in `Error::detail`) and the 1 GiB size limit. |

How the game list uses them (`BackportCore.cpp`): `ebootSdk()` reads `eboot.bin` (up to 512 MiB),
unwraps it when it is a SELF, and shows the PS5 SDK of its process param; `param.json` versions are
shown through `parsePs5VersionField`; the already-backported check hashes only files whose name and
size match a pinned library. The page uses these readers for its list only; everything a backport
does is the engine's.

Limits that protect the list from hostile files (a dump from someone else is untrusted input):

* every read in the SELF and ELF readers is bounds-checked without overflow;
* program headers must lie inside a 1 GiB executable, and `unwrap()` refuses to produce more than
  twice the SELF's own size plus 16 MiB (a fake-signed SELF is not compressed, so its ELF cannot be
  larger than that);
* the version segment is taken from the bytes after the SELF only when its size matches exactly.

### Licences

`SelfFormat.h` and `SelfReader.*` derive from `make_fself.py` by john-tornblom (ps5-payload-dev/sdk,
GNU GPL version 3), as modified by Nazky, and carry an attribution header; the reader is
reimplemented from the format description rather than translated from `decrypt_fself.py`. make_fself
is listed in `THIRD_PARTY_NOTICES-native.md`. `SceParam.*` is clean-room from the documented facts
(offsets, magics); no code from the old Python app's SDK patcher was used. The native code bundles
and downloads no library, firmware table or fakelib binary; the trio pins are hashes only.

## Tests

| Test | Covers |
|---|---|
| `tests/engines/backport/tst_backport_self.cpp` | The native readers on synthetic files built in memory: a fake-signed SELF unwraps to its ELF and SDK; program headers and a version segment that would inflate the output are refused; truncated and encrypted input is refused without crashing; an ELF without a param has no SDK. |
| `tests/app/tst_backport_engine.cpp` | The engine host. Always: scanner rules, preflight refusals, AMPR / PlayGo user-file checks, the settings round trip, worker failure paths. With `FW_BACKPORT_ENGINE` set: the engine's selftest and the protocol (progress, result, cancel and tree kill). With `FW_BACKPORT_E2E_GAME` as well: the game folder is copied into a temporary folder (under `FW_BACKPORT_E2E_COPY_DIR` when set) the first time an end-to-end test needs it, then a full backport of the copy with Apply off, a switch and an SDK rebuild, into temporary folders. The other tests never wait for the copy; too little free space for it skips the end-to-end tests, and a link in the dump fails them. |
| `tests/app/tst_backport_engine.cpp` (platforms) | The engine's folders per platform (XDG rules on Linux), the bundle path, the Linux unpack step on a made-up archive (links, exec bit, old folder removed, `.fw-engine-sha256` last), the standalone-program check (a copy of the test helper named like the engine, started through the shell), process names and ancestry, and cancel of a fake worker (`fw_test_helper --worker`) with a child of its own: the whole tree ends, also when it ignores SIGTERM (Linux, macOS). |
| `tests/app/tst_backport_dlc.cpp` | Add DLC's search on canned web pages and synthetic folders and ZIPs (IDs, param.json, dlc_emu.ini, DLC data folders, eboot.bin scan across reads, both sites, the merge and tick rules, offline and cancel), the `dlc` job keys and the file the (fake) worker reads, the fakelib job's `omit_appcontent` / `game_dir`, the title-package details, test6's wording for a site that does not list the game. MOCK. |
| `tests/app/tst_backport_page.cpp` | The page. |
| `tests/app/oneshot/tst_oneshot_app.cpp` | `backport.export` and the engine lock between the tab and queue jobs, with a stand-in worker (`fake_backport_engine.cpp`); see [`ONESHOT.md`](ONESHOT.md). MOCK. |
| `tests/app/tst_pagesb_backport.cpp` | The page's rules with a stand-in engine (a command script on Windows, a `/bin/sh` script elsewhere, speaking the worker protocol): one worker at a time, settings merging, the standalone program holding back every job, the Target SDK ceiling, Offline mode in the job, Add DLC from a backported folder to the `dlc` job, the destination check counting as busy, the dump check hand-over, the engine version texts, the SDK rebuild keys and the 0.3.5 result keys, "Allow a Target SDK above a game's own SDK" (off at start, the rows, `allow_sdk_raise` in both jobs, `sdk_raised_above_own` and the dump notes in the log; a canned `result.json` beside the stand-in gives a job its result). MOCK: never evidence of what the engine or a console does. |


Not tested here: anything on a PS5. Whether a console loads a backport is a property of the bundled
engine, not of this repository's code.
