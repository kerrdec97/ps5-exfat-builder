#pragma once

// Packs a game into a new folder with zstd packs (the folder an image build
// then takes as its source):
//
//   * the source is read as plain files (a zstd or LZ4 packed source is
//     unpacked on the fly and packed again);
//   * the always-loose files and, with the compatible strategy, the
//     keep-loose list stay loose: copied, or, for a temporary work folder
//     (linkFromFolder), hard-linked from the source folder when possible (no
//     copy, no space). A folder the user keeps never shares file data with
//     the source, so editing one cannot change the other;
//   * every other file goes into ampr_zstd.index + ampr_zstd-NNN.pak;
//   * fakelib/libSceAmpr.sprx becomes the bundled ampr-emu-ng (only that
//     file; the rest of fakelib/ is the game's);
//   * the old AMPR journal and logs are left out and ampr_emu.index is
//     written afresh from the files the folder holds (on-disk case kept);
//   * every chunk is decoded again while packing and every volume is read
//     back against its CRCs.
//
// The source is never changed. Stored names are untrusted when the source is
// a packed game or an image: every loose file is placed through HostPaths.

#include "core/Cancellation.h"
#include "core/Log.h"
#include "core/Progress.h"
#include "core/Result.h"
#include "engines/ampr/GameFiles.h"
#include "engines/ampr/PackRules.h"
#include "engines/ampr/Runtime.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <array>
#include <functional>
#include <memory>

namespace fw::ampr {

struct PackGameOptions {
    int level = kZstdDefaultLevel;
    int threads = 0;
    int readAhead = 1; // threads that open source files ahead (core/FileReadAhead.h)
    PackStrategy strategy = PackStrategy::Everything;
    bool verify = true;
    // Files and folders the user leaves out of the build (true = leave out).
    std::function<bool(const QString& relPath, bool isDir)> exclude;
    // When the source is this plain folder, loose files are hard-linked from
    // it. Only for an output that is removed again (an image build's work
    // folder): linked files are the same files as the user's originals.
    QString linkFromFolder;
    qint64 freeSpaceMarginBytes = 256LL * 1024 * 1024;
    // Progress phases of the caller (-1 = do not change phases).
    int packPhase = -1;
    int verifyPhase = -1;
    // The pack's archive id; all zero (the default) = random. Tests set one
    // to compare two packs byte for byte.
    std::array<char, 16> archiveId{};
};

struct PackGameReport {
    PackKind sourcePacks = PackKind::None; // the source was already packed
    qint64 files = 0;          // files in the output (logical)
    qint64 packedFiles = 0;
    qint64 packedBytes = 0;    // logical bytes inside the packs
    qint64 storedBytes = 0;    // bytes of the pack volumes
    qint64 volumes = 0;
    qint64 looseFiles = 0;
    qint64 looseBytes = 0;
    qint64 linkedFiles = 0;    // loose files hard-linked instead of copied
    qint64 excludedFiles = 0;
    QStringList droppedFiles;  // journal, logs, old packs
    RuntimeInfo previousRuntime;
    QString runtime;           // "ampr-emu-ng 0.3.3"
    bool amprIndexWritten = false;
    // The packs were written but the check that reads them back was cancelled:
    // the folder is complete (its ampr_emu.index too) and not verified.
    bool verifyCancelled = false;
    QStringList looseSummary;  // "executable or module: 12 files, 80.1 MB"
    QStringList warnings;
    int threads = 1;
    int level = kZstdDefaultLevel;
    qint64 elapsedMs = 0;

    QString summary() const;   // "4,810 files packed (38.4 GB from 90.6 GB, zstd level 5), 312 loose"
};

// A cancel while the written packs are checked (options.verify) does not
// throw the finished folder away: it is completed as with the check turned
// off and the report says so (verifyCancelled). A pack that does not read
// back as written fails as always.
Result<PackGameReport> packGame(std::shared_ptr<GameFiles> source, const QString& outFolder, const PackGameOptions& options,
                                const CancellationToken& token, ProgressReporter* progress, const Log& log);

// packGame() for an archived dump (GitHub #37), in ONE pass through the
// archive and with no copy of the game on disk: the same rules, the same
// loose files (written from the archive; nothing is linked), the same
// runtime, packs and ampr_emu.index as packGame() makes of the game unpacked
// to a folder. The packs are byte for byte that folder's (given one archive
// id): a ZIP is read in the packs' order and its chunks go straight into the
// volumes; a 7z or RAR gives its files in its own order, so the chunks are
// compressed as they come into a spool file in `spoolDir` (the job's
// temporary folder), which grows to the packs' stored size and is removed
// once the volumes are written from it in the packs' order
// (ZstdPackStream). Every entry's checksum is verified while it is decoded
// (archive::visitGameFiles). The old runtime and eboot.bin are looked at when
// the pass reaches them. Refused (Internal) for a game that is itself packed:
// archivePackProblem() says why such an archive is unpacked first.
Result<PackGameReport> packGameFromArchive(std::shared_ptr<ArchiveGame> source, const QString& outFolder,
                                           const PackGameOptions& options, const QString& spoolDir,
                                           const CancellationToken& token, ProgressReporter* progress, const Log& log);
// "" when packGameFromArchive() takes the archive, else why it is unpacked first.
QString archivePackProblem(const ArchiveGame& game);

// Writes every file of `source` (read as plain files: packs unpacked) into
// `outFolder`, leaving out the pack files. Used by extraction ("unpack").
struct UnpackReport {
    PackKind kind = PackKind::None;
    qint64 files = 0;
    qint64 bytes = 0;
    qint64 unpackedFiles = 0; // files that came out of packs
    bool amprIndexWritten = false;
    QStringList droppedFiles;
    // Files that got another name or place on this drive: stored path -> path
    // below the output folder; and the same as "stored path → new name" lines.
    QHash<QString, QString> hostPaths;
    QStringList renamed;
    QStringList warnings; // from the source's listing (skipped links, a damaged image)

    // Where the stored file `path` was written, relative to the output folder.
    QString hostPath(const QString& path) const { return hostPaths.value(path, path); }
};
struct UnpackOptions {
    // Rewrite ampr_emu.index for the unpacked files when the game has one.
    bool refreshAmprIndex = true;
    std::function<bool(const QString& relPath, bool isDir)> exclude;
    qint64 freeSpaceMarginBytes = 256LL * 1024 * 1024;
    int threads = 1; // files written at the same time (general::readersAtOnce())
};
Result<UnpackReport> unpackGame(std::shared_ptr<GameFiles> source, const QString& outFolder, const UnpackOptions& options,
                                const CancellationToken& token, ProgressReporter* progress, const Log& log);

// Sequential reader over one item of a GameFiles.
std::unique_ptr<SequentialReader> itemReader(std::shared_ptr<GameFiles> files, int index);

// A job's new output folder may be absent or an empty folder; a file or a
// folder with anything in it is refused (AlreadyExists).
Status checkNewFolderOutput(const QString& folder);

// A new folder written as "<final>.part" and given its name by commit(), so a
// failed or cancelled job leaves nothing under the final name and never
// removes anything it did not create. A marker file next to it
// ("<final>.part.writing") says a leftover "<final>.part" is this app's and
// may be replaced; without the marker begin() refuses it.
class StagedFolder {
public:
    static Result<std::unique_ptr<StagedFolder>> begin(const QString& finalFolder);
    // Removes the staged folder unless commit() succeeded.
    ~StagedFolder();
    StagedFolder(const StagedFolder&) = delete;
    StagedFolder& operator=(const StagedFolder&) = delete;

    const QString& path() const { return m_stage; }
    const QString& finalPath() const { return m_final; }
    // Checks the final folder again (it must still be absent or empty) and
    // renames the staged folder to it.
    Status commit();
    // commit(); when that fails (the chosen folder got files meanwhile, or is
    // open in another program) the finished work is not deleted: it moves to
    // a free name next to it, "<final>.new" (or stays as "<final>.part"), and
    // the returned error says where (never as an IoError: a retry would only
    // make another copy). `what` starts that message, for example
    // "The game was packed".
    Status commitOrKeep(const QString& what);
    // The staged folder is left where it is when this object goes. Its marker
    // is removed, so a later begin() refuses it instead of replacing it.
    void keep() { m_kept = true; }

private:
    StagedFolder() = default;
    QString m_final, m_stage, m_marker, m_parent;
    bool m_owned = false;
    bool m_committed = false;
    bool m_kept = false;
};

} // namespace fw::ampr
