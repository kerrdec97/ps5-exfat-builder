// Queue jobs of the PFS engine (native Lazy_MkPFS port, GPL-3.0-or-later).
//
// Safety rules (audit C1/H2/H6/M1/M2): a build is written to <output>.fw.part and
// verified before it gets its final name; any engine error or verification
// failure fails the job and removes the partial image; an existing output is
// only replaced when the job asks for it (and is restored if the rename
// fails); the source image is deleted only after full verification passed.
// A cancel during verification saves the finished image as with verification
// turned off (not verified), and a finished image that cannot take its name
// is kept next to it as "<name> (new).<ext>".

#include "engines/pfs/PfsJobs.h"
#include "core/ArchiveSource.h"
#include "core/ArchiveStream.h"

#include "core/EditJournal.h"
#include "core/FileUtil.h"
#include "engines/general/Fingerprint.h"
#include "engines/general/Module.h"
#include "engines/general/PackedGames.h"
#include "engines/general/ReadBack.h"
#include "engines/pfs/Module.h"
#include "engines/pfs/PfsVerify.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>

#include <optional>

namespace fw::pfs {

namespace {

QString absPath(const QString& p) { return p.isEmpty() ? p : QDir::cleanPath(QFileInfo(p).absoluteFilePath()); }

QString str(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); }

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

QString formatName(OutputFormat f) { return f == OutputFormat::Container ? QStringLiteral("FFPFSC") : QStringLiteral("FFPFS"); }

QString verifyDetail(const VerifyReport& r)
{
    if (r.passed)
        return r.summary;
    QString s = r.summary;
    if (r.problems.size() > 1)
        s += QStringLiteral(" (and %1 more)").arg(r.problemCount - 1);
    return s;
}

QJsonObject statsJson(const BuildStats& st)
{
    QJsonObject o;
    o.insert(QStringLiteral("files"), st.files);
    o.insert(QStringLiteral("compressedFiles"), st.compressedFiles);
    o.insert(QStringLiteral("sourceBytes"), st.sourceBytes);
    o.insert(QStringLiteral("storedBytes"), st.storedBytes);
    o.insert(QStringLiteral("allCompressedBytes"), st.allCompressedBytes);
    o.insert(QStringLiteral("nestedBytes"), st.nestedBytes);
    o.insert(QStringLiteral("imageBytes"), st.imageBytes);
    o.insert(QStringLiteral("containerCompressed"), st.containerCompressed);
    o.insert(QStringLiteral("threads"), st.threads);
    o.insert(QStringLiteral("seconds"), st.seconds);
    if (st.seconds > 0)
        o.insert(QStringLiteral("mibPerSecond"), double(st.sourceBytes) / (1024.0 * 1024.0) / st.seconds);
    return o;
}

bool hasEntry(const QDir& d, const QString& name)
{
    for (const QString& n : d.entryList(QDir::Files | QDir::Hidden | QDir::System))
        if (n.compare(name, Qt::CaseInsensitive) == 0)
            return true;
    return false;
}

// Lazy_MkPFS pack_folder find_game_root(): the source itself when it holds
// eboot.bin (or sce_sys/param.json, the legacy PFS tab's test), otherwise the
// first sub-folder (depth first, name order) that holds eboot.bin.
QString findGameRoot(const QString& dir, int depth = 0)
{
    const QDir d(dir);
    if (hasEntry(d, QStringLiteral("eboot.bin")) || (depth == 0 && QFileInfo(dir + QStringLiteral("/sce_sys/param.json")).isFile()))
        return dir;
    if (depth >= 8)
        return {};
    for (const QFileInfo& sub : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name)) {
        const QString r = findGameRoot(sub.absoluteFilePath(), depth + 1);
        if (!r.isEmpty())
            return r;
    }
    return {};
}

} // namespace

QString archiveStreamProblem(OutputFormat format, const BuildOptions& options, bool zip)
{
    if (format == OutputFormat::Container && !zip)
        return QStringLiteral("an .ffpfsc is compressed block by block, front to back, as it is written, so it needs the "
                              "game's files in the image's order, and a 7z or RAR archive gives them only in its own");
    if (format == OutputFormat::FolderImage && options.files.compress)
        return QStringLiteral("with per-file compression (Settings › PFS) a file's place in the image depends on how the "
                              "files before it compressed, so the files are needed in the image's order, not the archive's");
    return {};
}

namespace {

ProgressHooks hooksFor(ProgressReporter* p)
{
    ProgressHooks h;
    if (p) {
        h.advance = [p](qint64 n) { p->advance(n); };
        h.item = [p](const QString& s) { p->setCurrentItem(s); };
    }
    return h;
}

ReadThreads readThreadsFor(const SettingsValues& s, const QStringList& places)
{
    ReadThreads t;
    t.decode = threadsFrom(s);
    t.files = general::readersAtOnce(s, places);
    return t;
}

} // namespace

// ---- image.pfs.build -------------------------------------------------------------------

PfsBuildJob::PfsBuildJob(QJsonObject params)
    : m_params(std::move(params)), m_source(absPath(str(m_params, "source"))), m_output(absPath(str(m_params, "output")))
{
}

QString PfsBuildJob::kind() const { return kinds::kBuild; }

QString PfsBuildJob::title() const
{
    const QString t = str(m_params, "title");
    return t.isEmpty() ? QFileInfo(m_source).fileName() : t;
}

QString PfsBuildJob::subtitle() const
{
    return QStringLiteral("%1 · %2").arg(formatName(format()), native(m_output));
}

QStringList PfsBuildJob::phases() const
{
    return {QStringLiteral("Scanning"), QStringLiteral("Compressing and writing"), QStringLiteral("Verifying")};
}

QList<double> PfsBuildJob::phaseWeights(const SettingsValues& settings) const
{
    return verifyDepthFrom(settings) ? phaseWeights() : QList<double>{0.05, 0.95, 0};
}

OutputFormat PfsBuildJob::format() const
{
    const QString f = str(m_params, "format").toLower();
    if (f == u"ffpfs")
        return OutputFormat::FolderImage;
    if (f == u"ffpfsc")
        return OutputFormat::Container;
    return m_output.endsWith(QStringLiteral(".ffpfs"), Qt::CaseInsensitive) ? OutputFormat::FolderImage
                                                                              : OutputFormat::Container;
}

Status PfsBuildJob::validate(const SettingsValues& settings) const
{
    Q_UNUSED(settings);
    const QString f = str(m_params, "format").toLower();
    if (!f.isEmpty() && f != u"ffpfs" && f != u"ffpfsc")
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Unknown PFS format \"%1\".").arg(f));
    if (m_source.isEmpty() || !QFileInfo::exists(m_source))
        return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing game folder or image to pack."));
    if (m_output.isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose where to save the PFS image."));
    if (QFileInfo(m_output).isDir())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("The output must be a file name, not a folder."));
    if (QFileInfo(m_source).isFile())
        FW_TRY(requireNoInterruptedEdit(m_source)); // an image packed as a file, half edited
    const bool fromImage = m_params.value(QStringLiteral("fromImage")).toBool();
    if (fromImage || archive::isZipSource(m_source)) { // #67: a zipped dump, unpacked in run()
        if (!fromImage)
            FW_TRY(archive::checkZipSource(m_source));
        if (QFileInfo::exists(m_output) && !m_params.value(QStringLiteral("replaceExisting")).toBool())
            return Error(ErrorCode::AlreadyExists, QStringLiteral("%1 already exists. Choose another name or allow replacing it.")
                                                       .arg(QFileInfo(m_output).fileName()));
        return success();
    }
    const QFileInfo src(m_source);
    if (src.isDir() && isSameOrInside(m_output, m_source))
        return Error(ErrorCode::InvalidArgument,
                     QStringLiteral("The image would be saved inside the folder being packed. Choose an output "
                                    "folder outside %1.")
                         .arg(native(m_source)));
    if (!src.isDir() && isSameOrInside(m_output, m_source))
        return Error(ErrorCode::InvalidArgument, QStringLiteral("The output cannot replace the source image."));
    if (QFileInfo::exists(m_output) && !m_params.value(QStringLiteral("replaceExisting")).toBool())
        return Error(ErrorCode::AlreadyExists,
                     QStringLiteral("%1 already exists. Choose another name or allow replacing it.")
                         .arg(QFileInfo(m_output).fileName()));
    if (!src.isDir()) {
        const QString inner = innerName();
        if (inner.isEmpty() || inner.contains(u'/') || inner.contains(u'\\') || inner == u"." || inner == u"..")
            return Error(ErrorCode::InvalidArgument, QStringLiteral("\"%1\" cannot be used as a file name inside the image.").arg(inner));
        if (!isAscii(inner))
            return Error(ErrorCode::InvalidArgument,
                         m_params.contains(QStringLiteral("innerName"))
                             ? QStringLiteral("The name inside the image must be plain ASCII: %1.").arg(inner)
                             : QStringLiteral("PFS images only support plain ASCII file names. Rename %1 first.").arg(inner));
    }
    return success();
}

QString PfsBuildJob::innerName() const
{
    const QString n = str(m_params, "innerName").trimmed();
    return n.isEmpty() ? QFileInfo(m_source).fileName() : n;
}

Result<JobOutcome> PfsBuildJob::run(JobContext& ctx)
{
    FW_TRY(validate(ctx.settings));
    const qint64 ts = m_params.value(QStringLiteral("timestamp")).toInteger(0);
    const qint64 now = ts > 0 ? ts : QDateTime::currentSecsSinceEpoch();
    const OutputFormat fmt = format();
    BuildOptions opts = buildOptionsFrom(ctx.settings, now);
    // An archived dump (#37): an uncompressed folder image is built straight
    // from it (the layout comes from the archive's list, one pass writes the
    // files' data), and so is an .ffpfsc from a ZIP (its files are read out
    // of it in the image's order as the nested image is compressed). An
    // .ffpfsc from a 7z or RAR and per-file compression need the files in the
    // image's order and unpack it first.
    std::optional<archive::GameListing> game;
    if (m_params.value(QStringLiteral("fromImage")).toBool()) {
        // A conversion: the files of another image, which can be read in any order.
        if (const QString why = archiveStreamProblem(fmt, opts, true); !why.isEmpty())
            return Error(ErrorCode::Unsupported, QStringLiteral("The image cannot be built straight from another one: %1.").arg(why));
        ctx.log.info(archive::convertingLogLine(m_source));
        if (ctx.progress)
            ctx.progress->beginPhase(0, 0, 0, false);
        FW_TRY_ASSIGN(game, archive::listImageGame(m_source, ctx.token, threadsFrom(ctx.settings)));
    } else if (archive::isZipSource(m_source)) {
        const QString why = archiveStreamProblem(fmt, opts, archive::isZipFormatArchive(m_source));
        if (why.isEmpty()) {
            ctx.log.info(archive::streamingLogLine(m_source));
            if (ctx.progress)
                ctx.progress->beginPhase(0, 0, 0, false);
            FW_TRY_ASSIGN(game, archive::listArchiveGame(m_source, ctx.token));
        } else {
            const QString zip = m_source;
            ctx.log.info(archive::unpackFirstLogLine(zip, why));
            FW_TRY_ASSIGN(m_source, archive::unpackZipSource(zip, ctx.tempDir, ctx.token, ctx.progress, freeSpaceMarginFrom(ctx.settings),
                                                             general::filesAtOnce(ctx.settings, zip, ctx.tempDir)));
            ctx.log.info(QStringLiteral("Unpacked %1 to %2").arg(native(zip), native(m_source)));
            FW_TRY(validate(ctx.settings));
            // The unpack was a step of the first stage, which goes on (the stages
            // and their weights are declared again, as they were).
            if (ctx.progress)
                ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        }
    }
    ProgressReporter* pr = ctx.progress;
    // A streamed archive is built as its game's folder would be (and is never
    // deleted: only an image source is, after a conversion).
    const bool isFolder = game || QFileInfo(m_source).isDir();
    QStringList outcomeWarnings;

    // ---- Scanning ----
    if (pr)
        pr->beginPhase(0, 0, 0, false);
    BuildInput in;
    in.isFolder = isFolder;
    if (game) {
        FW_TRY_ASSIGN(in.plan, planArchive(*game, planOptionsFrom(ctx.settings, now), ctx.token));
        const SourcePlan& p = in.plan;
        ctx.log.info(QStringLiteral("Packing %1 files (%2) from %3").arg(formatCount(qint64(p.files.size())),
                                                                          formatBytes(p.totalBytes), native(m_source)));
        if (game->links > 0)
            ctx.log.info(QStringLiteral("%1 symbolic or hard links in the archive are left out, as unpacking leaves them out.")
                             .arg(formatCount(game->links)));
        if (p.excludedFiles || p.excludedFolders)
            ctx.log.info(QStringLiteral("Left out %1 file(s) and %2 folder(s): %3")
                             .arg(p.excludedFiles)
                             .arg(p.excludedFolders)
                             .arg(p.excludedSamples.join(QStringLiteral(", "))));
        if (p.emptyFolderMarkers)
            ctx.log.info(QStringLiteral("Kept %1 empty folder(s) with .pfskeep markers").arg(p.emptyFolderMarkers));
        if (const QString line = amprActionLogLine(p.amprAction); !line.isEmpty())
            ctx.log.info(line);
        if (p.amprStale) {
            outcomeWarnings << amprKeptStaleIndexWarning();
            ctx.log.warn(outcomeWarnings.back());
        }
        if (const QString line = amprLeftOutLogLine(p.amprLeftOut); !line.isEmpty())
            ctx.log.warn(line);
    } else if (isFolder) {
        QString root = m_source;
        if (m_params.value(QStringLiteral("findGameRoot")).toBool(true)) {
            const QString found = findGameRoot(m_source);
            if (!found.isEmpty() && found != m_source) {
                root = QDir::cleanPath(found);
                ctx.log.info(QStringLiteral("Game found in %1").arg(native(root)));
            } else if (found.isEmpty()) {
                outcomeWarnings << QStringLiteral("No eboot.bin or sce_sys/param.json found; the whole folder was packed.");
                ctx.log.warn(outcomeWarnings.back());
            }
        }
        FW_TRY_ASSIGN(in.plan, planFolder(root, planOptionsFrom(ctx.settings, now), ctx.token));
        const SourcePlan& p = in.plan;
        if (p.leftOutLinks > 0) {
            QString shown = p.leftOutLinkSamples.join(QStringLiteral(", "));
            if (p.leftOutLinks > p.leftOutLinkSamples.size())
                shown += QStringLiteral(", …");
            outcomeWarnings << QStringLiteral("Links left out of the image (their target is missing, or is a folder that is in "
                                              "the image already): %1 (%2).")
                                   .arg(p.leftOutLinks)
                                   .arg(shown);
            ctx.log.warn(outcomeWarnings.back());
        }
        ctx.log.info(QStringLiteral("Packing %1 files (%2) from %3").arg(formatCount(qint64(p.files.size())),
                                                                          formatBytes(p.totalBytes), native(m_source)));
        if (p.excludedFiles || p.excludedFolders)
            ctx.log.info(QStringLiteral("Left out %1 file(s) and %2 folder(s): %3")
                             .arg(p.excludedFiles)
                             .arg(p.excludedFolders)
                             .arg(p.excludedSamples.join(QStringLiteral(", "))));
        if (p.emptyFolderMarkers)
            ctx.log.info(QStringLiteral("Kept %1 empty folder(s) with .pfskeep markers").arg(p.emptyFolderMarkers));
        if (const QString line = amprActionLogLine(p.amprAction); !line.isEmpty())
            ctx.log.info(line);
        if (p.amprStale) {
            outcomeWarnings << amprKeptStaleIndexWarning();
            ctx.log.warn(outcomeWarnings.back());
        }
        if (const QString line = amprLeftOutLogLine(p.amprLeftOut); !line.isEmpty())
            ctx.log.warn(line);
    } else {
        in.file = m_source;
        in.fileName = innerName().toLatin1();
        if (in.fileName != QFileInfo(m_source).fileName().toLatin1())
            ctx.log.info(QStringLiteral("Packed as %1 inside the image").arg(QString::fromLatin1(in.fileName)));
    }

    // ---- free space (worst case: nothing compresses) ----
    const QString outDir = QFileInfo(m_output).absolutePath();
    if (!QDir().mkpath(outDir))
        return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(outDir)));
    FW_TRY_ASSIGN(const qint64 worstCase, estimateImageSize(in, fmt, opts));
    opts.readAhead = general::readersAtOnce(ctx.settings, {m_source}); // the bytes do not depend on it
    // Made before the free-space check: it removes what an interrupted build
    // of this image left, whose space the check must count as free.
    PartFile part(m_output);
    FW_TRY(ensureFreeSpace(outDir, worstCase, freeSpaceMarginFrom(ctx.settings)));

    // ---- Compressing and writing ----
    if (pr)
        pr->beginPhase(1, progressTotal(in), isFolder ? qint64(in.plan.files.size()) : 1);
    ctx.log.debug(QStringLiteral("PFS options: format=%1 level=%2 threads=%3 block=%4 caseInsensitive=%5 time=%6")
                      .arg(formatName(fmt))
                      .arg(opts.level)
                      .arg(opts.threads)
                      .arg(opts.layout.blockSize)
                      .arg(opts.layout.caseInsensitive)
                      .arg(now));
    BuildHooks hooks;
    if (pr) {
        hooks.advance = [pr](qint64 n) { pr->advance(n); };
        hooks.item = [pr](const QString& s) { pr->setCurrentItem(s); };
    }
    // writeImage() flushes the image to the drive before it closes it, and so
    // does the archive's (which also notes each file's digest in the plan).
    BuildStats st;
    if (game && fmt == OutputFormat::FolderImage) {
        FW_TRY_ASSIGN(st, writeFolderImageFromArchive(in.plan, *game, opts, part.partPath(), ctx.token, pr, ctx.log));
    } else {
        FW_TRY_ASSIGN(st, writeImage(in, fmt, opts, part.partPath(), ctx.token, hooks, ctx.log));
    }
    ctx.log.info(QStringLiteral("Image written: %1 in %2 s (%3)")
                     .arg(formatBytes(st.imageBytes))
                     .arg(st.seconds, 0, 'f', 1)
                     .arg(formatRate(st.seconds > 0 ? double(st.sourceBytes) / st.seconds : 0)));

    JobOutcome outcome;
    outcome.warnings = outcomeWarnings;
    outcome.details = statsJson(st);
    outcome.details.insert(QStringLiteral("format"), formatName(fmt));
    if (isFolder)
        outcome.details.insert(QStringLiteral("gameRoot"), in.plan.root);
    outcome.details.insert(QStringLiteral("timestamp"), now);

    // ---- Verifying ----
    const auto depth = verifyDepthFrom(ctx.settings);
    VerifyExpectation ex;
    ex.format = fmt;
    if (isFolder) {
        ex.kind = VerifyExpectation::Kind::Folder;
        ex.plan = &in.plan;
    } else {
        ex.kind = VerifyExpectation::Kind::File;
        ex.file = m_source;
        ex.fileName = in.fileName;
    }
    general::readBackFromDrive(part.partPath(), ctx);
    if (depth == VerifyDepth::Full && (game ? bool(game->feed) : !isFolder))
        general::readSourceFromDrive(m_source, game ? game->feed.get() : nullptr, ctx);
    const auto beginVerifying = [&] {
        if (!depth || !pr)
            return;
        auto work = verifyWorkBytes(part.partPath(), ex, *depth);
        pr->beginPhase(2, work.ok() ? *work : 0);
    };
    beginVerifying();
    // The header, the inode table, the path table and the folders are read
    // back from the drive and compared with what was written, whatever the
    // verification setting: a few megabytes, and nothing else looks at most of
    // those bytes (times, unused block pointers, reserved fields). A cancel
    // does not skip it: an image that is kept unverified has at least this.
    bool cancelledEarly = false;
    {
        auto same = verifyWrittenMetadata(part.partPath(), st.metadata, ctx.token);
        if (!same.ok() && ctx.token.isCancelled()) {
            if (!ctx.token.keepFinishedWork())
                return Error::cancelled();
            cancelledEarly = true;
            same = verifyWrittenMetadata(part.partPath(), st.metadata, ctx.token.untilShutdown());
        }
        if (!same.ok())
            return same.takeError();
        if (!*same) {
            outcome.verification = Verification::Failed;
            outcome.verificationDetail = QStringLiteral("The image does not read back from the drive as it was written (its header, "
                                                        "inode table or folders differ). The drive, its cable or the computer's "
                                                        "memory may be faulty.");
            ctx.log.error(QStringLiteral("Verification failed: %1").arg(outcome.verificationDetail));
            outcome.summary = QStringLiteral("Verification failed; the image was removed.");
            return outcome; // the .part is removed; nothing keeps the final name
        }
    }
    if (!depth) {
        outcome.verification = Verification::Skipped;
        outcome.verificationDetail = QStringLiteral("Checking PFS images is off in Settings › Verification.");
        outcome.warnings << outcome.verificationDetail;
    } else {
        auto vr = [&]() -> Result<VerifyReport> {
            if (cancelledEarly)
                return Error::cancelled();
            // The files of an .ffpfs written from another image are compared
            // with their digests, so that image is read again beside it; an
            // .ffpfsc is compared with its source's files themselves.
            std::vector<quint64> digests(game ? game->items.size() : 0, 0);
            if (game && fmt == OutputFormat::FolderImage)
                for (const SourceFile& f : in.plan.files)
                    if (f.hasDigest && f.archiveItem >= 0)
                        digests[size_t(f.archiveItem)] = f.digest;
            std::optional<archive::SecondReading> again;
            if (game && game->feed && fmt == OutputFormat::FolderImage) {
                again.emplace(*game, std::move(digests), *depth == VerifyDepth::Full, ctx.token, opts.readAhead);
                FW_TRY(again->readFirst(pr));
                beginVerifying();
            }
            auto rep = verifyImage(part.partPath(), ex, *depth, ctx.token, hooksFor(pr),
                                   readThreadsFor(ctx.settings, {part.partPath(), m_source}));
            if (again && !rep.ok())
                FW_TRY(again->giveUp());
            else if (again && rep->passed)
                FW_TRY(again->finish());
            return rep;
        }();
        if (!vr.ok() && ctx.token.isShutdown())
            return vr.takeError(); // the app closes: the image is discarded, the job comes back as interrupted
        if (!vr.ok() && vr.error().code != ErrorCode::VerificationFailed && ctx.token.isCancelled()) {
            // Cancel while the finished image is verified (GitHub #97): it is
            // saved as with verification turned off, and not called verified.
            // Not when the app is closing: the .part goes and an image it was
            // to replace stays as it is.
            if (!ctx.token.keepFinishedWork())
                return Error::cancelled();
            outcome.verification = Verification::Skipped;
            outcome.verificationDetail = QStringLiteral("Verification was cancelled, so the image is not verified.");
            outcome.warnings << outcome.verificationDetail;
            outcome.details.insert(QStringLiteral("verificationCancelled"), true);
            ctx.log.warn(outcome.verificationDetail);
        } else if (!vr.ok()) {
            outcome.verification = Verification::Failed;
            outcome.verificationDetail = vr.error().message;
            ctx.log.error(QStringLiteral("Verification failed: %1").arg(vr.error().toLogString()));
            outcome.summary = QStringLiteral("Verification failed; the image was removed.");
            return outcome; // the .part is removed; nothing keeps the final name
        } else {
            for (const QString& w : vr->warnings)
                ctx.log.warn(w);
            if (!vr->passed) {
                outcome.verification = Verification::Failed;
                outcome.verificationDetail = verifyDetail(*vr);
                for (const QString& p : vr->problems)
                    ctx.log.error(p);
                outcome.summary = QStringLiteral("Verification failed; the image was removed.");
                return outcome;
            }
            outcome.verification = Verification::Passed;
            outcome.verificationDetail = vr->summary;
            outcome.details.insert(QStringLiteral("verifiedFiles"), vr->filesChecked);
            outcome.details.insert(QStringLiteral("paddedFiles"), vr->paddedFiles);
            ctx.log.info(QStringLiteral("Verified: %1").arg(vr->summary));
        }
    }

    // A finished image is not thrown away when the file it replaces is in
    // use: it is kept next to it under a free name, and the error says where.
    FW_TRY(commitOrKeep(part, m_params.value(QStringLiteral("replaceExisting")).toBool(),
                        outcome.verification == Verification::Passed ? QStringLiteral("The image was built and verified")
                                                                     : QStringLiteral("The image was built")));
    outcome.outputs << m_output;

    // ---- delete the source image (convert) ----
    if (!isFolder && ctx.settings.boolean(keys::kDeleteSourceAfterConvert)) {
        if (outcome.verification == Verification::Passed && depth == VerifyDepth::Full) {
            if (QFile::remove(m_source)) {
                ctx.log.info(QStringLiteral("Deleted the source image %1").arg(native(m_source)));
                general::removeFingerprintOfDeletedImage(m_source, ctx);
                outcome.details.insert(QStringLiteral("sourceDeleted"), true);
            } else {
                outcome.warnings << QStringLiteral("The source image could not be deleted: %1").arg(native(m_source));
            }
        } else {
            outcome.warnings << QStringLiteral("The source image was kept because full verification did not run.");
        }
    }

    const double gain = st.sourceBytes > 0 ? 100.0 * double(st.sourceBytes - st.imageBytes) / double(st.sourceBytes) : 0;
    outcome.summary = QStringLiteral("%1 · %2 → %3").arg(formatName(fmt), formatBytes(st.sourceBytes), formatBytes(st.imageBytes));
    if (gain > 0.05)
        outcome.summary += QStringLiteral(" (%1% smaller)").arg(gain, 0, 'f', 0);
    general::writeFingerprintAfterBuild(m_output, ctx, outcome);
    return outcome;
}

// ---- image.pfs.verify ---------------------------------------------------------------------

PfsVerifyJob::PfsVerifyJob(QJsonObject params)
    : m_params(std::move(params)), m_image(absPath(str(m_params, "image"))), m_source(absPath(str(m_params, "source")))
{
}

QString PfsVerifyJob::kind() const { return kinds::kVerify; }
QString PfsVerifyJob::title() const { return QStringLiteral("Verify %1").arg(QFileInfo(m_image).fileName()); }
QStringList PfsVerifyJob::phases() const { return {QStringLiteral("Verifying")}; }

Status PfsVerifyJob::validate(const SettingsValues& settings) const
{
    Q_UNUSED(settings);
    if (m_image.isEmpty() || !QFileInfo(m_image).isFile())
        return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing .ffpfs or .ffpfsc image."));
    if (!m_source.isEmpty() && !QFileInfo::exists(m_source))
        return Error(ErrorCode::NotFound, QStringLiteral("The source %1 does not exist.").arg(native(m_source)));
    const QString d = str(m_params, "depth");
    if (!d.isEmpty() && d != u"full" && d != u"structure")
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Unknown verification depth \"%1\".").arg(d));
    return success();
}

Result<JobOutcome> PfsVerifyJob::run(JobContext& ctx)
{
    FW_TRY(validate(ctx.settings));
    FW_TRY_ASSIGN(const ImageSummary sum, inspectImage(m_image));
    QString d = str(m_params, "depth");
    if (d.isEmpty())
        d = m_source.isEmpty() ? QStringLiteral("structure") : QStringLiteral("full");
    const VerifyDepth depth = d == u"structure" ? VerifyDepth::Structure : VerifyDepth::Full;

    VerifyExpectation ex;
    SourcePlan plan;
    if (!m_source.isEmpty()) {
        if (QFileInfo(m_source).isDir()) {
            // The same plan the build made: settings snapshot + the image's own build time
            // (generated files carry it), so exclusions never cause false failures (H2).
            QString root = m_source;
            if (m_params.value(QStringLiteral("findGameRoot")).toBool(true)) {
                const QString found = findGameRoot(m_source);
                if (!found.isEmpty())
                    root = QDir::cleanPath(found);
            }
            FW_TRY_ASSIGN(plan, planFolder(root, planOptionsFrom(ctx.settings, sum.timestamp), ctx.token));
            ex.kind = VerifyExpectation::Kind::Folder;
            ex.plan = &plan;
            ex.format = sum.nested ? OutputFormat::Container : OutputFormat::FolderImage;
        } else {
            ex.kind = VerifyExpectation::Kind::File;
            ex.file = m_source;
            const QString inner = str(m_params, "innerName").trimmed();
            ex.fileName = (inner.isEmpty() ? QFileInfo(m_source).fileName() : inner).toLatin1();
            ex.format = OutputFormat::Container;
        }
    }
    general::readBackFromDrive(m_image, ctx);
    if (ctx.progress) {
        auto work = verifyWorkBytes(m_image, ex, depth);
        ctx.progress->beginPhase(0, work.ok() ? *work : 0);
    }
    FW_TRY_ASSIGN(const VerifyReport vr, verifyImage(m_image, ex, depth, ctx.token, hooksFor(ctx.progress),
                                                         readThreadsFor(ctx.settings, {m_image, m_source})));
    JobOutcome outcome;
    for (const QString& w : vr.warnings)
        outcome.warnings << w;
    outcome.verification = vr.passed ? Verification::Passed : Verification::Failed;
    outcome.verificationDetail = verifyDetail(vr);
    QJsonArray problems;
    for (const QString& p : vr.problems) {
        problems.append(p);
        ctx.log.error(p);
    }
    outcome.details.insert(QStringLiteral("problems"), problems);
    outcome.details.insert(QStringLiteral("files"), vr.filesChecked);
    outcome.details.insert(QStringLiteral("nested"), vr.nested);
    outcome.details.insert(QStringLiteral("depth"), d);
    outcome.summary = vr.summary;
    // On its own, a packed game's packs are unpacked too: their compressed
    // parts have checksums the image knows nothing about.
    if (vr.passed && m_source.isEmpty() && str(m_params, "depth") != u"structure") {
        FW_TRY_ASSIGN(const auto packed, general::readPackedGame(m_image, false, ctx, [&](qint64 bytes, qint64) {
                          if (ctx.progress)
                              ctx.progress->beginStep(QStringLiteral("Checking packs"), bytes);
                      }));
        if (packed && !packed->damage.isEmpty()) {
            outcome.verification = Verification::Failed;
            outcome.verificationDetail = QStringLiteral("The game's %1 packs are damaged: %2").arg(packed->packs, packed->damage);
            outcome.details.insert(QStringLiteral("problems"), QJsonArray{packed->damage});
            outcome.summary = outcome.verificationDetail;
            ctx.log.error(outcome.verificationDetail);
        } else if (packed) {
            outcome.verificationDetail += QStringLiteral("; %1 %2 (%3) unpacked from the game's %4 packs without errors")
                                              .arg(packed->files)
                                              .arg(packed->files == 1 ? QStringLiteral("file") : QStringLiteral("files"),
                                                   formatBytes(packed->bytes), packed->packs);
        }
    }
    FW_TRY(general::checkFingerprint(m_image, ctx, outcome));
    return outcome;
}

// ---- image.pfs.extract ----------------------------------------------------------------------

PfsExtractJob::PfsExtractJob(QJsonObject params)
    : m_params(std::move(params)), m_image(absPath(str(m_params, "image"))), m_output(absPath(str(m_params, "output")))
{
}

QString PfsExtractJob::kind() const { return kinds::kExtract; }
QString PfsExtractJob::title() const { return QStringLiteral("Extract %1").arg(QFileInfo(m_image).fileName()); }
QStringList PfsExtractJob::phases() const { return {QStringLiteral("Extracting")}; }

Status PfsExtractJob::validate(const SettingsValues& settings) const
{
    Q_UNUSED(settings);
    if (m_image.isEmpty() || !QFileInfo(m_image).isFile())
        return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing .ffpfs or .ffpfsc image."));
    if (m_output.isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose a folder to extract to."));
    if (QFileInfo(m_output).exists() && !QFileInfo(m_output).isDir())
        return Error(ErrorCode::AlreadyExists, QStringLiteral("%1 exists and is not a folder.").arg(native(m_output)));
    return success();
}

Result<JobOutcome> PfsExtractJob::run(JobContext& ctx)
{
    FW_TRY(validate(ctx.settings));
    ExtractOptions o;
    o.deep = m_params.value(QStringLiteral("deep")).toBool(true);
    o.overwrite = m_params.value(QStringLiteral("overwrite")).toBool(false);
    o.freeSpaceMargin = freeSpaceMarginFrom(ctx.settings);
    o.threads.decode = threadsFrom(ctx.settings);
    o.threads.files = general::filesAtOnce(ctx.settings, m_image, m_output);
    if (ctx.progress) {
        auto sum = inspectImage(m_image);
        // Not deep: the nested image comes out as the one file it is.
        const bool whole = sum.ok() && sum->nested && !o.deep;
        ctx.progress->beginPhase(0, !sum.ok() ? 0 : whole ? sum->outerBytes : sum->logicalBytes,
                                 !sum.ok() ? 0 : whole ? sum->outerFiles : sum->files);
    }
    FW_TRY_ASSIGN(const ExtractReport r, extractImage(m_image, m_output, o, ctx.token, hooksFor(ctx.progress)));
    JobOutcome outcome;
    outcome.outputs << r.output;
    outcome.warnings = r.warnings;
    for (int i = 0; i < r.renamed.size() && i < 20; ++i)
        outcome.warnings << QStringLiteral("Renamed for this drive: %1").arg(r.renamed[i]);
    if (r.renamed.size() > 20)
        outcome.warnings << QStringLiteral("%1 more names were changed.").arg(r.renamed.size() - 20);
    for (const QString& n : r.renamed)
        ctx.log.info(QStringLiteral("Renamed for this drive: %1").arg(n));
    outcome.verification = Verification::NotRun;
    outcome.details.insert(QStringLiteral("files"), r.files);
    outcome.details.insert(QStringLiteral("folders"), r.dirs);
    outcome.details.insert(QStringLiteral("bytes"), r.bytes);
    outcome.details.insert(QStringLiteral("nested"), r.nested);
    outcome.summary = QStringLiteral("%1 file%2 · %3").arg(formatCount(r.files), r.files == 1 ? QString() : QStringLiteral("s"),
                                                           formatBytes(r.bytes));
    return outcome;
}

// ---- registration ---------------------------------------------------------------------------

void registerJobs(ModuleContext& ctx)
{
    ctx.jobs.add(kinds::kBuild, QStringLiteral("Build PFS image"), [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new PfsBuildJob(p));
    });
    ctx.jobs.add(kinds::kVerify, QStringLiteral("Verify PFS image"), [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new PfsVerifyJob(p));
    });
    ctx.jobs.add(kinds::kExtract, QStringLiteral("Extract PFS image"), [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new PfsExtractJob(p));
    });
}

} // namespace fw::pfs
