# exFAT Image Builder 5

**Turn your PS5 game dumps into images that mount — and backport, convert,
verify and send them to your console — from one app, in one download.**

![Platform](https://img.shields.io/badge/Windows%20%7C%20Linux%20%7C%20macOS-x64%20%2F%20Apple%20Silicon-3d7bff)
![Release](https://img.shields.io/github/v/release/kerrdec97/ps5-exfat-builder?include_prereleases&color=8b5cf6)
![Downloads](https://img.shields.io/github/downloads/kerrdec97/ps5-exfat-builder/total?color=3d7bff)
![Licence](https://img.shields.io/badge/licence-proprietary-8b5cf6)
[![Ko-fi](https://img.shields.io/badge/Ko--fi-support%20the%20project-ff5e5b?logo=ko-fi&logoColor=white)](https://ko-fi.com/deckerr97)

![Home](docs/screenshots/home.png)

> **Version 5 is a complete rewrite.** The app is now native C++/Qt: it
> writes exFAT, UFS2 and PFS images itself, so it needs **no administrator
> rights, no OSFMount, no .NET and no Python**, and it ships as **one
> download**.
>
> ⚡ **New in 5.5: much less waiting.** Building, converting and extracting
> are several times faster, converting no longer needs spare room for the
> whole game, Verify catches more (and a damaged image is stopped in
> every job), the queue keeps jobs out of each other's way, and every
> finished image has **Send to PS5…**. Your images don't change: byte for
> byte the same as before. Also in this download, from 5.4: the Backport tab
> works the way PS5 Backport GUI does, with engine 0.3.6-test9: bad dumps are
> caught first, it asks before a risky build, and it backports straight from
> a `.pkg`.
>
> 🎯 **New in 5.3: One Shot.** Game folder + your firmware + a format →
> one press: backported and built in one go (for FPKG, a clean base package
> plus a small backport package). Also new: the PS5 Backport engine
> 0.3.5-test8 with crash explanations, Kraken Mount support, Make smaller
> (beta) and a much smaller Mac download. 5.3.1 makes verification
> stricter, makes Low impact and Balanced really hold back, tells you what
> to do when a job fails, and adds an image fingerprint (is my image still
> good?), a "Which format do I need?" helper and a timed queue start.
> 5.3.2 removes two false alarms when verifying FPKG packages.
>
> 🐧🍎 Windows, Linux and Mac (Apple Silicon and Intel): the same app, the
> same pages and formats.
>
> ⬇️ **Download 5.5.0** from the
> [Releases page](https://github.com/kerrdec97/ps5-exfat-builder/releases):
> one exe on Windows, an AppImage on Linux, an app on macOS. Nothing to
> install.

> ⚠️ For games and content **you legally own and dumped yourself**. The app
> does not download games, decrypt retail packages or bypass DRM, and it is
> not affiliated with Sony Interactive Entertainment.

---

## ✨ What it does

| | |
|---|---|
| **Build image** | Drop a dump folder, or a ZIP, 7z or RAR of one (built straight from the archive, without unpacking it first), pick a format, done. **exFAT**, **FFPKG** (UFS2), **PFS** (compressed `.ffpfsc` or plain `.ffpfs`), installable **FPKG** `.pkg` (with your own Sony Publishing Tools; from a folder, any image or a packed game), or a **Packed folder** (no image: the game folder with its files in zstd packs, for a USB drive or FTP). Each output shows only its own options; experts get the rest under *Advanced options*. **Performance mode** (Low impact / Balanced / Maximum) on every format. Every image is read back and verified before it gets its final name, unless you turn verification off or cancel it (the job then says the image is not verified). Not sure which format? **Which format do I need?** on the Format card asks two questions and suggests one. Optional **image fingerprint**: a small `.sha256` beside each image, which Verify later compares the image with, so you can tell whether a copy or a drive changed it. |
| **zstd packs** | *Compress game files*: the game's files go into zstd packs inside the image, served on the console by the bundled **ampr-emu-ng 0.5.0** runtime. Packed games (zstd or LZ4) are read through their packs everywhere: extract, convert, FPKG. Or skip the image: **Packed folder** packs the game folder itself. |
| **Backport** | Make games run on older firmware with the built-in **PS5 Backport engine 0.3.6-test9 by Deckerr97** — the same engine as the standalone PS5 Backport GUI, so results are identical. Target SDK 4–13, PS5 Pro console, Offline mode, dump and import checks before anything is built, game packages (.pkg) as a source, AMPR / PlayGo switch, **Add DLC** (the DLC emulator and a `dlc_emu.ini` for the game's DLC), and optional apply to the game folder with a verified originals backup and one-click restore. |
| **One Shot** | Game folder + your firmware + a format → one press. The app backports the game with the bundled engine and builds that format from the backported game, without touching your folder. For FPKG: a clean base package plus a small backport package for your firmware (or both 4.xx and 5.xx+). Optional, beta: remove languages you don't need. |
| **Backport updates** | Ship a backport as its own small **update package** that installs over the game's base package, so the base stays the original game: Build image › FPKG › **Backport** (4.xx and/or 5.xx+ backport files, folder or ZIP). Each update is checked against the base before it gets its name. |
| **DLC** | Turn DLC lists (`dlc_emu.ini` and other DLC INIs) and DLC `.pkg` files into installable PS5 DLC packages, retarget them to another region's game, and save updated INIs (needs your own fpkg-cli). |
| **Image tools** | Open an image to **extract** it (packed games come out as plain files; an image inside an .ffpfsc is read straight through), **verify** it (or compare it with a folder), **convert** between exFAT, FFPKG, FFPFSC and FFPFS, or **edit** it (add, replace, rename, delete files). |
| **PS5 connect** | A real FTP file manager with a transfer queue, payload sender, kernel log and crash-dump capture, **ShadowMount+ 1.7** configuration (new format, safe-to-unplug), Fakelib manager, autoloader, AMPR index, Y2JB tools (firmware → YouTube version table, one-click install from your own YouTube packages) and package install. |
| **Library** | Your dumps and images in a cover-art grid: formats at a glance, bulk build, backport, rename. **Check dump** says what is missing, damaged or left over; **Repair…** then cleans it in one go after one confirmation: junk to the Recycle Bin (the Trash on Linux and macOS), the originals put back from the app's own backup, a backport for your firmware, and the dump checked again, ready to build. |
| **Queue** | Everything runs in a queue you can pause, reorder, cancel and retry while you keep working, or set to start at a time of day (**Start later**). The page you start a job from turns into its monitor: every stage with its time, a live progress bar, speed and time left, and the job's log as it is written. |

<p align="center">
  <img src="docs/screenshots/build.png" width="49%" alt="Build image">
  <img src="docs/screenshots/backport.png" width="49%" alt="Backport">
  <img src="docs/screenshots/imagetools.png" width="49%" alt="Image tools">
  <img src="docs/screenshots/library.png" width="49%" alt="Library">
  <img src="docs/screenshots/build-backport.png" width="49%" alt="Backport update packages">
  <img src="docs/screenshots/dlc.png" width="49%" alt="DLC">
  <img src="docs/screenshots/ps5.png" width="98%" alt="PS5 connect">
</p>

## ⚡ Quick start

1. Download the file for your system from the
   [Releases page](https://github.com/kerrdec97/ps5-exfat-builder/releases)
   and check its SHA-256 (below):

   | System | Download | Then |
   |---|---|---|
   | **Windows** 10 / 11 | `exFAT Image Builder.exe` | Run it. The first start unpacks the app once (a second or two); later starts are instant. |
   | **Linux** (64-bit) | `exFAT-Image-Builder-linux-x86_64.AppImage` | Make it executable (`chmod +x`, or Properties › Allow executing) and run it. Or extract the folder edition `…-linux-x86_64.tar.gz` and run `exfat-image-builder` inside. |
   | **macOS** 13.3+ | `exFAT-Image-Builder-macos-arm64.zip` (Apple Silicon) or `…-macos-x86_64.zip` (Intel) | Unzip it and keep the app and its `tools` folder together. The first time, open it once, then System Settings › Privacy & Security › **Open Anyway**. The app is not signed: if macOS still refuses it (or says it is damaged), open Terminal in the folder and run `xattr -cr "exFAT Image Builder.app"`. |

2. **Build image** → drop your game folder (the one with `eboot.bin`) →
   pick a format → **Build image**.

Portable use (Windows and Linux): put an empty `portable.txt` next to the exe
or the AppImage, or into the folder edition, and the app keeps its settings,
logs and unpacked files in that folder.

Antivirus removes the exe? Download the **folder edition**
(`exFAT-Image-Builder-<version>-win64-folder.zip`) from the same release
instead: extract it anywhere and run the exe inside. It is the same program,
already unpacked, so nothing unpacks itself on first start.

## 🔐 Verify your download

Every release from 5.0.0 has `SHA256SUMS.txt`. In PowerShell:

```powershell
Get-FileHash ".\exFAT.Image.Builder.exe" -Algorithm SHA256
```

The download arrives as `exFAT.Image.Builder.exe`: GitHub replaces the spaces
in the file name with dots. Compare the hash with the line in
`SHA256SUMS.txt`; capital and small letters make no difference.

On Linux: `sha256sum exFAT-Image-Builder-linux-x86_64.AppImage`. On macOS:
`shasum -a 256 exFAT-Image-Builder-macos-arm64.zip`.

## 🛡 Antivirus warnings

The Windows exe is not code-signed and it is a self-extracting program (it unpacks
the app and the backport engine to your user folder on first start), which
some antivirus engines flag by heuristics (`Wacatac`, `!ml`). These are
guesses, not matches. You can check the hash or scan it on VirusTotal.
Please do not turn your protection off: [docs/ANTIVIRUS.md](docs/ANTIVIRUS.md)
explains how to check your copy, use the folder edition and report a false
positive to Microsoft or your antivirus vendor.

Found a security problem? Please report it privately ([SECURITY.md](SECURITY.md)).

## 🧰 Requirements

* **Windows** 10 1809+ or 11, 64-bit.
* **Linux**, 64-bit x86: Ubuntu 22.04 or a distribution of the same age or
  newer, X11 or Wayland. FPKG packages need your distribution's `wine`.
* **macOS** 13.3 or later, Apple Silicon or Intel. FPKG packages run through
  Wine, which the app downloads once when you first need it (about 64 MB,
  checked before use). On Apple Silicon they need Rosetta 2 (macOS offers to
  install it).
* Optional: your own **Sony Publishing Tools** (`prospero-pub-cmd.exe`) for
  FPKG packages (backport updates need a verified SDK Fix release). Nothing
  from Sony is included or downloaded.
* Optional: your own **fpkg-cli** (PSVIETHOA FPKG Builder, LibProsperoPkg by
  drakmor) for the DLC page.
* For console features: a jailbroken PS5 running an FTP server (ftpsrv or
  etaHEN), and ShadowMount+ to mount images.

## Which PS5 firmware?

* The builder runs on your PC and does not depend on your console's
  firmware: images and packages are built the same way for every firmware.
* Whether they load on the console depends on its jailbreak and loader
  (etaHEN, ShadowMount+ and so on), not on this app.
* A backport is only needed when a game's **Required FW** (shown on the
  Backport tab) is higher than your console's firmware. Otherwise build the
  game as it is.
* On the Backport tab, **Target SDK** N gives a backport that loads on
  firmware N.00 and later; the default, SDK 4, loads on every firmware from
  4.00. It cannot be higher than the game's own SDK.

## 🙏 Credits

Created and maintained by **Deckerr97** ([@kerrdec97](https://github.com/kerrdec97)).
This app stands on the work of these people and projects — thank you.

**Bundled with the app**

| What | By | Where |
|---|---|---|
| PS5 Backport engine 0.3.6-test9 for Windows, Linux and macOS (Backport tab), bundled unchanged | Deckerr97 | [kerrdec97/PS5-Backport-GUI](https://github.com/kerrdec97/PS5-Backport-GUI) |
| ampr-emu-ng 0.5.0 runtime (zstd packs), bundled unchanged | quer3q | [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng) |
| zstd compression library | Meta (Yann Collet and contributors) | [facebook/zstd](https://github.com/facebook/zstd) |
| LZ4 library (reading LZ4 packs) | Yann Collet | [lz4/lz4](https://github.com/lz4/lz4) |
| zlib | Jean-loup Gailly, Mark Adler | [madler/zlib](https://github.com/madler/zlib) |
| libarchive (reading 7z and RAR build sources) | Tim Kientzle and contributors | [libarchive/libarchive](https://github.com/libarchive/libarchive) |
| liblzma from XZ Utils (LZMA in 7z archives) | Lasse Collin and contributors | [tukaani-project/xz](https://github.com/tukaani-project/xz) |
| Qt 6 | The Qt Company and contributors | [qt.io](https://www.qt.io) |
| Lucide icons | Lucide contributors | [lucide-icons/lucide](https://github.com/lucide-icons/lucide) |

**In the owner's private build only**

| What | By | Where |
|---|---|---|
| DLC package builder | Lapy | — |
| fpkg-cli (PSVIETHOA FPKG Builder) | PSVIETHOA — Nguyễn Thanh Sơn, Ngô Phi Phương | [thanhsondev/PSVIETHOA-FPKG-Builder](https://github.com/thanhsondev/PSVIETHOA-FPKG-Builder) |
| LibProsperoPkg (the engine behind fpkg-cli) | drakmor | [drakmor/LibProsperoPkg](https://github.com/drakmor/LibProsperoPkg) |

**Downloaded by the app on a Mac, once, when FPKG packages need it**

| What | By | Where |
|---|---|---|
| Wine 11.17 for macOS (LGPL 2.1), unmodified builds as trimmed by PSVIETHOA FPKG Builder | The Wine project; Gcenx (macOS builds); PSVIETHOA | [winehq.org](https://www.winehq.org), source [gitlab.winehq.org/wine/wine](https://gitlab.winehq.org/wine/wine), [Gcenx/macOS_Wine_builds](https://github.com/Gcenx/macOS_Wine_builds) |

**Code ported or formats followed**

| What | By | Where |
|---|---|---|
| PFS / FFPFSC engine (C++ port) | Nazky (Lazy_MkPFS), PSBrew (MkPFS) | [Nazky/Lazy_MkPFS](https://github.com/Nazky/Lazy_MkPFS), [PSBrew/MkPFS](https://github.com/PSBrew/MkPFS) |
| UFS2 / FFPKG image layout | SvenGDK | [SvenGDK/UFS2Tool](https://github.com/SvenGDK/UFS2Tool) |
| PS5 package facts | SvenGDK | [SvenGDK/LibProsperoPKG](https://github.com/SvenGDK/LibProsperoPKG) |
| zstd pack writer and rules, LZ4 pack reader, images inside .ffpfsc | quer3q | [quer3q/ps5-dump-forge](https://github.com/quer3q/ps5-dump-forge) |
| AMPR index and asset packs | drakmor; Nazky (Lazy_AMPR) | [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu), [Nazky/Lazy_AMPR](https://github.com/Nazky/Lazy_AMPR) |
| DLC INIs (dlc_emu format) | drakmor | [drakmor/dlc_emu](https://github.com/drakmor/dlc_emu) |
| Fake-SELF reader (make_fself) | flat_z; john-tornblom (PS5 SDK); Nazky | [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) |
| Backport update packages, DLC converter | Deckerr97 (ppr-pkg Companion) | — |

**Console tools the app works with**

| What | By | Where |
|---|---|---|
| ShadowMount+ | drakmor | [drakmor/ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) |
| ftpsrv, elfldr, klogsrv | john-tornblom and ps5-payload-dev | [ps5-payload-dev](https://github.com/ps5-payload-dev) |
| etaHEN | the etaHEN team | [etaHEN/etaHEN](https://github.com/etaHEN/etaHEN) |
| kstuff-lite | EchoStretch | [EchoStretch/kstuff-lite](https://github.com/EchoStretch/kstuff-lite) |
| Y2JB | Gezine | [Gezine/Y2JB](https://github.com/Gezine/Y2JB) |
| Relapse (Y2JB on 13.40–13.60) | notmaj0r | [notmaj0r/Y2JB](https://github.com/notmaj0r/Y2JB) |
| ps5-y2jb-autoloader, ps5-unified-autoloader | itsPLK | [itsPLK/ps5-y2jb-autoloader](https://github.com/itsPLK/ps5-y2jb-autoloader), [itsPLK/ps5-unified-autoloader](https://github.com/itsPLK/ps5-unified-autoloader) |
| BackPork payload, backport research | BestPig | [BestPig/BackPork](https://github.com/BestPig/BackPork) |

**People**

* idlesauce, NookieAI and stonemodder (Porkfolio) — research and inspiration.
* [@alik70952](https://github.com/alik70952) — the UI modernisation proposal (PR #57).
* Everyone who reported bugs, translated and tested earlier versions.

Full notices: [native/packaging/THIRD_PARTY_NOTICES-native.md](native/packaging/THIRD_PARTY_NOTICES-native.md).

## ☕ Support the project

exFAT Image Builder is made by one person. It has grown through a lot of
requests, and the support of the people who use it is what kept it going. If
it has helped you and you'd like to give something back, you can do so on
[Ko-fi](https://ko-fi.com/deckerr97). It's entirely optional: reporting bugs,
testing and translating help just as much.

## 📜 Licence

Proprietary: Copyright © 2026 Deckerr97 (kerrdec97), all rights reserved
([LICENCE.txt](native/packaging/LICENCE.txt)). Third-party components keep
their own licences ([notices](native/packaging/THIRD_PARTY_NOTICES-native.md),
[LICENSES](LICENSES)). The bundled PS5 Backport engine is a separate program
under its own terms. Earlier Python versions (v1–v4) stay available under
their version tags with the licence they were released under.
