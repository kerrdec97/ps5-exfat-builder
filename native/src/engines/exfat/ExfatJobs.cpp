#include "engines/exfat/ExfatJobs.h"
#include "core/ArchiveSource.h"

#include "core/FileUtil.h"
#include "core/ArchiveStream.h"
#include "engines/exfat/ExfatAmpr.h"
#include "engines/exfat/ExfatArchive.h"
#include "engines/exfat/ExfatExtract.h"
#include "engines/exfat/ExfatFormat.h"
#include "engines/exfat/ExfatReader.h"
#include "engines/exfat/ExfatVerify.h"
#include "engines/exfat/Module.h"
#include "engines/exfat/PlatformFs.h"
#include "engines/general/Fingerprint.h"
#include "engines/general/Module.h"
#include "engines/general/PackedGames.h"
#include "engines/general/ReadBack.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <optional>

namespace fw::exfat {

// ---- settings -----------------------------------------------------------------------

ExfatSettings readSettings(const SettingsValues& s)
{
    ExfatSettings x;
    const QString cluster = s.string(keys::kClusterSize);
    x.writer.clusterBytes = cluster == u"auto" ? 0 : cluster.toInt();
    x.writer.sectorBytes = s.string(keys::kSectorSize) == u"4096" ? 4096 : 512;
    x.writer.volumeBytes = qint64(s.real(keys::kImageSizeGiB) * double(kGiB));
    x.writer.spare = s.string(keys::kSpareSpace) == u"fixed" ? SpareMode::Fixed : SpareMode::Legacy;
    x.writer.spareBytes = s.integer(keys::kSpareSpaceMiB) * kMiB;
    x.writer.fatChains = s.string(keys::kAllocation) == u"fatChain";
    x.writer.bufferBytes = std::clamp<qint64>(s.integer(general::keys::kIoBufferMiB), 1, 64) * kMiB;
    x.writer.bufferCount = 6;
    x.writer.openRetries = int(s.integer(keys::kOpenRetries));
    x.writer.retryWaitMs = int(s.integer(keys::kRetryWaitSeconds) * 1000);
    x.rules.excludePatterns = s.stringList(keys::kExcludePatterns);
    x.rules.excludeHidden = s.boolean(keys::kExcludeHidden);
    x.ampr = pfs::amprModeFromSetting(s.string(keys::kAmprIndex), pfs::AmprMode::Auto);
    x.requireEboot = s.boolean(keys::kRequireEboot);
    x.overwrite = s.boolean(keys::kOverwriteExisting);
    x.labelPolicy = s.string(keys::kLabelPolicy);
    x.label = s.string(keys::kLabel);
    x.deleteSource = s.boolean(keys::kDeleteSourceAfterVerify);
    x.verify = s.boolean(general::keys::kVerifyAfterBuild);
    x.fullVerify = s.string(general::keys::kVerifyMode) != u"structure";
    x.marginBytes = std::max<qint64>(0, s.integer(general::keys::kFreeSpaceMarginMiB)) * kMiB;
    x.editStrategy = s.string(keys::kEditStrategy) == u"rebuild" ? EditStrategy::Rebuild : EditStrategy::Auto;
    return x;
}

QString detectTitleIdFrom(const QByteArray& paramJson, const QStringList& names)
{
    static const QRegularExpression re(QStringLiteral("(CUSA|PPSA|PPLH)[-_ ]?(\\d{5})"),
                                       QRegularExpression::CaseInsensitiveOption);
    const auto pick = [](const QString& s) -> QString {
        const auto m = re.match(s);
        return m.hasMatch() ? m.captured(1).toUpper() + m.captured(2) : QString();
    };
    if (!paramJson.isEmpty()) {
        const QJsonObject o = QJsonDocument::fromJson(paramJson).object();
        const QString id = pick(o.value(QStringLiteral("titleId")).toString());
        if (!id.isEmpty())
            return id;
    }
    for (const QString& s : names)
        if (const QString id = pick(s); !id.isEmpty())
            return id;
    return {};
}

QString detectTitleId(const QString& sourceDir, const QString& outputPath)
{
    QByteArray json;
    QFile f(sourceDir + QStringLiteral("/sce_sys/param.json"));
    if (f.size() > 0 && f.size() < 4 * kMiB && f.open(QIODevice::ReadOnly))
        json = f.readAll();
    return detectTitleIdFrom(json, {QFileInfo(sourceDir).fileName(), QFileInfo(outputPath).fileName()});
}

QString resolveBuildOutput(const QString& source, const QString& output)
{
    if (output.trimmed().isEmpty())
        return {};
    QString out = QDir::cleanPath(QFileInfo(output).absoluteFilePath());
    if (output.endsWith(u'/') || output.endsWith(u'\\') || QFileInfo(out).isDir()) {
        // "D:/Games/Game/" still names the image Game; an archived dump gives
        // its name without its suffix.
        const QString base = archive::sourceName(source);
        out += u'/' + sanitizeFileName(base) + QStringLiteral(".exfat");
    }
    return out;
}

namespace {

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

QStringList stringList(const QJsonValue& v)
{
    QStringList out;
    for (const QJsonValue& x : v.toArray())
        if (!x.toString().trimmed().isEmpty())
            out << x.toString();
    return out;
}

Status checkImageFile(const QString& image)
{
    if (image.trimmed().isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose an .exfat image."));
    const QFileInfo fi(image);
    if (!fi.exists() || !fi.isFile())
        return Error(ErrorCode::NotFound, QStringLiteral("The image %1 does not exist.").arg(native(image)));
    return success();
}

Status checkSourceFolder(const QString& source)
{
    if (source.trimmed().isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the game folder."));
    const QFileInfo fi(source);
    if (!fi.exists() || !fi.isDir())
        return Error(ErrorCode::NotFound, QStringLiteral("The folder %1 does not exist.").arg(native(source)));
    return success();
}

// `places`: the image and what it is compared with, whose drives say how many
// files are read at once.
VerifyOptions verifyOptions(const ExfatSettings& x, JobContext& ctx, int phase, const QStringList& places)
{
    VerifyOptions vo;
    vo.full = x.fullVerify;
    vo.threads = general::readersAtOnce(ctx.settings, places);
    vo.bufferBytes = x.writer.bufferBytes;
    ProgressReporter* p = ctx.progress;
    vo.onCompareStart = [p, phase](qint64 total, qint64 files, bool bytes) { p->beginPhase(phase, total, files, bytes); };
    return vo;
}

void applyVerification(JobOutcome& o, const VerifyReport& r)
{
    o.verification = r.passed() ? Verification::Passed : Verification::Failed;
    o.verificationDetail = r.summary();
    o.details.insert(QStringLiteral("verification"), r.toJson());
    for (const QString& w : r.warnings)
        o.warnings << w;
}

// Cancel while finished work is being verified (GitHub #97): the work is kept
// exactly as with verification turned off, and the outcome says it was not
// verified. Anything that went wrong while the token was cancelled is part of
// that cancel, as the queue sees it, but damage that was found before the
// cancel stays found. Not while the app is closing: the result is then false,
// and the cancel stands.
template <typename T>
bool verificationCancelled(const Result<T>& r, const JobContext& ctx)
{
    return !r.ok() && r.error().code != ErrorCode::VerificationFailed && ctx.token.keepFinishedWork();
}

void markVerificationCancelled(JobOutcome& o, const QString& detail, const Log& log)
{
    o.verification = Verification::Skipped;
    o.verificationDetail = detail;
    o.details.insert(QStringLiteral("verificationCancelled"), true);
    log.warn(detail);
}

QString rate(qint64 bytes, qint64 ms)
{
    return ms > 0 ? formatRate(double(bytes) * 1000.0 / double(ms)) : QStringLiteral("—");
}

// The share of the bar each of the three phases (reading or scanning, writing,
// verifying) takes. Scanning a folder or reading an image's tree is quick;
// with a zipped dump the first phase also holds the unpacking (a step that
// takes its first half), which takes about as long as writing. A verification
// of names, sizes and structure reads metadata only, and one that is turned
// off takes no share: the bar does not stop short of the end.
QList<double> threePhaseWeights(bool zip, bool verify, bool fullVerify)
{
    QList<double> w = zip ? QList<double>{0.3, 0.45, 0.25} : QList<double>{0.05, 0.6, 0.35};
    const double check = !verify ? 0.0 : fullVerify ? w[2] : 0.05;
    w[1] += w[2] - check;
    w[2] = check;
    return w;
}

// ---- build ---------------------------------------------------------------------------

class BuildJob final : public Job {
public:
    explicit BuildJob(QJsonObject p) : m_p(std::move(p))
    {
        m_source = m_p.value(QStringLiteral("source")).toString();
        m_output = resolveBuildOutput(m_source, m_p.value(QStringLiteral("output")).toString());
        m_label = m_p.value(QStringLiteral("label")).toString();
        m_hasLabel = m_p.contains(QStringLiteral("label"));
        m_excludes = stringList(m_p.value(QStringLiteral("excludes")));
        m_fromImage = m_p.value(QStringLiteral("fromImage")).toBool();
    }
    QString kind() const override { return kJobBuild; }
    QString title() const override { return QFileInfo(m_source).fileName(); }
    QString subtitle() const override { return QStringLiteral("exFAT · %1").arg(QFileInfo(m_output).fileName()); }
    QStringList phases() const override
    {
        return {QStringLiteral("Scanning"), QStringLiteral("Writing image"), QStringLiteral("Verifying")};
    }
    // The verification's share follows the settings (none when it is off).
    // An archive is streamed into the image: no unpacking step in Scanning.
    QList<double> phaseWeights() const override { return threePhaseWeights(false, true, true); }
    QList<double> phaseWeights(const SettingsValues& settings) const override
    {
        const ExfatSettings x = readSettings(settings);
        return threePhaseWeights(false, x.verify, x.fullVerify);
    }
    QJsonObject parameters() const override { return m_p; }

    Status validate(const SettingsValues& settings) const override
    {
        const ExfatSettings x = readSettings(settings);
        // An archived dump (#67, #37), or an image whose files go into this one: streamed in run().
        const bool zip = m_fromImage || archive::isZipSource(m_source);
        if (m_fromImage) {
            if (!QFileInfo(m_source).isFile()) // the rest is listImageGame()'s
                return Error(ErrorCode::NotFound, QStringLiteral("%1 does not exist.").arg(native(m_source)));
        } else if (zip)
            FW_TRY(archive::checkZipSource(m_source));
        else
            FW_TRY(checkSourceFolder(m_source));
        if (m_output.isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose where to save the image."));
        if (isSameOrInside(m_output, m_source))
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("Save the image outside the folder it is built from."));
        if (!zip && x.requireEboot && !QFileInfo::exists(m_source + QStringLiteral("/eboot.bin")))
            return Error(ErrorCode::NotFound,
                         QStringLiteral("There is no eboot.bin in %1. Choose the game's top folder (the one that "
                                        "contains eboot.bin).")
                             .arg(native(m_source)));
        if (!x.overwrite && QFileInfo::exists(m_output))
            return Error(ErrorCode::AlreadyExists,
                         QStringLiteral("%1 already exists. Choose another name, or allow replacing images in Settings.")
                             .arg(native(m_output)));
        if (m_hasLabel)
            if (const QString why = checkVolumeLabel(m_label); !why.isEmpty())
                return Error(ErrorCode::InvalidArgument, QStringLiteral("The volume label cannot be used: %1.").arg(why));
        return success();
    }

    QString volumeLabel(const ExfatSettings& x, const archive::GameListing* game, const CancellationToken& token) const
    {
        if (m_hasLabel)
            return m_label;
        if (x.labelPolicy == u"none")
            return {};
        if (x.labelPolicy == u"titleId") {
            QString id;
            if (game) {
                // param.json out of the archive (in a solid one, what is stored before it is decoded too).
                QByteArray json;
                const int at = game->find(QStringLiteral("sce_sys/param.json"));
                if (at >= 0 && game->items[size_t(at)].size > 0 && game->items[size_t(at)].size < 4 * kMiB)
                    if (auto read = archive::readGameFile(*game, QStringLiteral("sce_sys/param.json"), 4 * kMiB, token); read.ok())
                        json = read.value();
                id = detectTitleIdFrom(json, {game->rootName(), QFileInfo(m_output).fileName()});
            } else {
                id = detectTitleId(m_source, m_output);
            }
            if (!id.isEmpty())
                return id;
        }
        return x.label;
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        const ExfatSettings x = readSettings(ctx.settings);
        // Before anything is counted (the unpacking of a zipped dump is the
        // first step of Scanning), so the shares never change under the bar.
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        FW_TRY(validate(ctx.settings));
        QElapsedTimer timer;
        timer.start();
        // An archived dump (#37) is built straight from the archive: its list
        // gives the tree, one pass through it the files' data. Nothing is
        // unpacked to disk.
        std::optional<archive::GameListing> game;
        ctx.progress->beginPhase(0, 0);
        if (m_fromImage || archive::isZipSource(m_source)) {
            m_zip = m_source;
            if (m_fromImage) {
                ctx.log.info(archive::convertingLogLine(m_source));
                FW_TRY_ASSIGN(game, archive::listImageGame(m_source, ctx.token, general::workerThreads(ctx.settings)));
            } else {
                ctx.log.info(archive::streamingLogLine(m_source));
                FW_TRY_ASSIGN(game, archive::listArchiveGame(m_source, ctx.token));
            }
            if (x.requireEboot && !game->hasEboot)
                return Error(ErrorCode::NotFound,
                             QStringLiteral("There is no eboot.bin at the top of the game in %1. Choose an archive of the "
                                            "game's top folder (the one that contains eboot.bin).")
                                 .arg(QFileInfo(m_source).fileName()));
        }

        // Scan.
        ScanRules rules = x.rules;
        rules.excludePatterns += m_excludes;
        SourceTree tree;
        if (game) {
            FW_TRY_ASSIGN(tree, treeFromArchive(*game, rules, QDateTime::currentDateTime(), ctx.token));
            if (game->links > 0)
                ctx.log.info(QStringLiteral("%1 symbolic or hard links in the archive are left out, as unpacking leaves them out.")
                                 .arg(formatCount(game->links)));
        } else {
            FW_TRY_ASSIGN(tree, scanSource(m_source, rules, ctx.token, ctx.progress));
        }
        ctx.log.info(QStringLiteral("%1 %2: %3 files, %4 folders, %5; %6 left out")
                         .arg(game ? QStringLiteral("Listed") : QStringLiteral("Scanned"), native(m_source),
                              formatCount(tree.fileCount), formatCount(tree.dirCount), formatBytes(tree.totalBytes),
                              formatCount(tree.excludedCount)));
        if (!tree.excludedSamples.isEmpty())
            ctx.log.debug(QStringLiteral("Left out: %1").arg(tree.excludedSamples.join(QStringLiteral(", "))));
        JobOutcome o;
        o.warnings = tree.warnings;

        // ampr_emu.index: a new one is a file in the job's temporary folder
        // that takes the root entry's place in the tree; the dump is not written.
        // From an archive, the dump's own index is read out of it when it has to be compared.
        NodeContents fromArchive;
        if (game)
            fromArchive = [&](const SourceNode& n) -> Result<QByteArray> {
                return archive::readGameFile(*game, n.relativePath, std::max<qint64>(n.size + 1, 1), ctx.token);
            };
        FW_TRY_ASSIGN(const AmprPlacement ampr, applyAmprIndex(tree, x.ampr, ctx.tempDir, fromArchive));
        if (const QString line = pfs::amprActionLogLine(ampr.action); !line.isEmpty())
            ctx.log.info(line);
        if (ampr.stale) {
            o.warnings << pfs::amprKeptStaleIndexWarning();
            ctx.log.warn(o.warnings.back());
        }
        if (const QString line = pfs::amprLeftOutLogLine(ampr.leftOut); !line.isEmpty())
            ctx.log.warn(line);

        // Plan.
        WriterOptions w = x.writer;
        w.readAhead = general::readersAtOnce(ctx.settings, {m_source});
        w.label = volumeLabel(x, game ? &*game : nullptr, ctx.token);
        FW_TRY_ASSIGN(ImagePlan plan, planImage(tree, w));
        const qint64 volume = plan.geo.volumeBytes();
        ctx.log.info(QStringLiteral("Image: %1, cluster %2, sector %3 bytes, label \"%4\"")
                         .arg(plan.sizeChoice, plan.clusterChoice)
                         .arg(plan.geo.sectorBytes())
                         .arg(plan.label));

        // Output drive.
        const QString outDir = QFileInfo(m_output).absolutePath();
        if (!QDir().mkpath(outDir))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(outDir)));
        if (tooLargeForDrive(outDir, volume))
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The output drive uses FAT32, which cannot store files of 4 GB or more. "
                                        "Choose a folder on an NTFS or exFAT drive."));
        // Made before the free-space check: it removes what an interrupted
        // build of this image left, whose space the check must count as free.
        PartFile part(m_output);
        FW_TRY(ensureFreeSpace(outDir, volume, x.marginBytes));
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        // Write.
        ctx.progress->beginPhase(1, tree.totalBytes, tree.fileCount);
        WriteStats ws;
        std::vector<quint64> digests;
        if (game) {
            FW_TRY_ASSIGN(ArchiveWriteStats as, writeImageFromArchive(tree, plan, *game, part.partPath(), w, ctx.token,
                                                                      ctx.progress, &ctx.log));
            ws.bytesWritten = as.metadata.bytesWritten + as.stream.bytes;
            ws.filesWritten = as.metadata.filesWritten;
            ws.elapsedMs = as.metadata.elapsedMs + as.stream.elapsedMs;
            digests = std::move(as.stream.digests);
        } else {
            FW_TRY_ASSIGN(ws, writeImage(tree, plan, part.partPath(), w, ctx.token, ctx.progress, &ctx.log));
        }
        ctx.log.info(QStringLiteral("Wrote %1 in %2 ms (%3)")
                         .arg(formatBytes(ws.bytesWritten))
                         .arg(ws.elapsedMs)
                         .arg(rate(ws.bytesWritten, ws.elapsedMs)));

        // Verify the finished image before it gets its final name (audit M1).
        if (x.verify) {
            ctx.progress->beginPhase(2, 0);
            general::readBackFromDrive(part.partPath(), ctx);
            // The folder is scanned again and compared with the image; the
            // index the build made is expected in place of the folder's.
            // From an archive there is no folder: every file the pass wrote
            // is read back and compared with the digest taken while writing it.
            auto checked = [&]() -> Result<VerifyReport> {
                if (game) {
                    if (game->feed && x.fullVerify)
                        general::readSourceFromDrive(m_source, game->feed.get(), ctx);
                    archive::SecondReading again(*game, digests, x.fullVerify, ctx.token, w.readAhead);
                    FW_TRY(again.readFirst(ctx.progress));
                    auto rep = verifyImage(part.partPath(), expectedFromArchive(tree, digests), verifyOptions(x, ctx, 2, {part.partPath()}),
                                           ctx.token, ctx.progress);
                    if (!rep.ok())
                        FW_TRY(again.giveUp());
                    else if (rep->passed())
                        FW_TRY(again.finish());
                    return rep;
                }
                FW_TRY_ASSIGN(SourceTree expected, scanSource(m_source, rules, ctx.token, ctx.progress));
                if (!ampr.indexFile.isEmpty())
                    placeAmprIndex(expected, ampr.indexFile);
                return verifyImage(part.partPath(), expectedFromFolder(expected), verifyOptions(x, ctx, 2, {part.partPath(), m_source}), ctx.token, ctx.progress);
            }();
            if (verificationCancelled(checked, ctx)) {
                markVerificationCancelled(o, QStringLiteral("Verification was cancelled, so the image is not verified."), ctx.log);
            } else {
                if (!checked.ok())
                    return checked.takeError();
                const VerifyReport& rep = checked.value();
                applyVerification(o, rep);
                ctx.log.info(QStringLiteral("Verification (%1): %2").arg(x.fullVerify ? QStringLiteral("full") : QStringLiteral("structure"), rep.summary()));
                if (!rep.passed()) {
                    o.summary = QStringLiteral("The image was not saved because it did not verify.");
                    return o; // the .part is removed; an older image stays in place
                }
            }
        } else {
            o.verification = Verification::Skipped;
            o.verificationDetail = QStringLiteral("Verification is turned off in Settings.");
        }

        FW_TRY(commitOrKeep(part, x.overwrite,
                            o.verification == Verification::Passed ? QStringLiteral("The image was built and verified")
                                                                   : QStringLiteral("The image was built")));
        o.outputs << m_output;
        // An undo journal of the image that was just replaced must never be
        // applied to the new one.
        for (const QString& j : {editJournalPath(m_output), PartFile::partPathFor(editJournalPath(m_output)),
                                 editJournalPath(m_output) + QStringLiteral(".part")})
            if (QFileInfo::exists(j) && QFile::remove(j))
                ctx.log.info(QStringLiteral("Removed %1, left by an interrupted edit of the image that was replaced.").arg(native(j)));

        // Delete the source only after a full content-verified pass (audit C2).
        if (x.deleteSource) {
            if (!m_zip.isEmpty()) {
                o.warnings << QStringLiteral("The ZIP %1 was kept: only folders are deleted after a build.").arg(native(m_zip));
            } else if (o.verification != Verification::Passed || !x.fullVerify) {
                o.warnings << QStringLiteral("The source folder was kept: it is deleted only after a full byte-for-byte "
                                             "verification.");
            } else if (tree.excludedCount > 0) {
                o.warnings << (tree.excludedCount == 1
                                   ? QStringLiteral("The source folder was kept: 1 item in it was left out of the image.")
                                   : QStringLiteral("The source folder was kept: %1 items in it were left out of the image.")
                                         .arg(formatCount(tree.excludedCount)));
            } else if (const Status st = removeTreeSafely(m_source); !st.ok()) {
                o.warnings << QStringLiteral("The source folder could not be deleted: %1").arg(st.error().message);
            } else {
                ctx.log.info(QStringLiteral("Deleted the source folder %1 after verification.").arg(native(m_source)));
                o.details.insert(QStringLiteral("sourceDeleted"), true);
            }
        }

        o.summary = QStringLiteral("%1 image, %2 (%3)")
                        .arg(formatBytes(volume), counted(tree.fileCount, "file", "files"), formatBytes(tree.totalBytes));
        o.details.insert(QStringLiteral("image"), m_output);
        o.details.insert(QStringLiteral("volumeBytes"), double(volume));
        o.details.insert(QStringLiteral("clusterBytes"), double(plan.geo.clusterBytes()));
        o.details.insert(QStringLiteral("sectorBytes"), double(plan.geo.sectorBytes()));
        o.details.insert(QStringLiteral("label"), plan.label);
        o.details.insert(QStringLiteral("serial"), QStringLiteral("%1").arg(plan.serial, 8, 16, QLatin1Char('0')));
        o.details.insert(QStringLiteral("files"), double(tree.fileCount));
        o.details.insert(QStringLiteral("folders"), double(tree.dirCount));
        o.details.insert(QStringLiteral("dataBytes"), double(tree.totalBytes));
        o.details.insert(QStringLiteral("excluded"), double(tree.excludedCount));
        if (pfs::amprActionChangesImage(ampr.action))
            o.details.insert(QStringLiteral("amprIndex"),
                             ampr.action == pfs::AmprIndexAction::Added ? QStringLiteral("added") : QStringLiteral("rebuilt"));
        o.details.insert(QStringLiteral("writeMs"), double(ws.elapsedMs));
        o.details.insert(QStringLiteral("totalMs"), double(timer.elapsed()));
        general::writeFingerprintAfterBuild(m_output, ctx, o);
        return o;
    }

private:
    QJsonObject m_p;
    QString m_source, m_output, m_label;
    QString m_zip; // the archived dump (or the image) the image was streamed from, if any
    bool m_fromImage = false; // m_source is an image: its files go into the new one
    bool m_hasLabel = false;
    QStringList m_excludes;
};

// ---- verify --------------------------------------------------------------------------------

class VerifyJob final : public Job {
public:
    explicit VerifyJob(QJsonObject p) : m_p(std::move(p))
    {
        m_image = m_p.value(QStringLiteral("image")).toString();
        m_source = m_p.value(QStringLiteral("source")).toString();
        m_excludes = stringList(m_p.value(QStringLiteral("excludes")));
    }
    QString kind() const override { return kJobVerify; }
    QString title() const override { return QFileInfo(m_image).fileName(); }
    QString subtitle() const override
    {
        return m_source.isEmpty() ? QStringLiteral("Check the image on its own")
                                  : QStringLiteral("Verify against %1").arg(native(m_source));
    }
    QStringList phases() const override { return {QStringLiteral("Reading image"), QStringLiteral("Comparing")}; }
    QList<double> phaseWeights() const override { return {0.1, 0.9}; }
    // A check of the image on its own in structure mode has no second phase.
    QList<double> phaseWeights(const SettingsValues& settings) const override
    {
        const bool structureOnly = m_source.trimmed().isEmpty() && !readSettings(settings).fullVerify;
        return structureOnly ? QList<double>{1, 0} : phaseWeights();
    }
    QJsonObject parameters() const override { return m_p; }
    Status validate(const SettingsValues&) const override
    {
        FW_TRY(checkImageFile(m_image));
        if (m_source.trimmed().isEmpty())
            return success(); // standalone check: structure (+ every byte readable in full mode)
        return checkSourceFolder(m_source);
    }
    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        const ExfatSettings x = readSettings(ctx.settings);
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        ctx.progress->beginPhase(0, 0);
        FW_TRY_ASSIGN(const bool recovered, recoverInterruptedEdit(m_image, &ctx.log));
        general::readBackFromDrive(m_image, ctx);
        if (m_source.trimmed().isEmpty())
            return runStandalone(ctx, recovered, x.fullVerify);
        ScanRules rules = x.rules;
        rules.excludePatterns += m_excludes;
        FW_TRY_ASSIGN(SourceTree expected, scanSource(m_source, rules, ctx.token, ctx.progress));
        // A build may have put a new ampr_emu.index into the image (exfat.amprIndex).
        const bool builtIndex = acceptBuiltAmprIndex(expected, m_image, ctx.tempDir, ctx.token);
        FW_TRY_ASSIGN(VerifyReport rep, verifyImage(m_image, expectedFromFolder(expected), verifyOptions(x, ctx, 1, {m_image, m_source}), ctx.token,
                                                     ctx.progress));
        JobOutcome o;
        if (recovered)
            o.warnings << QStringLiteral("An interrupted edit of this image was undone before verifying it.");
        if (builtIndex)
            ctx.log.info(QStringLiteral("ampr_emu.index: the image has the index built for these files; the folder has none or "
                                        "another one."));
        applyVerification(o, rep);
        o.summary = rep.passed() ? QStringLiteral("The image matches the folder.") : QStringLiteral("The image does not match the folder.");
        ctx.log.info(rep.summary());
        FW_TRY(general::checkFingerprint(m_image, ctx, o));
        return o;
    }

private:
    // Without a source folder: the structure must be intact, and in "full"
    // mode every file must read back to its full length without errors.
    Result<JobOutcome> runStandalone(JobContext& ctx, bool recovered, bool full)
    {
        JobOutcome o;
        if (recovered)
            o.warnings << QStringLiteral("An interrupted edit of this image was undone before verifying it.");
        // A damaged image is a failed verification, not a job error, exactly
        // as when it is compared with its folder.
        const auto damaged = [&o](const QString& detail, const QStringList& problems = {}) {
            o.verification = Verification::Failed;
            o.verificationDetail = detail;
            if (!problems.isEmpty())
                o.details.insert(QStringLiteral("problems"), QJsonArray::fromStringList(problems));
            o.summary = QStringLiteral("The image is damaged.");
            return o;
        };
        auto opened = ExfatReader::open(m_image);
        if (!opened.ok()) {
            if (opened.error().code != ErrorCode::CorruptData)
                return opened.takeError();
            return damaged(opened.error().message);
        }
        const std::unique_ptr<ExfatReader> reader = std::move(opened).value();
        FW_TRY_ASSIGN(ImageTree tree, reader->readTree(ctx.token, true));
        o.warnings << tree.warnings;
        if (!tree.problems.isEmpty())
            return damaged(QStringLiteral("The image is damaged: %1.").arg(tree.problems.first()), tree.problems);
        const QString lost = tree.lostFilesHint();
        if (!lost.isEmpty() && m_p.value(QStringLiteral("unwrapped")).toBool())
            o.warnings << lost + u'.';
        else if (!lost.isEmpty())
            return damaged(QStringLiteral("%1. Compare the image with the game's folder to see which.").arg(lost), {lost});
        if (!reader->volume().backupBootMatches)
            return damaged(QStringLiteral("The image is damaged: %1.").arg(reader->volume().backupProblem),
                           {reader->volume().backupProblem});
        qint64 files = 0, bytes = 0;
        for (const ImageEntry& e : tree.entries)
            if (!e.isDir) {
                ++files;
                bytes += e.size;
            }
        // A packed game is read through its packs, whose compressed parts have checksums.
        std::optional<general::PackedGameRead> packed;
        if (full) {
            FW_TRY_ASSIGN(packed, general::readPackedGame(m_image, true, ctx,
                                                          [&](qint64 b, qint64 n) { ctx.progress->beginPhase(1, b, n); }));
        }
        if (packed && !packed->damage.isEmpty())
            return damaged(QStringLiteral("The game's %1 packs are damaged: %2").arg(packed->packs, packed->damage), {packed->damage});
        if (full && !packed) {
            ctx.progress->beginPhase(1, bytes, files);
            ImageFileStream stream(m_image, reader->geometry());
            FW_TRY(stream.open());
            QByteArray buf;
            buf.resize(4 * 1024 * 1024);
            // In the order the files lie in the image: a hard disk then reads
            // it from one end to the other instead of going back and forth.
            std::vector<const ImageEntry*> order;
            for (const ImageEntry& e : tree.entries)
                if (!e.isDir)
                    order.push_back(&e);
            std::sort(order.begin(), order.end(), [](const ImageEntry* a, const ImageEntry* b) { return a->firstCluster < b->firstCluster; });
            for (const ImageEntry* const entry : order) {
                const ImageEntry& e = *entry;
                qint64 off = 0;
                while (off < e.size) {
                    if (!ctx.token.checkpoint())
                        return Error::cancelled();
                    auto n = stream.read(e, off, buf.data(), buf.size());
                    if (!n.ok() || n.value() <= 0) {
                        o.verification = Verification::Failed;
                        o.verificationDetail = QStringLiteral("%1 could not be read back.").arg(e.path);
                        o.summary = QStringLiteral("The image is damaged.");
                        return o;
                    }
                    off += n.value();
                    ctx.progress->advance(n.value());
                }
                ctx.progress->advanceFiles(1);
            }
        }
        o.verification = Verification::Passed;
        o.verificationDetail = packed ? QStringLiteral("Structure intact; %1 (%2) read back without errors, unpacked from the game's %3 packs.")
                                            .arg(counted(packed->files, "file", "files"), formatBytes(packed->bytes), packed->packs)
                               : full ? QStringLiteral("Structure intact; %1 (%2) read back without errors.")
                                            .arg(counted(files, "file", "files"), formatBytes(bytes))
                                      : QStringLiteral("Structure intact; %1.").arg(counted(files, "file", "files"));
        // exFAT keeps no checksum of a file's contents: only a fingerprint
        // made when the image was built proves those.
        o.summary = full ? QStringLiteral("The image's structure is intact and every file can be read.")
                         : QStringLiteral("The image's structure is intact.");
        FW_TRY(general::checkFingerprint(m_image, ctx, o));
        if (o.details.value(QStringLiteral("fingerprint")).toString() == QLatin1String("match"))
            o.summary = QStringLiteral("The image is intact: it is the file its fingerprint was made of.");
        return o;
    }

    QJsonObject m_p;
    QString m_image, m_source;
    QStringList m_excludes;
};

// ---- extract ---------------------------------------------------------------------------------

const QString kExtractMarker = QStringLiteral(".fw-extract-in-progress");

class ExtractJob final : public Job {
public:
    explicit ExtractJob(QJsonObject p) : m_p(std::move(p))
    {
        m_image = m_p.value(QStringLiteral("image")).toString();
        const QString out = m_p.value(QStringLiteral("output")).toString();
        m_output = out.trimmed().isEmpty() ? QString() : QDir::cleanPath(QFileInfo(out).absoluteFilePath());
    }
    QString kind() const override { return kJobExtract; }
    QString title() const override { return QFileInfo(m_image).fileName(); }
    QString subtitle() const override { return QStringLiteral("Extract to %1").arg(native(m_output)); }
    QStringList phases() const override
    {
        return {QStringLiteral("Reading image"), QStringLiteral("Extracting"), QStringLiteral("Verifying")};
    }
    QList<double> phaseWeights() const override { return threePhaseWeights(false, true, true); }
    QList<double> phaseWeights(const SettingsValues& settings) const override
    {
        const ExfatSettings x = readSettings(settings);
        return threePhaseWeights(false, x.verify, x.fullVerify);
    }
    QJsonObject parameters() const override { return m_p; }
    Status validate(const SettingsValues&) const override
    {
        FW_TRY(checkImageFile(m_image));
        if (m_output.isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the folder to extract to."));
        const QFileInfo fi(m_output);
        // Hidden entries count too (a desktop.ini would make the final rename fail after the whole extraction).
        if (fi.exists() && (!fi.isDir() || !QDir(m_output).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)))
            return Error(ErrorCode::AlreadyExists,
                         QStringLiteral("%1 already exists and is not empty. Choose a new or empty folder.").arg(native(m_output)));
        if (isSameOrInside(m_output, m_image) || isSameOrInside(m_image, m_output))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Extract to a folder that does not contain the image."));
        return success();
    }
    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        const ExfatSettings x = readSettings(ctx.settings);
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        ctx.progress->beginPhase(0, 0);
        FW_TRY_ASSIGN(const bool recovered, recoverInterruptedEdit(m_image, &ctx.log));
        FW_TRY_ASSIGN(std::unique_ptr<ExfatReader> reader, ExfatReader::open(m_image));
        FW_TRY_ASSIGN(ImageTree tree, reader->readTree(ctx.token, true));
        FW_TRY(ExfatReader::requireIntact(tree));
        // A folder whose list was wiped looks empty, and the check below
        // compares the extracted files with that same short list: it would
        // pass with the folder's files missing (as the stand-alone check says).
        // "unwrapped": the image came out of a container as it was put in,
        // which is said and not refused (as the check of such an image, and
        // the conversion that reads it through its container).
        const QString lost = tree.lostFilesHint();
        if (!lost.isEmpty() && !m_p.value(QStringLiteral("unwrapped")).toBool())
            return Error(ErrorCode::CorruptData,
                         QStringLiteral("The image is damaged: %1. It was not extracted, because those files would be missing "
                                        "without a word. Build the image again from the game's folder.")
                             .arg(lost));
        // The marker lives in the output's top folder, on a drive that
        // ignores case: an entry named like it in any case would be written
        // into the marker and deleted with it.
        qint64 largest = 0;
        for (const ImageEntry& e : tree.entries)
            if (!e.isDir)
                largest = std::max(largest, e.size);
        for (const int c : tree.root().children)
            if (tree.entries[size_t(c)].name.compare(kExtractMarker, Qt::CaseInsensitive) == 0)
                return Error(ErrorCode::Unsupported,
                             QStringLiteral("This image holds a file named %1, which this app uses itself. Rename it in "
                                            "the image first.")
                                 .arg(tree.entries[size_t(c)].name));

        // Work in "<output>.part"; a leftover one is ours only if it has our marker.
        const QString stage = m_output + QStringLiteral(".part");
        const QString parent = QFileInfo(m_output).absolutePath();
        if (QFileInfo::exists(stage)) {
            if (!QFileInfo::exists(stage + u'/' + kExtractMarker))
                return Error(ErrorCode::AlreadyExists,
                             QStringLiteral("%1 already exists. Move or delete it, then try again.").arg(native(stage)));
            FW_TRY(removeTreeSafely(stage, parent));
        }
        if (!QDir().mkpath(parent))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(parent)));
        if (tooLargeForDrive(parent, largest))
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The image holds a file of %1, and the destination drive uses FAT32, which cannot "
                                        "store files of 4 GB or more. Extract to a folder on an NTFS or exFAT drive.")
                             .arg(formatBytes(largest)));
        FW_TRY(ensureFreeSpace(parent, tree.totalBytes + (tree.dirCount + tree.fileCount) * 4096, x.marginBytes));
        if (!QDir().mkpath(stage) || !QFile(stage + u'/' + kExtractMarker).open(QIODevice::WriteOnly))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(stage)));
        struct StageGuard {
            QString path, parent;
            bool keep = false;
            ~StageGuard()
            {
                if (!keep)
                    (void)removeTreeSafely(path, parent);
            }
        } guard{stage, parent};

        ctx.progress->beginPhase(1, tree.totalBytes, tree.fileCount);
        ExtractOptions eo;
        eo.threads = general::filesAtOnce(ctx.settings, m_image, parent);
        eo.parallel = eo.threads > 1;
        eo.bufferBytes = x.writer.bufferBytes;
        FW_TRY_ASSIGN(ExtractStats st, extractTree(*reader, tree, stage, eo, ctx.token, ctx.progress));
        ctx.log.info(QStringLiteral("Extracted %1, %2 in %3 ms (%4)")
                         .arg(counted(st.files, "file", "files"), formatBytes(st.bytes))
                         .arg(st.elapsedMs)
                         .arg(rate(st.bytes, st.elapsedMs)));
        JobOutcome o;
        o.warnings = st.warnings;
        if (!lost.isEmpty())
            o.warnings << QStringLiteral("%1: %2.").arg(QFileInfo(m_image).fileName(), lost);
        for (int i = 0; i < st.renamed.size() && i < 20; ++i)
            o.warnings << QStringLiteral("Renamed for this drive: %1").arg(st.renamed[i]);
        if (st.renamed.size() > 20)
            o.warnings << (st.renamed.size() == 21 ? QStringLiteral("1 more name was changed.")
                                                   : QStringLiteral("%1 more names were changed.").arg(st.renamed.size() - 20));
        for (const QString& n : st.renamed)
            ctx.log.info(QStringLiteral("Renamed for this drive: %1").arg(n));
        if (recovered)
            o.warnings << QStringLiteral("An interrupted edit of this image was undone before extracting it.");

        // The marker stays until the files are verified: if the app is ended
        // while it reads them back, the next run still knows the folder as
        // its own and replaces it, instead of refusing a folder "that exists".
        if (x.verify) {
            ctx.progress->beginPhase(2, 0);
            auto checked = [&]() -> Result<VerifyReport> {
                FW_TRY_ASSIGN(SourceTree out, scanSource(stage, {}, ctx.token));
                // Compare renamed entries under their names in the image.
                for (SourceNode& n : out.nodes)
                    if (const auto it = st.imagePath.constFind(n.relativePath); it != st.imagePath.cend())
                        n.relativePath = *it;
                std::vector<ExpectedFile> expected = expectedFromFolder(out);
                std::erase_if(expected, [](const ExpectedFile& e) { return !e.isDir && e.path == kExtractMarker; }); // ours, not the image's
                return verifyImage(m_image, expected, verifyOptions(x, ctx, 2, {m_image, stage}), ctx.token, ctx.progress);
            }();
            if (verificationCancelled(checked, ctx)) {
                // GitHub #97: the extracted files are kept.
                markVerificationCancelled(o, QStringLiteral("Verification was cancelled, so the extracted files are not verified."),
                                          ctx.log);
            } else {
                if (!checked.ok())
                    return checked.takeError();
                applyVerification(o, checked.value());
                if (!checked->passed()) {
                    o.summary = QStringLiteral("Nothing was kept because the extracted files did not verify.");
                    return o;
                }
            }
        } else {
            o.verification = Verification::Skipped;
            o.verificationDetail = QStringLiteral("Verification is turned off in Settings.");
        }
        if (!QFile::remove(stage + u'/' + kExtractMarker))
            return Error(ErrorCode::IoError,
                         QStringLiteral("Could not finish the extraction: the marker file %1 could not be removed from the "
                                        "new folder. Close any program looking at that folder, then try again.")
                             .arg(kExtractMarker));
        reader.reset();
        if ((QFileInfo(m_output).isDir() && !QDir().rmdir(m_output)) || !renameWithoutCopying(stage, m_output)) {
            // The files are extracted (and verified): they are not deleted
            // because a folder name could not be taken.
            guard.keep = true;
            const QString kept = keepStagedFolder(stage, m_output);
            // Not an IoError: a retry would only extract another full copy.
            return Error(ErrorCode::PermissionDenied,
                         QStringLiteral("The files were extracted%1, but the folder %2 could not be used because it is "
                                        "open in another program. They were saved in %3.")
                             .arg(o.verification == Verification::Passed ? QStringLiteral(" and verified") : QString(),
                                  native(m_output), native(kept)));
        }
        guard.keep = true;
        o.outputs << m_output;
        o.summary = QStringLiteral("%1, %2").arg(counted(st.files, "file", "files"), formatBytes(st.bytes));
        o.details.insert(QStringLiteral("files"), double(st.files));
        o.details.insert(QStringLiteral("folders"), double(st.dirs));
        o.details.insert(QStringLiteral("bytes"), double(st.bytes));
        o.details.insert(QStringLiteral("extractMs"), double(st.elapsedMs));
        return o;
    }

private:
    QJsonObject m_p;
    QString m_image, m_output;
};

// ---- edit ------------------------------------------------------------------------------------

class EditJob final : public Job {
public:
    explicit EditJob(QJsonObject p) : m_p(std::move(p))
    {
        m_image = m_p.value(QStringLiteral("image")).toString();
        m_ops = parseEditOps(m_p.value(QStringLiteral("operations")).toArray());
    }
    QString kind() const override { return kJobEdit; }
    QString title() const override { return QFileInfo(m_image).fileName(); }
    QString subtitle() const override
    {
        const qsizetype n = m_ops.ok() ? qsizetype(m_ops->size()) : 0;
        return n == 1 ? QStringLiteral("Edit · 1 change") : QStringLiteral("Edit · %1 changes").arg(n);
    }
    QStringList phases() const override
    {
        return {QStringLiteral("Planning"), QStringLiteral("Writing"), QStringLiteral("Verifying")};
    }
    // An edit is always verified (it is undone when it does not pass).
    QList<double> phaseWeights() const override { return threePhaseWeights(false, true, true); }
    QList<double> phaseWeights(const SettingsValues& settings) const override
    {
        return threePhaseWeights(false, true, readSettings(settings).fullVerify);
    }
    QJsonObject parameters() const override { return m_p; }
    Status validate(const SettingsValues&) const override
    {
        FW_TRY(checkImageFile(m_image));
        if (!m_ops.ok())
            return m_ops.error();
        for (const EditOp& op : m_ops.value())
            if ((op.kind == EditOp::Kind::Add || op.kind == EditOp::Kind::Replace) && !QFileInfo::exists(op.localPath))
                return Error(ErrorCode::NotFound, QStringLiteral("%1 does not exist.").arg(native(op.localPath)));
        return success();
    }
    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        const ExfatSettings x = readSettings(ctx.settings);
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        EditOptions eo;
        eo.strategy = x.editStrategy;
        eo.rules = x.rules;
        eo.writer = x.writer;
        eo.writer.volumeBytes = 0;
        eo.verify.full = x.fullVerify;
        eo.verify.threads = general::readersAtOnce(ctx.settings, {m_image});
        eo.verify.bufferBytes = x.writer.bufferBytes;
        eo.freeSpaceMarginBytes = x.marginBytes;
        ProgressReporter* p = ctx.progress;
        eo.onPhase = [p](int phase, qint64 total, qint64 files, bool bytes) { p->beginPhase(phase, total, files, bytes); };
        eo.beforeVerify = [&ctx](const QString& image) { general::readBackFromDrive(image, ctx); };
        FW_TRY_ASSIGN(EditResult r, editImage(m_image, m_ops.value(), eo, ctx.token, ctx.progress, &ctx.log));
        JobOutcome o;
        o.warnings = r.warnings;
        // The engine decides: operations that cancel each other out (create a
        // folder, then delete it) count as changes but write nothing.
        if (!r.changed) {
            o.verification = Verification::NotRun;
            o.verificationDetail = QStringLiteral("Nothing needed to change.");
        } else if (r.verificationCancelled) {
            // GitHub #97: the edit was kept after a check of names, sizes and
            // the structure, which the engine has already logged.
            applyVerification(o, r.verification);
            o.verification = Verification::Skipped;
            o.verificationDetail = QStringLiteral("Verification was cancelled, so the edited image is not verified (its "
                                                  "structure, names and sizes were checked).");
            o.details.insert(QStringLiteral("verificationCancelled"), true);
        } else {
            applyVerification(o, r.verification);
        }
        if (r.restored) {
            o.verificationDetail += QStringLiteral(" The image was left unchanged.");
            o.summary = QStringLiteral("The edit was not kept because it did not verify.");
        } else {
            o.summary = r.summary();
            o.outputs << m_image;
        }
        o.details.insert(QStringLiteral("inPlace"), r.inPlace);
        o.details.insert(QStringLiteral("oldVolumeBytes"), double(r.oldVolumeBytes));
        o.details.insert(QStringLiteral("newVolumeBytes"), double(r.newVolumeBytes));
        o.details.insert(QStringLiteral("added"), double(r.added));
        o.details.insert(QStringLiteral("foldersAdded"), double(r.foldersAdded));
        o.details.insert(QStringLiteral("replaced"), double(r.replaced));
        o.details.insert(QStringLiteral("deleted"), double(r.deleted));
        o.details.insert(QStringLiteral("recoveredJournal"), r.recoveredJournal);
        ctx.log.info(o.summary);
        if (!r.restored)
            general::refreshFingerprintAfterEdit(m_image, ctx, o);
        return o;
    }

private:
    QJsonObject m_p;
    QString m_image;
    Result<std::vector<EditOp>> m_ops = std::vector<EditOp>{};
};

template <typename J>
JobFactory::Creator creator()
{
    return [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new J(p)); };
}

} // namespace

void registerJobKinds(JobFactory& jobs)
{
    jobs.add(kJobBuild, QStringLiteral("Build exFAT image"), creator<BuildJob>());
    jobs.add(kJobVerify, QStringLiteral("Verify exFAT image"), creator<VerifyJob>());
    jobs.add(kJobExtract, QStringLiteral("Extract exFAT image"), creator<ExtractJob>());
    jobs.add(kJobEdit, QStringLiteral("Edit exFAT image"), creator<EditJob>());
}

} // namespace fw::exfat
