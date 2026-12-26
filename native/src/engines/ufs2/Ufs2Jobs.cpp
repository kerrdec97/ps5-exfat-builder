#include "engines/ufs2/Ufs2Jobs.h"
#include "core/ArchiveSource.h"

#include "core/FileUtil.h"
#include "engines/general/Fingerprint.h"
#include "engines/general/Module.h"
#include "engines/general/PackedGames.h"
#include "engines/general/ReadBack.h"
#include "engines/ufs2/Module.h"
#include "core/ArchiveStream.h"
#include "engines/ufs2/Ufs2Ampr.h"
#include "engines/ufs2/Ufs2Archive.h"
#include "engines/ufs2/Ufs2Check.h"
#include "engines/ufs2/Ufs2Edit.h"
#include "engines/ufs2/Ufs2Reader.h"
#include "engines/ufs2/Ufs2Verify.h"
#include "engines/ufs2/Ufs2Writer.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

#include <algorithm>
#include <optional>

namespace fw::ufs2 {

namespace {

constexpr qint64 kMiB = 1024 * 1024;

QString native(const QString& p) { return QDir::toNativeSeparators(p); }
QString absolute(const QString& p) { return p.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(p).absoluteFilePath()); }

qint64 marginBytes(const SettingsValues& s) { return std::max<qint64>(0, s.integer(general::keys::kFreeSpaceMarginMiB)) * kMiB; }
qint64 ioBufferBytes(const SettingsValues& s)
{
    return std::clamp<qint64>(s.integer(general::keys::kIoBufferMiB), 1, 64) * kMiB;
}
bool verifyEnabled(const SettingsValues& s) { return s.boolean(general::keys::kVerifyAfterBuild); }
CompareDepth verifyDepth(const SettingsValues& s) { return compareDepthFromSetting(s.string(general::keys::kVerifyMode)); }

// Every live path with its size, sorted: two scans of a folder match when
// nothing was added, removed or resized in between.
QStringList listingOf(const SourceTree& t)
{
    QStringList out;
    for (size_t i = 1; i < t.nodes.size(); ++i) {
        const TreeNode& n = t.nodes[i];
        if (!n.removed)
            out << t.relativePath(int(i)) + (n.isDir() ? QStringLiteral("/") : u'\t' + QString::number(n.size));
    }
    out.sort();
    return out;
}

QString seconds(qint64 ms) { return QStringLiteral("%1 s").arg(QString::number(double(ms) / 1000.0, 'f', 1)); }

// The share of the bar of the three phases of a build or an extraction
// (scanning or reading the image, writing, verifying). Scanning and reading
// the image's tree are quick; with a zipped dump the first phase also holds
// the unpacking (a step that takes its first half), about as long as
// writing. The structure check and a compare of names and sizes read
// metadata only; a byte-for-byte compare reads everything again; a phase that
// does not run takes no share, so the bar does not stop short of the end.
QList<double> threePhaseWeights(bool zip, bool check, bool fullCompare)
{
    QList<double> w = zip ? QList<double>{0.3, 0.45, 0.25} : QList<double>{0.05, 0.6, 0.35};
    const double last = !check ? 0.0 : fullCompare ? w[2] : 0.05;
    w[1] += w[2] - last;
    w[2] = last;
    return w;
}

QJsonObject geometryJson(const PlanSummary& s)
{
    const Geometry& g = s.geometry;
    return QJsonObject{{QStringLiteral("blockSize"), g.bsize},
                       {QStringLiteral("fragmentSize"), g.fsize},
                       {QStringLiteral("minFreePercent"), g.params.minFreePercent},
                       {QStringLiteral("bytesPerInode"), g.params.bytesPerInode},
                       {QStringLiteral("cylinderGroups"), g.ncg},
                       {QStringLiteral("inodesPerGroup"), g.ipg},
                       {QStringLiteral("fragmentsPerGroup"), g.fpg},
                       {QStringLiteral("imageBytes"), double(s.imageBytes)},
                       {QStringLiteral("ufs2toolAutoSizeBytes"), double(s.autoSizeBytes)},
                       {QStringLiteral("enlarged"), s.enlarged}};
}

struct VerifyResult {
    Verification verification = Verification::NotRun;
    QString detail;
};

void logProblems(const Log& log, const QStringList& items, const QString& what)
{
    for (int i = 0; i < items.size() && i < 20; ++i)
        log.warn(QStringLiteral("%1: %2").arg(what, items[i]));
    if (items.size() > 20)
        log.warn(QStringLiteral("%1: %2 more").arg(what).arg(items.size() - 20));
}

// Opens `imagePath`, or says why it is no image (`failed`). Damage is a failed
// verification, not a job error.
Result<std::shared_ptr<Ufs2Reader>> openForVerify(const QString& imagePath, VerifyResult& failed)
{
    auto opened = Ufs2Reader::open(imagePath);
    if (opened.ok() || opened.error().code != ErrorCode::CorruptData)
        return opened;
    failed.verification = Verification::Failed;
    failed.detail = opened.error().message;
    return std::shared_ptr<Ufs2Reader>();
}

// Compares the image `reader` reads with `tree` in phase `phase`.
Result<VerifyResult> compareWithTree(Ufs2Reader& reader, const SourceTree& tree, CompareDepth depth, JobContext& ctx, int phase)
{
    VerifyResult v;
    const bool full = depth == CompareDepth::Full;
    ctx.progress->beginPhase(phase, full ? tree.totalBytes : tree.fileCount, tree.fileCount, full);
    FW_TRY_ASSIGN(CompareReport cmp, compareImage(reader, tree, depth, ctx.token, ctx.progress, ioBufferBytes(ctx.settings),
                                                  QStringLiteral("/"), general::readersAtOnce(ctx.settings, {reader.path(), tree.rootPath})));
    if (!full) // the compare counts one unit per file; this only makes sure the stage ends full
        ctx.progress->setDone(tree.fileCount);
    logProblems(ctx.log, cmp.missing, QStringLiteral("Missing"));
    logProblems(ctx.log, cmp.extra, QStringLiteral("Unexpected"));
    logProblems(ctx.log, cmp.changed, QStringLiteral("Different"));
    v.verification = cmp.ok() ? Verification::Passed : Verification::Failed;
    v.detail = cmp.summary(depth);
    return v;
}

// Reads back what the writer put into `imagePath` apart from the files' data
// (Ufs2Writer::verifyMetadata). A record that is not on the disk as it was
// written is a failed verification: the image is not saved. It is part of the
// structure check, so it runs with verification turned off too; it reads the
// file system's records only.
Result<VerifyResult> verifyWrittenRecords(const Ufs2Writer& writer, const QString& imagePath, JobContext& ctx)
{
    VerifyResult v;
    FW_TRY_ASSIGN(const QStringList problems, writer.verifyMetadata(imagePath, ctx.token));
    if (problems.isEmpty()) {
        v.verification = Verification::Passed;
        return v;
    }
    logProblems(ctx.log, problems, QStringLiteral("Read back"));
    v.verification = Verification::Failed;
    v.detail = QStringLiteral("The image does not read back from the drive as it was written: %1%2. The drive, its cable or "
                              "the computer's memory may be faulty.")
                   .arg(problems.mid(0, 3).join(QStringLiteral("; ")),
                        problems.size() > 3 ? QStringLiteral("; and more") : QString());
    return v;
}

// Opens `imagePath`, runs the structure check and, when `compare`, compares it
// with `tree`. Damage is a failed verification, not a job error.
// `structurePassed` (optional) is set once the structure check has passed.
// `written` (optional) is the writer that has just written the image: its
// records are read back as part of the structure check.
Result<VerifyResult> verifyImage(const QString& imagePath, const SourceTree& tree, bool compare, CompareDepth depth,
                                 JobContext& ctx, int checkPhase, int comparePhase, bool* structurePassed = nullptr,
                                 const Ufs2Writer* written = nullptr)
{
    VerifyResult v;
    FW_TRY_ASSIGN(const std::shared_ptr<Ufs2Reader> reader, openForVerify(imagePath, v));
    if (!reader)
        return v;
    const qint64 inodes = std::max<qint64>(0, qint64(reader->sb().inodeCount()) - reader->sb().csNifree);
    if (checkPhase == comparePhase && compare) {
        // One stage for both: the check (counted in inodes) is a step that
        // takes its first half, the compare goes on from there. Counted as
        // the whole stage, the check would fill it and leave the compare,
        // the long part, at 99 %.
        ctx.progress->beginPhase(checkPhase, 0, 0, false);
        ctx.progress->beginStep(QStringLiteral("Checking structure"), inodes, 0, false);
    } else {
        ctx.progress->beginPhase(checkPhase, inodes, 0, false);
    }
    FW_TRY_ASSIGN(CheckReport check, checkImage(*reader, ctx.token, ctx.progress));
    if (!check.ok()) {
        logProblems(ctx.log, check.problems, QStringLiteral("Structure"));
        v.verification = Verification::Failed;
        v.detail = check.summary();
        return v;
    }
    ctx.log.info(check.summary());
    if (written) {
        FW_TRY_ASSIGN(const VerifyResult records, verifyWrittenRecords(*written, imagePath, ctx));
        if (records.verification == Verification::Failed)
            return records;
    }
    ctx.progress->setDone(inodes); // the inodes in use include the reserved ones, which the check does not visit
    if (structurePassed)
        *structurePassed = true;
    if (!compare) {
        v.verification = Verification::Skipped;
        v.detail = QStringLiteral("Structure check passed. Comparing with the source is turned off in the Verification settings.");
        return v;
    }
    return compareWithTree(*reader, tree, depth, ctx, comparePhase);
}

// Cancel while finished work is being verified (GitHub #97): the work is kept
// exactly as with verification turned off, and the outcome says it was not
// verified. What runs with verification turned off still has to pass (the
// structure check; for an edit also the names and sizes of the edited tree):
// what has not passed yet is finished with a token that the cancel does not
// stop (it reads only the image's metadata) but closing the app does. A failed
// check is a failed verification, as always. While the app is closing nothing
// is kept: the cancel stands.
Result<VerifyResult> afterCancelledVerification(const QString& imagePath, const SourceTree* edited, bool structurePassed,
                                                JobContext& ctx, int phase, const Ufs2Writer* written = nullptr)
{
    if (!ctx.token.keepFinishedWork())
        return Error::cancelled();
    VerifyResult v;
    JobContext rest = ctx;
    rest.token = ctx.token.untilShutdown();
    if (!structurePassed && edited) {
        ctx.log.info(QStringLiteral("Verification was cancelled; checking the structure, names and sizes of the edited image before "
                                    "it is kept."));
        FW_TRY_ASSIGN(v, verifyImage(imagePath, *edited, true, CompareDepth::Structure, rest, phase, phase, nullptr, written));
    } else if (!structurePassed) {
        ctx.log.info(QStringLiteral("Verification was cancelled; checking the image's structure before it is kept."));
        FW_TRY_ASSIGN(v, verifyImage(imagePath, SourceTree(), false, CompareDepth::Structure, rest, phase, phase, nullptr, written));
    } else if (edited) {
        // The structure check passed before the cancel: the names and sizes are left.
        ctx.log.info(QStringLiteral("Verification was cancelled; checking the names and sizes of the edited image before it is kept."));
        FW_TRY_ASSIGN(const std::shared_ptr<Ufs2Reader> reader, openForVerify(imagePath, v));
        if (reader) {
            FW_TRY_ASSIGN(v, compareWithTree(*reader, *edited, CompareDepth::Structure, rest, phase));
        }
    }
    if (v.verification == Verification::Failed)
        return v;
    v.verification = Verification::Skipped;
    v.detail = edited ? QStringLiteral("Verification was cancelled, so the edited image is not verified (its structure, names and "
                                       "sizes were checked).")
                      : QStringLiteral("Verification was cancelled, so the image is not verified (its structure was checked).");
    ctx.log.warn(v.detail);
    return v;
}

// ---- build ------------------------------------------------------------------------------

class BuildJob final : public Job {
public:
    explicit BuildJob(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return kinds::kBuild; }
    QString title() const override
    {
        const QString name = QFileInfo(source()).fileName();
        return name.isEmpty() ? QFileInfo(output()).fileName() : name;
    }
    QString subtitle() const override { return QStringLiteral("FFPKG · %1").arg(native(output())); }
    QStringList phases() const override
    {
        return {QStringLiteral("Scanning"), QStringLiteral("Writing image"), QStringLiteral("Verifying")};
    }
    // An archive is streamed into the image (#37): no unpacking step in Scanning.
    QList<double> phaseWeights() const override { return threePhaseWeights(false, true, true); }
    // The structure check runs with verification turned off too; only a
    // byte-for-byte compare takes the verification's full share.
    QList<double> phaseWeights(const SettingsValues& s) const override
    {
        return threePhaseWeights(false, true, verifyEnabled(s) && verifyDepth(s) == CompareDepth::Full);
    }
    QJsonObject parameters() const override { return m_p; }

    Status validate(const SettingsValues& settings) const override
    {
        const QString src = source(), out = output();
        if (fromImage()) { // an image whose files go into this one: the rest is listImageGame()'s
            if (!QFileInfo(src).isFile())
                return Error(ErrorCode::NotFound, QStringLiteral("%1 does not exist.").arg(native(src)));
        } else if (archive::isZipSource(src)) // #67, #37: an archived dump, streamed in run()
            FW_TRY(archive::checkZipSource(src));
        else if (src.isEmpty() || !QFileInfo(src).isDir())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing game folder to build from."));
        if (out.isEmpty() || QFileInfo(out).fileName().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose where to save the .ffpkg image."));
        if (QFileInfo(out).isDir())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 is a folder. Choose a file name for the image.").arg(native(out)));
        if (isSameOrInside(out, src))
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("The image cannot be saved inside the game folder it is built from. Choose another output folder."));
        if (QFileInfo::exists(out) && !replaceExisting())
            return Error(ErrorCode::AlreadyExists,
                         QStringLiteral("%1 already exists. Choose another name, or allow replacing the existing image.")
                             .arg(QFileInfo(out).fileName()));
        return validateParams(formatParams(settings));
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        // As the queue declared them (a runner that declared none gets them
        // here), before anything is counted.
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        const QString src = source(), out = output();
        ProgressReporter& prog = *ctx.progress;
        JobOutcome outcome;

        prog.beginPhase(0, 0, 0, false);
        // An archived dump (#37) is built straight from the archive: its list
        // gives the tree, one pass through it the files' data. Nothing is
        // unpacked to disk.
        std::optional<archive::GameListing> game;
        SourceTree tree;
        if (fromImage() || archive::isZipSource(src)) {
            m_streamed = true;
            if (fromImage()) {
                ctx.log.info(archive::convertingLogLine(src));
                FW_TRY_ASSIGN(game, archive::listImageGame(src, ctx.token, general::workerThreads(ctx.settings)));
            } else {
                ctx.log.info(archive::streamingLogLine(src));
                FW_TRY_ASSIGN(game, archive::listArchiveGame(src, ctx.token));
            }
            FW_TRY_ASSIGN(tree, treeFromArchive(*game, QDateTime::currentDateTime(), ctx.token));
            if (game->links > 0)
                ctx.log.info(QStringLiteral("%1 symbolic or hard links in the archive are left out, as unpacking leaves them out.")
                                 .arg(formatCount(game->links)));
        } else {
            ctx.log.info(QStringLiteral("Scanning %1").arg(native(src)));
            FW_TRY_ASSIGN(tree, scanLocalFolder(src, ctx.token));
        }
        if (tree.fileCount == 0 && tree.dirCount == 0)
            return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 is empty.").arg(native(src)));
        ctx.log.info(QStringLiteral("%1 in %2, %3").arg(counted(tree.fileCount, "file", "files"),
                                                        counted(tree.dirCount, "folder", "folders"),
                                                        formatBytes(tree.totalBytes)));

        // ampr_emu.index: a new one is a file in the job's temporary folder
        // that becomes the root entry's content in the tree; the dump is not
        // written. The folder's own listing is kept for the check before the
        // folder is deleted.
        const QStringList folderListing = listingOf(tree);
        // From an archive, the dump's own index is read out of it when it has to be compared.
        NodeContents fromArchive;
        if (game)
            fromArchive = [&](const TreeNode& n) -> Result<QByteArray> {
                const QString rel = n.archiveItem >= 0 ? game->items[size_t(n.archiveItem)].path : QString();
                return archive::readGameFile(*game, rel, std::max<qint64>(n.size + 1, 1), ctx.token);
            };
        FW_TRY_ASSIGN(const AmprPlacement ampr,
                      applyAmprIndex(tree, pfs::amprModeFromSetting(ctx.settings.string(keys::kAmprIndex), pfs::AmprMode::Auto),
                                     ctx.tempDir, fromArchive));
        if (const QString line = pfs::amprActionLogLine(ampr.action); !line.isEmpty())
            ctx.log.info(line);
        if (ampr.stale) {
            outcome.warnings << pfs::amprKeptStaleIndexWarning();
            ctx.log.warn(outcome.warnings.back());
        }
        if (const QString line = pfs::amprLeftOutLogLine(ampr.leftOut); !line.isEmpty())
            ctx.log.warn(line);

        QStringList notes;
        WriterOptions opt;
        opt.params = formatParams(ctx.settings, &notes);
        opt.ioBufferBytes = ioBufferBytes(ctx.settings);
        opt.readAhead = general::readersAtOnce(ctx.settings, {src});
        opt.leaveArchiveData = game.has_value();
        for (const QString& n : notes) {
            ctx.log.warn(n);
            outcome.warnings << n;
        }
        Ufs2Writer writer(tree, opt);
        FW_TRY_ASSIGN(PlanSummary plan, writer.plan());
        const Geometry& g = plan.geometry;
        ctx.log.info(QStringLiteral("UFS2 layout: %1 image, block %2, fragment %3, -m %4, -i %5, %6 cylinder groups of %7 inodes")
                         .arg(formatBytes(plan.imageBytes))
                         .arg(g.bsize)
                         .arg(g.fsize)
                         .arg(g.params.minFreePercent)
                         .arg(g.params.bytesPerInode)
                         .arg(g.ncg)
                         .arg(g.ipg));
        if (plan.enlarged) {
            const QString w = QStringLiteral("UFS2Tool's automatic size (%1) is too small for this folder, so the image was made %2.")
                                  .arg(formatBytes(plan.autoSizeBytes), formatBytes(plan.imageBytes));
            ctx.log.warn(w);
            outcome.warnings << w;
        }
        const QString outDir = QFileInfo(out).absolutePath();
        // Made first: it removes what an interrupted build of this image left,
        // whose space the check below must count as free.
        PartFile part(out);
        FW_TRY(ensureFreeSpace(outDir, plan.imageBytes, marginBytes(ctx.settings)));
        if (!QDir().mkpath(outDir))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(outDir)));
        if (tooLargeForDrive(outDir, plan.imageBytes))
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The output drive uses FAT32, which cannot store files of 4 GB or more. "
                                        "Choose a folder on an NTFS or exFAT drive."));

        prog.beginPhase(1, tree.totalBytes, tree.fileCount);
        WriteStats ws;
        std::vector<quint64> digests;
        if (game) {
            // The metadata first, then the archive's files where the plan put them.
            FW_TRY_ASSIGN(ArchiveWriteStats as, writeImageFromArchive(writer, tree, *game, part.partPath(),
                                                                      ioBufferBytes(ctx.settings), ctx.token, ctx.progress,
                                                                      opt.readAhead));
            digests = std::move(as.stream.digests);
            ws = as.metadata;
            ws.elapsedMs += as.stream.elapsedMs;
            ws.bytesPerSec = ws.elapsedMs > 0 ? double(ws.dataBytes) * 1000.0 / double(ws.elapsedMs) : 0.0;
        } else {
            FW_TRY_ASSIGN(ws, writer.write(part.partPath(), ctx.token, ctx.progress));
        }
        ctx.log.info(QStringLiteral("Wrote %1 (%2 of files) in %3 — %4")
                         .arg(formatBytes(ws.imageBytes), formatBytes(ws.dataBytes), seconds(ws.elapsedMs), formatRate(ws.bytesPerSec)));

        const bool compare = verifyEnabled(ctx.settings);
        const CompareDepth depth = verifyDepth(ctx.settings);
        bool structurePassed = false;
        general::readBackFromDrive(part.partPath(), ctx);
        auto checked = [&]() -> Result<VerifyResult> {
            if (!game)
                return verifyImage(part.partPath(), tree, compare, depth, ctx, 2, 2, &structurePassed, &writer);
            const bool full = compare && depth == CompareDepth::Full;
            if (game->feed && full)
                general::readSourceFromDrive(src, game->feed.get(), ctx);
            archive::SecondReading again(*game, digests, full, ctx.token, opt.readAhead);
            if (fromImage())
                ctx.progress->beginPhase(2, 0);
            FW_TRY(again.readFirst(ctx.progress));
            auto r = verifyImage(part.partPath(), tree, compare, depth, ctx, 2, 2, &structurePassed, &writer);
            if (!r.ok())
                FW_TRY(again.giveUp());
            else if (r->verification != Verification::Failed)
                FW_TRY(again.finish());
            return r;
        }();
        // (Damage that was found before the cancel stays found.)
        const bool cancelled = !checked.ok() && checked.error().code != ErrorCode::VerificationFailed && ctx.token.isCancelled()
                               && !ctx.token.isShutdown();
        if (cancelled)
            checked = afterCancelledVerification(part.partPath(), nullptr, structurePassed, ctx, 2, &writer);
        FW_TRY_ASSIGN(VerifyResult v, std::move(checked));
        outcome.verification = v.verification;
        outcome.verificationDetail = v.detail;
        outcome.details = geometryJson(plan);
        if (cancelled)
            outcome.details.insert(QStringLiteral("verificationCancelled"), true);
        outcome.details.insert(QStringLiteral("dataBytes"), double(ws.dataBytes));
        outcome.details.insert(QStringLiteral("writeMs"), double(ws.elapsedMs));
        outcome.details.insert(QStringLiteral("writeBytesPerSec"), ws.bytesPerSec);
        if (pfs::amprActionChangesImage(ampr.action))
            outcome.details.insert(QStringLiteral("amprIndex"),
                                   ampr.action == pfs::AmprIndexAction::Added ? QStringLiteral("added") : QStringLiteral("rebuilt"));
        if (v.verification == Verification::Failed) {
            ctx.log.error(QStringLiteral("Verification failed: %1 The image was not saved.").arg(v.detail));
            outcome.summary = QStringLiteral("Not saved: the new image failed verification.");
            return outcome; // the .part file is removed with `part`
        }
        FW_TRY(commitOrKeep(part, replaceExisting(),
                            v.verification == Verification::Passed ? QStringLiteral("The image was built and verified")
                                                                   : QStringLiteral("The image was built")));
        outcome.outputs << out;
        outcome.summary = QStringLiteral("%1 · %2 · %3").arg(QFileInfo(out).fileName(), formatBytes(ws.imageBytes),
                                                              counted(tree.fileCount, "file", "files"));
        ctx.log.info(QStringLiteral("Saved %1").arg(native(out)));

        if (ctx.settings.boolean(keys::kDeleteSourceAfterBuild)) {
            QString why;
            if (m_streamed) {
                // an archive is never deleted (below)
            } else if (v.verification != Verification::Passed || depth != CompareDepth::Full)
                why = QStringLiteral("the image was not verified byte for byte");
            else if (!QFileInfo(QDir(src).filePath(QStringLiteral("eboot.bin"))).isFile())
                why = QStringLiteral("the folder has no eboot.bin");
            else if (auto again = scanLocalFolder(src, ctx.token); !again.ok() || listingOf(again.value()) != folderListing)
                why = QStringLiteral("files in it changed while the image was being built");
            if (m_streamed) {
                const QString w = QStringLiteral("The ZIP %1 was kept: only folders are deleted after a build.")
                                      .arg(native(absolute(m_p.value(QStringLiteral("source")).toString())));
                outcome.warnings << w;
                ctx.log.warn(w);
            } else if (why.isEmpty()) {
                Status st = removeTreeSafely(src);
                if (st.ok()) {
                    ctx.log.info(QStringLiteral("Deleted the game folder %1").arg(native(src)));
                    outcome.details.insert(QStringLiteral("sourceDeleted"), true);
                } else {
                    outcome.warnings << st.error().message;
                    ctx.log.warn(st.error().toLogString());
                }
            } else {
                const QString w = QStringLiteral("The game folder was kept: %1.").arg(why);
                outcome.warnings << w;
                ctx.log.warn(w);
            }
        }
        general::writeFingerprintAfterBuild(out, ctx, outcome);
        return outcome;
    }

private:
    QString source() const { return absolute(m_p.value(QStringLiteral("source")).toString()); }
    QString output() const { return absolute(m_p.value(QStringLiteral("output")).toString()); }
    bool replaceExisting() const { return m_p.value(QStringLiteral("replaceExisting")).toBool(false); }
    bool fromImage() const { return m_p.value(QStringLiteral("fromImage")).toBool(false); }
    QJsonObject m_p;
    bool m_streamed = false; // built straight from an archive or another image
};

// ---- verify -----------------------------------------------------------------------------

class VerifyJob final : public Job {
public:
    explicit VerifyJob(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return kinds::kVerify; }
    QString title() const override { return QFileInfo(image()).fileName(); }
    QString subtitle() const override
    {
        return source().isEmpty() ? QStringLiteral("Verify FFPKG") : QStringLiteral("Verify FFPKG against %1").arg(native(source()));
    }
    QStringList phases() const override { return {QStringLiteral("Checking structure"), QStringLiteral("Comparing")}; }
    QList<double> phaseWeights() const override { return {0.1, 0.9}; }
    // Without a folder, in structure mode, the check is all there is; a
    // compare of names and sizes reads metadata, as the check does.
    QList<double> phaseWeights(const SettingsValues& s) const override
    {
        if (verifyDepth(s) == CompareDepth::Full)
            return phaseWeights();
        return source().isEmpty() ? QList<double>{1, 0} : QList<double>{1, 1};
    }
    QJsonObject parameters() const override { return m_p; }

    Status validate(const SettingsValues&) const override
    {
        if (image().isEmpty() || !QFileInfo(image()).isFile())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing .ffpkg image to verify."));
        if (!source().isEmpty() && !QFileInfo(source()).isDir())
            return Error(ErrorCode::NotFound, QStringLiteral("The folder %1 does not exist.").arg(native(source())));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        JobOutcome outcome;
        const CompareDepth depth = verifyDepth(ctx.settings);
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        general::readBackFromDrive(image(), ctx);
        if (!source().isEmpty()) {
            ctx.progress->beginPhase(0, 0, 0, false);
            FW_TRY_ASSIGN(SourceTree tree, scanLocalFolder(source(), ctx.token));
            // A build may have put a new ampr_emu.index into the image (ufs2.amprIndex).
            if (acceptBuiltAmprIndex(tree, image(), ctx.tempDir))
                ctx.log.info(QStringLiteral("ampr_emu.index: the image has the index built for these files; the folder has none "
                                            "or another one."));
            FW_TRY_ASSIGN(VerifyResult v, verifyImage(image(), tree, true, depth, ctx, 0, 1));
            outcome.verification = v.verification;
            outcome.verificationDetail = v.detail;
        } else {
            FW_TRY_ASSIGN(VerifyResult v, verifyImage(image(), SourceTree(), false, depth, ctx, 0, 1));
            outcome.verification = v.verification == Verification::Skipped ? Verification::Passed : v.verification;
            outcome.verificationDetail = v.verification == Verification::Skipped ? QStringLiteral("Structure check passed.") : v.detail;
            if (outcome.verification == Verification::Passed && depth == CompareDepth::Full) {
                // No source to compare with: read every file back instead, a
                // packed game's through its packs.
                FW_TRY_ASSIGN(const auto packed, general::readPackedGame(image(), true, ctx, [&](qint64 bytes, qint64 files) {
                                  ctx.progress->beginPhase(1, bytes, files);
                              }));
                if (packed && !packed->damage.isEmpty()) {
                    outcome.verification = Verification::Failed;
                    outcome.verificationDetail = QStringLiteral("The game's %1 packs are damaged: %2").arg(packed->packs, packed->damage);
                } else if (packed) {
                    outcome.verificationDetail =
                        QStringLiteral("Structure check passed; %1 (%2) read back without errors, unpacked from the game's %3 packs.")
                            .arg(counted(packed->files, "file", "files"), formatBytes(packed->bytes), packed->packs);
                } else {
                    FW_TRY(readFiles(ctx, outcome));
                }
            }
        }
        FW_TRY(general::checkFingerprint(image(), ctx, outcome));
        outcome.summary = outcome.verification == Verification::Passed ? QStringLiteral("Verified: %1").arg(outcome.verificationDetail)
                                                                        : QStringLiteral("Problems found: %1").arg(outcome.verificationDetail);
        if (outcome.verification == Verification::Passed)
            ctx.log.info(outcome.summary);
        else
            ctx.log.warn(outcome.summary);
        return outcome;
    }

private:
    Status readFiles(JobContext& ctx, JobOutcome& outcome) const
    {
        FW_TRY_ASSIGN(auto reader, Ufs2Reader::open(image()));
        FW_TRY_ASSIGN(SourceTree tree, reader->loadTree(ctx.token));
        ctx.progress->beginPhase(1, tree.totalBytes, tree.fileCount);
        auto read = readEveryFile(*reader, tree, ctx.token, ctx.progress, ioBufferBytes(ctx.settings),
                                  general::readersAtOnce(ctx.settings, {image()}));
        if (!read.ok()) {
            if (read.error().code != ErrorCode::CorruptData)
                return read.takeError();
            outcome.verification = Verification::Failed;
            outcome.verificationDetail = read.error().message;
            return success();
        }
        outcome.verificationDetail = QStringLiteral("Structure check passed; %1 (%2) read back without errors.")
                                         .arg(counted(tree.fileCount, "file", "files"), formatBytes(read.value()));
        return success();
    }

    QString image() const { return absolute(m_p.value(QStringLiteral("image")).toString()); }
    QString source() const { return absolute(m_p.value(QStringLiteral("source")).toString()); }
    QJsonObject m_p;
};

// ---- extract ----------------------------------------------------------------------------

const QString kStagingMarker = QStringLiteral(".fw-extract-staging");

class ExtractJob final : public Job {
public:
    explicit ExtractJob(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return kinds::kExtract; }
    QString title() const override { return QFileInfo(image()).fileName(); }
    QString subtitle() const override { return QStringLiteral("Extract FFPKG · %1").arg(native(output())); }
    QStringList phases() const override
    {
        return {QStringLiteral("Reading image"), QStringLiteral("Extracting"), QStringLiteral("Verifying")};
    }
    QList<double> phaseWeights() const override { return threePhaseWeights(false, true, true); }
    QList<double> phaseWeights(const SettingsValues& s) const override
    {
        return threePhaseWeights(false, verifyEnabled(s), verifyDepth(s) == CompareDepth::Full);
    }
    QJsonObject parameters() const override { return m_p; }

    Status validate(const SettingsValues&) const override
    {
        if (image().isEmpty() || !QFileInfo(image()).isFile())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing .ffpkg image to extract."));
        if (output().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose a folder to extract into."));
        const QFileInfo fi(output());
        if (fi.exists() && (!fi.isDir() || !QDir(output()).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)))
            return Error(ErrorCode::AlreadyExists,
                         QStringLiteral("%1 already exists and is not an empty folder. Choose a new folder name.").arg(native(output())));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        const QString out = output();
        const QString staging = out + QStringLiteral(".part");
        JobOutcome outcome;
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        ctx.progress->beginPhase(0, 0, 0, false);
        FW_TRY_ASSIGN(auto reader, Ufs2Reader::open(image()));
        QStringList skipped;
        FW_TRY_ASSIGN(SourceTree tree, reader->loadTree(ctx.token, &skipped, fsPath()));
        for (const QString& s : skipped)
            outcome.warnings << QStringLiteral("Not extracted (link or special file): %1").arg(s);
        FW_TRY(ensureFreeSpace(out, tree.totalBytes, marginBytes(ctx.settings)));
        qint64 largest = 0;
        for (const TreeNode& n : tree.nodes)
            if (!n.isDir())
                largest = std::max(largest, n.size);
        if (tooLargeForDrive(QFileInfo(out).absolutePath(), largest))
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The image holds a file of %1, and the destination drive uses FAT32, which cannot "
                                        "store files of 4 GB or more. Extract to a folder on an NTFS or exFAT drive.")
                             .arg(formatBytes(largest)));

        // Staging folder; a leftover of ours (it carries the marker) is replaced.
        if (QFileInfo::exists(staging)) {
            if (!QFileInfo::exists(QDir(staging).filePath(kStagingMarker)))
                return Error(ErrorCode::AlreadyExists, QStringLiteral("%1 already exists. Move or delete it first.").arg(native(staging)));
            FW_TRY(removeTreeSafely(staging, QFileInfo(staging).absolutePath()));
        }
        // The marker lives in the staging folder, on a drive that ignores
        // case: an entry named like it in any case would be written into the
        // marker and deleted with it.
        for (const int c : tree.liveChildren(0))
            if (tree.nodes[size_t(c)].name.compare(kStagingMarker, Qt::CaseInsensitive) == 0)
                return Error(ErrorCode::Unsupported,
                             QStringLiteral("This image holds a file named %1, which this app uses itself. Rename it in "
                                            "the image first.")
                                 .arg(tree.nodes[size_t(c)].name));
        if (!QDir().mkpath(staging) || !QFile(QDir(staging).filePath(kStagingMarker)).open(QIODevice::WriteOnly))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(staging)));
        struct Cleanup {
            QString path;
            bool armed = true;
            ~Cleanup()
            {
                if (armed)
                    (void)removeTreeSafely(path, QFileInfo(path).absolutePath());
            }
        } cleanup{staging};

        ctx.progress->beginPhase(1, tree.totalBytes, tree.fileCount);
        FW_TRY_ASSIGN(ExtractReport ex, extractTree(tree, staging, ctx.token, ctx.progress, ioBufferBytes(ctx.settings),
                                                    general::filesAtOnce(ctx.settings, image(), staging)));
        for (int i = 0; i < ex.renamed.size() && i < 20; ++i)
            outcome.warnings << QStringLiteral("Renamed for this drive: %1").arg(ex.renamed[i]);
        if (ex.renamed.size() > 20)
            outcome.warnings << (ex.renamed.size() == 21
                                     ? QStringLiteral("1 more name was changed.")
                                     : QStringLiteral("%1 more names were changed.").arg(ex.renamed.size() - 20));

        if (verifyEnabled(ctx.settings)) {
            const CompareDepth depth = verifyDepth(ctx.settings);
            const bool full = depth == CompareDepth::Full;
            ctx.progress->beginPhase(2, full ? tree.totalBytes : tree.fileCount, tree.fileCount, full);
            auto checked = verifyExtracted(tree, ex, depth, ctx.token, ctx.progress, ioBufferBytes(ctx.settings),
                                           general::readersAtOnce(ctx.settings, {image(), staging}));
            if (checked.ok() && !full) // the compare counts one unit per file; this only makes sure the stage ends full
                ctx.progress->setDone(tree.fileCount);
            if (!checked.ok() && ctx.token.keepFinishedWork()) {
                // GitHub #97: the extracted files are kept, as with verification
                // turned off (not when the app is closing: the cancel then stands).
                outcome.verification = Verification::Skipped;
                outcome.verificationDetail = QStringLiteral("Verification was cancelled, so the extracted files are not verified.");
                outcome.details.insert(QStringLiteral("verificationCancelled"), true);
                ctx.log.warn(outcome.verificationDetail);
            } else {
                FW_TRY_ASSIGN(CompareReport cmp, std::move(checked));
                outcome.verification = cmp.ok() ? Verification::Passed : Verification::Failed;
                outcome.verificationDetail = cmp.summary(depth);
                if (!cmp.ok()) {
                    logProblems(ctx.log, cmp.changed + cmp.missing, QStringLiteral("Extracted"));
                    outcome.summary = QStringLiteral("Not saved: the extracted files did not match the image.");
                    return outcome; // staging removed by `cleanup`
                }
            }
        } else {
            outcome.verification = Verification::Skipped;
            outcome.verificationDetail = QStringLiteral("Verification is turned off in Settings.");
        }
        QFile::remove(QDir(staging).filePath(kStagingMarker));
        // A folder rename that a scanner briefly refuses is tried again (renameWithoutCopying).
        if ((QFileInfo(out).isDir() && !QDir().rmdir(out)) || !renameWithoutCopying(staging, out)) {
            // The files are extracted (and verified): they are not deleted
            // because a folder name could not be taken.
            cleanup.armed = false;
            QString kept = uniquePath(out + QStringLiteral(".new"));
            if (!renameWithoutCopying(staging, kept))
                kept = staging;
            // Not an IoError: a retry would only extract another full copy.
            return Error(ErrorCode::PermissionDenied,
                         QStringLiteral("The files were extracted%1, but the folder %2 could not be used because it is "
                                        "open in another program. They were saved in %3.")
                             .arg(outcome.verification == Verification::Passed ? QStringLiteral(" and verified") : QString(),
                                  native(out), native(kept)));
        }
        cleanup.armed = false;
        outcome.outputs << out;
        outcome.summary = QStringLiteral("%1 (%2) extracted").arg(counted(ex.files, "file", "files"), formatBytes(ex.bytes));
        ctx.log.info(QStringLiteral("Extracted %1 to %2").arg(counted(ex.files, "file", "files"), native(out)));
        return outcome;
    }

private:
    QString image() const { return absolute(m_p.value(QStringLiteral("image")).toString()); }
    QString output() const { return absolute(m_p.value(QStringLiteral("output")).toString()); }
    QString fsPath() const
    {
        const QString p = m_p.value(QStringLiteral("path")).toString();
        return p.isEmpty() ? QStringLiteral("/") : p;
    }
    QJsonObject m_p;
};

// ---- edit -------------------------------------------------------------------------------

class EditJob final : public Job {
public:
    explicit EditJob(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return kinds::kEdit; }
    QString title() const override { return QFileInfo(image()).fileName(); }
    QString subtitle() const override
    {
        const int n = int(m_p.value(QStringLiteral("operations")).toArray().size());
        return QStringLiteral("Edit FFPKG · %1 change%2").arg(n).arg(n == 1 ? QString() : QStringLiteral("s"));
    }
    QStringList phases() const override
    {
        return {QStringLiteral("Reading image"), QStringLiteral("Writing image"), QStringLiteral("Verifying"),
                QStringLiteral("Replacing original")};
    }
    // Replacing the original is a rename. The new image is always compared
    // with the edited tree, by name and size at least (then a quick check).
    QList<double> phaseWeights() const override { return editWeights(true); }
    QList<double> phaseWeights(const SettingsValues& s) const override { return editWeights(compareDepth(s) == CompareDepth::Full); }
    static QList<double> editWeights(bool fullCompare)
    {
        return fullCompare ? QList<double>{0.05, 0.5, 0.4, 0.05} : QList<double>{0.05, 0.85, 0.05, 0.05};
    }
    // The original is about to be replaced, so the new image is always
    // compared with the edited tree (at least by name and size).
    static CompareDepth compareDepth(const SettingsValues& s)
    {
        return verifyEnabled(s) ? verifyDepth(s) : CompareDepth::Structure;
    }
    QJsonObject parameters() const override { return m_p; }

    Status validate(const SettingsValues& settings) const override
    {
        if (image().isEmpty() || !QFileInfo(image()).isFile())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing .ffpkg image to edit."));
        FW_TRY(parseEditOps(m_p.value(QStringLiteral("operations")).toArray()));
        return validateParams(formatParams(settings));
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        FW_TRY_ASSIGN(std::vector<EditOp> ops, parseEditOps(m_p.value(QStringLiteral("operations")).toArray()));
        const QString img = image();
        JobOutcome outcome;
        PartFile part(img);
        const CompareDepth depth = compareDepth(ctx.settings);
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        {
            ctx.progress->beginPhase(0, 0, 0, false);
            FW_TRY_ASSIGN(auto reader, Ufs2Reader::open(img));
            QStringList skipped;
            FW_TRY_ASSIGN(SourceTree tree, reader->loadTree(ctx.token, &skipped));
            if (!skipped.isEmpty())
                return Error(ErrorCode::Unsupported,
                             QStringLiteral("The image contains links or special files (%1) that rebuilding would drop, so it cannot be edited here.")
                                 .arg(skipped.mid(0, 3).join(QStringLiteral(", "))));
            QStringList log;
            FW_TRY(applyEdits(tree, ops, ctx.token, &log));
            for (const QString& l : log)
                ctx.log.info(l);
            QStringList changed;
            for (const EditOp& op : ops)
                changed << op.path << (op.newName.isEmpty() ? QStringList() : QStringList{op.path.section(u'/', 0, -2) + u'/' + op.newName});
            const QString stale = pfs::amprStaleIndexWarning(tree.find(QStringLiteral("fakelib/libSceAmpr.sprx")) >= 0,
                                                             tree.find(QStringLiteral("ampr_emu.index")) >= 0, changed);
            if (!stale.isEmpty())
                outcome.warnings << stale;

            QStringList notes;
            WriterOptions opt;
            opt.params = formatParams(ctx.settings, &notes);
            // The rebuilt image keeps the original's block and fragment size
            // and free-space reserve; only the inode density follows Settings.
            FormatParams kept = opt.params;
            kept.blockSize = reader->sb().bsize;
            kept.fragmentSize = reader->sb().fsize;
            kept.minFreePercent = reader->sb().minfree;
            if (validateParams(kept).ok()) {
                if (kept.blockSize != opt.params.blockSize || kept.fragmentSize != opt.params.fragmentSize)
                    ctx.log.info(QStringLiteral("Keeping the image's %1/%2 block/fragment size (Settings say %3/%4).")
                                     .arg(kept.blockSize).arg(kept.fragmentSize)
                                     .arg(opt.params.blockSize).arg(opt.params.fragmentSize));
                opt.params = kept;
            } else {
                notes << QStringLiteral("The image's block size (%1/%2) cannot be rebuilt as is; the edited image uses the "
                                        "sizes from Settings (%3/%4).")
                             .arg(kept.blockSize).arg(kept.fragmentSize).arg(opt.params.blockSize).arg(opt.params.fragmentSize);
            }
            opt.ioBufferBytes = ioBufferBytes(ctx.settings);
            for (const QString& n : notes)
                outcome.warnings << n;
            Ufs2Writer writer(tree, opt);
            FW_TRY_ASSIGN(PlanSummary plan, writer.plan());
            if (tooLargeForDrive(QFileInfo(img).absolutePath(), plan.imageBytes))
                return Error(ErrorCode::Unsupported,
                             QStringLiteral("The edited image would be %1, and its drive uses FAT32, which cannot store "
                                            "files of 4 GB or more. Move the image to an NTFS or exFAT drive first.")
                                 .arg(formatBytes(plan.imageBytes)));
            FW_TRY(ensureFreeSpace(QFileInfo(img).absolutePath(), plan.imageBytes, marginBytes(ctx.settings)));
            ctx.progress->beginPhase(1, tree.totalBytes, tree.fileCount);
            FW_TRY_ASSIGN(WriteStats ws, writer.write(part.partPath(), ctx.token, ctx.progress));
            ctx.log.info(QStringLiteral("Rebuilt image: %1 in %2").arg(formatBytes(ws.imageBytes), seconds(ws.elapsedMs)));

            bool structurePassed = false;
            general::readBackFromDrive(part.partPath(), ctx);
            auto checked = verifyImage(part.partPath(), tree, true, depth, ctx, 2, 2, &structurePassed, &writer);
            const bool cancelled = !checked.ok() && ctx.token.isCancelled();
            if (cancelled)
                checked = afterCancelledVerification(part.partPath(), &tree, structurePassed, ctx, 2, &writer);
            FW_TRY_ASSIGN(VerifyResult v, std::move(checked));
            outcome.verification = v.verification;
            outcome.verificationDetail = v.detail;
            outcome.details = geometryJson(plan);
            outcome.details.insert(QStringLiteral("operations"), editOpsToJson(ops));
            if (cancelled)
                outcome.details.insert(QStringLiteral("verificationCancelled"), true);
            if (v.verification == Verification::Failed) {
                outcome.summary = QStringLiteral("Not changed: the rebuilt image failed verification. The original is untouched.");
                return outcome;
            }
            // `tree` and `reader` keep the original open; they close here,
            // before the original is replaced.
        }
        ctx.progress->beginPhase(3, 0, 0, false);
        FW_TRY(commitOrKeep(part, true,
                            outcome.verification == Verification::Passed ? QStringLiteral("The edited image was built and verified")
                                                                         : QStringLiteral("The edited image was built")));
        outcome.outputs << img;
        outcome.summary = QStringLiteral("%1 change%2 applied to %3").arg(ops.size()).arg(ops.size() == 1 ? QString() : QStringLiteral("s"),
                                                                           QFileInfo(img).fileName());
        ctx.log.info(outcome.summary);
        general::refreshFingerprintAfterEdit(img, ctx, outcome);
        return outcome;
    }

private:
    QString image() const { return absolute(m_p.value(QStringLiteral("image")).toString()); }
    QJsonObject m_p;
};

template <typename T>
JobFactory::Creator creator()
{
    return [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new T(p)); };
}

} // namespace

void registerJobs(JobFactory& jobs)
{
    jobs.add(kinds::kBuild, QStringLiteral("Build FFPKG image"), creator<BuildJob>());
    jobs.add(kinds::kVerify, QStringLiteral("Verify FFPKG image"), creator<VerifyJob>());
    jobs.add(kinds::kExtract, QStringLiteral("Extract FFPKG image"), creator<ExtractJob>());
    jobs.add(kinds::kEdit, QStringLiteral("Edit FFPKG image"), creator<EditJob>());
}

} // namespace fw::ufs2
