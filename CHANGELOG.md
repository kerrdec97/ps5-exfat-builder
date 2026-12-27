# Changelog

All notable changes to exFAT Image Builder. Newest first.

## [5.5.0] - 2026-12-27

Speed, checks that notice more, a queue whose jobs do not get in each other's
way, and clearer pages. **The bytes of every image the app builds are the same
as before** (the golden images of every format are unchanged), with one
exception: a Windows shortcut (`.lnk`) inside a game folder is now packed as
the file it is in PFS images and packed folders, as exFAT and FFPKG always did.
Contains everything of 5.4.0, which was not released on its own.

### Faster

Whole jobs, checks included, on one PC (Ryzen 7 7800X3D, NVMe SSD, Windows 11
with Defender; 2 GiB synthetic game in 6,000 files; default settings):

| Job | 5.4.0 | 5.5.0 |
|---|---|---|
| Build exFAT, game just copied to the drive | 20.5 s | 4.5 s |
| Build FFPFSC (level 9, the default), game just copied | 29.2 s | 5.9 s |
| Build FFPFSC again, files read before | 10.5 s | 3.2 s |
| Build exFAT with its `.sha256` file | 16.4 s | 3.6 s |
| Convert FFPKG to exFAT | 31.4 s | 4.4 s |
| Convert exFAT to FFPFSC | 8.7 s | 3.3 s |
| Extract FFPKG | 25.6 s | 3.3 s |
| Extract FFPFSC | 6.4 s | 2.8 s |
| Build exFAT from a ZIP | 7.1 s | 3.9 s |

Not faster: a plain exFAT build of files the PC has read before (1.8 s, the SSD
is the limit), extracting exFAT, packing zstd and reading 7z. On a USB hard disk
comparing takes less than half the time and extracting about two thirds, while
a **build takes longer than before** (43 s instead of 31 s for 768 MiB): the
image is now really read back from the disk (see Checks below). All numbers:
`native/docs/PERFORMANCE.md`.

* Source files are opened ahead of the writer, several at a time, on SSDs
  (`core/FileReadAhead`): the virus scanner's 3 to 4 ms per new file are no
  longer waited for one after the other. A hard disk, a network folder or a
  drive that does not say what it is still gets one reader, in image order.
* FFPFSC: a compressor of our own for the one block size the format has
  (`BlockDeflate`), an altered version of zlib's own code that writes the same
  bytes as zlib at every level. Blocks are decoded by several threads.
* exFAT: small files are written in 4 MiB blocks and read together with their
  neighbours.
* Conversions no longer unpack the game to a temporary folder: the files go
  from one image into the other, and both are then compared. No temporary
  space is needed and the game is written once.
* FFPKG and PFS images are checked and extracted several files at a time on
  SSDs; "Extract several files at the same time" is now Automatic, Always or
  Never (a stored choice is kept). ZIP entries are unpacked ahead on up to four
  threads. SHA-256 uses the processor's own instructions.
* `tst_pipeline_bench` measures whole jobs, so two builds can be compared.

### Checks

* **A cut-off `.ffpfs` or `.ffpfsc` fails Verify** and is no source for a
  conversion or a package; before, the missing part was read as zeros with a
  warning. A plain extraction still saves what is there and says so.
* **An exFAT folder whose list was wiped is noticed**: entries behind the end of
  a list, and clusters in use that belong to no file, fail a check on its own.
  Such an image is not extracted or converted either, and is no source for a
  smaller image or a package: the folder would come out empty and "verified".
* A cut-off container around an `.exfat` or `.ffpkg` file is refused as a source
  like any other cut-off image, also when the files are unpacked first.
* A PFS build that keeps the game's own `ampr_emu.index` (the default, as
  Lazy_MkPFS does) says so when that index no longer lists the game's files, for
  example after a backport added libraries. What counts is the list of files:
  another tool's index of the same files is not called out of date. exFAT and
  FFPKG builds write a current index, as before.
* A container around a damaged `.exfat` converts the same way whatever the
  build settings are: with a warning about the image inside. Before, the route
  that unpacks first (per-file compression on) refused what the other accepted.
* **An extraction that was cut short while it checked its files can be run
  again.** If the app was ended (a crash, a power cut) while an `.exfat`
  extraction read its files back, the next try refused the half-made folder as
  "already exists". It is now known as the app's own and replaced, as it already
  was at any earlier moment and for the other formats.
* Extracting a PFS image into a folder that already has files: a file called
  like another file's working name (`b.bin.fw.part` beside `b.bin`) gets a free
  name instead of failing the job or being lost.
* A damaged exFAT image, or one with an interrupted edit, is refused as the
  source of a conversion, a smaller image or a package. Before, the files that
  could not be read were left out.
* **Verify unpacks the zstd and LZ4 packs of a packed game**, so damage inside
  them is found.
* "Verified" says what it means: exFAT, FFPKG and plain `.ffpfs` hold no
  checksums of file contents, and Image tools says so and what proves the rest.
* **Read back from the drive itself** (Settings › Verification): a new image is
  dropped from the computer's memory before it is read back, on USB and other
  external drives by default. A stick that stores rubbish is now noticed.
* A ZIP that holds more files than its header counts is read whole or refused,
  never silently shortened; links in a ZIP are left out and counted.
* A full drive is reported as a full drive by every format and is not retried.
  That now holds for the last places that still said "could not write": the
  extraction of an `.ffpfs` or `.ffpfsc`, the image taken out of a container and
  the working file of a zstd pack. It is checked on a small drive that is
  really filled under each running job (`tst_disk_full`): the job says that
  the drive is full, leaves nothing behind, the source is as it was, and the
  next try with room ends verified.
* An edit that changes files behind an `ampr_emu.index` says the index is old.
* The undo journal of an interrupted edit is never thrown away because another
  program held the image.
* "Make smaller" can no longer be pointed at its own source by a name that
  differs only in upper and lower case.

### Queue

* Two jobs that would save to the same file: the second is refused with the
  reason. Two copies of one game from the Library get two names. Before, the
  second image replaced the first.
* With several jobs at a time, one job per hard disk (new setting "Jobs on the
  same hard disk"), and a job that fits only once another has finished waits for
  it instead of filling the drive. The row says what it waits for.
* Retry all that failed, Run next, Move to the end, Remove all waiting jobs, and
  the time left for the whole queue. "Retry all" leaves out a job that may
  already have changed something on the console (a payload that was sent) and
  names it; Retry on its own row still runs it.
* The room that running jobs still need is counted more carefully: a job that
  asks twice keeps what it asked for first, what the drive lost is not taken off
  every job, and a job that has ended does not make the others look further
  along than they are. Two jobs that ask at the same moment cannot both be given
  the same room. A job that has written everything and only verifies keeps no
  other job waiting.
* Pausing the queue also holds a job that was started by hand and still waits
  for its turn. Retry pressed twice (row, message, Home) adds one job, not two;
  once that job has ended too, Run again runs it again.
* A drive that fills up at the moment an image is given its size is reported as
  a full drive (before: "Could not set the image size" with "Unknown error").
* A job that runs is saved as running, so a crash brings it back as interrupted.
  A saved queue that cannot be opened is not overwritten. A crashed job's
  temporary folder is removed at the next start instead of a day later.
* What already changed something on the console (a payload, an install) is not
  repeated by itself. Closing with a timed start or a retry pending asks first.
  The computer stays awake for both. Update checks take no place from builds.

### Command line

* `--version` started from a script (its output redirected) prints the version
  and ends. Before, it also showed a message and waited for a click, so a script
  never got past it. Started from the desktop it shows the message as before.
  `--help`, `--help-all` and a wrong option are answered in the output too.

### Pages

* One Shot, Extract and Convert say what is free on the drive and what the
  result needs. **One Shot refuses at once what cannot fit**, not after the
  backport. A folder that holds several games offers them to choose from.
* "Send to PS5…" on a finished image and in the Library; a file of the same name
  on the console is asked about first.
* Cancel says what happens to the unfinished file. Folder settings show the
  folder that is used. Whole first sentences instead of cut ones. Buttons wrap
  instead of being cut off. DLC says above the list that fpkg-cli is missing.
* The four actions of Image tools show their whole text in every language: it
  takes a second line where it needs one. So do the texts in a drop zone, and
  what Settings › Tools says about a tool that is not there. "Cover art cache"
  in Settings › Storage shows the folder it uses instead of "Not set".
* All new texts in 42 languages. In Arabic, Persian, Hebrew and Urdu, a sign stays
  at its Latin name: "ShadowMount+" and ".zstd", no longer "+ShadowMount" and
  "zstd.".

### Linux and macOS

* The request to keep the computer awake no longer holds up the window: each
  change of the queue started a helper program and waited up to 0.3 s for its
  answer. A system that refuses is asked again after ten minutes.

Tests: `tst_queue_rules`, `tst_fast_io`, `tst_convert_stream`, `tst_pfs_deflate`
and `tst_pipeline_bench` are new. The whole suite passes on Windows, Linux and macOS
(Apple silicon and Intel). Nothing here has been tried on a console by the tests
(HARDWARE REQUIRED).

## [5.4.0] - released as part of 5.5.0

The Backport tab is brought level with PS5 Backport GUI 0.3.6-test9. No
change to the bytes of any image or package the app builds itself; backports
come from the newer engine.

Changed: the bundled engine is 0.3.6-test9 (`3e08eda5-29ef078fd3`) on
Windows, Linux and macOS. 0.3.5-test8, test7 and test5 stay selectable
(`FW_BACKPORT_ENGINE_VERSION`).

Changed: the Backport tab offers the choices of the standalone window and no
others. Options has Target SDK, Apply, PS5 Pro console and Offline mode; the
PS5 Pro GPU fix (it was "PS5 Pro fix") and "Allow a Target SDK above a
game's own SDK" are under Backport settings › Troubleshooting. A More tools
button holds the tools for a ZIP or folder you pick, the checks and the crash
explanation; a game's menu shows only what can be done with that game now.
Removed: "Make a package…" and "Package as an installable update (FPKG)…",
which the standalone window does not have. Update packages are made under
Build image › FPKG › Backport.

New: checks before a build. Every ticked dump is checked for files that are
cut off, empty or still encrypted; a dump that cannot be built is named in
seconds and the others go on. The engine compares every function a game
imports with each firmware: when one is missing it asks before anything is
patched (Skip this game, Build all, Build anyway). Both checks also run on
their own, without a build (`BackportDumpCheck.*`, `BackportImportCheck.*`).

New: Your console. With its firmware set, the tab says which Target SDK
builds load on it, asks before a build that would not, and reads the import
check for that firmware (`BackportConsoleFw.*`). Several consoles can be kept.

New: game packages (.pkg, fake packages) as a source, read with your own
fpkg-cli; the one chosen under Settings › Tools is used when the tab has none.
"Also make an installable update package" is off by default. Not tested on a
console.

New: Add DLC reads a `dlc_emu.ini` you made ("Read a dlc_emu.ini…") and keeps
the settings and entitlement keys an existing one has. The crash explanation
picks the game that crashed in a log of several, also explains refused starts,
kernel stops and save-data errors, and says how sure it is.

New: the time left of a run, a line of counts at its end, "Copy this session's
results (text)", and Skipped as a state of its own. An apply that was stopped
half-way is offered for restore at the end of the run, not only at the next
start. Export logs says what the ZIP will hold before it is written, and
network addresses and other accounts' folders are replaced in it.

Changed: a damaged PS5 Backport `settings.json` is kept as
`settings.json.damaged-<time>` and a new one is written, as the standalone
program does; before, nothing was saved until the file was deleted by hand.

Fixed (GitHub #102): Build image › FPKG › Backport refused a game that is a
dump with "Choose the base package (.pkg)". Without a base package the job now
builds it from the game folder, then the update against it. The version
counted up from a base package goes when that package is cleared. Test
`tst_build_page` (`backportUpdatesSubmitBackportJobs`).

Fixed: a dialog is as wide as its row of buttons needs. Three buttons with
long texts, as in a German question, were cut off at both ends. A note that
had once been narrow no longer keeps the space it needed then.

Fixed: in the Balanced performance mode, an app that was started at a
low disk priority went up to normal after its first job. It keeps the priority
it was started with. Test `tst_workload` (`aLowDiskPriorityIsNotRaised`).

Fixed: Windows' own Explorer is started by its full path.

Tests: `tst_backport_dumpcheck`, `tst_backport_imports` and
`tst_backport_core536` are new; `tst_pagesb_backport` has the parity test of
the tab's choices. All of them are MOCK: nothing in this release has been
tried on a console by the tests.

## [5.3.2] - 2026-12-14

A fix release for FPKG verification: two false alarms from `img_verify`.
No change to the bytes of any package or image the app builds.

Fixed: an FPKG build of a backported game that kept its VRR flag ended as
"img_verify reported a problem … check it before use". `img_verify` says
"Required System Software version < 05.00 (VRR flag requirement)" for it: a
rule for store submissions (`param.json` has the VRR flag and requires a
firmware below 5.00), not a fault in the package. The message is now counted
on its own, the build stays verified, and the result says in plain words
what it means. Any other message is still reported. Found in a user's 5.3.1
log (Marvel's Spider-Man: Miles Morales, 8 December 2026). Whether a console
minds the flag is untested. `engines/fpkg/PubCmd.*`, `FpkgBuilder.cpp`;
tests `tst_fpkg_rules` (`imgVerifyVrrFirmwareRuleIsNoProblem`) and
`tst_fpkg_build` (`verifyVrrFirmwareRuleIsExplained`).

Fixed: verifying an FPKG package on its own (the `fpkg.verify` job) reported
every package built from a dump as failed, because `img_verify` always
complains about fake-signed executables there, and named the first three of
those as the reason. The job now sorts the messages as a build does: the
ones every dump package gets (and the VRR rule above) are no failure, with
the SDK version 0 warning when the package carries 0; anything else fails
the check and the result names that problem. Test
`verifyJobSortsImgVerifyMessages`.

## [5.3.1] - 2026-12-05

A correctness and polish release with three small additions: no new formats,
no change to the bytes of any image the app builds (the golden and reference
tests are unchanged).

New: image fingerprint. With Settings › Verification › "Write a fingerprint
file beside each image" (`verification.writeFingerprint`, off by default:
the image is read once more) an exFAT, FFPKG or PFS build writes
`<image name>.sha256` beside the image, in the form `sha256sum` writes and
checks, with the image's size and date in comment lines. Every Verify job
compares an image with the fingerprint beside it, whoever wrote it: another
size or hash is a failed verification, and the text says whether the bytes
changed under an unchanged date (damage on a drive or in a copy) or the file
was changed later. This is the check a build's verification cannot be: is
the file still what was built, after a copy, an upload or a year on a drive.
exFAT has no checksum of file data, so nothing else could tell. Edits write
this app's fingerprint again or remove it; a `.sha256` the app did not write
is read and never replaced. `engines/general/Fingerprint.*`,
`ARCHITECTURE.md` "Image fingerprint", test program `tst_image_fingerprint`.

New: "Which format do I need?" on the Format card of Build image and One
Shot. A sheet asks how the game will be used on the console (mount an image,
install a package, copy a folder, Kraken Mount MOD) and, for a mounted
image, what matters most (quickest build, smallest file, opens on a PC too),
names the format that fits and says why; "Use this format" selects the tile
and nothing else. The answers restate what the pages already say about each
format and nothing more (`FormatHelperSheet`).

New: Queue › "Start later". The waiting jobs start at a time of day (today,
or tomorrow when that time has passed) instead of at a press on Start queue,
for a list set up in the evening. It uses the queue's own hold, so Start
queue before the time simply starts the list; the time is kept in memory
only, and the clock is read every second, so a computer that slept through
the time starts the list when it wakes (`app/services/QueueSchedule`).

Image writers. A sweep that changed one byte of a finished image at a time
showed that full verification let damage through wherever no reader looks:
about half of the non-zero metadata bytes of an FFPKG and three quarters of
an `.ffpfs`. FFPKG builds and edits now read back every region the writer
wrote apart from file data and compare it with the plan; PFS builds note the
SHA-256 of everything in front of the first file as written and read it back
first in the Verifying stage. Both run with verification off too; a
difference is a failed verification and nothing is saved. New test program
`tst_writer_edges` (sizes on every cluster and block boundary, the UFS2
double-indirect boundary, 255-unit and Unicode names, deep paths, 3,000
entries in a folder, ZIP and 7z sources, two damage sweeps, and on Linux a
build whose writes fail part-way, as on a drive that fills up: an error, no
image and no unfinished file left). The edge cases found no writer bug.

One Shot. After the engine ran with Apply off, the job compares the names,
sizes and times of everything in the game folder with what it noted before:
an engine that wrote into the game fails the job, and nothing is built from
the changed folder. Removing a staging tree no longer clears the read-only
attribute of a hard-linked file (the attribute is the original's). A failed
verification no longer lists the backport ZIPs it removes among the outputs.

Performance modes. Low impact and Balanced now lower the CPU and disk
priority of every thread of an image build, a packed folder and an FPKG
build (`core/WorkLoad`: Windows background mode or below-normal with low
disk priority, Linux nice 19 / 10 with the idle disk class, macOS QoS with
throttled disk). Until now a mode changed only the thread count of the
image engines, and nothing for exFAT and FFPKG writing. Measured on Windows:
a Low impact thread sharing one core with a normal one gets under 1 % of it.
On Linux the disk class acts only under the BFQ scheduler. See
`native/docs/PERFORMANCE.md`.

Convert. A conversion that repacks (for example FFPKG to exFAT) unpacks the
image first; where the PC's drive cannot keep a name (two names that differ
only in upper/lower case on Windows and macOS) the files were renamed and a
"Verified" image was built from them. It now stops, writes nothing and says
how to convert instead. The format matrix's known failure F-MX-03 is gone.

Interface. A failed job's card says what to do next, one translated "What to
do: …" sentence per kind of failure, under the engine's error. Build image:
the exFAT card shows Speed only; cluster size and image size are under
Advanced options. One Shot: the firmware caption says the SDK is the
backported game's. Home: a One Shot button beside Build an image and
Backport a game. Backport: the Activity card's buttons show as icons with
tooltips when the window is too narrow for their texts (they were cut off at
the minimum window size). A fold's caption ("Advanced options" and the
like) is cut with "…" where it does not fit instead of making the form
wider, which could push the Jobs dock under the form in languages with long
words. Settings › Performance says what a mode lowers.
Screenshot mode also renders every page at the minimum window size
(`min-<key>`). 53 new texts in the 42 languages (13 of the interface
changes, 40 of the three additions), 3 old ones removed.

Tests added without a code change: Make smaller's "removed languages" ZIP,
put back through Library › Languages › Restore, gives the game of the source
image byte for byte (exFAT, FFPKG, FFPFS, FFPFSC); an FPKG build never
packages the AMPR index at the app root, the index and `libSceAmpr.sprx` in
`fakelib`, or the PlayGo fake module, and leaves the dump unchanged.

**Test, not confirmed fix** (checked on the PC with stand-ins only; a
console, the real engine or a Mac has not confirmed them):

* One Shot's game-folder check and staging clean-up: tested against the
  stand-in engine. The real engine with Apply off is not expected to trip it.
* The FPKG runtime-file test runs against the stand-in publisher (MOCK);
  that the resulting packages install and start (#93, #94, #95, #100) still
  needs a console.
* The macOS part of the performance modes is compiled and tested by CI
  only (its test passes on both Mac runners): nobody has watched a Low
  impact build on a real Mac.
* The read-back checks compare what the PC reads from its own drive, mostly
  from the system's file cache: a drive that stores a write wrong can still
  pass.
* The fingerprint is tested on the PC with synthetic images. Its file was
  checked with GNU `sha256sum -c` on Windows and Linux; macOS's `shasum` was
  not tried. It says a file changed, not that a console mounts it.
* "Which format do I need?" repeats the app's own texts about each format.
  None of its answers was checked on a console.
* "Start later" was tested with a clock the test sets; a real night's wait
  and a computer waking from sleep were not.

## [5.3.0] - 2026-12-03

One Shot: a new tab and queue job (`oneshot.run`) that backports a game folder
with the bundled engine (`backport.export`, ZIP only, the folder untouched) and
builds the chosen format (exFAT, FFPKG, FFPFSC, FFPFS, packed folder, ZSTD
image, or FPKG base plus backport packages via `fpkg.backport`) from a
hard-link staging tree with the backport laid over it (a full copy only when
links are impossible), then verifies it; optional beta language removal; an
app-wide engine lock keeps the Backport tab and queue jobs from running two
engine workers at once.

Make smaller (#101, beta: labelled as such in the app, with Library › Languages): one queue job takes a package or image apart, removes the
languages you do not keep (zipped for Restore) and builds the same kind of file
again, compressed where the format allows, with a per-drive space estimate
first. Library and Image tools show the AMPR runtime inside each game and can
update it (bundled ampr-emu-ng 0.5.0 or a chosen `libSceAmpr.sprx`) or remove
it, in folders, packed folders, exFAT and FFPKG images, with `ampr_emu.index`
kept right. PS5 connect detects Kraken Mount (API on port 8097, free space from
`/api/state`) and has a Mounters › Kraken Mount tab for its runtime folder and
`config.toml`. The Backport tab has "Make a package…" for a finished backport,
and backport update packages take `.7z` and `.rar` backports (#102). The macOS
update check takes the release's zip. New texts in the 42 languages.

The bundled PS5 Backport engine is 0.3.5-test8 (one pin per platform; test7
and test5 stay selectable; test8's engine is test7's): dump_runner dumps (#40),
data files in an executable format (#41) and the low-energy CPU mask below FW
12.70 (#39) are handled by the engine. test8's four tools are on the Backport
tab: Explain a console crash (the `explain` job; the log can come from PS5
connect's kernel log), Report a test result (the GitHub Test result form,
filled in), the ShadowMountPlus 1.7 package (the `smplus` job) and Extra
builds (the + beside Target SDK: SDK and PS5 Pro builds after each game's
backport). The Backport tab has its new "Allow a Target SDK above a game's own
SDK (untested)" switch, off at every start (`allow_sdk_raise`, results show
`sdk_raised_above_own`), logs the dump profile's other notes, and Add DLC uses
test6's wording when a site does not list the game.

The macOS editions no longer bundle Wine (about 400 MB less per download):
on a Mac without Wine, Settings › Tools and the Build page's FPKG row offer
"Download Wine (about 64 MB)", a queue job (`tools.wine.download`) that
fetches the pinned `wine-11.17-macos-x86_64.7z` once from the project's
`wine-macos-11.17` release, checks its size and SHA-256, unpacks it with its
links and execute bits into the app's data folder and marks it complete; the
Wine search uses that copy after a bundled one, and the tools are checked
again when the job ends. `make-private-macos.sh --with-wine` still builds an
edition with Wine inside.

About › Support the project opens the owner's Ko-fi page (https://ko-fi.com/deckerr97).

## [5.2.0] - 2026-11-29

The app runs on Linux and macOS as well as Windows, from the same code: an
AppImage and a folder edition for 64-bit Linux, and builds for Apple Silicon
and Intel Macs (macOS 13.3 or later). Every page works there; FPKG packages
and backport updates run Sony's Publishing Tools through Wine, DLC packages
use fpkg-cli's Linux and macOS builds, and the Backport tab runs the engine's
own build for each system. Data folders follow each system (XDG on Linux,
Application Support on macOS); power actions, keep-awake, Low impact priority
and Show in folder use the system's own tools; on macOS names that differ only
in case or Unicode form are treated as one file.

The bundled PS5 Backport engine is 0.3.5-test5 (one pin per platform), with
Add DLC on the Backport tab and the "PS5 Pro console (Pro FW 9.00+)" option.
Backport updates refuse a base package that the Publishing Tools did not build
at once, before any packing (#100); FPKG App builds take "DLC to include"
folders as `addcont` folders with their `dlc_emu.ini` entries (#95); Check dump
has a one-click Repair (#26): junk to the system's trash, originals restored,
a backport for your firmware and a fresh check. New texts in the 42 languages.

## [5.1.0] - 2026-11-23

Images and packed folders are built straight from a ZIP, 7z or RAR: exFAT,
FFPKG and uncompressed PFS in one pass with nothing unpacked to disk,
compressed PFS from a ZIP, and builds with zstd packs by packing the game
directly from the archive (#37). The results are the same, byte for byte, as
from the unpacked folder; FPKG packages still unpack the archive first, because
the Publishing Tools read a folder. Building from a folder is unchanged.

The exFAT tile now starts with "Image type: Standard / Compressed": compressed
is the same `.exfat`, smaller, with the game's files in zstd packs. New
"ZSTD image" tile (experimental, #98): one `.zstd` file for Kraken Mount MOD.
The bundled ampr-emu-ng is 0.5.0 and the bundled PS5 Backport engine is
0.3.5-test4 (Offline mode, the 0.3.5 states and space rules, a clearer Target
SDK caption, #92; Dump check hands a game over to the Backport tab, #26).

Also: FPKG from ZIP, 7z and RAR dumps and "Title for all languages" (#94); no
directory entry of a PFS image crosses a block; "Only after this run" for the
action after the queue (#96); Settings › Storage lists the Backport tab's
folders (#90, #91); closing the app stops and records running jobs first and
asks while a PS5 tool or a backport run is at work; bounded FTP reads and
kernel log batches in PS5 connect; interface fixes from a UI review; all new
texts in the 42 languages. zlib 1.4 and LZ4 1.11.1.

## [5.0.3] - 2026-11-14

FPKG packages built with 5.0.2 could crash on the console. The package builder now
follows the current PSVIETHOA FPKG Builder (3.1, Sony toolkit `sdk-fpkg279-fix15`):
the SDK version of `eboot.bin` goes into `param.json` when the dump has 0, the
dump's own PlayGo chunk layout is kept by default, generated chunks no longer tie
the game data to one language, a misplaced `.sceversion` trailer of an executable
is corrected, missing or unusable `sce_sys/uds` archives are replaced by empty
ones, and more dump leftovers are left out. A warning names packages that carry
SDK version 0 because of an older Sony toolkit. Rebuild packages made with
5.0.0 - 5.0.2; images are not affected.

From the GitHub issues: cancelling verification keeps the finished image,
extraction, conversion, edit, packed folder or package, marked not verified
(#97), with "Verify after extracting / converting" switches in Image tools; the
AMPR index of a dump is kept only when it is exactly the one the app would write
(#93); the countdown after the queue no longer comes back after a restart, can
always be cancelled, and the Queue page has a "When the queue finishes" choice
(#96); the build log names the languages that keep their own package title and
the DLC folders packed with the game (#94, #95). Safety: FTP transfers with
Resume on keep what arrived; an upload replaces a file on the PS5 only once the
new one is complete (so it needs room for both there); downloads never write
into or continue another program's `.part`;
autoloader backups never remove your own `autoload.txt.bak`; the Library page
and the Library folders setting are one list. The full notes are in
`native/RELEASE_NOTES.md`.

## [5.0.2] - 2026-11-11

A line-by-line audit of the whole app: path traversal on unpack closed,
crafted images and packages can no longer hang the app, verified work is never
thrown away, the update check finds version 5 releases, the Backport tab no
longer overwrites the settings it shares with the standalone PS5 Backport GUI,
pause works for FPKG builds, and several hundred smaller fixes. A design
refresh of the interface. From the GitHub issues: `ampr_emu.index` for exFAT
and FFPKG builds again (#93), Add to queue makes a list (#87), 7z and RAR
build sources (#37), Check dump (#26), Settings › Storage shows every folder
and makes the app portable (#91, #90), easy image renaming (#88), a folder
edition for PCs whose antivirus removes the exe (#78), and 42 interface
languages, right to left included (#35, #89). The full notes are in
`native/RELEASE_NOTES.md`.

## [5.0.1] - 2026-11-08 — version 5

A complete rewrite as a native C++20 / Qt 6 Windows program, with a new
interface, the PS5 Backport engine built in, zstd packs, a Packed folder
output, backport update packages and DLC packages. The full notes are in
`native/RELEASE_NOTES.md` and on the release page. From this version the app
is proprietary (see `native/packaging/LICENCE.txt`).

## [4.1.0] - not released — Farewell Edition (Python)

This version was never released: it has no tag and no download. Version 5
replaced it, and the files this entry names (the Python sources, `build.bat`,
`docs/farewell/`, `tools/`, `tests/`, `vendor/`, the Windows build workflow)
are no longer in the repository. The entry is kept as a record.

It was planned as the final release of the Python app. It restores the v4.0.2 source that
was never published, fixes the problems reported since, and gives the app a
consistent look. Every existing feature, setting and language is kept.

### Added — FPKG (installable PS5 packages)
- New **FPKG** output format in the Build tab. The app writes a Publishing
  Tools project (GP5) from the dump and packs it with **your own**
  `prospero-pub-cmd.exe`. No Sony software is included or downloaded.
  See `docs/FPKG.md`.
- Pre-flight before anything slow: Content ID and version from
  `param.json`, the dump's 96-byte keystone, non-ASCII paths, `%`/`;`/trailing
  dots in names, links, free space and the Visual C++ runtime.
- Project: layout-order file list; SDK-generated files, dump leftovers and OS
  clutter left out (each listed in `01-create-gp5.log`); empty folders such
  as DLC mount points declared; DRM type `standard`; automatic package size
  class; a PlayGo layout where every chunk is initial and has data.
- Packing shows the tool's progress bar (or bytes written). Any `[Error]`
  line fails the build even with exit code 0, and known SDK errors are
  explained. The package header is checked (unsigned, plaintext debug
  marker) before the file gets its final name. Output from a stock
  Publishing Tools install, which consoles will not install, is reported as a
  failure. Packages are never overwritten; optional `img_verify` afterwards.
- Cancel stops the tool's whole process tree and removes the partial file.
- Update builds against a base package, and *Verify a package…* /
  *Extract a package…* for existing packages.
- **Add-on (DLC) packages** (`prospero_ac`, experimental) from a content
  folder with its own `param.json` and entitlement key, optionally filled
  from the game's `dlc_emu.ini`. Entitlement-only add-ons (`prospero_al`)
  are refused because the debug installer rejects them.
- Non-ASCII game and output folder paths work through temporary ASCII
  junctions on Windows.

### Fixed — data safety (technical and issue audits, `docs/farewell/`)
- **PFS:** mkpfs exit code 1 means it wrote the image and then its check
  found errors. That was reported as "Done ✓" and could delete the source
  image; now it is a failure and the source is kept.
- **"Delete source folder"** only runs after verification really compared
  the image with the source. Skipped, OSFMount-missing, mount-failed and
  inconclusive checks keep the source. The FFPKG option requires a
  complete-size image.
- **Verification** requires every copied file on the image at full size; the
  old 0.5 % / 2-file tolerance could pass an image with missing files. Native
  MkPFS verification no longer reports false failures for dumps with excluded
  files (decrypted folder, old images, hidden files).
- **Build script:** source statistics count only what robocopy copies, so a
  dump containing an old `.exfat` no longer fails its post-copy check and
  loses the image; an unreadable image root is "unknown", not "0 files".
- **Rebuilding** keeps the previous image until the new one succeeds
  (restored on failure; the failed attempt is kept as `.failed.exfat`).
- **FFPKG** builds write `<name>.part` and rename on success, so a failed
  build never leaves a broken image under the real name.
- **Build queue:** a job that finishes after Cancel keeps its image; a
  finished `.ffpfsc` is no longer deleted because the intermediate image was
  locked; end-of-queue messages count real outcomes instead of queued items.
- **Closing the app** stops the tools it started (PowerShell, robocopy,
  UFS2Tool, mkpfs, Publishing Tools) before releasing drives.
- **Threads:** every widget's `after()` is safe to call from worker threads
  (seen as "main thread is not in main loop" in Windows test runs).
- **Verification first:** a built exFAT image shows "Built — verifying…"
  until verification ends; "Complete!" and the history entry carry the
  real verdict.
- **Drive letters** mapped to network shares (invisible to the elevated app)
  are no longer picked for mounting images (#64, #42).
- **Stale-mount sweep** never unmounts volumes that were mounted before the
  app started.
- **Console output** of the build and robocopy is decoded with the OEM code
  page (measured on Windows), so accented file names are no longer garbled.
- **Large dumps:** the source-size walk and "delete source folder" no longer
  run on the UI thread.
- **Settings and history:** a settings file that is valid JSON but not an
  object is set aside instead of crashing every start; history is written
  atomically and an unreadable one is kept as `.corrupt`.
- **Build errors** are always written to the Output Log.

### Fixed — backports
- The "basic byte-patch" fallback, used when the backport engine could not
  load, wrote the SDK number into executable header bytes that are not the
  SDK field and reported success. It is removed; nothing is changed and the
  run fails clearly instead.
- The backport engine is unpacked to a fresh private folder every time (it
  reused a stale `Backport.py` and put the shared Temp folder on the module
  path of the elevated app).
- Safeguards from the PS5 Backport GUI: a Target SDK above the game's own SDK
  is refused; an already backported folder (same fakelib set) is refused
  because its originals would be patched files; another tool's fakelib folder
  is backed up and allowed; free space for backups is checked first.
- **Decrypted (ELF) dumps:** the backport engine patches their executables
  in place, so the "originals" ZIP held already patched files and the real
  originals were left as `.bak` files inside the game. Executables are now
  copied to the originals before the engine runs, and the `.bak` files are
  removed afterwards. SDK-patch failures are reported.
- **Originals are never lost.** The ZIP folders are chosen and checked before
  any file changes (the originals ZIP is required). Before, cancelling the
  folder prompt after patching, a ZIP error, or **Backport All** with only a
  backported-ZIP folder left the originals in a temp folder that Backport All
  then deleted. The temp copy is removed only after the originals ZIP was
  written and read back; otherwise the log says where the originals are.
- ZIPs are written as `.part` and renamed, and never overwrite an earlier ZIP
  (`… original files (2).zip`). A ZIP error, or files that failed to decrypt
  or sign, is reported as a failure instead of "Auto backport complete".
- Another tool's fakelib files that get replaced are now really in the
  originals ZIP (they were left out).
- Refused before anything changes: a ZIP folder inside the game folder; a ZIP
  or temp path longer than Windows' 259 characters; a fakelib set with
  libraries in sub-folders (e.g. the folder above the set), empty or tiny
  placeholder files, non-ELF/SELF files, or a set inside the game folder.
- A folder this app backported before is recognised from the file hashes it
  now records after each run (profile manifest next to the originals ZIPs);
  files that differ from the recorded originals ask for confirmation.
- **Backport All** runs the same checks per game (Target SDK ≤ game SDK,
  already backported, fakelib, ZIP folders) and skips a game instead of
  guessing; it also backs up another tool's fakelib files and writes the
  profile manifest.
- Restoring an originals ZIP refuses entries that would be written outside
  the game folder, and a partial restore is reported as failed.

### Security & dependencies
- PyInstaller 6.22.3 (hardening for elevated one-file apps), Pillow 13.0.0
  (fixes the advisories against 12.3.0, two critical), cryptography 50.0.2.
  `docs/farewell/DEPENDENCIES.md` has the inventory.
- Cover art from dumps is decoded only as PNG/JPEG/WEBP/BMP/DDS, and very
  large images are refused.
- UFS2Tool may run on .NET 9/10: .NET 8 support ends on 2026-11-10. The
  .NET check accepts 8 or newer.
- The build scripts and UFS2Tool, which run elevated from a temp folder,
  are compared byte for byte with the copies inside the app before every
  use and re-extracted if changed; PowerShell is started by its full path;
  temp folders left by earlier sessions are removed at start-up.
- In-app updates: packaged `.exe` only, never during a build, the release's
  `.sha256` is required (fail closed), downloads time out, and the app exits
  through its normal close path.
- Notices: DokanNet (MIT), the bundled Python runtime and packages, and
  corrected Lazy_MkPFS licence provenance.

### Fixed — shortcuts
- `Ctrl+B` and `Esc` work on the Build tab again (they called removed
  functions); `Esc` asks before cancelling.

### Restored
- **The v4.0.2 source is back in the repository (#75).** The published
  v4.0.2 was built from code that was never committed; the repository only
  held v3.6.4. Every module was rebuilt from the official v4.0.2 executable
  and verified to compile to identical Python bytecode (1,237 code objects in
  `exfat_builder.py`, 64 UI/theme modules, 10 modules that were missing
  entirely). The vendored **Lazy_MkPFS** backend (`vendor/lazy_mkpfs`, GPL-3.0)
  is restored too.

### Fixed — finished images were deleted
- **Non-English Windows (#72, #73, #74, #76, #79, #80).** Robocopy's summary is
  translated ("Fichiers :", "File:", "文件:" …), so the copied-file count was
  never read, the build was judged "0 of N source files copied" and the
  finished image was deleted. Copies are now counted on the mounted image
  itself (`[COPY-STATS]`), with a language-independent fallback that reads
  the robocopy summary by its table layout.
- **Status checks can no longer delete an image.** Only hard evidence (no
  files on the image, or a corrupt container) fails a build, and even then the
  image is kept and its location logged. An "ERROR 87" line on its own no
  longer rejects a build.
- **Verification warnings no longer delete the image (#86).** The Build tab
  deleted a finished exFAT/FFPKG image when verification raised a doubt, and
  deleted the verified intermediate image when only the `.ffpfsc` compression
  failed. Both are kept now; a flagged job shows **CHECK** in the queue and is
  not compressed.
- **Queue crash** `TypeError: %d format: a real number is required, not str`
  after every build or failure (#73, #74, #76, #77, #79, #80).

### Fixed — building, verifying, extracting
- **Verification "Mounted drive did not appear" (#86):** waits up to 90 s for
  a freshly mounted image and reports *inconclusive* instead of *failed* if
  Windows never makes it readable.
- **Repeated "install OSFMount" prompts during verification (#86, likely
  cause):** a lone `osfmount.exe` (PassMark's installer has that name) saved as
  the custom path no longer beats a real installation.
- **False "Image is missing data" (#81):** hidden files are excluded from the
  comparison when the build excluded them, and the missing or short files are
  named in the log.
- **Stuck at "Creating & mounting image" (#82):** OSFMount calls now have
  timeouts and a clear message, so a stuck driver cannot hang a queue
  overnight. Drive letters are chosen with knowledge of network drives mapped
  outside the elevated session (#64, #42).
- **Robocopy ERROR 87 with unbuffered copies (#62):** the copy is retried once
  without `/J`.
- **exFAT extraction (#71):** bounded mount/dismount, scan progress, and
  robocopy failures are reported instead of a silent "complete".
- **Full images (#33):** adding files to an image that is too small is refused
  up front with an explanation, instead of failing file by file.
- **Missing .NET 8 runtime (closed #70):** UFS2Tool failures caused by it say
  so and link the download.

### Fixed — PFS
- **`OSError: [Errno 22] Invalid argument` (#85, #69, closed #46):** the
  Lazy_MkPFS worker's UTF-8 output was decoded with the Windows code page; the
  first unusual byte stopped the reader and the worker died on its next
  progress line. Output is decoded as UTF-8 and worker output can no longer
  abort a pack.

### Fixed — other
- **Languages (#23, #35):** sidebar and page titles had no translations in any
  table and stayed English; added for all 16 languages (existing community
  translations are never overwritten). **Apply** in Settings → Language, and
  "Upload to PS5 now?" after a build, opened a blank page; they now open the
  right screen.
- **In-app updater (closed #6):** the new exe is started without the old
  process's PyInstaller state (cause of "Failed to import encodings module"),
  and the updater no longer appends bytes to the exe as a lock test.
- **Touchpad scrolling** did nothing (small wheel steps were rounded to zero);
  follow-up to the scrolling remark in #39.
- Error messages in two mount helpers turned into `UnboundLocalError`.
- Crash reports and other text files are written as UTF-8.
- The changelog and icon are found inside the single-file exe.
- Tk 9 compatibility (`trace_add`).

### Changed — interface
- New neutral graphite theme with one blue accent, visible keyboard focus and
  taller table rows (direction and status colours from pull request #57 by
  @alik70952). Text contrast meets WCAG AA.
- One application bar instead of the old banner plus header; author credit and
  the "Inspired by NookieAI • stonemodder (Porkfolio)" acknowledgement stay on
  every screen.
- The OSFMount warning sits under the app bar in the theme's warning colours.
- Version **4.1.0 — Farewell Edition** in the title bar, app bar and release
  notes.

### Build & release
- `build.bat` builds in an isolated, pinned environment
  (`requirements-build.txt`), runs `tools/release_check.py` (compile, bundled
  files, version, tests) first, embeds Windows version information, disables
  UPX, bundles the vendored backend, changelog, notices and licence texts, and
  writes the `.sha256` file for the updater. v4.0.2 had accidentally bundled
  numpy, PyYAML and charset_normalizer from the build machine.
- Third-party licences verified against upstream; full texts in `LICENSES/`.
- Automated tests in `tests/` (118 tests; `EXFAT_GUI_SMOKE=1` adds GUI
  tests, including an FPKG job driven through the real Build tab).
- **Windows CI** (`.github/workflows/windows-build.yml`, windows-2025): builds
  the exe with `build.bat`, runs the tests on Windows (including a real
  UFS2Tool `.ffpkg` build and a PowerShell parse of the embedded build
  script), opens and screenshots every page in English, German and Japanese,
  and launches the built exe. The exe and screenshots are kept as artifacts.

### Removed
- Code that nothing referenced: the superseded What's New and launch-time
  Ko-fi popups, the old Build Parameters pane, `_log_write_OLD`, no-op
  compatibility shims and unused helpers (about 1,100 lines).

### Known limitations
- Files over 4 GB inside an `.ffpkg` cannot be extracted with the bundled
  UFS2Tool (#65, #21). This is a UFS2Tool limitation.
- Archives (zip/7z/rar) are not read directly (#67, #37) and there is no
  "dump fixer" (#26); these were feature requests.
- Unsigned PyInstaller executables can still be flagged by antivirus heuristics
  (#78, #63). The build no longer uses UPX and carries version information, but
  only a code-signing certificate addresses this properly.
- **FPKG** has not been run against real Publishing Tools or installed on a
  console; its tests use a stand-in tool. Source must be a dump folder with
  ASCII paths; no DLC packages, SELF repair, `.ucp` repair or DDS→PNG
  recovery yet. Update builds exist in the engine but not in the Build tab.
- The PS5 Backport GUI's engine (import-table audit, confirmed-fix
  families, audio gate, AMPR/PlayGo variants, `right.sprx` replacement) is
  not merged; the checks above are independent equivalents.
- Not tested on real hardware for this release: image builds with OSFMount,
  robocopy on a real game, Windows 10/11 locales, and a PS5. The Windows CI
  runner has no OSFMount and no console. See the README.


## [4.0.2] - 2026-07-05

Build stability, FTP navigation and AMPR integration. (Recorded from the
published GitHub release notes; the v4.0.2 source was restored from the
release executable for the Farewell Edition.)

### Build & PFS
- Fixed PFS build telemetry flickering and jumping.
- Fixed the premature "Build Complete" dialog appearing before compression had
  actually finished.
- When building PFS / FFPFSC from a game dump, temporary intermediate images
  are named by PPSA (shorter Windows paths); final `.ffpfsc` files keep their
  descriptive names and custom output names are preserved.

### PS5 FTP
- Folder navigation and double-click to enter folders fixed across the PS5
  Browser, FTP Manager and AMPR picker; better PS5 FTP server compatibility
  and error reporting.

### AMPR
- New folder-only PS5 browser for generating an AMPR index from a connected
  console (double-click navigation, Up, Refresh, quick shortcuts for
  `/data/etaHEN/games`, `/mnt`, `/mnt/data`, `/user/app`); the selected folder
  is validated before indexing.
- `ampr_emu.index` is generated automatically during exFAT, FFPKG and
  PFS / FFPFSC builds when `fakelib/libSceAmpr.sprx` is present.

### DLC-emu
- Automatic PPSA detection from the selected game; PSAC recommended as the
  entitlement type (all existing types still supported); clearer guidance that
  both `dlc_emu.ini` and the runtime SPRX modules are required.

### UI
- Cleaner Advanced Build Parameters layout, better default / restore workflow,
  wrapped descriptions.

## [3.6.4] - 2026-06-12

### Fixed
- **Extract tab showed the wrong cover art** when an `.exfat` was selected from
  a folder containing other extracted games. The Extract tab scanned the whole
  parent folder and used the first `icon0.png` it found, so a skull/face cover
  from a different title could appear. Cover art is now matched to the selected
  game: **Library Title ID first, then the exact sibling dump folder** (by image
  name or Title ID), then a placeholder. It never scans the parent folder.
  Build / Convert / Library cover art is unchanged.
- **Extraction progress now advances during multithread (`/MT`) extraction.**
  Progress had been parsed from robocopy's percentage output, which `/NP`
  suppresses, so the bar barely moved under `/MT`. Percentage and ETA are now
  driven by a destination-size poller (the same approach as the .ffpkg path),
  with a **"Scanning image…"** status shown during the initial size scan. The
  poller stops on success, failure, or cancellation.
- **exFAT build/convert: "OSFMount failed with exit code N" now preflights and
  explains itself (issue #42).** OSFMount allocates the full-size image
  container the moment it attaches, so an output drive without enough free
  space failed at attach with nothing but a bare OSFMount exit code. The build
  script now checks free space on the output drive (image size + 256 MB
  headroom) **before** mounting and fails with the actual numbers ("needs X,
  only Y free at Z") and a way out. When the attach still fails for another
  reason, OSFMount's own output is matched against known failure phrasings
  (out of space / access denied / driver not loaded / file or letter in use)
  and a likely-cause line is appended to the error instead of the bare exit
  code. The check uses `System.IO.DriveInfo` only (no WMI, per the
  media-detection hang history) and is skipped with a logged note on network
  shares / unmapped volumes, where the attach itself remains the backstop.
- **Added progress reporting for PFS unpack (`.ffpfs` / `.ffpfsc`) (issue #40).**
  mkpfs's CLI runs `unpack` without a progress reporter (unlike `pack`), so
  there were no progress lines to parse and the Extract bar sat at "Starting
  PFS unpack…" until completion. Progress is now driven by a destination-size
  poller — the same approach as the `.exfat` and `.ffpkg` extract routes —
  showing percent against the image size, bytes written, speed, and an
  estimated ETA, updating every 2 seconds. For a compressed `.ffpfsc` the
  decompressed output can exceed the image size, so percent caps at 99% until
  mkpfs finishes (the bytes/speed line stays accurate throughout); only the
  success path sets 100%. If a future mkpfs build emits unpack progress
  lines, they take precedence automatically — the poller only speaks after
  3 seconds of parser silence. This completes #40 across all three extract
  routes: `.exfat` (this release), `.ffpkg` (v3.6.2 engine), and PFS.
- **Library now detects uncompressed `.ffpfs` PFS images (issue #20).**
  The Library / My Images scanner recognized `.exfat`, `.ffpkg`, and
  `.ffpfsc` but skipped the uncompressed `.ffpfs` variant, so legacy and
  manually-packed PFS images never appeared. `.ffpfs` is now in the scan
  extension set, which covers all three filter sites at once: the local
  Library scan, the PS5-sync local pass, and the PS5 FTP listing. Cards
  label both `.ffpfs` and `.ffpfsc` as **PFS** (the display layer already
  supported this), and the empty-state hint lists all four formats. Note
  for the issue: Dump Rename scans game **dump folders** (via `eboot.bin`),
  not image files, so the Dump Rename half of the request doesn't apply —
  image files live in the Library.
- **Final-output moves are now cross-drive safe and verified (issue #39
  hardening).** A user report of `WinError 17` with a build that said
  complete while the final `.ffpfsc` was missing could not be reproduced in
  the current code, but the whole class is now structurally impossible. A
  new `_move_final` helper handles every final placement: same drive =
  atomic rename; cross drive (`WinError 17` / `EXDEV`) or any failed rename
  = chunked copy to `<name>.part` with progress, fsync, a **size verify
  against the source**, atomic rename into place — and the staged file is
  deleted only after the destination verifies. On any failure the completed
  file is left intact and the error states exactly where it is. Used by the
  unified Build tab's existing-image → `.ffpfsc` finalize (replacing a raw
  `os.replace`) and the pipeline's Temp-drive → output move-back. The
  Build-tab staging cleanup also gained a guard: it never deletes the
  staging folder if the finished file still lives inside it. Log lines:
  "Finalizing output", "Same-drive move complete" / "Cross-drive output
  detected, copying final image...", "Final output verified".
- **Dump → `.ffpfsc` now stages the intermediate image on the temp folder
  (issue #31 / #25 / #45).** Previously, building a dump folder to
  compressed `.ffpfsc` always created the intermediate exFAT/ffpkg image in
  the *output* directory, ignoring the configured temp/staging folder for
  that stage. With temp on a fast SSD/NVMe and output on a slow HDD, the
  heaviest, longest-running stage (the full image build — high disk active
  time and heavy writes) ran on the slow drive, producing "extremely slow"
  builds. The intermediate is now built on the temp folder when it's both
  safe and useful, decided by a new `_choose_intermediate_dir` guard:
  temp must exist, be on a *different* drive than output (same-drive gives
  no benefit), and have enough free space for the image plus headroom; for
  the **ffpkg** intermediate it must additionally support hard links (the
  exFAT/FAT32 `os.link` staging trap), while the **exFAT** intermediate —
  a plain OSFMount/robocopy file write — is safe on any temp drive.
  Otherwise it falls back to the output folder (the previous behaviour),
  and fails early with a clear message only if the output drive itself
  can't hold the image. Clear `[PFS] Intermediate image staging: …` log
  lines state which folder was chosen and why. **The final `.ffpfsc` still
  goes to the selected output folder, always** — the pipeline is now told
  the real output path explicitly so it never infers it from the (possibly
  temp) intermediate location. Stage B compression, its `--temp-folder`
  spool, its `.ffpfsc`-on-temp redirect + 2.2× space guard, and the #39
  `_move_final` data-safety contract are all unchanged; the intermediate is
  still deleted only after a verified-good compression, and a failed move
  never deletes the only finished file. Only `ui/tab_unibuild.py` changed.
- **Settings cleanup — clearer Build screen, no pipeline change (pre-4.0
  safe pass).** Four surgical UI/label changes, zero backend behaviour
  change: **(1)** removed the dead "Save robocopy log to file" controls
  from the Advanced tab — the toggle and its path field wrote settings
  (`adv_robo_log` / `adv_robo_log_dir`) that no build path ever consumed
  (no `/LOG` flag was ever passed to robocopy), so it was a control that
  did nothing; the backing vars are left defined for settings-compat.
  **(2)** Renamed the ambiguous "Retries (/R)" to "Robocopy file retry
  count (/R)" and clarified its help text, to distinguish it from the
  separate whole-build auto-retry (different layers — robocopy's per-file
  `/R` vs re-running the whole build). **(3)** Unified the copy-threads
  default: the parse-failure fallback in `_get_threads_arg` was 8 while
  the stored default everywhere else is 1, so a corrupt value behaved
  differently from a fresh one — both are now 1. **(4)** Moved the Build
  copy-threads and compression-level selectors off the main Build surface
  into a collapsed "Advanced performance options" disclosure; they're
  power-user knobs with safe defaults (threads 1, compression 9) that most
  users never touch. The controls bind the exact same vars and handlers as
  before — re-parenting only — so builds and persistence are identical.

### Changed
- **exFAT extraction Robocopy flags refined** to `/E /COPY:DAT /DCOPY:DA /R:2
  /W:2 /NP`: directory timestamps dropped (harmless for PS5 dumps, safer on
  virtual mounts), retry/wait tuned, and the inert `/ETA` removed. `/MT:N` is
  still added only when multithread extraction is enabled, and the classic
  single-thread copy remains the default fallback.
- **Build vs extraction copy-thread settings disambiguated.** The build setting
  "Concurrent Copy Threads" is now **"Build Copy Threads"**, and the extraction
  controls are **"Extraction multithread (/MT)"** and **"Extraction copy threads
  (/MT:N)"**, so the two are no longer confused. Default extraction thread count
  is unchanged (32).

## [3.6.3] - 2026-06-09

A major update focused on faster workflows, smarter progress tracking,
improved extraction performance, and a cleaner user experience.

### Added
- **Optional multithreaded Robocopy extraction (issue #38, Windows only).**
  A new Settings option ("Extraction (.exfat images) -> Robocopy multithread
  (/MT)") extracts .exfat images with `robocopy /MT:N` instead of the classic
  single-thread copy. Off by default; thread count is configurable (default
  32, range 1-128). Ideal for NVMe/SSD destinations. The extract log states
  which mode is active and echoes the full command line so you can confirm
  the path. The .ffpkg/.ffpfs/.ffpfsc (UFS2Tool/Dokan) extraction path is
  unchanged. Dismount now always runs in a finally block.
- **Permanent dashboard support card** showing live Downloads / Releases
  counts pulled from GitHub, replacing the old startup donation popup.

### Changed
- **Faster existing-image conversions to .ffpfsc.** Converting an existing
  .exfat/.ffpkg to .ffpfsc now hard-links the source into the staging area
  instead of copying it whenever the drive supports it (NTFS), making staging
  near-instant and using no extra disk space. A full copy is now only a
  fallback for drives that can't hard-link (exFAT/FAT32), and that copy runs
  on a background thread with live bytes/speed/ETA instead of freezing the UI.
  The log states the source filesystem and staging mode; the original image is
  never modified.
- **Byte-based progress is now the single source of truth.** Copy progress,
  percentage and ETA are driven by bytes written rather than robocopy's file
  count, fixing the "high percentage too early / Almost done" behaviour on
  games made of a few very large files.
- **Format-aware build phases.** The phase tracker now matches the output
  format: exFAT/ffpkg builds show 5 phases (no compression step), ffpfsc
  builds show 6. Inactive phases are no longer shown for formats that don't
  use them.
- **Release experience is now a single, data-driven modal** shown once per
  new version, with support integrated inline. No more stacked startup
  popups and no separate startup donation popup. Future release notes are
  driven by data only.
- **Experimental mkpfs is now a universal external-tool hook.** The feature
  is no longer branded to one specific tool: generic UI wording and folder
  picker, generic launcher auto-detection that reports the actual launcher
  detected, generic logging, and renamed settings keys
  (`experimental_mkpfs_enabled` / `experimental_mkpfs_folder`) with automatic
  migration so existing saved values carry over.

### Fixed
- **Build progress no longer appears frozen at "Copy Files / 98% / Almost
  done."** After robocopy finishes, Windows/OSFMount can flush and dismount
  silently for minutes. The UI now leaves the copy state the instant the copy
  ends and reports the real stage: "Copy complete - finalizing image" ->
  "Verifying copied data" -> "Please wait - Windows is finishing disk writes"
  -> "Dismounting image" -> "Extraction complete." Progress holds at 99% with
  speed/ETA blanked during the silent window.
- **Build telemetry hardened.** Startup speed spikes (e.g. "10.6 GB/s") are
  filtered with a warm-up gate; implausible burst speeds are clamped and fall
  back to the cumulative average; "Almost done" only appears when genuinely
  near completion; and the file counter can no longer exceed the total (no
  more "532 / 103").

## [3.6.2] - 2026-06-07

Hotfix release. Two confirmed fixes only.

### Fixed
- **UI no longer lags or jumbles when scrolling during large builds.** The
  Output Log pump drained the queue one line at a time, doing a separate
  widget insert, a scroll-to-bottom, and a file write for every line. Under
  robocopy/mkpfs line floods that meant dozens of inserts and forced
  scroll-to-bottom calls per tick, which fought manual scrolling and made
  the log (and page) look jumbled and unreadable. The pump now drains the
  whole queue each tick and writes it in a single transaction: one insert
  pass, one file write, and a single autoscroll that only fires when the
  view is already pinned to the bottom \u2014 so scrolling up to read
  mid-build stays put. The visible log is also capped (trimmed to the most
  recent ~4000 lines past 5000) so the widget can't grow huge and slow every
  redraw. Full logs are still written to disk uncapped; nothing is dropped.

### Experimental (off by default)
- **Optional external lazy_mkpfs for existing .exfat \u2192 .ffpfsc (testing
  only).** A new, OFF-by-default Settings toggle ("Use experimental mkpfs
  for exFAT \u2192 FFPFSC") plus a folder picker ("Experimental mkpfs
  folder") let you point the app at a friend's external lazy_mkpfs tool and
  use it instead of the bundled mkpfs \u2014 but ONLY on the existing-image
  \u2192 .ffpfsc route. Dump-folder builds, ffpkg, extraction, and the stable
  PFS path are untouched. When on and an existing .exfat is packed, the app
  runs the tool's platform launcher (lazy_mkpfs.bat/.sh, or `python main.py`
  if no launcher) with `-i <source.exfat> -o <final.ffpfsc>
  --compression-level N --cpu N --pfs-version PS5 --temp-folder DIR`, writes
  straight to the chosen output path (no .pfs_stage, no source copy), logs
  the full command + stdout/stderr + exit code under `[EXPERIMENTAL]`, and
  the produced file flows through the same verification as stable output.
  Any failure (no Python, missing launcher, invalid folder, dependency
  install failure, non-zero exit, missing/implausibly-small output) logs
  "[EXPERIMENTAL] lazy_mkpfs failed \u2014 falling back to stable mkpfs" and
  the stable path runs instead. The source .exfat is never deleted on this
  route. Isolated in ui/experimental_mkpfs.py for easy removal; not shipped
  as a default. The
  confirmed-stop flow previously matched any klog line containing
  "shadowmount" plus a loose keyword ("cleanup complete/shutdown/released/
  unmounted") because the exact stop output hadn't been captured. With a
  real v1.6 stop capture in hand, confirmation is now anchored to actual
  markers: definitively the kernel "shadowmountplus.elf calls exit()" line
  (SM+ only exits after every LVD unit is released), or as a secondary
  path the "[SHUTDOWN] stop requested" ack followed by every started
  unmount completing. Unmounts are only counted after the ack so a prior
  game's lingering klog lines can't be misread, and the wait now shows a
  live "released N/M mounts" status. Green "safe to unplug" still requires
  confirmation; klog unreachable/dropped/timeout still yields the amber
  unconfirmed warning.
  Packing an existing `.exfat`/`.ffpkg` into `.ffpfsc` used to stage a full
  copy of the source under `.pfs_stage` before compression — turning a 76 GB
  source into 76 GB source + 76 GB stage + output, with a long, sometimes
  UI-freezing copy up front (worst on exFAT source drives, which can't
  hard-link). Investigation confirmed mkpfs `pack file` reads the source in
  place and writes a separate `.ffpfsc`, so the copy was never technically
  required. Now, for normal (ASCII) source paths the original image is
  passed directly to mkpfs and the `.ffpfsc` is written straight to the
  chosen output folder via a new explicit-output-path option — no
  `.pfs_stage`, no hard link, no copy, no rename, and the source is never
  modified or deleted (`delete_source_on_success=False`). The log states
  "Using existing image directly. No staging copy required." with the source
  and output paths. A narrow staging fallback (hard link, then copy with
  progress as a last resort) remains ONLY for non-ASCII source paths, which
  mkpfs can mishandle; it is never used for ASCII paths. During
  the copy phase two progress sources were competing: the byte-based drive
  poller (correct — the status grid already showed e.g. "75.05 GB / 76.11
  GB") and robocopy's per-FILE percentage parsed from stdout. With PS5
  dumps that contain a few huge files, one 72 GB file mid-copy made the top
  line jump to "50% / Almost done" while tens of GB were still pending. The
  byte poller is now the single source of truth during Copy: robocopy
  per-file percentages and per-file ETAs (and any "Almost done" derived from
  them) are ignored while the poller is active, and the top progress line is
  driven from the byte counts + byte-throughput ETA so it matches the grid
  ("Copying game files — 75.05 GB / 76.11 GB"). UI/status only; robocopy
  flags unchanged.
- **Phase tracker is now format-aware.** exFAT and ffpkg builds show five
  phases (Scan Source · Create Image · Format · Copy Files · Finalize) with
  no Compression step; FFPFSC builds show six (Scan Source · Create exFAT ·
  Format · Copy Files · Finalize · Compress). The tracker is rebuilt per
  job at dispatch based on the selected output type, so an exFAT-only build
  no longer displays a Compression phase that never runs. The
  status card used to freeze on "Copy Files / Almost done" through the
  whole post-copy flush, OSFMount dismount, and mkpfs startup — sometimes
  minutes of apparent nothing on large images. The phase tracker is now
  six steps (Scan · Create exFAT · Format · Copy · Finalizing · Preparing
  PFS). After the copy hits 100% it advances to **Phase 5/6 Finalizing**
  with real sub-status (Flushing pending writes / Waiting for Windows to
  finish writing image data / Dismounting OSFMount volume / Verifying
  intermediate), then **Phase 6/6 Preparing PFS compression** with a
  time-based heartbeat ("Preparing PFS compression… 0m 12s elapsed",
  updated every ~2.5s) and an indeterminate pulsing progress bar — no
  fabricated percentages. The moment mkpfs emits its first real progress
  line the heartbeat stops and the bar switches to the real percentage,
  throughput and ETA. If no progress appears after 60s the message softens
  ("still working after 1m 00s; large images can take several minutes…")
  and again after 3 minutes, but the build is never failed on the wait —
  only an actual mkpfs error fails it. The Output Log gains a timestamped
  timeline (Copy phase complete → Flushing → Dismounting → Intermediate
  ready → Starting mkpfs → Compression progress started). During the
  heartbeat the card also shows live Disk Read / Disk Write rates (via
  psutil) so activity is obvious, a rotating sub-status (Opening source
  image / Reading image layout / Preparing compression workers / Waiting
  for first compression progress), and the source image size plus a
  "this can take several minutes on large images" note in the log. Phase
  names are short ("Finalizing Image", "Starting Compression"). Closing the
  app mid-build now asks a context-aware question: "compression has not
  started yet — cancelling now should be safe, but temporary files may
  still need cleanup" before mkpfs begins, versus "compression already
  running — cancelling may take several minutes" once it has. UI/
  status only — no change to compression logic or mkpfs arguments. Every line that
  reaches the Output Log (OSFMount/robocopy/mkpfs/FTP/Klog/ShadowMount/
  mount/unmount/errors/warnings/completion summaries) is now mirrored to
  disk in the logs folder: a timestamped `exfat_builder_YYYY-MM-DD_HH-MM-SS.log`
  plus a rolling `latest.log`, each opened with a startup banner (app
  version, Windows, Python/frozen). Old logs are pruned on startup (older
  than 30 days, then capped at the newest 50). The **Report Issue** flow
  (button already next to Credits) now writes a much fuller
  `exfat_builder_report_*.txt`: app version, timestamp, system info
  (machine/CPU/RAM), free-disk summary across the logs/temp/output drives,
  recent build summary if available, last error/traceback, a settings
  snapshot with sensitive values (anything keyed pass/token/secret/key/
  credential/auth) replaced by `<redacted>`, and the full output log. The
  modal now offers GitHub, **Telegram Group** (t.me/ps5exfatbuilder),
  **Telegram Direct** (@deckerr97), Discord, and Open Report Folder; browser
  opens fall back to copying the URL to the clipboard, and a clear "Could
  not create diagnostic report" error is shown if the report can't be
  written. No automatic API upload is attempted — the user attaches the
  file manually. When packing an
  existing image whose source drive is exFAT/FAT32 (no hard-link support),
  the staging step's `os.link` failed and fell back to a blocking
  `shutil.copyfile` of the entire image (up to hundreds of GB) — run on the
  Tkinter main thread, with no progress — so the window showed "not
  responding" while a second copy of the image appeared under `.pfs_stage`.
  Fixes: (1) all staging/prep now runs on a worker thread, marshalling UI
  updates through `after(...)`, so the app stays responsive; (2) staging
  prefers a zero-copy hard link and only copies when no link is possible;
  (3) when a copy is unavoidable it uses a chunked copy that reports
  `source / total · MB/s · ETA` live, names the source and stage paths in
  the log, and explains why ("source filesystem does not support hard
  links, so a temporary staged copy is required to protect the original");
  (4) preflight checks source size, hard-link support, and destination free
  space, and `.pfs_stage` is never created on an exFAT source drive that
  can't link there — a hard-link-capable drive with room is chosen instead,
  failing before any copy if none has space. The user's original image is
  now passed read-only and never deleted or modified: the convert step is
  invoked with a new `delete_source_on_success=False` flag for
  user-selected sources (throwaway build intermediates still get cleaned up
  as before). Follow-up, not in this patch: a Size / Used / Free readout
  when mounting an image for editing, with a low-free-space warning.
- **Staging guidance for existing-image packs.** A tip under the Build tab
  Temp folder now explains that the Temp folder doubles as the staging
  location and that an NTFS folder gives fast zero-copy (hard-link) staging
  while exFAT/FAT32 force a full image copy. When the tool does fall back to
  a copy, the log now states the source filesystem (e.g. "Current source
  filesystem: exFAT"), the staging mode ("Full copy"), the source and stage
  paths, and points the user to set the Temp folder to an NTFS drive with
  enough free space for faster staging next time. No popups — status card,
  progress text, and log only; the build continues normally. (A dedicated
  "Set Temp Folder" button / staging-drive picker is a possible later
  improvement.) mkpfs compresses
  blocks with a `multiprocessing.Pool`. Because mkpfs ran in-process inside
  this frozen (`--noconsole`) GUI, each Pool worker re-launched the exe and
  re-imported the GUI module under the spawn start method, then touched
  `sys.stdout`/`sys.stderr` — which the runner had swapped for a
  non-picklable capture object and which are `None` in a windowed build —
  producing `AttributeError: 'NoneType' object has no attribute 'write'`
  and a `BrokenPipeError [WinError 232]` that took the whole app down (and
  left `_MEI*` / `exfat_builder_*` temp dirs behind, since shutdown was not
  clean). Fix (Option B): mkpfs now runs in a **separate process**. The exe
  re-invokes itself in a dedicated `--__mkpfs_worker__` mode (GUI-free, real
  stdout/stderr), and the runner pipes that child's output through the same
  progress/log parser. Crucially `multiprocessing.freeze_support()` runs
  first in `__main__`, so mkpfs's own Pool children re-exec that lightweight
  worker path and exit immediately — they never reach the GUI or the
  hijacked streams. If the subprocess cannot start, the runner falls back to
  in-process mkpfs forced to a single core (`--cpu-count 1`), which avoids
  the Pool path entirely. (`build.bat` also now explicitly bundles
  `mkpfs.__main__` for the worker shim.) Bundled mkpfs 0.0.6 changed the default
  zlib compression level from 9 (0.0.5) to 7. Because the app passes
  `--cpu-count <all cores>` and no explicit level, 3.6.1 silently ran level 7,
  where the parallel compression workers outrun the disk-bound writer; mkpfs's
  internal `Pool.imap` result queue then backs up without bound and the
  finished-but-unwritten compressed blocks pile up in RAM, ballooning to
  gigabytes on large games. All `.ffpfsc` build/convert routes now force
  `--compression-level 9` (restoring 3.5.3 throughput-matched behaviour) and
  cap CPU at `cpu_count()-1` (never above the user's selection) for extra
  headroom. The single-file streaming pack path stays enabled, so the fix adds
  no spool. Applies to: dump folder → .ffpfsc, existing .exfat → .ffpfsc,
  existing .ffpkg → .ffpfsc, and the PFS tab build/convert paths. The log now
  prints `mkpfs compression level: 9` and `mkpfs CPU count: N`.
- **FFPKG extract-to-folder failed on real dumps (longstanding).** The bundled
  UFS2Tool `extract` reads each file fully into memory (~2 GB cap, "File too
  large to read into memory"), so it could never extract a real game with
  multi-GB packaged files. Extract-to-folder now mounts the .ffpkg read-only
  (UFS2Tool `mount_udf` / Dokan — the same path Mount-as-drive already uses)
  and robocopies the mounted drive to the output folder, then unmounts. This
  streams through the filesystem driver with no size limit. robocopy exit codes
  0–7 are treated as success; the drive is always unmounted in a `finally`,
  including on cancel/failure. The summary reports source, output, files
  copied, total size, and the robocopy exit code. If the Dokan driver isn't
  installed the app explains it and links the free download. Applies to both
  the dedicated ffpkg Extract sub-tab and the unified Build-tab Extract route.
- **Dump Rename: the Rename button could fall off-screen.** The footer
  (status line, progress bar, Rename selected) was packed after the dumps
  list, so whenever the fixed cards plus the list outgrew the window height,
  Tk clipped the footer first — the button vanished and scrolling couldn't
  reach it (it lives outside the list's scroll canvas). The footer is now
  packed first with side='bottom', so it always keeps its space and the
  list shrinks instead. Same clipping class as the 3.6.0 Advanced-pane fix.
- **Backports: game cards crushed into slivers.** The games grid computed
  its column count as window-width / 200, but a card's natural width is
  ~400px (a 180px cover plus the text column). On wide windows this packed
  up to twice as many columns as actually fit, so the grid compressed every
  card — covers survived but titles, metadata and the Queue/Process buttons
  were squeezed to nothing. Columns are now sized from the real card width
  and kept uniform so all cards share space evenly; stale column weights
  from a previous wider layout are cleared (empty columns no longer claim
  width); and the grid only rebuilds when the column count actually changes
  instead of on every resize pixel.

### Changed — cover art normalization (premium-storefront grid)
- **All cover art is now normalized to one fixed 2:3 portrait format
  before display.** Previously each card showed the raw source artwork
  stretched into a square, so portrait, landscape, square and banner
  icons all rendered as different shapes with inconsistent scaling
  (some filled, some cropped, some letterboxed) — the grid looked
  messy. A new pipeline runs every cover through: border-trim → scale
  to FILL the 2:3 box → center-crop the overflow → save a 260x390 PNG
  master (CSS object-fit: cover, applied consistently, never contain or
  stretch). Cards display only the normalized master, resized to a
  fixed height. Masters are cached under exfat_builder_logs/covers_norm
  and keyed by source path + mtime + size + master dimensions, so
  edited sources re-normalize automatically and any pre-existing
  mixed-size cache migrates itself lazily on next view.
- **Game cards are now a fixed size regardless of content.** The card's
  cover is a fixed 2:3 slab (height-driven, width locked to height x
  2/3) and the info column is a fixed width, so card width and height
  no longer change with cover dimensions, title length, metadata length
  or PPSA length. Long titles truncate with an ellipsis instead of
  growing the card. Applied across the Backports, Library and Images
  grids: identical artwork dimensions, identical card size, uniform
  columns, and column counts computed from the real fixed card width so
  rows align cleanly even with 100+ games.

### Fixed (post-release)
- **Pipeline (build → .ffpfsc) crashed with "cannot access local variable
  'ffpfsc'".** In the convert worker, the Temp-drive move-back fallback
  reassigned the `ffpfsc` variable, which made Python treat `ffpfsc` as
  local to the worker for its entire body — so the earlier reads (before
  that line ever ran) raised UnboundLocalError and every pipeline convert
  failed right after the build finished. The fallback now uses a separate
  `result_path` variable, leaving `ffpfsc` as a clean read from the
  enclosing scope. The built image itself was always fine; only the
  auto-convert step was affected.

### Added — live build progress (unified Build tab)
- **Detailed build status card with a 5-phase tracker.** During a build the
  unified Build tab now shows each pipeline stage (Scan Source → Create
  exFAT → Format → Copy Files → Compress/Finalize) with a per-phase state
  icon (done / running / pending), plus a live metrics grid: source,
  output, current file, progress (GB/GB), files (copied/total), speed, ETA,
  compression (ratio · level · workers), temp used + peak, temp free, CPU
  and RAM. Every metric degrades to '—' when a value isn't available rather
  than showing a fabricated number.
- **Per-file copy visibility.** The copy phase now drops robocopy's /NFL so
  the current filename and an exact copied-file count are shown — but only
  when the source has ≤ 50,000 files. Above that, per-file logging is
  skipped automatically and the display falls back to GB-copied / speed /
  ETA with a periodic file count, so huge-file-count sources aren't slowed
  by log spam.
- **PFS compression telemetry.** During mkpfs the card shows throughput,
  compression ratio, worker count and compression level (9) with a live
  ETA. mkpfs does not expose a per-chunk filename, so none is invented.
- **Temp-space tracking** (folder, currently used, peak used, free) so it's
  clear why large builds need scratch space, and **system stats** (CPU /
  RAM) via the newly bundled psutil.
- **Queue panel** now shows current / next / after, and **milestone log
  lines are timestamped** (e.g. '[16:32:04] Phase 4/5 — Copying game
  files') so the OUTPUT LOG reads like a build timeline.

### Fixed (post-release)
- **Converting an image to .ffpfsc across drives copied the whole source
  first.** When the source (e.g. D:) and the chosen output (e.g. F:) were
  on different drives, the staging step created its work folder on the
  OUTPUT drive, so the instant same-volume hard link failed and the tool
  fell back to copying the entire multi-GB .exfat onto the output drive
  before compression even began — a slow, redundant step. Staging now
  always happens on the SOURCE drive, so the hard link is instant and no
  source bytes are copied. The original file is still never modified (the
  pack step consumes the hard link, not the real file); only the final,
  much smaller .ffpfsc is written to the chosen output drive.

### Added (post-release)
- **Selectable PFS compression level.** A new control on the Build tab (under
  CPU cores) lets you choose the .ffpfsc compression level: 1 (Fastest),
  3 (Fast), 6 (Balanced — new default) or 9 (Maximum). PS5 game data is
  largely incompressible, so high levels spend a lot of CPU for almost no
  size reduction; 6 is a much better speed/size balance than the old forced
  9, and 1–3 are faster still with near-identical output size. The level is
  remembered and applies to every .ffpfsc route (Build pipeline, Convert,
  PFS tab). Any level mounts identically under ShadowMount — zlib
  decompresses level-independently, so the level only affects the encoder.
  To stay clear of the v3.6.1 memory-overflow regression, the worker count
  is automatically scaled to the level (lower levels run fewer workers) so
  faster compression can't outrun the disk writer and balloon RAM.

### Fixed (post-release)
- **Converting very large images to .ffpfsc could fail with "[Errno 22]
  Invalid argument" mid-compression.** mkpfs 0.0.6 compresses blocks in a
  multiprocessing pool; on Windows, a very large single file (70 GB+, i.e.
  over a million 64 KB blocks) packed with several worker processes can
  fault inside the pool's result handling. The convert step now detects a
  failed parallel pack and automatically retries once single-core
  (--cpu-count 1), which avoids the multiprocessing path entirely and
  bounds memory. It's slower, but compression isn't the long pole on a big,
  mostly-incompressible game image, and the retry only triggers on an actual
  failure — successful parallel packs are unaffected. The chosen compression
  level, temp-folder and paths are all preserved across the retry.
- **Build could hang forever right after "Selected filesystem".** The next
  step, source-media detection (HDD/SSD/network, used to pick a robocopy
  thread default), calls Windows WMI/Storage cmdlets (Get-PhysicalDisk,
  Get-Disk, Get-CimInstance) that can block indefinitely when the WMI
  service or storage stack is wedged — freezing the build at "Scan Source"
  with no error. Detection is now skipped entirely when a thread count is
  set (the app always sets one; the network /COMPRESS check uses a cheap
  UNC-prefix test instead of WMI), and on the auto-threads path it runs in
  a background job with a hard 8-second timeout, falling back to 'unknown'
  defaults if Windows doesn't answer.
- **Build could also hang right after the image mounted ("Creating &
  mounting" → never reaching "Formatting").** The post-mount "wait for the
  drive to appear" check and the post-format filesystem check both polled
  WMI (Get-CimInstance Win32_LogicalDisk), so a wedged WMI service stalled
  them the same way. Both now use WMI-free Win32 calls instead — Test-Path
  for drive readiness and System.IO.DriveInfo for the filesystem type — so
  no step in the build path depends on WMI any more.

### Changed (post-release)
- **mkpfs updated 0.0.6 → 0.0.7.** Notable upstream changes: packs are
  faster on game data out of the box (blocks must now gain ≥5% to stay
  compressed, and files smaller than one 64 KB block are stored raw instead
  of being pointlessly compressed); executables and platform files are
  skipped more thoroughly (.json/.txt/.png/keystone and everything under
  sce_sys/ and sce_module/ stay raw — slightly larger .ffpfsc output,
  faster packs, identical mounting behaviour); a temp-space preflight now
  fails fast with a clear error when the temp drive can't hold the
  compression spool; failed packs clean up their partial temp files; and a
  path-hash collision handling fix. Note: 0.0.7 does NOT change the
  parallel compression internals, so this app's level-scaled worker caps
  and the automatic single-core retry for very large files remain in place.

### Fixed (post-release)
- **Status card PROGRESS stayed blank during PFS compression.** The
  PROGRESS field only filled in from a byte count, which mkpfs doesn't
  provide while compressing — it reports a percent of input processed. The
  field now shows that percent during the Compress/Finalize phase instead
  of a dash. (CURRENT FILE and FILES remain blank in this phase by design —
  mkpfs exposes no per-file data.)
- **CPU readout could show 0% spuriously on its first sample.**
  psutil.cpu_percent() returns 0.0 on its first call (it needs two samples
  to compute a delta); the meter is now primed when the process handle is
  created so the first displayed value is real. A sustained 0% during
  compression is genuine, not a bug — it means the pack is disk-bound (the
  compression workers are idle waiting on I/O), not CPU-bound.
- **A large build could produce a tiny, useless .ffpfsc (e.g. 112 MB from a
  78 GB game) reported as "99.9% saved".** Root cause: robocopy returns as
  soon as its writes hit the Windows write cache, so after copying 70 GB+
  into the mounted image, gigabytes of data can still be sitting in RAM as
  dirty pages. The build then dismounted and immediately packed the .exfat
  into a .ffpfsc — but mkpfs read the on-disk image before the cache had
  flushed, saw mostly zeroes, and compressed them to almost nothing,
  yielding a near-empty image that still "succeeded". Two fixes: (1) the
  build now explicitly flushes the volume write cache to the image file
  before dismounting; and (2) the convert step sanity-checks the result — if the
  .ffpfsc is implausibly small versus the source image (under ~1% of a 2 GB+
  image), it's treated as a failed pack, the source .exfat is KEPT (never
  silently deleted), and a clear warning is logged instead of a bogus
  success. The misleading "% saved" figure (which compared against the full,
  partly-empty image size) is no longer reported for these bad packs.
- **Post-copy flush could hang the build indefinitely (same-day hotfix of
  the fix above).** The first cut of the explicit flush used
  `Write-VolumeCache` — a Storage-module CIM cmdlet that rides the same
  WMI / Storage Management Provider as `Get-PhysicalDisk`, the provider
  this release already stopped trusting for media detection because it can
  block forever. Field-confirmed on a 77 GB build: the cmdlet hung 22+
  minutes with ~0 disk activity while the data had long since hit disk
  (the user dismounted manually and the image packed to .ffpfsc perfectly).
  The flush is now `FlushFileBuffers` on a raw `\\.\X:` volume handle — a
  direct kernel call, no CIM, cannot WMI-wedge — run in a background job
  with a heartbeat log line every 15s (elapsed time included) and a 15-min
  hard timeout that falls through to dismount, which performs its own
  driver-level flush anyway. The build can no longer hang here. The flush
  is a single inline `FlushFileBuffers` call on a `\\.\X:` volume handle
  (P/Invoke added via `Add-Type` at script scope); with /J keeping the
  cache drained during the copy it returns near-instantly, and if it's
  ever unavailable the following dismount flushes at driver level as the
  safety net.
- **Robocopy /J (unbuffered I/O) now triggers on total payload size, not
  just single-file size.** The old trigger (any one file ≥ 4 GB) measured
  the wrong thing: a 77 GB dump made of 100 MB–3 GB files floods the
  Windows cache exactly the same — robocopy "finished" at 1.3 GB/s (RAM
  speed), deferring the entire physical write into the opaque post-copy
  flush. /J now engages when any file is ≥ 1 GB OR the total payload is
  ≥ 16 GB, so writes drain to disk during the copy: the copy phase shows
  real speed/ETA and the end flush collapses to seconds.
- **The status card no longer freezes during the post-copy flush.** The
  flush window had no `[n/4]` marker and no percent lines, so the phase
  tracker sat on "Copy Files" with a stale ETA (e.g. a frozen "10s") for
  its whole duration. The worker now recognizes the flush start, the 15s
  heartbeats, the completion line, and the timeout line: the tracker
  advances to Compress/Finalize, the status shows live flush elapsed time,
  and the stale copy ETA/speed readouts are blanked instead of left
  lying.
- **ShadowMount "Safe to unplug" could green-light an unsafe unplug
  (intermittent console crash).** The old flow wrote the
  `/data/shadowmount/STOP` sentinel, slept a blind 3 seconds, and showed
  a green "safe to unplug" — without ever verifying ShadowMountPlus saw
  the sentinel or finished releasing mounts. Cleanup runs roughly a
  second or two per mounted game, so 3s loses to any real library; and if
  the ELF crashed or was never sent this boot, the sentinel is ignored
  entirely while the dialog still claims safe. Unplugging with live
  mounts kernel-panics the console — hence "sometimes fine, sometimes
  crash". The flow is now a confirmed handshake: a temporary klog socket
  is opened first (saved klog port, default 3232; the Klog tab's own
  connection is untouched), then STOP is written, then the app watches
  the kernel log for up to 45 seconds for a ShadowMountPlus cleanup line
  (tolerant case-insensitive match for now: 'shadowmount' plus one of
  'cleanup complete' / 'shutdown' / 'released' / 'unmounted'), ticking a
  live "Waiting for ShadowMountPlus confirmation... Ns" status. The
  green "safe to unplug" dialog is shown ONLY on confirmation. If klog
  is unreachable, drops mid-wait, or the window times out, an amber
  warning is shown instead: STOP was sent but safety is unconfirmed —
  wait ~5s per mounted game and for an idle enclosure LED, check the
  Klog tab, or resend the payload. The temporary klog socket is closed
  on every path.

### Changed (post-release)
- **Compression defaults are now stable-first.** Default level is back to
  **9 (Stable / safest)** and the default worker count is capped at
  **min(4, cores)**. Level 9's slower workers keep pace with the disk writer
  and avoid the memory pressure faster levels can cause; the lower worker
  cap further bounds RAM use. The Build-tab dropdown now lists 9 — Stable
  (default), 6 — Balanced, 3 — Fast, 1 — Fastest; power users can still pick
  a faster level, but the tool no longer silently defaults to 6.
- **Build now verifies the copy landed before finishing.** After the file
  copy, the build checks that the mounted image actually holds at least ~90%
  of the source's data. If it holds far less (an empty or partial image —
  e.g. a "build" that finishes in seconds with nothing copied), the build
  FAILS loudly instead of producing a useless image. Combined with the
  pre-dismount cache flush, this guards both the "empty image" and
  "unflushed image" failure modes.
- **THE empty-image root cause: builds finished in ~20s with a full-size but
  empty .exfat.** Two compounding bugs, both fixed:
  1. The post-mount "wait for drive" check (rewritten in an earlier hotfix to
     drop WMI) used Test-Path on the drive root. Immediately after OSFMount
     mounts, the volume is still RAW (unformatted), so Test-Path "D:\" returns
     false — the wait timed out after 20s and the script threw BEFORE
     formatting or copying anything. The image was created at full size but
     never filled. The wait now uses [System.IO.DriveInfo]::GetDrives() to
     detect the drive LETTER's presence (which is true the moment the device
     mounts, RAW or not), with Test-Path only as a post-format fallback. Still
     no WMI, so it can't hang.
  2. The launcher treated "the .exfat file exists" as build success. OSFMount
     creates that file at full size the instant it mounts, so it always
     exists — even when the build failed right after mounting. A failed,
     empty build was therefore laundered into a "success" and fed to the
     .ffpfsc packer. The launcher now treats the PowerShell exit code as
     ground truth: any non-zero exit is a failure, the partial/empty image is
     deleted, and the convert step never runs on it.

## [3.6.1] - 2026-06-06

### Fixed
- **Intermittent hang/freeze during builds (thread-safety).** The UI
  refactor exposed a latent threading bug: background worker threads (the
  build runner, the mkpfs pipeline logger, and the drive-dismount helper)
  were updating Tk widgets directly. Tkinter/Tcl is single-threaded, so
  cross-thread widget access works most of the time but occasionally wedges
  or crashes the interpreter \u2014 the "hangs sometimes" reports. The output
  log now delivers worker-thread lines through a thread-safe queue drained
  by a main-thread pump, and every widget-touching UI helper
  (`_log`, `_log_clear`, `_set_status`, `_set_progress`,
  `_ffpkg_set_progress`, `_elog`/`_elog_clear`, `_update_extract_bar`,
  `_ffpkg_extract_log_line`/`_ffpkg_extract_set_progress`, `_render_queue`,
  and the unified Build tab's progress/render helpers) now detects an
  off-thread call and reschedules onto the Tk thread automatically. Builds
  no longer depend on every caller remembering to marshal manually.


### Added
- **Optional Extra Files (user-supplied file inclusion).** A new collapsible
  section in the Build tab lets you include your own files/folders in the
  image before packing \u2014 pick folders/files, choose a destination (default
  /app0), and optionally generate `/app0/ampr_emu.index` over the staged
  files so lookups resolve without launching first (for your own
  homebrew/app files). Everything defaults OFF; nothing is added unless you
  select it, and the original source is never modified \u2014 files are copied
  into the writable image only. Applies to exFAT builds and PFS built via
  exFAT; direct .ffpkg packing and re-packing an existing image can't inject
  (the build warns clearly and those jobs build unchanged). If the optional
  step fails (e.g. the index can't be generated), the build aborts with a
  clear error instead of packing an incomplete image. The logic lives in an
  isolated `ui/extra_files.py` module (`copy_optional_extra_files`,
  `generate_ampr_index`, `apply_optional_extra_files_stage`) so the build
  engine just calls one entry point. Selections persist across restarts.
- **Build tab: "Fastest builds & compression" guidance.** A collapsible
  tips panel in the Configure output card explains how to avoid the common
  disk-bound slowdown: put the dump, output, and Temp folder on separate
  physical drives; point Temp at a fast (NVMe) drive with enough free space;
  and that idle cores during compression mean the disk is the bottleneck,
  not the CPU. Defaults collapsed so it doesn't crowd the panel.
- **Report Issue button + diagnostic report.** The Credits footer now has a
  "\U0001f41b Report Issue" button beside Support. Clicking it auto-generates a
  timestamped diagnostic report
  (`exfat_builder_bug_report_YYYYMMDD_HHMMSS.txt` in the logs folder)
  containing the app version, OS, timestamp, and the full Output Log, then
  opens a card-style modal with four routes: GitHub Issues, Discord (copy
  `scottish_deckerr`), Telegram (copy `@deckerr97`), and Open Report Folder
  (reveals the .txt in Explorer to attach). The report is built by a
  reusable `create_bug_report_file()` helper returning `{path, filename}`,
  so future additions (settings snapshot, build summary, diagnostics, crash
  traces, system info) can be folded in without changing the UI.
- **Library & PS5 manager now list .ffpkg and .ffpfsc images.** The Game
  Library ("My Images") and the PS5 file manager previously scanned only
  .exfat files, so the compressed PFS images the Build tab produces
  (.ffpfsc) and .ffpkg images didn't show up. All three formats are now
  detected (locally and over FTP) and render with the correct format badge
  (.ffpfsc shows as "PFS"). Existing per-image actions — upload to PS5,
  reveal in Explorer, delete — already work on any format. (Note: "Open in
  File Manager" still applies only to .exfat, since that route mounts the
  image; the new "Mount as drive" on the Extract tab covers .ffpkg.)
  Dump Rename is unchanged: it scans game *dump folders* (by eboot.bin),
  not finished image files, so .ffpfsc doesn't apply there.
- **ffpkg Extract: "Mount as drive" for large images.** UFS2Tool's
  `extract` reads each file fully into memory and is capped at 2 GB per
  file, so games containing a single packaged file larger than that (e.g.
  It Takes Two's ~12 GB data file) can't be extracted directly. The
  Extract tab now has a **Mount as drive** button that mounts the .ffpkg
  read-only as a Windows drive letter (via UFS2Tool's `mount_udf` +
  Dokan) and opens it in Explorer, so you can browse and copy out exactly
  the files you need with no size limit. The button toggles to **Unmount**
  while mounted, an **Open** shortcut reopens the drive, and any mount is
  released automatically on app exit. If the Dokan driver isn't installed
  the app explains it and links the (free, one-time) download \u2014 the
  same kind of dependency as OSFMount on the build side.
- **Build tab: PFS direct from an existing `.exfat` / `.ffpkg`.** When
  PFS is the chosen output on the main Build tab, a new "PFS — source"
  toggle lets you pick **Existing .exfat / .ffpkg** instead of a game
  dump folder. Point it at an image you already built and it packs
  straight into a `.ffpfsc` (single `mkpfs pack file`) — no dump, no
  intermediate rebuild, no extraction. In this mode the "build
  intermediate via" radios are hidden (there's no intermediate), the
  source picker becomes a file dialog filtered to `*.exfat *.ffpkg`,
  and PPSA / title / version are read from the filename to pre-fill the
  output name. Your original image is never modified or deleted: it's
  staged via a hard link (or a copy across volumes) into a temporary
  `.pfs_stage` folder that is cleaned up after the build, and only the
  staged copy is consumed by the packer. Mirrors the standalone
  Build → PFS sub-tab's "Build from .exfat / .ffpkg" route, but inline
  in the unified Build flow with the mixed queue.

### Changed
- **Bundled mkpfs 0.0.5 \u2192 0.0.6.** Build now pins `mkpfs==0.0.6`
  (build.bat). 0.0.6 brings performance improvements, lower memory
  use, better Windows compatibility, and \u2014 most relevantly \u2014 fixes
  the cross-drive / exFAT temp-folder hardlink failures the PFS tab
  used to work around. PS5 + 32-bit inodes are now mkpfs defaults
  (the flags the app already passes), so this is a clean drop-in: no
  app-code or CLI changes were required. The non-ASCII filename
  fail-fast new in 0.0.6 is already pre-empted by the PFS tab, which
  stages an ASCII-safe nested name before packing.

### Improved
- **PFS packs write to the Temp drive during compression (big speed-up on
  the disk-bound case).** Previously the only contention relief was steering
  mkpfs's spool via `--temp-folder`, but the final `.ffpfsc` still wrote next
  to the source image — so on large games the source-read and output-write
  hammered the *same physical disk* at once, collapsing throughput to a few
  MB/s while the CPU sat idle (the "extremely slow" reports). Now, when the
  Temp folder is on a *different drive* than the source/output, the Build tab
  writes the .ffpfsc to the Temp drive during compression (so the read and
  write hit different disks) and moves the finished file to the output folder
  afterwards. The compressed result is far smaller than the source, so that
  move is cheap next to the time saved. A free-space check guards the Temp
  drive: if it can't safely hold the staged image (~2x the source size), the
  build falls back to writing beside the source instead of risking filling
  the Temp drive mid-pack. When Temp is unset or on the same drive as the
  output, behavior is unchanged. Still bottleneck-bound by physical disks: best results come from source, output, and Temp each on a
  separate drive — ideally an NVMe SSD for Temp.
- **PFS pack honors the Temp folder (faster on disk-bound builds).** mkpfs
  spools the compressed output to a temporary file before moving it into
  place; by default that scratch lives beside the source. The Build tab now
  passes your configured **Temp folder** to mkpfs as `--temp-folder`, so you
  can steer that scratch onto a fast, separate drive. On large PFS packs
  that are bottlenecked by disk I/O rather than CPU (symptom: low MB/s with
  cores nearly idle), putting source, output, and temp on different physical
  drives \u2014 ideally an NVMe SSD \u2014 can multiply throughput. When no Temp
  folder is set, behavior is unchanged.
- **Live progress during the PFS pack/compress stage.** The Build tab's
  progress row and the status bar now show what mkpfs is actually doing
  while packing to `.ffpfsc`: real percent of the input processed, live
  throughput and a normalised ETA — e.g. `Compressing → .ffpfsc · 43% ·
  compressing · 120 MB/s · ETA 5m 20s`. Previously the pipeline watched
  the output file's size, which barely grows until late because mkpfs
  spools — so long compressions looked stalled. The size-watcher is kept
  only as a silent fallback that speaks if no mkpfs progress line has
  arrived for 3 seconds. Applies to both PFS routes on the Build tab
  (from a dump folder and from an existing image).
- **PFS \u2014 "Build from .exfat / .ffpkg".** The PFS route that packs an
  existing image straight into a `.ffpfsc` (single `mkpfs pack file`,
  no extraction, for both `.exfat` and `.ffpkg`) is now labelled as a
  build-from-existing route instead of "Convert", so users who
  already have a built image can find it. Same engine and method as
  before \u2014 wording only.

## [3.6.0] - 2026-06-06

### Added
- **CPU core selection on the Build tab** — a "CPU cores" dropdown in
  the Configure-output card (values scale to the machine's core
  count). It drives the same robocopy /MT threads setting as
  Advanced → Build Parameters → "Threads (safe)", so the two controls
  stay in sync; picking a value clamps (1–128) and saves immediately.
- **What's-new dialog on launch** — a Steam-style release screen:
  MAJOR UI REFRESH hero, four stat counters (7 tabs / 12 UI
  improvements / 3 features / 100% compatible), three real screenshot
  highlight cards (Backports, Advanced, Settings — bundled under
  assets/whatsnew/), a What's-Improved checklist, a community
  supporters banner, and an integrated Support / Open Changelog /
  Let's Build footer. The amber PFS testing-phase notice is kept. The
  separate close-time Ko-fi popup is also kept (it fires on exit, not
  alongside this dialog); it can be removed in one line if preferred.
- **Support popup on exit** — a small thank-you dialog with the Ko-fi
  link (ko-fi.com/deckerr9746220). Either button continues the normal
  close path (settings save, temp cleanup, mount sweep).

### Changed
- **Credits — supporters**: the Ko-fi donations total was removed; the
  panel now simply thanks donors. Total downloads is fetched live from
  the GitHub releases API (the same figures as the github-release-stats
  page), with the optional donors.json value as the offline fallback.
  The "Support the tool" button now opens the project Ko-fi page.

### Changed — thread recommendation is now 1 (anti-fragmentation)
- The hardware detector recommended 16/32 threads on SSD/NVMe, which
  optimised raw copy speed but ignored that multi-threaded robocopy
  (/MT) fragments the output image — bad once it's mounted on the PS5.
  The recommendation is now **1 (single-threaded)** for every drive
  type. The detected model/kind still drives the device name and
  performance/health labels. Side effect: the default of 1 now reads
  as OPTIMAL in the build profile instead of being flagged CUSTOM, and
  the Threads guidance no longer implies "higher is better".

### Fixed — Advanced pane scrolling + layout (from screenshot feedback)
- **Scroll bug (root cause)**: the three Advanced sub-tab panes
  (Build Parameters / Post-Build / Language Stripper) built directly
  into non-scrolling frames, so content taller than the viewport was
  clipped — most visibly Post-Build's Danger Zone falling off the
  bottom. All three panes now build inside a scroll host whose
  scrollregion tracks the content height, so nothing is unreachable
  and future cards can't push content off-screen.
- **Build Parameters layout**: the cramped 300px right sidebar (which
  wrapped text and unbalanced the cards at higher Windows scaling) is
  gone. The four cards now sit in a full-width 2x2 grid with a
  full-width Recommendation Assistant beneath them — Recommended setup
  / Current build profile / Why these defaults across three roomy
  columns.
- **Post-Build**: the Automation Summary became a compact Automation
  Pipeline — the checklist and the Build → Verify → Log → Upload flow
  now hug the left instead of stranding the flow in empty space,
  reclaiming ~100px of vertical room.

### Fixed — Build Parameters layout (from live screenshot feedback)
- **Text clipping**: the forced-uniform 2x2 card rows squeezed the
  Filesystem card (cutting the "Locked. 4096…" help text) while
  stretching the ffpkg card with dead space. Rows now size to content
  and pairs equalize naturally.
- **Card balance**: the three ffpkg rows (block size, fragment, locked
  sector) moved from Filesystem layout into the ffpkg parameters card
  where they belong — Filesystem/Image pair on top, Performance/ffpkg
  pair below, all four visually balanced.
- **Alignment**: Write speed is now a proper label/control row aligned
  with the entries above it; int/text entries share one width.
- **Toggle status** chips became real pill badges (✓ Enabled /
  ○ Disabled).
- **Sidebar**: the Recommended card's border now matches the center
  cards; "Why these defaults?" copy shortened so the sidebar fits
  without clipping.
- **Typography**: larger page title and richer subtitle, bigger card
  titles/subtitles and row labels, more breathing room between rows.

### Changed — Advanced & Settings premiumization pass
- **Build Parameters** side rail gained compact hardware stat cells
  (Threads / Sector / Performance / Health, from the existing drive
  detection) inside the Recommended card, plus a **Current Build
  Profile** card mirroring Cluster / Sector / Threads / Retries /
  Bytes-inode live with per-row status dots and an overall OPTIMAL /
  CUSTOM / RISKY pill (red = the known-risky 4096 sector).
- **Post-Build** gained a full-width **Automation Summary**: a ✓/✗
  enabled-actions checklist and a Build → Verify → Log → Upload
  workflow strip whose steps light up as the matching toggles are
  enabled. The Danger Zone got a red header band and a DESTRUCTIVE
  badge. Every toggle row across Advanced now shows a live Enabled /
  Disabled status chip next to the control.
- **Language Stripper** summary gained a Selected cell and a live
  "Keep: …" line (both read from the future scan stats dict).
- **Settings**: OSFMount summary gained a Detected Path cell; Logs
  shows a premium "No logs available" empty state; Theme now uses the
  preview cards exclusively (the redundant radio row was retired —
  same var, same toggle path); Auto-Shutdown gained a live
  Trigger → Wait → Action workflow preview; SettingsCard headers got
  larger titles and more breathing room app-wide.

### Changed — Advanced & Settings dashboard pass
- **Advanced → Post-Build** became an automation dashboard: Upload /
  Verification / Logging / Image Output cards in a grid plus a
  full-width red-bordered **Danger Zone** for the delete-source
  toggles. Every card carries a live ON / OFF / ARMED state pill; the
  six setting rows keep their exact vars and callbacks.
- **Advanced → Language Stripper** became a feature page: top summary
  strip (Selected Folder — live, Languages Found, Estimated Saving),
  bottom summary (Space To Save / Files To Remove / New Estimated
  Size), and a large primary "Strip Selected Languages" action. The
  scan-derived cells read `app._adv_lang_stats` and show "—" until a
  scan backend populates it (none exists in this build yet).
- **Settings → Logs** became a dashboard: Total Logs / Total Size /
  Failed / Last Log cells plus a Recent Logs table (newest six,
  double-click opens the file), refreshed automatically after builds
  and Clear all logs. Open / Clear buttons unchanged.
- **Settings → Theme** gained two selectable preview cards (Dark
  Purple / Light) with mini window mockups; clicking one drives the
  same `_theme_var` + `_toggle_theme` path as the radios below.
- **Settings → PS5 FTP** summary strip gained an **Auto Upload** cell
  mirroring the pane's auto-upload-after-build toggle.
- `ui/tab_settings.py` now imports `os` explicitly instead of relying
  on the star-import.

### Changed — Backports / Convert / Dump Rename / History / Advanced / Settings / Credits presentation pass
Second presentation pass (after the PS5 section below) bringing the
remaining seven tabs to the Build-tab visual language, matched against
the v3.6/v3.7 design boards. No backend, workflow, pipeline, or
settings-storage logic was touched.

- **Backports — Games** cards now carry the SDK badge on the cover,
  the dump size and date, the source folder, and a per-card action row
  (Queue toggle, Process, ⋮ menu with open-folder). A bottom stats
  strip shows Games / Queued / Completed / Estimated queue time.
  Size and date are computed asynchronously alongside the existing SDK
  detection — display only.
- **Backports — Auto Backport**'s selected-game banner became a full
  hero card: cover, title/PPSA, and a live Detected SDK / Target
  Firmware / Patches / Status strip with a READY TO PATCH badge fed by
  the existing detection vars. The form below is unchanged.
- **Backports — Results** entries became status-edged cards (cover
  tile, PPSA chip, zip chips with NOT FOUND state, Open Folder / Open
  ZIP) with All / Worked / Failed filter pills and live counts. The
  It Worked / Didn't Work workflow and its file handling are untouched.
- **Convert** gains a selected-image hero (game parsed from the
  filename, source → output format, size, READY TO CONVERT badge) and
  compact .exfat → .ffpkg flow chips on both cards.
- **Dump Rename** gains a four-cell stats strip (Dumps Found / Matched
  / Unknown / Already Named), a per-row outcome chip (✓ Will rename /
  ⚠ No match / ✓ Already OK), and the Rename button now shows the live
  selection count.
- **History** rows gained a small async cover thumbnail next to the
  game title, matching the Library cards.
- **Advanced**'s "Recommended for your setup" card got a stronger
  accent border.
- **Settings** sections gained dashboard summary strips above the
  controls: OSFMount (version, detected status, last checked,
  architecture — read from the executable itself), Build (temp usage,
  retries, retry wait, app version), Logs (file count, folder), PS5
  FTP (IP, port, reachability), Notifications (sound state), Theme
  (current theme + palette preview), and Auto-Shutdown (action, delay,
  active rules).
- **Credits** became a dashboard: identity hero with icon tile,
  contributor tile cards, and a supporters panel with a stats strip
  (total supporters, Ko-fi total, downloads — the latter two read from
  optional `kofi_total` / `total_downloads` keys in donors.json and
  show "—" until added). Donor loading is unchanged.

### Changed — PS5 section presentation pass
Pure presentation pass bringing the whole PS5 section in line with the
Build-tab visual language (hero cards, stat strips, library cards, shared
empty states). No protocol, transfer, or workflow logic was touched.

- **ShadowMount+ / MicroMount** now land on an **Overview dashboard**:
  one summary tile per configuration section showing live values from
  the editor rows (click a tile to open the existing editor), plus a
  Recent Activity panel (last payload send / config load / config push
  / log fetch, recorded from the existing status line). An Overview
  row was added to the section rail; the editors, dirty tracking,
  save bar, and search are untouched. The ShadowMount+ hero also
  gained a per-image **Rules** count cell.
- **Y2JB** gained a deployment hero strip (PS5 IP / FTP port / DPI
  port / live install state), a Quick Actions card (Browse PS5,
  Upload Package, Open etaHEN folder — each jumps to the existing FTP
  sub-tabs), and an Install Queue panel mirroring the live install
  progress with a session activity feed and last-installed time.
- **Payloads** gained a payload-bus metrics strip (payload count,
  console IP, default port, last-sent time recorded from the status
  line). Per-card Send buttons already existed and are unchanged.
- **PS5 Manager** is now a "PS5 Control Center": hero card with live stats
  (IP, FTP, storage used/free, games on PS5, local images) fed by the
  existing refresh, plus a quick-actions row that jumps to the other PS5
  sub-tabs. Firmware / etaHEN / temperature cells are present but show "—"
  (no data source in the current refresh worker — wired for a future pass).
- **FTP — Quick Upload** is now a transfer dashboard: connection / target
  path / upload-state strip, a connection-information card, and the upload
  form, progress, and log split into discrete cards.
- **FTP — PS5 Browser** gains a stats strip above the dual panes
  (connection, current path, files listed, selection, upload queue), and
  the transfers panel summary now reflects active/cleared state.
- **Klog Monitor** gains a live stats strip (total lines, lines/sec,
  warnings, errors, connection) derived from the existing line buffer via
  a 1-second UI poll — the stream socket and parser are untouched.
- **Payloads** list rows became spaced library cards (file chip, port,
  per-payload IP, last-sent) and the detail pane gained a READY/MISSING
  badge, effective port, and last-sent facts. "Last sent" displays "—"
  until a future pass records it (recording would be a logic change).
- **Y2JB — Install** replaced the stacked region fields with three
  side-by-side USA / EU / JP region cards (PPSA id, patchable badge, PKG
  picker, readiness status, install button). Same DPI install workflow.
- **ShadowMount+ / MicroMount** toolbars became hero cards with config
  stats (sections, port, config source, live status; MicroMount also
  mirrors target dir / scan paths / interval from the form) and the same
  action buttons. The settings editors below are untouched.

## [3.5.3] - 2026-06-05

First release since 3.4.0. The headline is PFS / MicroMount support — none
of it existed in 3.4.0, so the entire PFS tab and its workflows are new to
anyone updating from the public build.

### Added — PFS / MicroMount
- New **PFS** tab with three workflows: build a dump folder into a PFS image,
  convert an existing image, and extract a PFS image back to a folder.
- **Build**: pack a PS5 game dump into a mountable PFS, with an output-format
  toggle — `.ffpfsc` (compressed container, smaller on disk) or `.ffpfs`
  (uncompressed, full console read speed, single fast pass, no temp file).
- **Convert**: turn an existing `.exfat` or `.ffpkg` straight into a `.ffpfsc`
  in one `mkpfs pack file` — no extraction, no OSFMount.
- **Extract**: unpack a `.ffpfs` or `.ffpfsc` to a folder.
- `mkpfs` bundled and run in-process (works in the frozen exe), with a build
  queue, live progress, and CPU-core selection.

### Fixed
- **Containers now mount on ShadowMount+/MicroMount.** The nested image was
  written as `.pfs_image.dat` (leading dot); the mounter only recognises a
  nested PFS named exactly `pfs_image.dat`, so earlier containers mounted
  empty. Any `.ffpfsc` built before this must be re-packed.
- Nested `.exfat` / `.ffpkg` images keep their extension so the mounter
  recognises them.
- Removed mkpfs `--verify` post-create read-back — builds are roughly twice as
  fast, with byte-identical output.

### Changed
- Convert no longer extracts first (was OSFMount + robocopy for exFAT, UFS2Tool
  for ffpkg) — both formats now pack directly.
- Mounts left open (file manager, ffpkg editor, a build) are dismounted
  automatically and safely when the app closes.
- Removed an orphaned PFS-cards module.
- Extract guidance clarified: an uncompressed `.ffpfs` unpacks straight to game
  files, while a `.ffpfsc` unpacks to its nested image.
