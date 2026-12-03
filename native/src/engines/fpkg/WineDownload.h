#pragma once

// The Wine a Mac downloads once (owner's decision, 2 Dec 2026).
//
// From 5.3.0 the macOS private editions no longer carry Wine (about 400 MB in
// every release). When a Mac finds no Wine, the app offers to download one
// pinned build, once, from a release of this project on GitHub:
// tools.wine.download fetches the file (connect/update's downloader: GitHub's
// hosts only), checks its size and SHA-256 against the pin below, unpacks it
// next to its final place, writes a marker last, clears the quarantine flag
// and gives the folder its name in one step:
//
//   <Paths local data>/wine/<version>/wine/bin/wine
//   <Paths local data>/wine/<version>/fw-complete.json   (the marker)
//
// The Wine search (WineHost.h) takes that copy after a bundled one and
// before the system's, and only when it is complete (its marker names the
// pin's checksum). Linux keeps the distribution's wine and Windows needs none:
// there the download is neither offered nor accepted (winePolicy()).
//
// The file is Wine 11.17 for macOS x86-64 (Gcenx's builds, unmodified, as
// trimmed by PSVIETHOA FPKG Builder; LGPL-2.1), packed as 7z because the
// app's archive reader reads 7z and RAR only (core/ArchiveReader.h); Apple
// Silicon runs it under Rosetta 2.

#include "core/Result.h"
#include "jobs/Job.h"

#include <QString>

#include <optional>

namespace fw::fpkg {

struct WinePin {
    QString version;  // "11.17": the folder under <local>/wine
    QString fileName; // the release asset
    QString url;      // https://github.com/<repo>/releases/download/<tag>/<fileName>
    qint64 size = 0;
    QString sha256;   // lower-case hex
    qint64 unpackedBytes = 0; // the files' bytes once unpacked (free-space check, progress)
};

// The pin (or a test's stand-in).
WinePin wineDownloadPin();
// Tests: another file and address (a local server). nullopt restores the pin.
void setWinePinForTests(const std::optional<WinePin>& pin);

// What this system does when no Wine is found.
enum class WinePolicy {
    NotNeeded, // Windows: Sony's tools run as they are
    System,    // Linux: the distribution's wine package
    Download,  // macOS: the pinned build, downloaded once
};
WinePolicy winePolicy();
// Tests: act as another system for the offer and the job. nullopt: this system.
void setWinePolicyForTests(std::optional<WinePolicy> policy);

inline const QString kWineDownloadJob = QStringLiteral("tools.wine.download");
inline const QString kWineMarkerName = QStringLiteral("fw-complete.json");

QString downloadedWineRoot();                                           // <Paths local data>/wine
QString downloadedWineDir(const QString& root = downloadedWineRoot()); // <root>/<pin version>
// <dir>/wine/bin/wine when the copy is complete (the marker is there and
// names the pin's version and checksum); "" otherwise.
QString downloadedWineProgram(const QString& root = downloadedWineRoot());

// The download's size in whole megabytes (decimal, as Finder counts).
int wineDownloadMegabytes();

// False while FW_OFFLINE is set to anything but "0" (tests, CI): nothing may
// reach GitHub then.
bool wineDownloadOnlineAllowed();

// tools.wine.download {} (no parameters: the pin says everything).
void registerWineDownloadJob(JobFactory& jobs);

} // namespace fw::fpkg
