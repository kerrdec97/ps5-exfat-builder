# exFAT Image Builder — native C++ architecture

The native rebuild of the PS5 exFAT Image Builder. C++20, Qt 6 (Widgets for
the UI, Core/Network/Concurrent for the backend), CMake + Ninja, MSVC 2022 on
Windows (release), GCC/Clang on Linux (development and CI tests). It replaced
the Python application of versions 1 to 4, which is no longer in the
repository.

## Decisions

| Decision | Choice | Why |
|---|---|---|
| GUI framework | **Qt 6 Widgets** + QSS + custom-painted widgets | Native text rendering, high-DPI, accessibility, tables/dialogs/file pickers, mature on Windows; QSS + `QStyle` painting reproduce the design system exactly. Dear ImGui was rejected: immediate-mode, no accessibility, reads as a developer tool. Qt Quick was rejected for now: heavier deployment and the design system has no motion to justify it. |
| Backend dependency | Qt Core only (no Widgets) | Clean UI/backend split; QProcess, JSON, file APIs and threads are shared by every engine and testable headless. |
| Error handling | `fw::Result<T>` / `fw::Status`, no exceptions across modules | Explicit failure paths; user message + technical detail separated. The queue catches stray exceptions as a last resort. |
| Concurrency | One worker thread per running job (dedicated `QThreadPool`); engines may use internal worker pools sized by `performance.workerThreads` | Disk-bound jobs run one at a time by default; CPU-bound stages (compression, hashing) scale with cores. |
| Cancellation | Cooperative `CancellationToken` with pause; process trees killed via Windows job objects (+ `taskkill /T`) / POSIX process groups | Audit H3/H4: nothing keeps running after cancel or close. |
| Outputs | Always `<final>.fw.part` then rename (`PartFile`); an existing output is replaced in one step (a read-only one loses its flag for the replace and gets it back on failure) | Audit H6, M2. |
| Settings | Schema declared by the consuming module; Settings page generated from the schema; immutable per-job snapshots with validated per-job overrides | "Every setting must be functional": no control without a consumer. |
| Tests | Qt Test executables, one per `tests/**/tst_*.cpp`, registered with CTest | Ships with Qt, no extra dependency. |
| Licence | Proprietary from 5.0.1 (Copyright © 2026 Deckerr97, all rights reserved; `packaging/LICENCE.txt`) | Third-party components keep their own licences (`packaging/THIRD_PARTY_NOTICES-native.md`). Owner's note: the PFS engine and the AMPR index (Lazy_MkPFS / MkPFS) and the fake-SELF reader (make_fself) are ports of GPL-3.0 code, and the zstd pack writer follows ps5-dump-forge (GPL-3.0-or-later); their authors' terms still apply to those parts. Other programs' behaviour is reimplemented, not copied. The published build bundles no Sony tools. |

## Layout

```
native/
  CMakeLists.txt            project, options, Qt/zlib discovery
  cmake/FwWarnings.cmake    fw_configure_target(), fw_add_module()
  cmake/AmprRuntime.cmake   the bundled ampr-emu-ng runtime (pinned by SHA-256)
  cmake/BackportEngine.cmake  the bundled PS5 Backport engine (pinned by SHA-256)
  src/
    core/                   fw_core     — Result, Cancellation, Progress, Log, Settings, Paths,
                                          FileUtil, PathSafety, ProcessRunner, Dependencies
    jobs/                   fw_jobs     — Job, JobFactory, JobQueue, JobHistory, ModuleContext
    engines/<name>/         fw_engine_<name> — one static library per feature module
      general/              app-wide settings (General, Performance, Storage, Verification, Logging, Advanced)
      gameinfo/             dump detection, param.json/param.sfo, metadata, covers, library scan, dump rename
      exfat/                native exFAT image writer/reader/verify/extract/edit
      pfs/                  PFS / FFPFSC compressed image builder/reader/verify (GPL port), AMPR index
      ufs2/                 FFPKG (UFS2) images (port of UFS2Tool newfs), reader/verify/extract/edit
      fpkg/                 FPKG packages through the user's Publishing Tools
      backport/             read-only helpers for the Backport page's game list (SELF reader, SDK table,
                                          metadata); backports are made by the bundled PS5 Backport engine
      ampr/                 zstd asset packs (write, read, unpack), LZ4 pack reader, the bundled runtime
      dlc/                  DLC packages through the user's fpkg-cli, dlc_emu INIs, key lookup
      tools/                Language Stripper, DLC-emu editor, problem reports
      integration/          cross-engine workflows: image.convert, image.compare (ImageFiles: read-only
                                          file access to any image or folder), FPKG image stagers, post-build upload
    connect/ps5/            fw_connect_ps5 — FTP, payload sender, kernel log, DPI/Y2JB, mount configs
    connect/update/         fw_connect_update — release check and verified download
    connect/notify/         fw_connect_notify — Discord webhook message when the queue finishes
    registration/           calls every module's registerModule()
    app/                    the Qt Widgets application (theme, widgets, pages, main.cpp)
      backport/             host of the bundled PS5 Backport engine (worker process, settings, ledger)
    onefile/                the single-file launcher (plain Win32) and its packer
  tests/
    support/                fw_test_support, fw_test_helper process
    core/                   core + queue tests
    engines/<name>/         module tests (tst_*.cpp)
    connect/<name>/         connection module tests, with the fake PS5
    app/                    UI tests (offscreen)
    onefile/                launcher and packer tests
  docs/                     architecture, UI, design, engine documents; records of the v5 rewrite
```

Every `src/engines/*/CMakeLists.txt` is a single `fw_add_module(<target> DEPENDS ...)`
line; sources are globbed, and the module adds itself to the app and the tests.
Nobody edits a shared source list. The only shared file is
`src/registration/Registration.cpp`, which already calls every planned module.

## Module contract

Each module exposes `void fw::<name>::registerModule(fw::ModuleContext&)` in
`Module.h` and registers:

1. **Settings** (`ctx.settings.add(SettingDef{...})`): key `<module>.<camelCase>`,
   the section it appears in, sentence-case label, a description that says what
   it does and when to change it, type/default/range/choices,
   `perJob` if a job may override it, `enabledWhenKey` for dependent settings,
   `dependencyId` if it needs a tool, `keptOnReset` for the user's own list
   that Reset section and Reset all leave (the Library page's folders). Legacy
   keys map with `addLegacyKey()`; a `folderList` setting is joined on import.
   The module must read every setting it declares.
2. **Dependency probes** (`ctx.dependencies.add(id, name, purpose, probe)`):
   a probe never downloads anything and returns status, version, path, detail
   and a user-facing `howToFix`.
3. **Job kinds** (`ctx.jobs.add(kind, displayName, creator)`): `creator` builds a
   job from JSON parameters (the same JSON `Job::parameters()` returns), so the
   queue can persist, restore and retry it.

## Job rules

* `validate()` is cheap (no tree walks) and runs on the UI thread.
* `run()` runs on a worker thread: declare `phases()`, call
  `ctx.progress->beginPhase(i, totalBytes, totalFiles)`, `advance()` from any
  thread, `ctx.token.checkpoint()` at least every 4 MiB / 100 files, log through
  `ctx.log` (`info` for milestones, `debug` for command lines and timings).
* Progress: give the phases their relative cost in `phaseWeights()` (declared
  before the job runs, so a ZIP step is measured with them; a job whose stages
  depend on its settings also overrides `phaseWeights(const SettingsValues&)`,
  which the queue calls with the job's settings, so a stage a setting leaves
  out takes no share, and a job that runs another passes it that job's
  settings), a total of 0 only
  for a stage that really cannot be measured, one `beginPhase` per stage with
  the total of all its work (a phase entered again continues from where it
  stood; work inside a phase that is not a phase of its own is a `beginStep`),
  and never run another job on your own reporter (map it onto one of your
  phases, as BackportUpdate's `StageProgress` does; a stage that maps another
  job's whole bar onto units of its own shows that job's counts with
  `showFiguresOf()`, and a sink that forwards reports drops one whose
  `sequence` is older than the last it forwarded).
* Check free space (`ensureFreeSpace`) with the `storage.freeSpaceMarginMiB`
  reserve before writing.
* Write outputs through `PartFile`; never delete or overwrite user data that the
  job did not create; never delete a source unless verification passed.
  `PartFile` writes `<final>.fw.part`, a name only this app uses, so the
  leftover of an interrupted run is known as its own and removed when the
  output is written again (make the `PartFile` before `ensureFreeSpace`, so the
  check counts that space as free); a file called `<final>.part` (the user's,
  or an older version's) is never touched. A name with no room for the suffix
  within 255 characters gets a shortened working name of its own
  (`PartFile::partPathFor`). An extractor must not write a file whose working
  name another extracted file has (rename or refuse it first). It replaces an existing output in one
  step (its name is never empty) and never sets one aside; open its
  `partPath()` with `QIODevice::NewOnly`. `commitOrKeep()` errors are never
  `IoError`, so the queue does not retry a job whose work was saved under
  another name.
  Rename finished work with `renameWithoutCopying()`, never `QFile::rename()`,
  which copies a file it cannot rename, under the new name and uncancellably;
  a finished file whose temporary name the caller chose (FTP downloads) takes
  its name with `commitFinishedFile()`, `PartFile::commit()`'s rules. Over an
  existing file use `replaceWithoutCopying()`. A page checks
  `JobQueue::isPathInUse()` before it renames a file a job may have open.
* Verification result goes in `JobOutcome::verification`; `Failed` makes the job
  fail. "Done" is only shown after verification (audit M1).
* A cancel while finished work is being verified finalises it as with
  verification off: `Verification::Skipped` ("Verification was cancelled, so …
  not verified.", `details.verificationCancelled`), and the queue records
  Succeeded. A mismatch found before the cancel still fails: the verifiers then
  return their partial report, flagged `cancelled`, instead of only
  `Error::cancelled()`. The job asks `ctx.token.keepFinishedWork()` before it
  keeps anything: closing the app (`JobQueue::shutdown()` calls
  `CancellationSource::shutdown()`) is no Cancel the user chose, so it says no,
  and the job ends as cancelled, removing its `.part` and leaving what it was
  to replace (the job comes back as Interrupted). The short checks a kept
  result still gets (structure, names and sizes) run on
  `ctx.token.untilShutdown()`, which closing the app stops too. After a yes an
  error the job returns (the kept work could not take its name and was saved
  as "(new)") is the job's own: the queue reports it as Failed with its text
  instead of turning it into "Cancelled". Not yet the FPKG build
  (`FpkgBuilder.cpp`): its package is in place, header checked, before
  img_verify runs, and it does not ask `keepFinishedWork()`. A cancel during
  img_verify, closing the app included, keeps the new package unverified and
  puts back the package it was to replace ("Overwrite"); an error img_verify
  printed before the cancel still counts.
* A failure that saved the finished work under another name (`<name> (new)`,
  `<folder>.new`, a kept package) is not an `IoError`: the queue retries
  `IoError`, `ExternalToolFailed` and `Timeout` (`general.autoRetryCount`),
  which would only do the work again into another copy.
* Use `ctx.tempDir` (private, removed by the queue) for intermediate files.
* A job that writes one file or folder names it in `Job::outputFile()`: the
  queue refuses a second job for the same output while one waits or runs.
  `Job::autoRetry()` says no for a job that must not run again by itself.
* `VerificationFailed` is never a cancel: a job that finds damage and is
  cancelled in the same moment fails.

### Which job starts (`JobQueue::schedule`)

`performance.maxConcurrentJobs` (default one) is the number of jobs at the
same time. With more than one, a waiting job is passed over, and says why
(`JobRecord::waitsFor`, shown in the Queue), while a running one

* uses the same file, game or output folder (`SameFiles`, `busyPaths()`);
* uses the same hard disk (`SameDrive`, `performance.jobsPerDrive`, default one
  per hard disk). Two jobs on one hard disk take longer than one after the
  other, because the heads go back and forth. SSDs are not limited. An external
  drive that does not say what it is counts as a hard disk. A paused job does
  not hold its disk;
* needs room the drive does not have for both (`Space`): what the running job
  has yet to write is subtracted before a job starts, so a job waits instead of
  failing with a full drive hours later. It waits only when it would fit once
  that job has ended.

What kind a drive is, is asked on a worker thread (a sleeping USB disk takes
seconds to answer); the queue goes on without it and looks again when the
answer is there. Later jobs may overtake a waiting one.

Also: `retryFailed()` runs every failed or interrupted job again,
`moveToFront()` / `moveToEnd()` / `removeWaiting()` sort the queue, and
`performance.keepComputerAwake` covers a set start time and a retry that is
due. A `queue.json` that cannot be opened at the start is not replaced: it is
read later and its jobs are added. The history file survives a torn last line.
A temporary folder left by a crash is removed at the next start when its marker
names a process of this computer and user that no longer runs; one from
another computer (a shared folder) is left alone.

### Converting without a temporary copy

`image.convert` hands the source image's files to the builder one after the
other (`integration/ImageFeed`, `archive::GameFeed`, build parameter
`"fromImage": true`), the way a ZIP is streamed. The game is not unpacked to
the drive first: a conversion needs no temporary space and writes the game
once. The new image is then compared with the source, which is read a second
time (`archive::SecondReading`) so that a mistake in the first reading is
noticed. Images it cannot hand over that way are unpacked first as before, and
the log says why (`imageFeedProblem()`): names that differ only in case, names
Windows cannot store, and `.ffpfs` with per-file compression. A damaged image
is refused as a source.

### Reading back from the drive

A file that was just written is still in the system's memory, so reading it
back proves what was written and not what the drive stored.
`general::readBackFromDrive()` makes the system forget the image first
(`core/FileCache`: an unbuffered open on Windows, `posix_fadvise` on Linux,
`msync` with `MS_INVALIDATE` on macOS), by the setting `verification.readFromDrive`:
on USB and other external drives (default), always, or never. On Windows it
works only while nobody else has the file open, so a conversion closes its
source before it reads it again (`readSourceFromDrive()`).

### What a check proves

| Image | Without the game folder | With it |
|---|---|---|
| exFAT, FFPKG, plain `.ffpfs`, `.zstd` image | the structure, and that every file can be read. These formats hold no checksums of file contents, and the app says so | every byte |
| `.ffpfsc` | the same, and every compressed block is decoded (zlib checksum) | every byte |
| a packed game inside (zstd packs) | its packs are unpacked too (`general/PackedGames`); compressed chunks carry a checksum, raw ones do not | every byte |
| any image with its `.sha256` | that the file is the one that was built | — |

An image that is shorter than its own tables say is a failed check, and no
source for a conversion. Clusters that belong to no file fail a check of an
exFAT image without its folder (the folder that listed them may be gone); for
an image just unwrapped from a container that was verified they are a warning.

### Image fingerprint

`engines/general/Fingerprint.h`. With `verification.writeFingerprint` on (off
by default: the image is read once more), a job that gives an image its final
name writes `<image name>.sha256` beside it: the image's SHA-256 in the form
`sha256sum` writes and checks (`<hash> *<name>`, LF), below comment lines that
say this app wrote it and give the image's size and date. A build's
verification says the image holds the game's files; the fingerprint says the
file is still that file after a copy, an upload or a year on a drive, which
exFAT in particular cannot say for file data.

* Build jobs (`image.exfat.build`, `image.ffpkg.build`, `image.pfs.build`,
  the same-format unpack of `image.convert`, and through them One Shot, Make
  smaller, Convert and the builds with zstd packs) call
  `writeFingerprintAfterBuild()` as their last step. It never fails the job:
  cancelled or not writable is a warning of the outcome. A fingerprint this
  app wrote for the image that was replaced is removed first, with the
  setting off too.
* Edit jobs call `refreshFingerprintAfterEdit()`: this app's fingerprint is
  written again (setting on) or removed (off). An edit never creates one.
* A conversion that deletes its verified source image
  (`pfs.deleteSourceAfterConvert`) removes this app's fingerprint of that
  image with it (`removeFingerprintOfDeletedImage()`).
* Verify jobs call `checkFingerprint()` after their own checks passed,
  whenever the file is there, whatever the setting and whoever wrote it
  (`sha256sum`'s and BSD's forms and a bare hash are read). Another size is
  said without reading the image; another hash is a failed verification
  whose text depends on whether the image's date still is the recorded one
  (bytes changed under an unchanged date: damage) or not (changed or damaged;
  "if you changed it on purpose, delete the file"). A file that holds no
  SHA-256 is a warning.
* A `.sha256` this app did not write (no marker line) is the user's file: it
  is read, never replaced or removed. A build that would have written one
  says in a warning that it did not.

Both steps report inside the running phase (`beginStep`: "Writing
fingerprint", "Checking fingerprint"), so no job's phase list changed.
FPKG packages are not covered: `fpkg.computeSha256` already notes a
package's SHA-256 in the job's result.

## UI rules

* The UI never blocks: anything that touches the disk or a tool goes through the
  queue or `QtConcurrent::run` with results posted back via queued signals.
* Pages read services from `AppContext` (settings store, queue, history,
  dependencies, log buffer).
* All look-and-feel comes from the design system (`docs/DESIGN_V5.md`):
  tokens in one place, QSS generated from tokens, custom widgets for the rest.

## Dependencies by module

| Target | Qt modules | Why |
|---|---|---|
| core, jobs, most engines | Core, Concurrent (+ zlib) | — |
| gameinfo | + Gui (QImage only) | cover normalisation; no widgets, no GUI application object |
| connect/ps5 | + Network, Sql | sockets; SQLite edits of the console's app.db/appinfo.db (ships `sqldrivers/qsqlite.dll`) |
| connect/update | + Network | HTTPS to GitHub |
| connect/notify | + Network | HTTPS POST to a Discord webhook |
| app | + Gui, Widgets, Svg, Network | the interface |

Qt sockets only work on threads Qt started (the queue's `QThreadPool`,
`QThread`, `QtConcurrent`); never use them from `std::thread`.

## Archives as build sources

`core/ArchiveSource.h`: a build job's `source` may be a `.zip`, `.7z` or `.rar` of a dump (the first bytes decide
the reader, not the name). `validate()` lists the archive (nothing is unpacked) and checks it holds exactly one
game. The exFAT, FFPKG and uncompressed PFS builds then **stream** the archive (GitHub #37, `core/ArchiveStream.h`): the image is
planned from the list alone (`listArchiveGame`), its metadata written, and one pass through the archive writes every
file's bytes where the plan put them, checksums verified while decoded and each file digested for the read-back
verification; nothing of the game is written to disk outside the image, and the image is byte for byte the one the
unpacked folder gives (`engines/EXFAT.md`, *Building from an archive*, which has the table of every build). An
`.ffpfsc` streams from a ZIP; zstd-pack and packed-folder builds feed the packer in one pass (`visitGameFiles`,
`ampr::packGameFromArchive`; from a 7z or RAR through a spool of compressed chunks in the temp folder). An `.ffpfsc`
from a 7z or RAR, per-file PFS compression, an archive of a packed game and FPKG still unpack first (the log says
which and why): `run()` unpacks only the game into `<tempDir>/zip-source`
in one pass, after a free-space check from the listed sizes, with every checksum verified and file times kept, then
builds from that folder. ZIP uses the app's own reader
(`core/Zip.*`); 7z and RAR use libarchive 3.8.11 with liblzma 5.8.4 (`core/ArchiveReader.*`,
`cmake/ArchiveLibs.cmake`: only the 7z, RAR and RAR5 readers are compiled, with the hand-written configuration in
`cmake/libarchive/`, so the app's configure runs no libarchive platform checks). A 7z or RAR list is kept while the
file is unchanged; `param.json` is read from it only within a budget (256 MiB, 5 s), else the game is shown without
it. Refused, each with one sentence: password-protected archives, solid RAR 4, RAR 5 dictionaries over 64 MiB,
unsupported methods (named), a later part of a multi-part RAR (the first part is named) or a missing part, damaged or
cut-short archives (the entry is named), unsafe or Windows-unstorable names, names that differ only in case (the game
folder's own name may come in several spellings), a file next to `<its name>.fw.part` (files are written as
`.fw.part` first), paths over 32,767 characters, more than 2,000,000 entries, a 7z list of files over 64 MiB, a file larger than
listed. The name rules are the same for ZIP, 7z and RAR (`checkExtractable`, which costs each name its length), and
nothing is unpacked over a file that is there already. Links are counted and never created.
Tests: `tests/core/tst_archive_source.cpp` (7z made with libarchive's writer, linked into that test only; fixtures in
`tests/data/archives` made by hand with 7-Zip, see `make_archive_fixtures.py`; RAR from libarchive's own samples).

## Testing switches

`FW_DATA_DIR` isolates the app's own data (tests, CI). The Backport page also
uses the files of the bundled PS5 Backport engine, which `D97BETA_CONFIG_DIR`
and `D97BETA_DATA_DIR` move; CTest points both into the build folder, and a
test that shows the page sets them to its own temporary folders. `FW_OFFLINE=1` stops the
silent update check and the Discord webhook (set for every test and CI run). `power::perform` (sleep, shut down…
after the queue) never acts in a test program (`tst_*`) or with `FW_NO_POWER_ACTIONS` set, which CTest sets for
every test; tests install `power::setPerformHook` to see what would have happened. Test programs find the bundled
ampr-emu-ng runtime next to themselves (`<tests>/engines/ampr-emu-ng/libSceAmpr.sprx`, copied by the build, as the
app looks for it), so they also run outside CTest; `FW_AMPR_RUNTIME` names another file. The benchmarks
(tst_exfat_bench, tst_pfs_benchmark, the UFS2 benchmark, tst_zstd_games) run with the Performance settings that
`FW_BENCH_MODE` (`lowImpact`, `balanced`, `maximum`), `FW_BENCH_THREADS` (`performance.workerThreads`, 0 = from the
mode) and `FW_BENCH_BUFFER_MIB` (`performance.ioBufferMiB`) give (`tests/engines/BenchSettings.h`; unset: the app's
defaults); `FW_PFS_BENCH_SINGLE=0` leaves the PFS benchmark's one-thread build out (`docs/PERFORMANCE.md` has the
sizes and the rest). Module tests link only their own module (`tests/engines/<m>/`, `tests/connect/<m>/`); helper
executables come from a module's `tests/.../extra.cmake`.

## Data locations

`Paths`: settings, history and queue in `%APPDATA%\kerrdec97\exFAT Image Builder Farewell`;
logs, temp and caches in `%LOCALAPPDATA%\...`; portable mode with
`portable.txt` next to the exe (`<exe>\data`); `FW_DATA_DIR` overrides both
(tests, CI). Stale `fw-*` temp folders older than a day are removed at start;
in a temporary folder the user chose, only job folders that carry the app's
marker are removed. A folder whose marker names a process that still runs (a
job of this or of another copy of the app that shares the temporary folder)
is never removed, by that sweep or by Settings › Storage › Clear.

## Command line

`exFAT Image Builder.exe [--self-test] [--screenshot-pages <dir>] [--quit-after <ms>] [--version]`
— `--self-test` prints a JSON dependency/settings report; `--screenshot-pages`
renders every page to PNG (CI evidence); `--quit-after` for launch smoke tests.

## See also

`AGENTS.md` at the repository root (build, test and agent rules),
`REPOSITORY_MAP.md`, `TESTING.md`, `TROUBLESHOOTING.md`, `DEPENDENCIES.md`,
`RELEASE_CHECKLIST.md`.
