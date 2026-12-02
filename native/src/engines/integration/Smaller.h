#pragma once

// "Make smaller" (GitHub #101): one queue job that gives a game back in the
// same kind of file, without the languages the user does not keep and, where
// the format has compression, at the chosen level:
//
//   extract  — game.extract into the job's temp folder (an .exfat, .ffpkg,
//              .ffpfs or .ffpfsc image, an image inside a PFS container, or a
//              game folder, which is copied: the source is never changed);
//              fpkg.extract for a .pkg (the user's Sony Publishing Tools)
//   strip    — the Language Stripper (tools::stripLanguages) on that copy:
//              every language item whose code is not kept; the removed files
//              go into a verified ZIP that is kept next to the output (by
//              default) or dropped with the temp folder
//   build    — the same format again from the stripped copy, exactly as it
//              is (image.exfat/ffpkg/pfs.build with the conversion's "as it
//              is" settings), or fpkg.build for a package
//
//   image.smaller {source, output, keep: [codes], level?, keepBackup?, replaceExisting?, format?}
//     source       .pkg, .exfat, .ffpkg, .ffpfs, .ffpfsc, or a game folder
//     output       an image: the new image file (same extension as the
//                  source); a .pkg (or format "pkg"): the folder the package
//                  goes into (named by the publishing tool, never replacing one)
//     keep         language codes to keep ("en", "ja", ...); at least one
//     level        compression level where the target has one: FFPFSC 1-9,
//                  FPKG 0-9 (9 = maximum, the default for both)
//     keepBackup   keep the ZIP of the removed files next to the output (default true)
//     replaceExisting  an existing output file is replaced (only by the
//                  verified new image's final rename)
//     format       a game folder only: the format to build ("exfat", "ffpkg",
//                  "ffpfs", "ffpfsc" or "pkg"; default "ffpfsc"). A file keeps
//                  its own format (Convert changes formats).
//
// Before anything is written the job looks inside the source (images and
// folders, cheap: no file is read), refuses when nothing would make it
// smaller or no kept language is in the game, and checks the free space on
// every drive it writes to (the extracted copy, the output, the ZIP).

#include "core/Cancellation.h"
#include "core/Result.h"
#include "engines/tools/LanguageStripper.h"
#include "jobs/Module.h"

#include <vector>

namespace fw::integration {

inline const QString kSmallerJob = QStringLiteral("image.smaller");

// "pkg", "exfat", "ffpkg", "ffpfs", "ffpfsc", "folder"; "" when Make smaller
// cannot take it (a .zstd image keeps its files in zstd packs).
QString smallerSourceFormat(const QString& path);
// The format the job builds: the source's own, or for a folder `format`
// (default "ffpfsc").
QString smallerTargetFormat(const QString& source, const QString& format = {});
// The target has a compression level (FFPFSC, FPKG).
bool smallerFormatCompresses(const QString& format);
// The new image's default path in `outputDir`: the source's name, or "<name>
// (smaller).<ext>" next to the source itself. A package: the folder itself.
QString smallerDefaultOutput(const QString& source, const QString& outputDir, const QString& format = {});

// Sony's publishing tool has failed on packages above about this size
// (PSVIETHOA #22, this app's #100: the largest size class 0 package).
// Unconfirmed, so it is a warning that the build "may fail", never a refusal.
qint64 packageMayFailBytes();

// What the source holds, read without extracting it.
struct SmallerScan {
    QString source;
    QString format;              // smallerSourceFormat()
    tools::LanguageScan languages; // paths relative to the game root inside the source
    QString gameRoot;            // that root inside the source ('/'-separated, "" = top)
    qint64 sourceBytes = 0;      // the file (image or package); a folder: its files
    qint64 contentBytes = 0;     // the files inside; a package: an estimate (see contentKnown)
    qint64 contentFiles = 0;
    bool contentKnown = false;   // false for a .pkg: nothing reads one without Sony's tools
    bool packed = false;         // the game's files are in zstd or LZ4 packs (languages inside them stay)

    QStringList codes() const { return languages.codes(); }
    // The items whose language is not kept.
    QStringList toRemove(const QStringList& keep) const;
    qint64 bytesToRemove(const QStringList& keep) const;
    // The bytes each language code holds.
    QList<QPair<QString, qint64>> bytesByCode() const;
};

Result<SmallerScan> scanForSmaller(const QString& source, const CancellationToken& token = {});

// The room the job needs, per drive.
struct SpaceNeed {
    QString path;   // a folder on the drive (the first one the job writes there)
    QString drive;  // its root ("D:/"); "" when the drive is not available
    qint64 bytes = 0;
};
struct SmallerEstimate {
    qint64 extracted = 0; // the copy in the temp folder
    qint64 output = 0;    // the new image or package, at most
    qint64 backup = 0;    // the ZIP of the removed files
    qint64 removed = 0;   // the language files that go
    std::vector<SpaceNeed> drives; // the three above, added up per drive
    bool packageMayFail = false;   // a package above packageMayFailBytes()
    qint64 packageBytes = 0;       // its estimate (FPKG targets)
};
// `tempDir`: where the job's temp folder will be; `outputDir`: the output's folder.
SmallerEstimate estimateSmaller(const SmallerScan& scan, const QStringList& keep, const QString& targetFormat,
                                const QString& outputDir, const QString& tempDir, bool keepBackup);

void registerSmallerJob(ModuleContext& ctx);

} // namespace fw::integration
