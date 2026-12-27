# exFAT Image Builder 5.5.0 · release notes

5.5.0 runs on **Windows, Linux and macOS**. Pick the download for your
system and check it against `SHA256SUMS.txt`.

**Windows 10 / 11:** download `exFAT Image Builder.exe` (GitHub lists it as
`exFAT.Image.Builder.exe`) and run it: one file, nothing to unzip or install,
no administrator rights, no OSFMount, no .NET, no Python, no VC++
Redistributable. The first start unpacks the program once to
`%LOCALAPPDATA%\kerrdec97\exFAT Image Builder\runtime` (with `portable.txt`
next to the exe: beside the exe instead). Antivirus removes the exe? Download
the **folder edition** (`exFAT-Image-Builder-5.5.0-win64-folder.zip`) instead:
the same program, already unpacked. Extract it anywhere and run the exe
inside.

**Linux (64-bit x86, Ubuntu 22.04 or a distribution of the same age or
newer):** download `exFAT-Image-Builder-linux-x86_64.AppImage`, make it
executable (`chmod +x`, or Properties › Allow executing) and run it. Or take
the folder edition `exFAT-Image-Builder-linux-x86_64.tar.gz`: extract it and
run `exfat-image-builder` inside. FPKG packages run Sony's Publishing Tools
through Wine, so install your distribution's `wine` package for those.

**macOS 13.3 or later:** `exFAT-Image-Builder-macos-arm64.zip` for Apple
Silicon (M1 and later), `exFAT-Image-Builder-macos-x86_64.zip` for Intel
Macs. Unzip it and move the whole **exFAT Image Builder** folder where you
like (for example into Applications): keep the app and the `tools` folder next
to each other. The first time, macOS says it cannot check the app: open it
once, then System Settings › Privacy & Security › **Open Anyway**. The app is
not signed by Apple: if macOS still refuses it, or says it is damaged, open
Terminal in that folder and run `xattr -cr "exFAT Image Builder.app"`. FPKG
builds use Wine, which the app downloads once when you first need it. On
Apple Silicon, they need Rosetta 2 (macOS offers to install it).

## What's new in 5.5.0

Most of the waiting is gone, Verify notices more, and the queue keeps jobs out
of each other's way. Your images don't change: the same game gives the same
image, byte for byte, as before.

* **Much less waiting.** On our test PC, the first build of a freshly copied 2 GB
  game went from 20 to 5 seconds as exFAT and from 29 to 6 seconds as FFPFSC.
  Converting FFPKG to exFAT went from 31 to 4 seconds, extracting an FFPKG from
  26 to 3. The default FFPFSC compression now needs a third of the processor
  time, and the files come out identical.
* **Converting needs no spare room any more.** The game goes straight from one
  image into the other. It used to be unpacked to a temporary folder first,
  which took the space of the whole game and most of the time.
* **Verify notices more.** An image that was cut off while copying, a folder
  that lost its list, a damaged zstd pack inside a packed game: all of those
  passed before and are found now. The page also says honestly what each format
  can prove on its own. Only a comparison with the game folder, or the `.sha256`
  file, proves every byte.
* **A damaged image is stopped everywhere.** An image that Verify would fail is
  no longer extracted, converted or packed either. Before, the folder could come
  out empty and still be called verified.
* **Fewer surprises when something goes wrong.** A full drive is called a full
  drive in every job, an extraction that a crash or power cut interrupted can
  simply be run again, and Pause and Retry in the queue do what they say.
* **USB drives are really read back.** Right after a build, the image is still in
  your PC's memory, so a check says little about the stick. On external drives
  the app now makes Windows forget it first and reads the drive. A build to a USB
  drive takes a bit longer because of that. You can turn it off, or on for every
  drive, under Settings › Verification.
* **One Shot tells you right away if the drive is too full**, not after half an
  hour of backporting. If a folder holds several games, you pick the one you
  want.
* **A calmer queue.** Two jobs can't save to the same file, two jobs don't fight
  over one hard disk, and a job waits when there isn't room for both. The row
  tells you what it is waiting for. New: Retry all that failed, Run next, Move
  to the end, and the time left for the whole queue.
* **Send to PS5…** sits on every finished image and in the Library.
* **Clearer pages.** Free space where you need it, a plain answer to "what
  happens to my files if I cancel?", and settings that show the folder they
  really use.

Two things behave differently. A cut-off `.ffpfs` or `.ffpfsc` now fails Verify
and can't be converted (you can still extract what's left of it). And with
several jobs at a time, only one works on a hard disk; Settings › Performance
has the switch.

## What's new in 5.4.0

The Backport tab now works the way PS5 Backport GUI does. It has the newest
engine (0.3.6-test9), the same options and the same fixes.

* **Bad dumps are caught first.** Before a run, every ticked game is checked
  for files that are cut off, empty or still encrypted. You hear about it in
  seconds instead of minutes into a build, and the good games still get built.
* **It asks before a risky build.** If a game needs a function that a firmware
  doesn't have, you get to choose: skip it, or build it anyway. You can also
  run that check on its own without building anything.
* **Tell it which console you have.** Set your firmware under Backport
  settings and the tab tells you which Target SDK will load on it.
* **Backport straight from a .pkg.** Fake packages work as a source, using
  your own copy of fpkg-cli. This one is new, so keep the ZIP as well.
* **Add DLC reads your own dlc_emu.ini**, and keeps the keys that are in it.
* **Better crash explanations.** More kinds of crash, and it says how sure it is.
* **A tidier tab.** Only the options PS5 Backport GUI has. The PS5 Pro GPU fix
  moved to Backport settings › Troubleshooting, and everything for a ZIP you
  pick yourself is under More tools.
* **FPKG updates from a dump.** Build image › FPKG › Backport no longer insists
  on a base package: with just a dump, it builds the base package for you and
  then the update. Thanks to venomsrt10 for reporting it. This is also where
  you make an update package now; the shortcut on the Backport tab is gone.

## What's new in 5.3.2

A small fix release for FPKG packages: two false alarms are gone. Nothing
else changed, and packages and images are byte for byte what 5.3.1 builds.

* **No more false alarm for backported games with VRR.** Building an FPKG
  from a backported game that supports VRR ended with "img_verify reported
  a problem … check it before use". The message behind it ("Required System
  Software version < 05.00 (VRR flag requirement)") is one of Sony's rules
  for store submissions, not a fault in your package. The app knows it now:
  the build is marked verified, and the result says in plain words what the
  message means. Thanks to the user who sent the log.
* **Verifying a package no longer fails for every dump.** Image tools ›
  Verify said "failed" for any package built from a dump, because Sony's
  tool always complains about the game's executables there. It now judges
  the messages the way a build does: the usual ones pass, a real problem
  fails, and the result names that problem.

The red "Result : ERROR" at the end of Sony's check still shows in the log.
That is normal for a package built from a dump: what counts is the app's
own line under it.

## What's new in 5.3.1

A release about trust: the checks got stricter, the performance modes do
what they say, and the app tells you what to do when something fails. Three
small things are new. The images themselves are byte for byte what 5.3.0
builds.

* **New: is my image still good?** Turn on Settings › Verification › "Write
  a fingerprint file beside each image" and every exFAT, FFPKG or PFS build
  leaves a small `.sha256` file next to the image. Later, Image tools ›
  Verify compares the image with it and tells you if a copy, an upload or
  the drive changed even one byte. It is off by default because the image
  is read once more after the build. The file is an ordinary `sha256sum`
  file, so you can check it without the app too.
* **New: "Which format do I need?"** A link on the Format card of Build
  image and One Shot. Two questions (how you will use the game on the
  console, and what matters most to you), one suggestion with the reason,
  and a button that picks that tile for you.
* **New: start the queue later.** On the Queue page, set a time and the
  waiting jobs start then: set the list up in the evening and let it run
  overnight. Keep the app open and the computer awake until that time.

* **Verification catches more.** I changed one byte at a time in finished
  images to see what "Verified" lets through. For FFPKG and PFS images it
  let through damage in the parts no file read touches. Builds now read
  those parts back and compare them with what was meant to be written, also
  when verification is switched off. A build that does not match fails and
  nothing is saved. exFAT has checksums of its own that already caught
  this (all but the volume label).
* **Low impact and Balanced really hold back now.** Until now they mostly
  changed how many threads a build used, and did nothing for exFAT and
  FFPKG. Now the whole build runs at a lower CPU and disk priority in those
  modes, so the PC stays usable while it works, and on an idle PC it is
  hardly slower. (On Linux the disk part needs the BFQ scheduler.)
* **A failed job says what to do next.** Under the error there is now one
  plain sentence in your language: free up space, check the drive, set up
  the tool in Settings, and so on.
* **Convert no longer builds a broken image from renamed files.** Some
  games hold two files whose names differ only in upper and lower case.
  Windows and macOS drives cannot keep both, so a conversion that unpacks
  first used to rename one and still say "Verified". It now stops and tells
  you how to convert that image instead.
* **One Shot double-checks your game folder.** After the backport step it
  compares the folder with what it saw before. If anything in it changed,
  the job stops and nothing is built from it. Cleaning up its temporary
  links can no longer touch a read-only flag on your own files.
* **Tidier pages.** The exFAT card on Build image shows only Speed; cluster
  size and image size moved under Advanced options, where Automatic is
  right for every mounter. Home has a One Shot button. The Backport page
  no longer cuts off its Activity buttons in a small window. One Shot's
  firmware note is clearer about what the SDK number means.

Not tried on a console yet: nothing here changes what ends up on the
console, but One Shot's new check has only met the test engine, the Mac
side of the performance modes has only been built by CI, and the format
helper only repeats what the app already says about each format. If something looks
off, please open an issue with the job's log.

## What's new in 5.3.0

One Shot, three things you asked for, and Kraken Mount joins ShadowMount+.

* **One Shot.** A new tab that does the whole job in one go. Pick your game
  folder, your console's firmware (4.xx to 13.xx) and the format you want,
  press **One Shot**, and the app backports the game with the bundled engine
  and builds that format from the backported game: exFAT, FFPKG, FFPFSC,
  FFPFS, a packed folder, a ZSTD image or FPKG. For FPKG you get two
  packages: the clean base game and a small backport package that installs
  over it, so if you update your firmware later you only need a different
  backport package, never a new base (tick **Both backport packages** to get
  the 4.xx and 5.xx+ ones together). Your game folder is never changed: the
  backport is laid over links to your files in a temporary folder, so there
  is no full copy of the game unless it sits on a drive that can't link
  (an exFAT USB drive, for example), and the page tells you which before you
  start. The backport ZIP is kept next to the result by default. **Remove
  languages** is there too, as a beta and off by default. While One Shot
  backports, the Backport tab waits for it, and the other way round. None of
  this has been tried on a console yet, so please tell me how it goes.
* **Make smaller (#101), in beta.** Pick a `.pkg`, `.exfat`, `.ffpkg`, `.ffpfs` or
  `.ffpfsc` in Image tools (or several in the Library) and press **Make
  smaller…**. Tick the languages you play in, and you get the same kind of
  file back without the others, compressed at the level you choose where the
  format has compression (FFPFSC and FPKG; 9 is the smallest). The removed
  files go into a ZIP next to it, so Library › Languages › Restore can put
  them back. Your original is not touched. You need free space for the
  extracted game while it works: the sheet tells you how much, per drive,
  before you start. Packages need Sony's Publishing Tools, as for any FPKG
  build.

  This is a beta. Removing languages has only been tried on a few games, and
  I can't test every game and format on my own, so check that the smaller
  copy starts before you delete the original. If a game breaks, please open
  an issue with the game's title ID, the format and the job's log: your
  reports are what makes this feature reliable. The same goes for Library ›
  Languages.
* **Update or remove the AMPR runtime in games you already built.** The
  Library now shows which runtime each game and image carries (for example
  `ampr-emu-ng 0.3.3`). **Runtime… › Update runtime…** puts this app's
  ampr-emu-ng 0.5.0 (or a `libSceAmpr.sprx` you choose) into folders,
  packed folders, `.exfat` and `.ffpkg` images in place, brings
  `ampr_emu.index` up to date and checks the result. **Remove runtime…**
  takes it out of games that are not packed, as Kraken Mount 0.4.3
  recommends for games that carry their own. PFS images can't be changed in
  place: convert them first.
* **Kraken Mount.** PS5 connect recognises Kraken Mount as well as
  ShadowMount+: the console card names whichever answers, and free space comes
  from Kraken Mount when ShadowMount+ isn't running. The new **Mounters ›
  Kraken Mount** tab checks and installs the runtime in Kraken Mount's own
  folder (`/data/krakenmount/ampr/`) and edits its `config.toml` with a check
  as you type. Run one mounter at a time.
* **Backport as a package (#102).** After a backport, **Make a package…**
  (under Activity on the Backport tab, or in the game's details) opens Build
  image with the game and its backport filled in, ready to build an update
  package. Build image › FPKG › Backport now also takes backports packed as
  `.7z` or `.rar`, not only ZIP or a folder.
* **PS5 Backport engine 0.3.5-test8**, bundled for Windows, Linux and macOS.
  It brings four new tools to the Backport tab. **Explain a console crash**
  (in Backups & support, or a game's menu) reads the console's kernel log,
  straight from PS5 connect or a saved log or PS5_logs ZIP, and tells you in
  plain words what stopped the game, and for a missing system function which
  one. You can copy the text into your report; nothing is sent anywhere.
  **Report a test result** opens the GitHub form already filled in with the
  game and how it was built. **ShadowMountPlus 1.7 package** puts a backport
  into the folder layout ShadowMountPlus 1.7 reads from
  `/data/homebrew/backports/`. **Extra builds** (the + beside Target SDK) makes
  the SDK builds and a PS5 Pro build you tick right after each game's backport,
  so one run covers several firmware versions. None of the four has been tried
  on a console yet. The engine itself is the same as test7's:
  dumps made with dump_runner build again (#40), games that keep data files
  looking like executables, such as TMNT: Splintered Fate, no longer stop the
  build (#41), and games that call the low-energy CPU function on firmware
  below 12.70 get a stand-in for it (#39). New in Options: **Allow a Target
  SDK above a game's own SDK (untested)**, for an old-SDK game whose FW 4xx
  build has problems. With it on, Start Backport and the SDK rebuild build such
  a game with the Target SDK you choose; that build then needs that firmware.
  Nobody has seen it work on a console yet, so it is off every time the app
  starts. Add DLC also says plainly when a site doesn't list the game.
* **Mac updates:** the update check now finds the macOS zip as well as a disk
  image, so from 5.3.0 on a Mac is told about new versions like Windows and
  Linux are.
* **A much smaller Mac download.** The Mac editions no longer carry Wine, so
  they are about 400 MB smaller. The first time you build an FPKG package,
  the app offers **Download Wine** (about 64 MB): it fetches it once from this
  project's GitHub release, checks it and keeps it, so later builds and app
  updates don't download it again. Already have Wine installed? Then it just
  uses yours.
* **Languages:** the new texts are in all 42 languages.
* **Support the project.** This app is made by one person, and it has come
  this far because of the people who use it, report problems and ask for
  features. If it has helped you and you'd like to say thanks, there's now a
  Ko-fi page: [ko-fi.com/deckerr97](https://ko-fi.com/deckerr97) (also under
  **About › Support the project**). It's entirely optional; the app stays the
  same either way.

## What's new in 5.2.0

The big one: the app now runs on Linux and macOS as well, built from the same
code as the Windows version, with the same pages, formats and checks. And
three of your reports are fixed.

* **Linux and macOS.** Everything you know from Windows: exFAT, FFPKG, PFS and
  packed-folder builds (also straight from a ZIP, 7z or RAR), Image tools, the
  Library with Check dump and Repair, the Queue and its monitor, PS5 connect,
  and the Backport tab with the engine's own Linux and macOS builds. FPKG
  packages and backport updates use Sony's Publishing Tools through Wine; DLC
  packages use fpkg-cli's own Linux and macOS builds. The download carries
  them, so there is nothing to set up (on Linux, Wine comes from your
  distribution). Settings and logs live in `~/.config/exfat-image-builder` and
  `~/.local/share/exfat-image-builder` on Linux and in
  `~/Library/Application Support/exFAT Image Builder` on macOS. On Linux a
  `portable.txt` next to the AppImage, or in the folder edition, keeps
  everything beside it, as on Windows. Sleep or shut down after the queue,
  keeping the computer awake while a job runs, Low impact priority and Show in
  folder work the way each system does them. On a Mac, names that differ only
  in letter case or accents are one file, as the Mac's disk sees them, so
  extracting renames such a file instead of writing over it. The Linux and
  macOS versions are new: if something behaves differently from Windows,
  please open an issue.
* **PS5 Backport engine 0.3.5-test5**, bundled for Windows, Linux and macOS:
  **Add DLC…** on the Backport tab finds a game's DLC (in its own files and,
  if you allow it, online) and adds the DLC emulator with a `dlc_emu.ini` for
  the DLC you tick to the backport; the PS5 Pro option is now **PS5 Pro
  console (Pro FW 9.00+)**; and the engine's own fixes.
* **Backport updates check the base package first (#100).** An update can only
  be built against a base package made by Sony's Publishing Tools. A base built
  by another engine (LibProsperoPkg, as in PSVIETHOA's built-in mode or
  fpkg-gui) made the Publishing Tools stop with "NAPS metadata missing" at the
  very end. Now such a base is refused the moment you press Build, with the
  two ways out: rebuild the base with the Publishing Tools, or build a full
  package with the backport files.
* **DLC folders in an FPKG build (#95).** Build image › FPKG › App has **DLC to
  include**: add each DLC's extracted folder (the one with its own
  `sce_sys/param.json`) and it goes into the package as the next free
  `addcont` folder, with its entry in the packaged `dlc_emu.ini`. Your game
  and DLC folders are not changed. The game needs the DLC emulator in
  `fakelib`, which the app checks before it starts.
* **Repair a dump (#26).** When Library › Games › **Check dump…** finds
  something it can fix, **Repair…** shows the plan and then does it in one go:
  junk and leftover files to the Recycle Bin (the Trash on Linux and macOS),
  the originals put back from the app's backup when the dump was backported
  before, a backport for your console's firmware, and the dump checked again,
  with **Build image…** one click away. What it cannot fix (a missing
  `eboot.bin` or `param.json`, still-encrypted executables) is listed, and a
  broken dump is not backported.
* **Languages:** the new texts are in all 42 languages.

## What's new in 5.1.0

The big ones: images and packed folders are built straight from a ZIP, 7z or
RAR without unpacking it first, compressed exFAT is now a clear choice on the
exFAT tile, there is a new single-file ZSTD image, and the bundled ampr-emu-ng
and Backport engine are newer. If something does not behave on your console,
please open an issue: they are read and answered.

* **ZSTD image (experimental), GitHub #98.** A new format tile on the Build
  page: one `.zstd` file, an exFAT image with the game in zstd packs, for
  Kraken Mount MOD. ShadowMount+ does not mount the name: rename the file to
  `.exfat` for it. `.zstd` images open everywhere images open (verify,
  extract, convert, edit, compare, Library, PS5 connect lists); a file that is
  a plain zstd stream or not an exFAT image is refused with a clear text.
* **Build straight from an archive, GitHub #37.** exFAT, FFPKG and
  uncompressed PFS (`.ffpfs`) images are built directly from a `.zip`, `.7z`
  or `.rar`, and compressed PFS (`.ffpfsc`) directly from a `.zip`: one pass
  through the archive, nothing is unpacked to disk, so the temporary drive no
  longer needs room for the game. Builds with zstd packs (compressed exFAT,
  ZSTD image, FFPKG and PFS with packs, packed folder) pack the game straight
  from the archive too: only the packs and the loose files are written, as
  from a folder, and from a `.7z` or `.rar` the packs' data also waits in the
  temporary folder (up to the packs' size) until the packs are written in
  order. The images and packs are the same, byte for byte, as when the
  archive was unpacked first. Every entry's checksum is verified while it is
  read, and the result is read back and checked before it gets its name.
  FPKG packages, an `.ffpfsc` from a `.7z` or `.rar`, PFS with per-file
  compression and an archive of an already packed game still unpack the
  archive first; the Build page and the job log say which way a build goes
  and why.
* **Compressed exFAT is a visible choice.** The exFAT tile starts with
  **Image type: Standard / Compressed**. Compressed is the same `.exfat`,
  smaller, with the game's files in zstd packs (it replaces the "Compress
  game files" switch further down the tile).
* **ampr-emu-ng 0.5.0** is the bundled runtime for zstd packs (was 0.3.3).
  The pack format is unchanged. `.ini` files are never packed; a game that
  already carries a newer runtime gets a warning; the mounter notes name
  ShadowMount+'s `[emulators]` keys and Kraken Mount.
* **PFS images:** no directory entry crosses a block any more, so `.ffpfs` /
  `.ffpfsc` images with very large folders can be read by the package builders
  that parse a directory block by block. Images of games without such folders
  are byte for byte as before.
* **Backport tab:** the bundled engine is the testing build
  **PS5 Backport GUI 0.3.5-test4** (0.3.4 can still be bundled with
  `-DFW_BACKPORT_ENGINE_VERSION=0.3.4`). New: Offline mode, "Restore needed"
  and "Needs SDK ≤ N" states, the 0.3.5 space rules, no job while the
  standalone program runs, Dump check hands a game over to the Backport tab
  (#26), a clearer Target SDK caption (#92).
* **Libraries:** zlib 1.4 (was 1.3.1) and LZ4 1.11.1 (was 1.10.0), which fix
  memory-safety and decoding bugs in the code that unpacks compressed data.
* **FPKG:** the FPKG tile takes ZIP, 7z and RAR dumps like the other tiles
  (#37); "Title for all languages" writes a changed title for every language
  of `param.json` (#94, on by default). An FPKG made from a PFS image leaves
  out the `.pfskeep` markers.
* **Queue:** "Only after this run" for the action after the queue (#96).
* **Closing the app:** running jobs are stopped and recorded before the window
  goes; a job that ends while the app closes keeps its result; closing asks
  when a PS5 tool or a backport run is still at work; Windows is told the app
  is busy at log-off; update checks and downloads are not kept across
  restarts; a queue that cannot be saved is reported.
* **PS5 connect:** bounded FTP reads (log tail, download ceiling, listing
  limits), kernel log lines handed over in batches, the ShadowMount+ editor
  warns when `auto_update_ampr` would replace ampr-emu-ng, "Send" instead of
  "Push", "Start log" / "Stop log".
* **Settings:** Storage lists the Backport tab's folders (#90, #91); a copy is
  not made portable when its settings cannot be saved.
* **Interface:** the status bar says when a backport run is on, one table
  header style, the percent sign in right-to-left languages, screen readers
  read the format tiles as a choice.
* **Tests:** a new end-to-end format matrix (`tst_format_matrix`): every
  source kind into every format, extract, compare by SHA-256, conversions,
  edits, difficult names, cancellation.

## What's new in 5.0.3

**FPKG packages built with 5.0.2 could crash on the console** ("Game or App
Error", SIGSEGV in `eboot.bin`) although the same dump runs from an image and
packs fine with the PSVIETHOA FPKG Builder. This version builds packages the
way that tool's current release (3.1, Sony toolkit `sdk-fpkg279-fix15`) does.
Rebuild packages made with 5.0.0 – 5.0.2. Images (`.exfat`, `.ffpkg`, PFS) are
not affected.

What was different, and is now the same:

* **The package keeps the game's SDK version.** A dump often has
  `sdkVersion` 0 in `param.json`. The version is now read from `eboot.bin`
  and written into the package, and the required system software version is
  raised to it when it is lower. The log shows both changes.
* **The game's own PlayGo layout is kept by default.** The chunk count comes
  from the dump's `playgo-chunk.dat`; with `playgo-ficm.dat` and
  `playgo-hash-table.dat` each chunk keeps its name and languages and every
  file goes back into its chunk. Before, every package got 100 generated
  chunks unless "Reuse the dump's PlayGo chunk table" was switched on. Every
  scenario still lists every chunk and every chunk is installed before the
  game starts. Tables that are damaged or misnamed give a warning and
  generated chunks, as before.
* **Generated chunks: the game data is no longer tied to one language.**
  Without usable tables, chunk 0 now carries every language and each language
  gets its own chunk after it. Before, chunk 0 (all the game files) was marked
  as the first language only.
* **Executables are corrected the same way.** A `.sceversion` trailer that
  sits a few bytes too early is moved to where Sony's publisher looks for it
  (in a copy, the dump is not changed). This is what the checker's
  "Format of the SELF file is not valid (…, sceversion format)" was about.
* **Activity archives.** A `sce_sys/uds/udsNN.ucp` that `npbind.dat` names but
  the dump lacks, or that belongs to another game or cannot be read, is
  replaced by an empty archive so the package builds; a stale digest is
  corrected. "Fix trophy and UDS archive digests" is now on by default, and an
  archive it cannot read is packed as it is (with a warning) instead of
  stopping the build.
* **More dump leftovers are left out**: `entitlements.txt` and
  `entitlement_key.dat` (written by pfsdump), Unreal Engine settings written
  while a dump ran (`…/Saved/Config/<platform>/*.ini`), and a
  `playgo-languages` folder from an extracted package.
* **Up to 800 PlayGo chunks** (255 before).

**The Sony toolkit matters too.** Toolkits older than `sdk-fpkg279-fix15`
write SDK version 0 into the package whatever `param.json` says. The app now
warns after the build when the finished package carries SDK version 0 (read
back by img_verify, or, with only the header checked, when the toolkit's files
are those of fix12 or fix13). Use the fix15 toolkit (Settings › Tools).
Backport updates accept fix15 as the recommended release; fix13 and fix12
still work, with a note.

Not tested: a PS5 console and real Sony tools. The project the app writes was
compared entry by entry with the reference toolkit's own script on a test
folder (`native/tests/data/fpkg/compare_with_reference.py`).

### From your reports (GitHub issues)
* **Cancelling verification keeps the finished work** (#97). Cancelling the
  check after an extraction used to throw the extracted files away. Now, when
  only the verification is cancelled, the finished output gets its final name
  exactly as with verification off, and the job says "Verification was
  cancelled, so … not verified" ("Not verified" in the monitor and the queue).
  This applies to building exFAT, FFPKG and PFS images and packed folders,
  and to extracting, converting and editing; with "Replace" the new,
  unverified image takes the old one's place. An FPKG package is kept under a
  numbered name and, with **Overwrite**, the previous package stays (Overwrite
  replaces it only after the new one passed its checks). A mismatch found
  before the cancel still fails the job and keeps nothing (an FPKG package
  whose `img_verify` check reports a problem is kept with a warning, as
  before). Closing the app during a verification is not such a cancel: the
  unverified work is not used, the previous output stays, and the job comes
  back as interrupted. A source is never deleted nor an output uploaded after
  a cancelled verification.
* **Verify after extracting / Verify after converting**: Image tools › Extract
  and Convert have a switch for each job, which starts at Settings ›
  Verification › Verify every output.
* **AMPR index** (#93, follow-up): "When the game uses the AMPR emulator" keeps
  the dump's `ampr_emu.index` only when it is byte for byte the index the app
  would write for the files as they are. One that differs only in file dates
  gets a fresh index in the image (the AMPR emulator gives those dates to the
  game). The dump folder is still never changed.
* **The countdown after the queue** (#96): only jobs started in this session
  start it, so the update check at start-up and a restored queue no longer
  bring it back after the app was ended. It stays on top, **Cancel** is its
  default button, and Esc or closing the window cancels it. The Queue page has
  a **When the queue finishes** choice to see and change the action before or
  during a run; while one is set, the queue chip at the top ends in
  "· then sleep" (or shut down, …). Importing 4.x settings no longer sets it.
* **Package title and DLC** (#94, #95): when the Build page's Title changes a
  package whose `param.json` has its own name for other languages, the build
  log says which languages keep their name (the console shows the name of its
  own language). The log also lists the DLC folders `dlc_emu.ini` puts into
  the package.

### Safety of your files
* **FTP transfers with Resume on keep what arrived** after a cancel, a lost
  connection or a refused transfer, and the next resume run continues it (a
  warning names the file). A file that arrived whole with the wrong size, and
  an upload cancelled before the console took a byte of it, are still removed.
* **An upload no longer removes the console's copy of a file.** A file the PS5
  already has is replaced only once the new one is complete and size-checked
  (it is sent as `<name>.uploading` first), so a cancel or a failure removes
  only that temporary file. Replacing a file therefore needs free space on the
  PS5 for the new file next to the old one; when there is not enough, the
  upload fails, the old file stays, and the message says so (free space, or
  delete the old file on the PS5 first). A server that cannot rename files gets
  the files written over directly, with one warning.
* **Downloads from the PS5 leave other programs' files alone**: they are
  written as `<name>.fw.part`, never into a `<name>.part` a browser or another
  program has there. With Resume on, a partial download that 5.0.2 left as
  `<name>.part` is not continued either: the file is downloaded again and the
  old `.part` is left for you to delete. A finished download is never copied
  when its rename is refused, and with Overwrite the old file is replaced in
  one step.
* **Autoloader backups** are called `autoload.txt.fw.bak` (`.fw.bak.2`, …);
  the newest three stay. A plain `autoload.txt.bak`, yours or one an older
  version made, is never removed.
* **Update downloads**: half a download left in the update cache by a crash or
  a power cut is removed by the next download.
* **Library folders**: the Library page and Settings › General › Library
  folders are one list; at the first start of 5.0.3 the two are joined.
* **A portable copy in a very deep folder** unpacks to `%LOCALAPPDATA%` when
  Windows' long paths are off: from the portable folder the program could not
  have started.
* **A file of yours is never taken for the app's temporary file.** Outputs are
  written as `<name>.fw.part`, a name only this app uses, and replace an
  existing file in one step, so a power cut never leaves the name empty; what
  a crash left is recognised as the app's own and removed by the next run. A
  `<name>.part` file is left alone (one that 5.0.2 left is named in the log).
* **ZIP, 7z and RAR sources**: an archive with two names Windows takes for one
  (`Game.bin` and `game.bin`), or a file and a folder of one name, is refused
  instead of unpacked with a file lost; names such as `COM¹`, `CONIN$` or
  `CON .txt` are refused as device names; very deep or very long lists are
  checked in a time that grows with their length, not its square.
* **Pausing the queue pauses the external tools too** (Sony's publisher,
  fpkg-cli, the Backport engine), and their time limit stops while paused.
* **The end-of-queue action waits for other work**: it does not shut down or
  restart while a Backport run or restore or a PS5 connect tool is still at
  work, and its countdown holds while a Windows dialog covers the window.
* **Settings › Storage › Clear** no longer removes the temporary folder of a
  job that is still running, and Reset all keeps the Library folders.
* **Language Stripper restore** checks the free space first, and DLC packages
  and lists are written through a temporary file and kept when a cancel comes
  during their read-back. FPKG Extract works in `<destination>.part` and
  renames it when done. A crash report is written even in a very long folder.

### Progress and time left
* The bar no longer says 100 % before a job has finished and verified, never
  moves backwards, and ends at its end when verification is off.
* Time left is smoothed and covers the whole job; the monitor also shows the
  average speed, the time left of the current stage, and warnings and errors
  as they happen. Durations and numbers follow the interface language
  ("1,5 GB" in German).

### Interface
* A polish pass over every page: the search field's icon, toasts that covered
  the status bar, setting rows that did not line up, clipped or wrongly cut
  texts in long languages, buttons that changed weight, sort arrows away from
  their column, tree views without folder arrows, empty areas that said
  nothing, "ShadowMount+" read backwards in right-to-left languages, and
  Japanese, Chinese and Korean text now in the Windows UI font of that
  language. The Jobs panel stays in view on long forms, and the sidebar folds
  to its rail in a narrow window.
* The armed end-of-queue action is shown next to **Start queue**, and Image
  tools says when an action starts at once instead of joining the queue.

### Faster
* The exFAT source scan is about 10× faster on games with many files (one
  directory listing per folder instead of two lookups per file), which also
  speeds up full verification (about 2× here); extracting sets each file's
  times and attributes on the open file (about 20 % faster).

### Single exe and folder edition
* The folder edition now carries the Visual C++ runtime, so it starts on a PC
  without the redistributable, and is about 30 MB smaller; unused Qt plugins
  are left out of both editions.
* The single exe unpacks a file again when it was changed after unpacking, and
  its first start writes everything to the disk before marking the unpack
  complete.

### Settings from version 4
* The old after-queue action is no longer imported (it could switch on Sleep
  or Shut down without you knowing), a 4096-byte sector size is imported as
  512 (what 4.0.2 really built), and the Library folders are joined with the
  ones the app already has.

New and changed texts are translated into the 42 languages like the others
(machine-made); a text a language still lacks shows in English.

## What's new in 5.0.2

Every part of the app was read line by line (engines, queue, launcher,
console code, every page, the build scripts and the tests); this version
carries the fixes, a design refresh and answers to the open GitHub issues.
Images built with 5.0.1 stay valid.

### From your reports (GitHub issues)
* **`ampr_emu.index` is back for exFAT and FFPKG builds** (#93). A game that
  uses the AMPR emulator (`fakelib/libSceAmpr.sprx`) gets the index when the
  dump has none, and a fresh one when it no longer matches the game's files,
  as version 4 did. The index goes into the image only; the dump folder is
  never changed. New setting **AMPR file index** (Settings › Build, and under
  Advanced on the Build page): when the game uses the AMPR emulator
  (default), add when the dump has none, always rebuild, never add or change.
  PFS builds have the same new choice. The build log says what was done.
* **Add to queue makes a list** (#87). It puts the job on the list instead of
  starting it: add as many games as you like, then press **Start queue** (on
  the message, in the Jobs panel or on the Queue page). The main button
  ("Build image", "Pack game", …) still starts that one job at once. A waiting
  list is kept when the app is closed.
* **7z and RAR archives as build sources** (#37), as ZIPs already were:
  choose or drop `game.7z` or `game.rar`. For a multi-part RAR, choose the
  first part. Every file's checksum is checked while it is unpacked.
  Password-protected archives, solid RAR 4 archives and 7z archives using
  BZip2 are refused with a plain explanation.
* **Check dump** (#26): Library › Games › "Check dump…" reads a dump without
  changing it and lists missing or empty files, encrypted or cut-short
  executables, signs of a backport, junk files, links and names exFAT cannot
  store, with a report you can copy.
* **Where the app keeps its files** (#91, #90): Settings › Storage lists the
  unpacked program, settings, queue, logs and temporary files, each with
  "Show in folder". "Make this copy portable…" moves them next to the exe,
  for example on an external drive, copying your settings and queue; the
  switch happens at the next start.
* **Renaming images is easy to find** (#88): Library › Images has a "Rename
  images…" button, and a "Rename…" button when images are selected. Names can
  be "PPSA01234 - Title" or follow your own template, with a live preview.
* **Folder edition** (#78): each release also offers the program as a zip,
  already unpacked, for PCs whose antivirus removes the single exe.
* **Languages are back** (#35, #89): Settings › General › Language offers 42
  languages next to English: every language Windows 11 itself ships in, plus
  Persian, Urdu, Hindi, Bengali, Malay and Filipino. Arabic, Persian, Hebrew
  and Urdu mirror the whole window (right to left); paths, IDs and logs stay
  left to right. The interface switches after a restart ("Restart now"). Log
  files and error details from the engines stay in English. The translations
  are machine-made; "Show in folder" next to the setting opens a folder where
  you can correct a translation or add a language yourself (README.txt there
  says how).

### Safety of your files
* **Unpacking a crafted packed game or image can no longer write outside the
  folder you chose** (Unpack, Extract, Pack with zstd, FPKG from an image).
  Such names are refused before anything is written.
* **Pack and Unpack never delete anything they did not create**: they work in
  `<output>.part` and rename it when done. A Packed folder no longer shares
  its loose files with the original dump through hard links.
* **A finished, verified image is never thrown away** when the file it should
  replace is open elsewhere (mounted, being uploaded): it is saved next to it
  as "<name> (new)" and the message says where.
* The clean-up at start no longer removes your own folders named `fw-…` from a
  temporary folder you chose in Settings; only the app's own job folders go.
* Unpacking a ZIP fails with a clear message when the drive fills up, instead
  of leaving empty files that the image was then built from.
* Converting an image keeps every file, whatever "Leave out" patterns are set.
* Removing and restoring languages touch only files that are safely in the
  checked backup; Dump Rename applies only what the preview showed and says
  exactly what a cancelled rename or undo did.
* A game folder the app is not allowed to read now stops the build instead of
  producing an image without those files.

### Damaged and crafted files
* A damaged or deliberately broken `.exfat`, `.ffpkg` or PFS image, `.pkg`,
  `param.sfo`, cover or `eboot.bin` can no longer hang the app or use up all
  memory; it is reported as damaged within moments.
* Titles, file names and messages that come from dumps, images, packages, tools
  or a console are always shown as plain text, never as formatting.
* Problem reports no longer contain passcodes, the DLC entitlement key, tokens
  or webhook addresses; a console address is kept only when it is a local
  network address. Crash reports (text) are now really included.

### Updates
* **"Check for updates" now finds version 5 releases** (5.0.0 and 5.0.1 said
  "Up to date" for every release). When a version is available the app
  downloads it from GitHub on request, checks it against the release's SHA-256
  list and shows where the file is; you replace the program file yourself.
  There is no installer any more and the running program is never replaced.

### Backport
* A run can no longer be started twice, and a scan that finishes during a run
  no longer makes the page forget the run.
* **The settings shared with the standalone PS5 Backport GUI are no longer
  overwritten with an old copy**: a change made in the other program is kept,
  and a damaged or locked settings file is left alone.
* An apply still running in the standalone program is no longer offered as
  "interrupted". "Clear list" asks first; "Switch AMPR / PlayGo" no longer
  crashes when both lists are left on "Keep".

### Build image and FPKG
* **An FPKG built from an image has its pictures again**: a package made from
  an `.exfat`, `.ffpkg` or PFS image lacked `pic1.png` and `pic2.png` when the
  game only had them as `.dds` (the copy left the `.dds` files out, so they
  could not be rebuilt). Packages from a game folder were not affected.
* **`.auth_info` files are left out of every package**, also
  `eboot.bin.auth_info` at the game's root (Sony's checker refuses them).
* **A clearer verdict from Sony's checker**: every package built from a dump
  gets the same errors (fake-signed executables, SDK version fields). These
  no longer make a build look doubtful; the app now names only the problems
  that need attention, such as a missing picture, and counts the usual ones.
* **Pause really pauses an FPKG build**: Sony's publisher is suspended until
  you resume. Performance mode and the CPU limit also apply to package
  verification, extraction and backport builds.
* "Overwrite" keeps your previous package until the new one passed its checks
  (since 5.0.3 a package whose check you cancel replaces it, marked not verified).
* Importing old settings no longer limits builds to one CPU thread.
* The free-space check is repeated when you press the button, so freeing space
  or plugging the drive in is enough. A Packed folder can be saved to a FAT32
  drive again; files of 4 GB or more are refused up front on FAT32 for every
  image format.
* An image or `.gp5` source no longer inherits the content ID and version of
  the game chosen before; the Content ID field is read-only except for add-ons.
* Images built with zstd packs are uploaded to the PS5 when "Upload new images
  to the PS5" is on. zstd builds include folders that are links or junctions.
* Zipped dumps: stage names stay right after "Unpacking ZIP", the image is
  named without ".zip", and a ZIP is never deleted by "delete the source".

### Image tools, Library, DLC
* Image tools reads the file tree again after an edit, keeps staged changes on
  F5 and asks before discarding them; Extract waits until the image was read.
* Editing an exFAT image in place shows progress, can be cancelled, and a
  finished edit can no longer be undone later by a leftover undo file.
* Library: a rescan keeps dumps you added by hand; renaming several images
  keeps their extension; games that carry a backport show a badge.
* DLC and dlc_emu.ini: deleting a row is safe, unsaved edits are asked about,
  keys stay with their entry, and one backup copy is kept instead of many.

### PS5 connect
* Fixed a crash when a folder listing changed under the right-click menu.
* Disconnect really stops (queued deletes no longer run after it); Rename
  refuses a name that already exists; cancelling a transfer, dropping files on
  the page and uploading over a file ask first.
* `/user`, `/mnt` and folders named like system folders get the same extra
  confirmation as the system folders themselves.
* A payload or package the console stopped accepting part-way is reported as
  failed instead of "sent"; a transfer that gives up no longer leaves a
  half-written file behind without saying so.
* Pushing ShadowMount+ settings keeps comments, line endings and unusual
  characters of the lines it does not change. "Safe to unplug" asks before it
  stops ShadowMount+. "Find my PS5" only searches private home networks.

### Interface: a design refresh
* **Depth and contrast**: cards lift off the page, fields read as wells, lines
  and secondary text are easier to see, and buttons no longer look like fields.
  White text on the blue-violet gradient and on red buttons now passes the
  4.5:1 contrast mark.
* **The page title and its main button stay in view** while a long form
  scrolls, so "Build image" or "Start Backport" is always one click away. The
  button's tooltip names the first thing that is still missing.
* **Motion**: switches, segmented controls, hover states, progress bars, toasts
  and dialogs now move, briefly and quietly. Windows' "show animations" setting
  turns it all off.
* **Games without cover art** get one of six colours from their title ID
  instead of identical blocks; dropdowns show their arrow; empty lists are
  compact and say what to do next.
* **Job monitor**: larger percentage, clearer status line, a tinted result
  block for success and failure.
* Backport: status chips never cut their text, the selection links sit in one
  group, shorter folder placeholders. Build: the two backport folders each get
  the full width.
* Text colours match the design again: links are blue, captions are dimmer than
  body text, errors red, confirmations green, and the separator lines are back.
* Scrolling a page no longer changes a dropdown or number field under the
  pointer. Enter presses the focused button and a dialog's default button.
* Retry, Run again and Show in folder say why nothing happened.
* The Queue shows the time left for the whole job, lists every job that runs
  at the same time, and its "Failed" tab is now "Not finished".
* New app icon in all sizes. The Logs page no longer loses lines.
* Settings: a description that just wraps onto a second line is no longer cut
  off (Storage › Default output folder).
* "When the queue finishes": with "Only if every job succeeded" off the action
  also runs after failures.

### Under the hood
* The program file no longer contains the folder path of the PC it was built
  on. The launcher loads Windows libraries only from the Windows folder.
* 74 automated test programs (53 in 5.0.1), among them crafted-image, 7z and RAR,
  right-to-left, path-traversal and shared-settings tests. Not tested: a PS5
  console, real Sony tools, a real GitHub release.

## What version 5 brought (5.0.0 and 5.0.1)

Version 5 is a complete rewrite of the app as a native C++20 / Qt 6 Windows
program, with a new interface and the PS5 Backport engine built in.

### A new interface
* A new design: blue-black surfaces, one signature gradient for what matters
  (the main action, selection, progress), big clear targets, and far less
  text. Help is one short line; the details are a hover away. Rare settings
  sit in a folded **Advanced options** section on each page.
* **Home** is a real landing page: what to do first, console / queue / disk
  at a glance, the last problem with Retry, recent jobs and a PS5 setup guide
  that disappears once done.
* Fewer, clearer pages: **Build image** · **Image tools** · **Backport** ·
  **DLC** · Queue · PS5 connect · Library · Logs · Settings · About.

### Watching a job: the monitor
* Press **Build image** (or Extract, Convert, Convert DLC…) and the page
  turns into that job's monitor: a big progress bar with the percentage, the
  stage it is in, speed, time left and the file being written; five live
  numbers (elapsed, remaining, speed with a small graph, done, stage); the
  **stage timeline** with the time each stage took; the **live log** — every
  line the job and the Sony tools write, as it happens, warnings and errors
  marked, a Verbose switch for the tools' own output, Copy and Open in Logs;
  the result (verification, warnings, outputs) and the job's buttons (Pause,
  Cancel, Show in folder, Retry / Run again, New build).
* **Add to queue** keeps the form; **Watch** on the Jobs dock opens any
  running job in the monitor; the Queue page shows the same monitor for the
  selected job.
* A cancelled job now shows **Cancelling…** until it has stopped at its safe
  point (before, a paused job that was cancelled kept saying "Paused").
* **Build now / Retry / Run again start that one job**: a queue you paused
  stays paused for everything else. Update checks and problem reports also
  no longer resume a paused queue.

### Build image
* Drop a dump folder (or the folder above it: the game inside is found for
  you), pick **exFAT**, **FFPKG**, **PFS**, **FPKG** or **Packed folder**,
  done. Each output shows only its own options.
* **Zipped dumps**: drop a .zip of a game and build exFAT, FFPKG or PFS from
  it directly; it is unpacked to a temporary folder and checked as it goes.
* **FPKG** packages moved onto the Build page (built with your own Sony
  Publishing Tools; app, add-on and update packages; from a folder, an image
  or a .gp5 project).
* **PFS**: compressed `.ffpfsc` or uncompressed `.ffpfs` (how much
  `.ffpfsc` saves depends on the game; it is no longer called "smallest").
* **Performance mode on every format**: Low impact / Balanced / Maximum right
  on the Build page, with what it means on this PC ("16 logical cores:
  Maximum uses 16 …"); CPU threads per job under Advanced. A £300 laptop can
  build without freezing, a workstation can use every core.
* File names: editable, Unicode kept ("Ghost of Yōtei"), presets and a
  template with `%TITLE% %PPSA% %VERSION% %FIRMWARE% %TYPE% %DATE% %SDK%
  %FOLDER%` (Settings › Build › Output name), imported from v4 settings.
* exFAT images use **64 KB clusters** by default (ShadowMount+ 1.7 requires
  them).
* Every image is read back and verified before it gets its final name, unless
  verification is turned off or (since 5.0.3) cancelled: the job then says the
  image is not verified.

### Backport — the PS5 Backport engine, built in
* The Backport tab runs the **PS5 Backport engine 0.3.4 by Deckerr97** — the
  same engine as the standalone PS5 Backport GUI, bundled unchanged — so
  results are identical: Target SDK 4–13, PS5 Pro fix, PS5 Pro build,
  Rebuild a ZIP with another SDK, Switch AMPR / PlayGo (known-good libraries
  or your own signed .sprx), Apply to the game folder with a verified
  originals backup, Restore originals, interrupted-apply recovery, Export logs
  and Report a problem.
* It shares the standalone program's settings and applied-backports record,
  so your scan folders, destinations and applied backports carry over.
* The old built-in backport port is gone; the engine replaces it.

### Backport updates — backports as their own installable package
From the owner's ppr-pkg Companion ("DualBackports"):
* **Build image › FPKG › Backport**: choose the base package installed on
  the console and the 4.xx and/or 5.xx+ backport files (a folder, or the ZIP
  the Backport tab made). Each backport becomes its own small update
  (`<TITLEID>-backport-4xx.pkg`, `<TITLEID>-backport-5xxplus.pkg`) that
  installs over the base, so the base stays the original game. The game
  folder is optional (without it the base is unpacked); the new version is
  filled in from the base (last field + 1).
* **FPKG › App** with backport files builds the game's package first and
  then the separate updates against it in one job.
* Right-click a backported game on the Backport tab › **Package as an
  installable update** opens this with everything filled in.
* Every update is checked before it gets its name: the base passes Sony's
  integrity check, the update must be a delta that references the base's
  digest (an update that does not fails on the console with CE-107891-6), its
  full image must carry the base's identity and the requested version and
  pass the integrity check. Existing files are never replaced (`-2`, `-3`).
* Needs Sony's publisher from a verified SDK Fix release (sdk-fpkg279-fix13,
  or fix12 with a note); the toolkit is checked by SHA-256.

### DLC packages (new page)
From the ppr-pkg Companion's DLC Converter:
* Drop DLC INIs (dlc_emu.ini and other DLC lists) or DLC .pkg files; edit
  titles and IDs in the list, pick icon0.png, and **Change region…** to
  retarget DLC to another region's game: the publisher prefix and title ID
  change, each DLC keeps its own suffix. The game's regional releases are
  looked up on the PlayStation Store, SerialStation and ProsperoPatches (can
  be turned off; manual identifiers always work).
* **Convert DLC** builds installable PS5 DLC packages (`<ContentId>.pkg`),
  verified and read back; **Save updated INIs** writes edited copies that keep
  comments, unknown keys and the encoding. A results report is saved.
* Built with fpkg-cli (LibProsperoPkg); choose your own copy in Settings ›
  Tools.

### Settings from the Companion
* Performance › **Performance mode** (Low impact / Balanced / Maximum): CPU,
  disk and memory priority of Sony's publisher and the DLC engine, and the
  core count when "CPU threads per job" is 0.
* PlayGo › **All 31 PlayGo languages**.
* FPKG › package size class is the SDK Fix attributePub rule.
* DLC › output folder, entitlement key, PKG source passcode, online lookup,
  report, and the DLC engine options (image mode, Kraken level and encoder,
  PFS format, SDK override, deterministic builds, full verification).

### zstd packs (ampr-emu-ng) — new on the Build page
* **Compress game files (zstd packs)**, a switch on exFAT, FFPKG and PFS: the
  game's files go into `ampr_zstd.index` + `ampr_zstd-NNN.pak` volumes
  (256 KiB zstd chunks, the format of quer3q's ampr-emu-ng) inside the image,
  and the bundled **ampr-emu-ng 0.3.3** runtime goes to
  `fakelib/libSceAmpr.sprx`. A smaller image; mount it with ShadowMount+ with
  "Update game fakelib emulators" off.
* **Packed folder**, the fifth output on the Build page: no image, the game
  folder itself with its files in zstd packs and the runtime in `fakelib`,
  ready for a USB drive or an FTP upload. The same settings (level, what to
  pack, check after packing), from a dump folder or a zipped dump; **Pack
  game** turns the page into the job's monitor like every build. The Library
  has **Pack with zstd…** on a game and **Packed folder** in the bulk Build
  images… sheet. A packed folder next to the dump gets " (zstd)" after its
  name, and the dump folder itself is never the output.
* Advanced: zstd level (3, 5 default, 9, 15, 19), what to pack ("everything
  except system files", or "compatible": containers, configs and media stay
  loose for games that do not start fully packed), check after packing.
* Fixes for problems reported against ps5-dump-forge and ampr-emu-ng:
  * names keep their exact case in both indexes (Silksong crashed on a
    case mismatch);
  * only `fakelib/libSceAmpr.sprx` is replaced, never the game's other fakelib
    libraries (backports keep working), and the log says what was there;
  * `ampr_emu.index` is rebuilt from the game's real file list, the old AMPR
    journal and logs are left out;
  * no empty folder is created where a folder holds only packed files (the
    runtime would list the empty folder instead of the packed one);
  * every chunk is decoded again while packing and every volume is read back
    against its CRCs; the output is identical whatever the thread count;
  * a plain (unsigned) eboot.bin is reported before you waste a build;
  * exclusions you set are applied before packing; the work folder sits next
    to the output (loose files hard-linked, no copy) and is removed after the
    build, also after a crash.
* A packed game (zstd, or LZ4 from ampr_emu) is read through its packs
  everywhere: building it again repacks it, FPKG unpacks it.

### FPKG straight from images and packed games
* Build an FPKG from an **.exfat, .ffpkg, .ffpfs or .ffpfsc** image, including
  an image wrapped in an .ffpfsc (ps5-dump-forge's default, or this app's own
  "pack the image as it is"), and from a **zstd- or LZ4-packed** game folder.
* Only the files the package keeps are written: packs are unpacked on the fly
  and SDK files, dump leftovers, the AMPR emulator, its index, journal and
  logs are left out — one copy of the game, not two. It goes next to the
  output (not on the app data drive) and is removed afterwards.

### Image tools (was Extract & verify + Edit image)
* Open an image once, then **Extract**, **Verify** (its own checksums, or
  compare with a folder or another image), **Convert** (exFAT, FFPKG, FFPFSC,
  FFPFS; exFAT/FFPKG → FFPFSC packs the image as it is, without a temporary
  copy) or **Edit** (add, replace, rename, delete).
* An .ffpfsc that holds an .exfat or .ffpkg (ps5-dump-forge, Meaners) opens
  straight through to the game inside: title, extract and FPKG without
  unpacking the inner image first.
* **Extract packed games**: an image or folder with zstd or LZ4 packs shows
  "zstd-packed"; Extract writes the game's own files (switch: keep the packs
  as they are). Every file is read back afterwards (unless verification is
  turned off or, since 5.0.3, cancelled).

### Library
* Cover-art grid or list, format chips per game, search, filter, sort,
  multi-select with bulk Build / Backport.
* New **Images** tab: your .exfat/.ffpkg/.ffpfs/.ffpfsc files with their
  title read from inside the image, rename by title/ID/version, open in Image
  tools.

### PS5 connect
* A console card with live service chips (FTP server and version, kernel
  log, payload loader, ShadowMount+ version, package installer) and five
  clear groups: **Files**, **Payloads**, **Logs**, **ShadowMount+** and
  **Console tools**.
* A real **file manager**: places (games, USB, extended storage, M.2,
  ShadowMount+, etaHEN), breadcrumbs, sortable list, multi-select, drag and
  drop, keyboard shortcuts, and a transfers panel with per-file progress,
  speed, time left, pause, cancel and retry.
* **ShadowMount+ 1.7**: reads and writes the 1.6/1.7 flat and the new
  sectioned format (`version = 2`, `profiles.ini`), changes only the keys you
  edit (comments and unknown keys are kept), drops the removed `kstuff_*`
  keys, uses its HTTP API (port 10101) for version, free space, USB eject and
  logs, and confirms **Safe to unplug** from its own shutdown messages.
* **ftpsrv 0.21**: SELF decryption is switched off after login, so uploads
  and backups of fake-signed files keep their exact bytes.
* Payloads default to **port 9021** (elfldr); a stored 9090 (etaHEN's package
  installer) is moved once. Package install only reports success when the
  console says so. Autoloader rules follow the current format; the AMPR index
  refuses folders that use ampr_emu 0.4.2.1 asset packs; Find my PS5 also
  probes ports 1337 and 2120; Y2JB shows the firmware → YouTube version table
  with the exploit of each range (Y2JB 1.6, Relapse for 13.40–13.60), lists
  the YouTube packages in your own folder with the firmware each one is for,
  and installs the right one in one click;
  crash-dump capture saves each console crash as a ZIP.

### Single-file download
* One exe with a small native launcher (no VC++ runtime needed); cached start
  ~70 ms; the payload is checked with SHA-256 before it runs; portable mode
  with `portable.txt`.

## GitHub issues fixed
Fixed or made obsolete by the rewrite: #86, #85, #84, #82, #81, #80, #79,
#77, #76, #74, #73, #72, #71, #69, #68, #65, #61, #60, #53, #43, #39, #36,
#33, #27, #21, #20, #19, #67 (ZIP dumps; #37 asked to stream without
unpacking: ZIPs are unpacked to a temporary folder) and PR #57 superseded.
Since then: 7z and RAR archives and building straight from an archive (#37,
5.1.0), interface translations (#35, 5.0.2), a dump checker (#26, 5.0.2)
and its one-click repair (#26, 5.2.0), DLC folders in FPKG builds (#95,
5.2.0), backport updates against a base the Publishing Tools did not build
(#100, 5.2.0), a single-file zstd image and its extraction (#98, 5.1.0).
Antivirus false positives on the single exe (#78): use the folder edition.

## How it was tested
* **Automated tests** (63 test programs) on Windows (MSVC 2022, Qt 6.10):
  every engine, byte-for-byte golden comparisons with UFS2Tool and
  Lazy_MkPFS, every page opening, the job monitor following a real job
  (stages, clocks, live log, Run again) and the form → monitor switch,
  the Build page submitting every output and packing a dump into a zstd
  folder (from the folder and from a ZIP),
  Image tools jobs, the Library, the PS5 tools against a fake console, the
  single-file launcher (arguments, exit codes, caches, damaged payloads,
  concurrent first starts, portable mode), zstd packs (format, multi-volume
  packs, identical output at any thread count, read-back through every image
  format, images inside .ffpfsc, FPKG staging, LZ4 reading), backport update
  packages and DLC conversion.
* **Real end-to-end runs on this PC**: exFAT, FFPKG, FFPFSC, FFPFS and FPKG
  (fake Publishing Tools) builds of a dummy dump with a Unicode name, all
  verified; extract / verify / convert / edit of those images; a **real game
  backport** (Ghost Song, PPSA09232) through the Backport tab — clicking
  Start Backport, the bundled engine, the backport and originals ZIPs — plus
  an AMPR/PlayGo switch, an SDK 5 rebuild and a cancel of the same game.
* **With real Sony Publishing Tools and fpkg-cli** (the owner's own copies):
  backport update packages for Ghost Song (base + 4.xx and 5.xx+ updates,
  checked against the base); an FPKG built straight from a zstd-packed exFAT
  image; DLC packages from an INI entry and from a DLC package, retargeted to
  another region.
* **zstd packs with a real dump** (Ghost Song): packed into exFAT, FFPKG and
  FFPFS and read back byte for byte.
* **Not tested here**: a PS5 console (mounting, payloads, ShadowMount+,
  launching a backport on its target firmware, a zstd-packed game, installing
  the packages).

## zstd packs: what to know
* Packed games were tested here by reading them back byte for byte and by
  building a real FPKG from a packed image, not on a console. ampr-emu-ng
  0.3.3 reports for these games are open: Crimson Desert, God of War
  Ragnarök, Sonic X Shadow Generations, Forza Horizon 5, Kingdom Come:
  Deliverance II, Metal Gear Solid 4, Ratchet & Clank: Rift Apart, Wolverine,
  7 Days to Die, Astro Bot. Keep your original dump.
* LZ4 packs are only read (unpacked), never written.

## Reliability and safety fixes from the first engineering audit (5.0.0)
A read of every engine, the queue, the launcher, the console code and the
interface before this release. What changed:
* **Queue**: a job's context menu, drag or cancel confirmation can no longer
  outlive the row it belongs to (a crash when the job ended under an open
  menu); jobs cancelled while waiting and jobs interrupted by a crash are in
  the history and survive a restart until you retry or remove them; the
  "queue finished" notification and the after-queue power action fire when
  the queue finishes even if you paused it, and never for a run you cancelled
  in full; the job history is kept in memory (it was re-read from disk on
  every queue change); the free-space probes no longer run on the interface
  thread (a sleeping network drive froze the window).
* **Interface**: a confirmation sheet now blocks the window's shortcuts,
  drops and Esc; Esc never offers to cancel an update check or a problem
  report; settings of another build of the app (the private one with more
  engines) are kept in settings.json instead of being deleted; search fields
  wait for a pause in typing; progress updates no longer rebuild widgets ten
  times a second.
* **Extraction and files**: "Extract" of a game or image goes to a `.part`
  folder first and is renamed only after it verified (an unverified or
  cancelled extraction never sits under the final name; since 5.0.3 a
  cancelled verification keeps the finished extraction, marked not
  verified); a hidden
  `desktop.ini` in the output folder no longer throws a finished exFAT
  extraction away; read-only folders left by an extraction can be removed
  again; a source file deleted during a build is reported as such.
* **FPKG / DLC / packs**: an `img_extract` that printed `[Error]` with exit
  code 0 is a failure (a partly extracted base could become a delta that
  deletes files); passcodes are masked in the logs and problem reports; the
  free-space checks before extracting a package ask for twice the package
  size (the tree is larger than the Kraken-compressed file); an image staged
  onto a FAT32 drive is refused before copying; a DLC conversion cancelled
  half-way is reported as cancelled with the packages it did not build; the
  publisher's progress bar can no longer run backwards.
* **PS5 connect**: cancelling an upload against a console that went to rest
  mode returns in seconds (it retried the cleanup for minutes); a listing
  without a size fact no longer breaks downloads; a stalled listing drops the
  connection instead of answering the next command with the old reply;
  Connect, Return in the address field and the chips follow one connection
  state (no double connects, "not connected" after you disconnect instead of
  "not reachable"); downloads of two files whose names differ only in case
  are skipped instead of written over each other; `/system_data`, `/user/app`,
  `/user/home` and `/mnt/sandbox` ask for the extra confirmation; a
  ShadowMount+ `profiles.ini` section whose image name holds `]` is parsed
  right, and a flat-format value with `#` or `;` is refused instead of
  silently truncated on the console; the diagnostics speed test will not
  write into a system folder; Y2JB's small files are swapped in place
  instead of overwritten; an interrupted update download is reported as
  interrupted.

## Known limitations
* Not code-signed; some antivirus engines flag unsigned self-extracting
  programs by heuristics. Check the SHA-256, or use the folder edition.
* Interface languages: English and 42 machine-made translations, not yet
  reviewed by native speakers. Log files and engine error details are in
  English.
* Images from untrusted sources are checked as they are read, but the app is
  not a sandbox: open only images you trust.

## Before marking it "latest" (owner's checklist)
1. Build one small game as exFAT, FFPKG and FFPFSC; mount/launch each on the
   PS5 with ShadowMount+ 1.7.
2. Backport one game; launch it on the target firmware; restore it.
3. PS5 connect: connect, browse/upload/download over FTP, send a payload,
   kernel log, ShadowMount+ config load/save, Safe to unplug.
4. One FPKG with your Publishing Tools; install it.
5. A backport update package over its base, and one DLC package; install them.
6. One game with zstd packs (ShadowMount+, fakelib updates off); launch it and
   check that "ampr-emu-ng: v0.5.0 (zstd) running" shows.
7. One game as a Packed folder on a USB drive (or sent over FTP); launch it
   the same way.

## Requirements
* Windows 10 1809+ or 11, 64-bit.
* Linux, 64-bit x86: Ubuntu 22.04 or a distribution of the same age or newer
  (X11 or Wayland). Wine from the distribution for FPKG packages.
* macOS 13.3 or later, Apple Silicon or Intel. Rosetta 2 for FPKG packages on
  Apple Silicon.

## Licence
Proprietary from this release: Copyright © 2026 Deckerr97 (kerrdec97), all
rights reserved (`LICENCE.txt` next to the app). Third-party components keep
their own licences (`THIRD_PARTY_NOTICES.md`); the bundled PS5 Backport engine
is a separate program under its own terms.
