# One Shot (`oneshot.run`, `backport.export`)

One Shot backports a game for the user's firmware with the bundled PS5 Backport engine and builds
the chosen format from the backported game, in one queue job. **The game folder is never changed**:
the engine runs with Apply off, and the build reads a staging tree of hard links.

| Part | Files | What it does |
|---|---|---|
| The page | `src/app/pages/OneShotPage.*` | The **One Shot** tab (sidebar key `oneshot`, icon `zap`, right after Backport). |
| The job | `src/engines/integration/OneShot.*` | `oneshot.run`: backport → stage → languages (beta) → build → verify. |
| The staging tree | `src/engines/integration/BackportStage.*` | The game as hard links with the backport ZIP laid over it. |
| The engine run | `src/app/backport/BackportJobs.*` | `backport.export`: one engine `backport` job (Apply off, ZIP) as a queue job. |
| The engine lock | `src/app/backport/EngineLock.*` | One engine worker at a time in the whole app. |
| Hard-link count | `src/core/FsLinks.*` (`hardLinkCount`) | For the tests and the log. |

## The job

    oneshot.run {game, targetSdk (4..13), format, output (folder), name?, proFix?, pssr2?, offline?,
                 bothFpkgGroups?, keepBackportZip? (true), keepLanguages? [codes]}

`format` is `exfat`, `ffpkg`, `ffpfsc`, `ffpfs`, `zstdimage` (the ZSTD image: `image.build.zstd`
with format exfat and a `.zstd` name), `zstdfolder` (a packed folder: `ampr.pack`) or `fpkg`.

Phases (`phases()` depends on the parameters):

1. **Backporting**: `backport.export` as a child job (the Smaller/ChildStage pattern: created
   through the factory, run inline on a `ChildStage` reporter). FPKG with `bothFpkgGroups` runs it
   twice: the chosen firmware and the other group's (SDK 4, or SDK 5 when 4.xx was chosen); the
   second run failing (for example the game's own SDK is below 5) is a warning, not a failure.
   The ZIP goes into the output folder when `keepBackportZip` (default; a later firmware change
   can reuse it) or into the job's temporary folder; ZIPs this run made are removed again when the
   job fails or is cancelled.
2. **Preparing the game** (images; FPKG only with language removal): the staging tree below.
3. **Removing languages** (beta, only with `keepLanguages`): `tools::scanLanguages` on the staged
   tree, then the items whose code is not kept are removed from the tree. Only links and copies
   go: the dump keeps every file, so no backup ZIP is written (unlike Make smaller). Refused when
   none of the kept languages is in the game.
4. **Building** and 5. **Verifying**: the format's build job reads the staged folder
   (`findGameRoot: false`, `replaceExisting: false`) with verification forced on and every
   "delete the source" and "overwrite" setting forced off; the user's other build settings apply
   as on the Build page. The child's own verification phase fills the Verifying stage
   (`BuildStage` in `OneShot.cpp`); "Done" only after it. FPKG: one stage "Building and checking
   the packages": `fpkg.backport {game, backport4xx?, backport5xx?, buildBase: true, output}` (a
   clean base package from the game folder, or from the language-stripped staging tree, and one
   small backport update package per firmware group, each verified by the publisher), with
   `fpkg.outputConflict` = keep both.

The staging tree is removed at the end whatever happened (`StageGuard`).

**Names.** Images and packed folders: the Build page's name (Settings › Build › Output name,
rendered by the page and sent as `name`; default the game folder's name) plus
` (backport N.xx)` and the extension: `Demon's Souls (backport 4.xx).exfat`; never over an existing
file or folder (`uniquePath`: `… (2).exfat`). FPKG packages are named by `fpkg.backport`
(`<TITLEID>-backport-4xx.pkg`, `-backport-5xxplus.pkg`, the base by its content ID; never
replacing a file).

**Nothing to backport.** An engine result `NO_CHANGE` (the game already runs on that firmware) is
not a failure: the game is built as it is from its own folder (FPKG: a plain `fpkg.build`), with a
warning, and the name carries no "(backport …)". The page refuses a firmware above the game's own
SDK before anything is queued (the engine would refuse it too: its Target SDK ceiling).

**validate()** (cheap, UI thread): the game folder has `sce_sys/param.json`; `targetSdk` 4..13;
the format is known; `output` is an absolute folder (or not there yet), writable, not inside the
game; `keepLanguages`, when given, is not empty; `backport.export` and the build kind are
registered; FPKG: the user's Sony Publishing Tools are found (`locatePublisher`).

## The staging tree (`BackportStage.h`)

The game folder is rebuilt from hard links to its files; a file the backport ZIP replaces is
**never linked**, its new version is written as a new file (`QIODevice::NewOnly`), so nothing is
ever written through a link. One wrapper folder around the ZIP's files is skipped, as
`fpkg::resolveBackportFolder` does for folders.

Where it goes (the first that works; a probe link is made and removed to find out):

1. a folder in the job's temporary folder (`ctx.tempDir`), when a hard link from the game can be
   made there (same drive, a file system with hard links: not exFAT or FAT32);
2. a work folder `.fw-stage-oneshot-<random>` in the output folder, when a link works there
   (tracked like the FPKG work folders: `fpkg::createTrackedWorkFolder`, so a crash leaves it to
   the sweep at the next start);
3. otherwise a **full copy** in the temporary folder, after `ensureFreeTempSpace`; the log, the
   job's warnings and the page's space note say so.

**Room is checked before the backport starts (5.5.0).** The engine run can take
many minutes, so `oneshot.run` adds up what the whole run will need (the
backport ZIP if it is kept, the staging tree, the image; excluded files left
out) and refuses at once when a drive has less, naming the drive and both
sizes. The part file a crashed run of the same output left behind is removed
first, so its room counts as free.

On Windows a read-only file is copied rather than linked: removing a link to it would need its
read-only attribute cleared, which is the original's (`removeTreeNoFollow` clears it when a remove
fails). A game with a symbolic link or junction inside is refused. Everything the tree holds is a
link, a copy or the backport's own file, so removing it (`removeTreeNoFollow`, never through a
link) leaves the dump exactly as it was, every file with one name again.

**Removing a link never changes the file (5.3.1).** `removeTreeNoFollow` used
to clear the read-only attribute of a file it could not remove and try again.
Through a hard link that attribute is the original's. A file with more than
one name is now removed by `removeHardLinkName` (Windows: a delete that ignores
the read-only attribute instead of clearing it, Windows 10 1809 and NTFS;
elsewhere `unlink`), or left where it is: nothing the names share is changed.

## `backport.export` and the engine lock

    backport.export {game, targetSdk (4..13), output (folder), proFix?, pssr2?, offline?}

One engine `backport` job with `{apply: false, zip: true, target_sdk, pro_fix, pssr2,
offline_mode?}` (offline only when asked, as the Backport tab sends it). The game is read as the
Backport tab reads it (`bp::readGame`): a folder that already carries backport files is refused,
and the worker's Target SDK ceiling (`bp::sdkCeiling`) is said before the run. The engine writes
into `<output>/.fw-stage-backport-<random>` (tracked work folder: `backport/` and `originals/`,
checked with the tab's destination check `bp::preflight`); its ZIP then takes its own name in
`output` (`renameWithoutCopying`, never over a file: `… (2).zip`) and the work folder goes, with
the engine's run details and its originals ZIP (the dump still has those files). Details:
`{zip, status, headline, targetSdk, titleId, title, version, gameSdk}`. FAILED is an
`ExternalToolFailed` error with the engine's headline; CANCELLED is a cancel.

**The game folder is checked after the engine ran (5.3.1).** Apply off is the
engine's promise, and the engine is another program. The job notes the names,
sizes and times of everything in the game folder before the worker starts and
compares them when it has ended, whatever its result. A difference fails the
job: "The backport engine changed the game folder although it was only to read
it (sce_sys\… was added). Nothing was built from it. Compare … with your own
copy of the dump before you use it again." One Shot then builds nothing. No
file is opened for this (two walks of the folder).

**Event loop.** `bp::Worker` needs one: the job runs a `QEventLoop` on its own queue thread, polls
`ctx.token` every 100 ms and calls `Worker::cancel()` (the host's own rules: "cancel" on stdin,
the process tree killed after 1.5 s while the engine stage runs).

**Registration.** The engine host lives in the app (`fw_app_lib`), so `backport.export` cannot be
an engine module's kind: `AppContext`'s constructor calls `bp::registerBackportJobs(m_factory)`
right after `registerAllModules()`, before the queue exists (a restored queue finds the kind).
`oneshot.run` is the integration module's and only names the kind; its `validate()` refuses
("not available in this build") where the app's kind is missing (engine-only test programs).

**The lock** (`EngineLock.h`): every engine worker job clears the engine's shared work folders, so
two workers of this app must never run at once. One process-wide lock with an owner id:

* the **Backport tab** takes it when it leaves Idle (its destination check, a run, a batch, a
  restore) and gives it back at Idle; its selftest takes it too. While a queue job holds it, the
  tab's actions that start a worker are refused with "The backport engine is busy with a job in
  the queue (…). Wait for it to finish, or cancel it on the Queue page.", the badge says "Engine
  in use by the queue", and a selftest that was due waits and starts when the lock is free;
* a **queue job** waits for it (cancellable; its row says "Waiting for the backport engine (the
  Backport tab)"): the tab's run ends by itself, and a second One Shot simply runs after the
  first. Waiting rather than failing was chosen because both holders always finish on their own,
  and a failed job would have to be started again by hand.

The standalone PS5 Backport GUI is not covered by the lock (another process): the job refuses
while it runs (`foreignEngineRunning()`), before and again after it waited for the lock.

## The tab

Game (drop zone / browse → card with title, ID, version, SDK; a wrapper folder with one game below
it resolves to that game), **Your console's firmware** (4.xx … 13.xx = Target SDK N; a warning
when it is above the game's own SDK), **Format** (the Build page's tiles and texts, PFS with its
Compressed / Uncompressed switch; FPKG shows whether the Sony Publishing Tools were found), **Save
to** (folder; the name it will get; the space note: links or a copy, about how much room, about how
long), **Options** (PS5 Pro GPU fix, PS5 Pro console (Pro FW 9.00+), Offline mode (skip PSN sign-in)
as the Backport tab names them; FPKG: Both backport packages (4.xx and 5.xx+); Keep the backport
ZIP (on); **Remove languages (beta)**, off at every start, with the beta note "Beta: removing
languages is still being tested … please report problems on GitHub." and the game's languages,
English kept by default). An information bar at the top says what will happen for the chosen
format (FPKG: a clean base package and a small backport package; install the base, then the
backport that fits the firmware). The primary button **Backport and build** queues the job and shows the job
monitor. Demo states for `--screenshot-pages`: `ready` (exFAT), `fpkg-beta` (FPKG, both packages,
languages on).

## Tests and evidence

| Test | Covers (all MOCK) |
|---|---|
| `tests/engines/integration/tst_oneshot.cpp` | The staging tree (links, overlay as new files, wrapper folder, originals byte-identical with link count 1 afterwards, copy fallback, a junction refused, read-only file copied on Windows, cancel half way, a tree with a link to a read-only file removed without touching the file); after every run the game folder's fingerprint (every name, each file's size, bytes, time, permissions and number of names, each folder's time) is the one taken before; staging in the output folder when no link works in the temporary folder (two drives), also cancelled; the copy fallback through the job; a build that fails after the staging (nothing left); cancel while languages are removed; `oneshot.run` with a stand-in `backport.export` job: exFAT, FFPKG and FFPFSC images, names, "(2)", ZIP kept or not, NO_CHANGE, language removal on the staged copy only, cancel in Backporting / Preparing / Building (nothing left), cancel while verifying (kept unverified), the refusals in `validate()`. |
| `tests/app/oneshot/tst_oneshot_app.cpp` | With a stand-in engine worker (`fake_backport_engine.cpp`, the worker protocol, a made-up ZIP, overlap detection) and the FPKG tests' stand-in publisher: the job file `backport.export` sends (Apply off, ZIP, options, offline only when asked), the ZIP and no work folder left, refusals (SDK ceiling, standalone program, engine failure), cancel; the engine lock both ways (a job holds it: the tab's selftest waits and Start Backport is refused; the tab runs: a job waits), no two workers ever overlapping; `oneshot.run` through the real queue for exFAT, FFPFSC and FPKG (base + both backport packages); "Both backport packages" with the second engine run failing (a warning; the chosen package and the base are made) and cancelled (the first run's ZIP goes again); FPKG with languages removed; an engine that writes into the game folder (caught); cancel while the engine works; the page's parameters per format, the beta option off by default and its note when on, a firmware above the game's SDK refused. |

**HARDWARE REQUIRED** (not tested here, for the owner): a real backport by the bundled engine
with Apply off on a real dump (the ZIP layout One Shot lays over the game is the engine's), the
images and packages One Shot builds starting on a console at the chosen firmware, the FPKG base +
backport package pair installing with Sony's real Publishing Tools on a console, language removal
on real games (beta), the hard-link staging on the user's real drives (NTFS same drive, exFAT USB
drives, network drives: the copy fallback), and the run time of a large game.
