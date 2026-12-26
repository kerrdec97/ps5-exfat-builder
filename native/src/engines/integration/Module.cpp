#include "engines/integration/Module.h"
#include "engines/integration/GameSources.h"
#include "engines/integration/GameRuntime.h"

#include "connect/ps5/Module.h"
#include "engines/integration/AmprFtp.h"
#include "engines/integration/ChildStage.h"
#include "engines/integration/OneShot.h"
#include "engines/integration/Smaller.h"
#include "core/FileUtil.h"
#include "engines/exfat/ExfatExtract.h"
#include "engines/exfat/ExfatReader.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/SourceStager.h"
#include "engines/general/Fingerprint.h"
#include "engines/general/Module.h"
#include "engines/integration/ImageCompare.h"
#include "engines/integration/ImageFeed.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/ZstdImage.h"
#include "engines/pfs/Module.h"
#include "engines/pfs/PfsJobs.h"
#include "engines/pfs/PfsReader.h"
#include "engines/pfs/PfsVerify.h"
#include "engines/ufs2/Module.h"
#include "engines/ufs2/Ufs2Reader.h"
#include "engines/ufs2/Ufs2Verify.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>
#include <mutex>

namespace fw::integration {

namespace {

// ---- image.convert ------------------------------------------------------------------

// The format of an image to read: a .zstd single file is an exFAT image
// (checked by its first sector in validate()).
QString formatOfFile(const QString& path) { return imageFormatByName(path); }

bool isPfsFormat(const QString& format) { return format == u"ffpfs" || format == u"ffpfsc"; }

// (ChildStage.h: a child job's progress as one stage of the conversion.)

QString engineOf(const QString& format)
{
    if (format == u"exfat")
        return QStringLiteral("image.exfat");
    if (format == u"ffpkg")
        return QStringLiteral("image.ffpkg");
    if (isPfsFormat(format))
        return QStringLiteral("image.pfs");
    return {};
}

// A plain ASCII name for an image packed into a PFS container (PFS names are
// ASCII): accents are dropped ("Yōtei" -> "Yotei"), other characters become
// '_'; a name with nothing usable left falls back to the title ID in it.
QString asciiInnerName(const QString& fileName)
{
    const QFileInfo fi(fileName);
    const QString ext = fi.suffix().toLower();
    const QString base = fi.completeBaseName();
    QString out;
    bool usable = false;
    for (const QChar c : base.normalized(QString::NormalizationForm_KD)) {
        if (c.category() == QChar::Mark_NonSpacing)
            continue;
        const char16_t u = c.unicode();
        if (u >= 0x20 && u < 0x7F && u != u'/' && u != u'\\') {
            out += c;
            usable |= c.isLetterOrNumber();
        } else if (!out.endsWith(u'_')) {
            out += u'_';
        }
    }
    out = out.trimmed();
    if (!usable) {
        static const QRegularExpression id(QStringLiteral("[A-Z]{4}[0-9]{5}"));
        const auto m = id.match(base.toUpper());
        out = m.hasMatch() ? m.captured(0) : QStringLiteral("image");
    }
    return ext.isEmpty() ? out : out + u'.' + ext;
}

// The lines of an extraction's warnings that say a name was changed for this
// drive (the extract jobs of the three engines and of the packed folders
// write them the same way).
QStringList renamedByTheDrive(const QStringList& warnings)
{
    QStringList out;
    for (const QString& w : warnings)
        if (w.startsWith(QStringLiteral("Renamed for this drive: ")) || w.endsWith(QStringLiteral(" more names were changed."))
            || w.endsWith(QStringLiteral(" more name was changed.")))
            out << w;
    return out;
}

// Converts an image to another format (legacy Convert tab). Methods:
//   direct — .exfat/.ffpkg -> .ffpfsc only: the image file itself is packed into
//            a compressed PFS container (legacy 3.5.3+ "no extraction"); no
//            temporary copy, free space is needed for the output only.
//   repack — an image of the target format is built from the source's files
//            (the only way for every other pair). They go straight from the
//            one image into the other (ImageFeed.h), each read once more while
//            the new image is verified; no temporary copy. What cannot be
//            handed over so (whyUnpackFirst()) is extracted to the job's temp
//            folder first and built from there.
// A container that holds an .exfat/.ffpkg file (a direct conversion) converts
// back by unpacking that file: to its own format as is, straight to where it
// goes; to another format its files are taken as above.
// An existing output is only replaced with replaceExisting, and only by the
// final rename of the finished image, after its verification (a cancel during
// that verification saves it unverified, as with verification turned off).
class ConvertJob final : public Job {
public:
    ConvertJob(QJsonObject p, const JobFactory* factory) : m_p(std::move(p)), m_factory(factory) {}
    QString kind() const override { return kConvertJob; }
    QString title() const override { return QFileInfo(image()).fileName(); }
    QString subtitle() const override
    {
        return QStringLiteral("Convert to .%1 → %2").arg(target(), QDir::toNativeSeparators(QFileInfo(output()).absolutePath()));
    }
    QStringList phases() const override
    {
        if (method() == u"direct")
            return {QStringLiteral("Scanning"), QStringLiteral("Packing"), QStringLiteral("Verifying")};
        // "repack": the build's own (run() declares others when it unpacks first).
        if (auto build = plainBuild())
            return build->phases();
        return {QStringLiteral("Extracting"), QStringLiteral("Building")};
    }
    // "direct": the PFS build reports on these phases itself (scanning one
    // file is quick).
    QList<double> phaseWeights() const override
    {
        if (method() == u"direct")
            return {0.02, 0.6, 0.38};
        auto build = plainBuild();
        return build ? build->phaseWeights() : QList<double>{1, 1};
    }
    // Without verification the direct build has no third phase.
    QList<double> phaseWeights(const SettingsValues& settings) const override
    {
        if (method() == u"direct" && !settings.boolean(general::keys::kVerifyAfterBuild))
            return {0.02, 0.98, 0};
        if (method() != u"direct")
            if (auto build = plainBuild())
                return build->phaseWeights(settings);
        return phaseWeights();
    }
    QJsonObject parameters() const override { return m_p; }
    QStringList busyPaths() const override
    {
        return {QDir::cleanPath(QFileInfo(image()).absoluteFilePath()), QDir::cleanPath(QFileInfo(output()).absoluteFilePath())};
    }

    Status validate(const SettingsValues&) const override
    {
        const QString from = formatOfFile(image());
        if (!QFileInfo(image()).isFile() || from.isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose an .exfat, .zstd, .ffpkg, .ffpfs or .ffpfsc image to convert."));
        if (isZstdImageName(image()))
            FW_TRY(checkZstdImage(image()));
        if (engineOf(target()).isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the format to convert to."));
        if (from == target())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The image is already in that format."));
        if (output().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose where to save the converted image."));
        // The output is named by its format exactly (a converted image is never a .zstd).
        if (QFileInfo(output()).suffix().toLower() != target())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The converted image must end in .%1.").arg(target()));
        if (QFileInfo(output()).absoluteFilePath() == QFileInfo(image()).absoluteFilePath())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The converted image cannot replace its source."));
        if (QFileInfo(output()).isDir())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The output must be a file name, not a folder."));
        if (QFileInfo::exists(output()) && !replaceExisting())
            return Error(ErrorCode::AlreadyExists, QStringLiteral("%1 already exists. Choose another name or allow replacing it.").arg(QFileInfo(output()).fileName()));
        const QString m = m_p.value(QStringLiteral("method")).toString();
        if (!m.isEmpty() && m != u"direct" && m != u"repack")
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Unknown conversion method \"%1\".").arg(m));
        if (m == u"direct" && !directPossible())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Only .exfat and .ffpkg images can be packed into an .ffpfsc as they are."));
        if (!m_factory || !m_factory->contains(engineOf(target()) + QStringLiteral(".build"))
            || (method() == u"repack" && !m_factory->contains(engineOf(from) + QStringLiteral(".extract"))))
            return Error(ErrorCode::Unsupported, QStringLiteral("Converting between these formats is not available in this build."));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        ctx.log.info(QStringLiteral("Converting %1 to .%2 (%3)")
                         .arg(QFileInfo(image()).fileName(), target(),
                              method() == u"direct" ? QStringLiteral("packing the image as it is") : QStringLiteral("repacking its files")));

        // An existing output keeps its name until the new image is finished
        // and has been verified: every path below writes "<output>.fw.part" and
        // replaces the old file only in its final rename (PartFile::commit), so
        // a failure, a cancel before the image is finished or a crash leaves
        // the previous image where it was.
        if (QFileInfo::exists(output()))
            ctx.log.info(QStringLiteral("The existing %1 is replaced once the new image is finished.").arg(QFileInfo(output()).fileName()));
        // As the queue declared them (a runner that declared none gets them here).
        ctx.progress->setPhases(phases(), phaseWeights(ctx.settings));
        auto result = convert(ctx);
        if (result.ok())
            result->details.insert(QStringLiteral("method"), method());
        return result;
    }

private:
    QString image() const { return m_p.value(QStringLiteral("image")).toString(); }
    QString target() const { return m_p.value(QStringLiteral("format")).toString().toLower(); }
    QString output() const { return m_p.value(QStringLiteral("output")).toString(); }
    bool replaceExisting() const { return m_p.value(QStringLiteral("replaceExisting")).toBool(false); }
    bool directPossible() const
    {
        const QString from = formatOfFile(image());
        return (from == u"exfat" || from == u"ffpkg") && target() == u"ffpfsc";
    }
    // "direct" by default where it is possible (legacy behaviour), else "repack".
    QString method() const
    {
        const QString m = m_p.value(QStringLiteral("method")).toString();
        if (m == u"repack")
            return m;
        return directPossible() ? QStringLiteral("direct") : QStringLiteral("repack");
    }

    // "repack": the job that builds the new image straight from this one's files.
    std::unique_ptr<Job> plainBuild() const
    {
        const QString kind = engineOf(target()) + QStringLiteral(".build");
        if (!m_factory || !m_factory->contains(kind))
            return nullptr;
        auto job = m_factory->create(kind, buildParams());
        return job.ok() ? std::move(job).value() : nullptr;
    }
    QJsonObject buildParams() const
    {
        QJsonObject p{{QStringLiteral("source"), image()}, {QStringLiteral("output"), output()}, {QStringLiteral("fromImage"), true}};
        if (isPfsFormat(target()))
            p.insert(QStringLiteral("format"), target());
        return p;
    }

    static bool verifyEnabled(const JobContext& ctx) { return ctx.settings.boolean(general::keys::kVerifyAfterBuild); }

    // `stage`: the child reports there (see ChildStage); without one, on this
    // job's own reporter, whose phases it then fills itself ("direct").
    Result<JobOutcome> runChild(JobContext& ctx, const QString& kind, const QJsonObject& params, ChildStage* stage = nullptr)
    {
        FW_TRY_ASSIGN(auto job, m_factory->create(kind, params));
        FW_TRY(job->validate(ctx.settings));
        if (!stage)
            return job->run(ctx);
        JobContext sub = ctx;
        sub.progress = stage->reporter();
        sub.progress->setPhases(job->phases(), job->phaseWeights(ctx.settings));
        auto result = job->run(sub);
        sub.progress->flush(); // its last progress, which the throttle may have held back
        return result;
    }

    // The build that writes output(): it may replace an existing file exactly
    // when this job may (the FFPKG and PFS builds take that as a parameter,
    // the exFAT build from its setting).
    // `asItIs`: the source is the tree of the image being converted, and the
    // new image must hold exactly that. The user's build settings that leave
    // files out, move the root or add files do not apply then: no search for
    // the game folder, no exclusions, no ampr_emu.index rebuilt, nothing deleted.
    Result<JobOutcome> runBuild(JobContext& ctx, const QString& kind, QJsonObject params, bool asItIs = false,
                                ChildStage* stage = nullptr)
    {
        params.insert(QStringLiteral("replaceExisting"), replaceExisting());
        QVariantMap overrides{{exfat::keys::kOverwriteExisting, replaceExisting()}};
        if (asItIs) {
            params.insert(QStringLiteral("findGameRoot"), false);
            overrides.insert(pfs::keys::kAmprIndex, QStringLiteral("off"));
            overrides.insert(exfat::keys::kAmprIndex, QStringLiteral("off"));
            overrides.insert(ufs2::keys::kAmprIndex, QStringLiteral("off"));
            overrides.insert(pfs::keys::kExcludes, QStringList());
            overrides.insert(pfs::keys::kDeleteSourceAfterConvert, false);
            overrides.insert(exfat::keys::kExcludePatterns, QStringList());
            overrides.insert(exfat::keys::kExcludeHidden, false);
            overrides.insert(exfat::keys::kDeleteSourceAfterVerify, false);
            overrides.insert(ufs2::keys::kDeleteSourceAfterBuild, false);
        }
        JobContext sub = ctx;
        sub.settings = ctx.settings.withOverrides(overrides);
        return runChild(sub, kind, params, stage);
    }

    Result<JobOutcome> convert(JobContext& ctx)
    {
        if (method() == u"direct") {
            const QString inner = asciiInnerName(QFileInfo(image()).fileName());
            QJsonObject build{{QStringLiteral("source"), image()},
                              {QStringLiteral("output"), output()},
                              {QStringLiteral("format"), QStringLiteral("ffpfsc")},
                              {QStringLiteral("innerName"), inner}};
            FW_TRY_ASSIGN(JobOutcome built, runBuild(ctx, QStringLiteral("image.pfs.build"), build));
            built.details.insert(QStringLiteral("convertedFrom"), image());
            built.details.insert(QStringLiteral("innerName"), inner);
            if (built.verification != Verification::Failed)
                built.summary = QStringLiteral("Packed %1 into %2. %3").arg(QFileInfo(image()).fileName(), QFileInfo(output()).fileName(), built.summary);
            return built;
        }

        const QString from = formatOfFile(image());
        QString wrapped;
        if (isPfsFormat(from)) {
            // A container holding an .exfat/.ffpkg file (a direct conversion).
            auto sum = pfs::inspectImage(image());
            if (sum.ok() && !sum->nested && !sum->singleFile.isEmpty()) {
                const QString inner = QString::fromLatin1(sum->singleFile);
                const QString innerFormat = formatOfFile(inner);
                if (innerFormat == target())
                    return unwrap(ctx, inner);
                if (innerFormat == u"exfat" || innerFormat == u"ffpkg")
                    wrapped = inner;
            }
        }

        // The new image is built from this one's files as they are read.
        QStringList warnings;
        FW_TRY_ASSIGN(const QString why, whyUnpackFirst(ctx, warnings));
        if (why.isEmpty()) {
            FW_TRY_ASSIGN(JobOutcome built, runBuild(ctx, engineOf(target()) + QStringLiteral(".build"), buildParams(), true));
            built.warnings = warnings + built.warnings;
            return converted(std::move(built));
        }
        ctx.log.info(QStringLiteral("The files of %1 are unpacked to the temporary folder first: %2.")
                         .arg(QFileInfo(image()).fileName(), why.endsWith(u'.') ? why.chopped(1) : why));
        // Each with its own read-back, the two take about as long as each other.
        ctx.progress->setPhases({QStringLiteral("Extracting"), QStringLiteral("Building")}, {1, 1});
        if (!wrapped.isEmpty())
            return convertWrapped(ctx, wrapped, formatOfFile(wrapped));
        return repack(ctx, image(), from, QDir(ctx.tempDir).filePath(QStringLiteral("converted")));
    }

    JobOutcome converted(JobOutcome built) const
    {
        built.details.insert(QStringLiteral("convertedFrom"), image());
        if (built.verification != Verification::Failed)
            built.summary = QStringLiteral("Converted to %1. %2").arg(QFileInfo(output()).fileName(), built.summary);
        return built;
    }

    // "" when the new image can be built straight from this one, with what
    // reading it said as `warnings`; else why its files are extracted first.
    // An image that cannot be read or is damaged goes that way too: the
    // extraction undoes an interrupted edit, or says what is wrong with it.
    Result<QString> whyUnpackFirst(JobContext& ctx, QStringList& warnings) const
    {
        QString settingsSay;
        if (isPfsFormat(target())) {
            const auto format = target() == u"ffpfs" ? pfs::OutputFormat::FolderImage : pfs::OutputFormat::Container;
            settingsSay = pfs::archiveStreamProblem(format, pfs::buildOptionsFrom(ctx.settings, 0), true);
        }
        // A PFS image is looked at in any case: see below.
        const bool pfsSource = isPfsFormat(formatOfFile(image()));
        if (!settingsSay.isEmpty() && !pfsSource)
            return settingsSay;
        auto tree = openFileTree(image(), ctx.token);
        if (ctx.token.isCancelled())
            return Error::cancelled();
        if (!tree.ok())
            return settingsSay.isEmpty() ? tree.error().message : settingsSay;
        // The extraction of an exFAT or FFPKG image refuses a damaged one. That
        // of a PFS image saves what is there and says what is missing, which is
        // right for a rescue and wrong here: the bytes behind the cut come out
        // as zeros, and the new image would verify against them.
        if (pfsSource)
            FW_TRY(tree.value()->requireIntact());
        if (!settingsSay.isEmpty())
            return settingsSay;
        warnings = tree.value()->warnings();
        return imageFeedProblem(*tree.value());
    }

    // Extract `source` (format `from`) to `stage`, build the target from it.
    // The extraction takes Extracting from `extractFrom` on (the first part
    // of it went to unpacking a container), the build takes Building.
    Result<JobOutcome> repack(JobContext& ctx, const QString& source, const QString& from, const QString& stage,
                              double extractFrom = 0.0, bool unwrapped = false)
    {
        QJsonObject ex{{QStringLiteral("image"), source}, {QStringLiteral("output"), stage}};
        if (isPfsFormat(from))
            ex.insert(QStringLiteral("deep"), true);
        // The same container must not convert with one build setting and
        // fail with another: what the short way only says about the image
        // inside (see FileTree), this way only says too.
        if (unwrapped)
            ex.insert(QStringLiteral("unwrapped"), true);
        ChildStage extracting(ctx.progress, 0, extractFrom, 1.0);
        FW_TRY_ASSIGN(JobOutcome extracted, runChild(ctx, engineOf(from) + QStringLiteral(".extract"), ex, &extracting));
        // The extraction keeps its files when its own check is cancelled, but
        // for a conversion that is only half the work: the cancel stands.
        if (ctx.token.isCancelled())
            return Error::cancelled();
        if (extracted.verification == Verification::Failed)
            return Error(ErrorCode::VerificationFailed, QStringLiteral("The source image could not be read back correctly. %1").arg(extracted.verificationDetail));
        // The new image must hold the image's own names. Where this drive
        // could not keep one (two names that differ only in case on Windows
        // and macOS, a name the system does not allow), the extraction gave
        // the file another name: building from that would give a "Verified"
        // image in which the game does not find its file.
        if (const QStringList renamed = renamedByTheDrive(extracted.warnings); !renamed.isEmpty()) {
            for (const QString& line : renamed)
                ctx.log.error(line);
            QString what = QStringLiteral("%1 holds file names this computer's drive cannot keep, for example names that differ only in "
                                          "upper/lower case (%2). Repacking the files here would rename them, so nothing was written.")
                               .arg(QFileInfo(image()).fileName(), renamed.first().section(QStringLiteral(": "), 1));
            if (target() == u"exfat")
                what += QStringLiteral(" An exFAT image cannot hold two names that differ only in upper/lower case at all: keep this "
                                       "game in the format it has.");
            else if (directPossible())
                what += QStringLiteral(" Choose the method that packs the image as it is: it does not unpack the files.");
            else
                what += QStringLiteral(" Convert it on Linux, or with the temporary folder on a drive that tells upper and lower "
                                       "case apart.");
            return Error(ErrorCode::Unsupported, what);
        }

        QJsonObject build{{QStringLiteral("source"), stage}, {QStringLiteral("output"), output()}};
        if (isPfsFormat(target()))
            build.insert(QStringLiteral("format"), target());
        ChildStage building(ctx.progress, 1);
        FW_TRY_ASSIGN(JobOutcome built, runBuild(ctx, engineOf(target()) + QStringLiteral(".build"), build, true, &building));
        built.warnings = extracted.warnings + built.warnings;
        return converted(std::move(built));
    }

    // The image inside a container, unpacked and then taken apart.
    Result<JobOutcome> convertWrapped(JobContext& ctx, const QString& inner, const QString& innerFormat)
    {
        ctx.log.info(QStringLiteral("%1 holds the image %2; unpacking it first.").arg(QFileInfo(image()).fileName(), inner));
        const QString unpacked = QDir(ctx.tempDir).filePath(QStringLiteral("unpacked"));
        // The first half of Extracting; the other is taking the image apart.
        ChildStage unpacking(ctx.progress, 0, 0.0, 0.5);
        FW_TRY_ASSIGN(JobOutcome ex, runChild(ctx, QStringLiteral("image.pfs.extract"),
                                              {{QStringLiteral("image"), image()}, {QStringLiteral("output"), unpacked}, {QStringLiteral("deep"), false}},
                                              &unpacking));
        if (ctx.token.isCancelled())
            return Error::cancelled();
        const QString innerPath = QDir(unpacked).filePath(inner);
        if (!QFileInfo(innerPath).isFile())
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 was not found inside %2.").arg(inner, QFileInfo(image()).fileName()));
        auto built = repack(ctx, innerPath, innerFormat, QDir(ctx.tempDir).filePath(QStringLiteral("converted")), 0.5, true);
        if (built.ok())
            built->warnings = ex.warnings + built->warnings;
        return built;
    }

    // The image inside a container is the result: unpacked to
    // "<output>.fw.part" on the output's own drive, checked there, and given
    // its name (or put in place of an existing output) only after that.
    Result<JobOutcome> unwrap(JobContext& ctx, const QString& inner)
    {
        ctx.log.info(QStringLiteral("%1 holds the image %2, which is unpacked as it is.").arg(QFileInfo(image()).fileName(), inner));
        const bool verify = verifyEnabled(ctx);
        ctx.progress->setPhases({QStringLiteral("Extracting"), QStringLiteral("Verifying")}, verify ? QList<double>{0.65, 0.35} : QList<double>{1, 0});
        ctx.progress->beginPhase(0, 0);
        ctx.progress->setCurrentItem(inner);

        auto file = std::make_shared<pfs::FileByteSource>(image());
        FW_TRY(file->open());
        FW_TRY_ASSIGN(const std::unique_ptr<pfs::PfsImage> container, pfs::PfsImage::open(file));
        if (const QString cut = container->cutOffProblem(); !cut.isEmpty())
            return Error(ErrorCode::CorruptData, cut);
        const pfs::PfsEntry* entry = container->findFile(inner.toLatin1());
        if (!entry)
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 was not found inside %2.").arg(inner, QFileInfo(image()).fileName()));
        const pfs::Inode& inode = container->inodes()[entry->inode];
        const qint64 size = inode.logicalSize();

        const QString outDir = QFileInfo(output()).absolutePath();
        if (!QDir().mkpath(outDir))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(QDir::toNativeSeparators(outDir)));
        if (tooLargeForDrive(outDir, size))
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The image is %1 large, and the destination drive uses FAT32, which cannot store files of 4 GB "
                                        "or more. Save it on an NTFS or exFAT drive.")
                             .arg(formatBytes(size)));
        // PartFile never picks a name that is taken, and the file is opened
        // with NewOnly: nothing is written over.
        PartFile part(output());
        // Up to 5.4 the image was copied into the working file under that
        // file's own working name: what an interrupted copy left there goes
        // before the free-space check, which must count its space as free.
        if (const QString copyLeft = PartFile::partPathFor(part.partPath()); QFileInfo::exists(copyLeft))
            QFile::remove(copyLeft);
        FW_TRY(ensureFreeSpace(outDir, size, general::freeSpaceMarginBytes(ctx.settings)));
        ctx.progress->beginPhase(0, size, 1);
        ctx.progress->setCurrentItem(inner);
        container->setDecodeThreads(pfs::threadsFrom(ctx.settings));
        {
            QFile f(toLongPath(part.partPath()));
            const auto failed = [&](const QString& what) {
                return Error(ErrorCode::IoError, what.arg(QDir::toNativeSeparators(output())), f.errorString());
            };
            if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly | QIODevice::Unbuffered))
                return failed(QStringLiteral("Could not create %1."));
            FW_TRY(container->readFile(inode, [&](const char* data, qint64 len) -> Status {
                if (f.write(data, len) != len)
                    return fileError(QStringLiteral("Could not write %1.").arg(QDir::toNativeSeparators(output())), f);
                ctx.progress->advance(len);
                return success();
            }, ctx.token));
            if (f.size() != size)
                return failed(QStringLiteral("Could not write all of %1."));
            // On the drive, not only in the system's cache, before it replaces
            // anything: a power cut after the final rename cannot leave a
            // damaged image in place of a good one.
            FW_TRY(flushToDisk(f, QFileInfo(output()).fileName()));
        }
        ctx.progress->advanceFiles(1);
        // A cancel while the image was saved (the flush cannot be cut short)
        // comes before its verification: the image is not finished, and an
        // existing output stays as it was (the .part goes with `part`).
        if (ctx.token.isCancelled())
            return Error::cancelled();
        JobOutcome checked;
        if (verify) {
            ChildStage checking(ctx.progress, 1);
            // "unwrapped": the image comes out as it was put in, and what is
            // odd about it but loses nothing that it lists is only mentioned.
            auto result = runChild(ctx, engineOf(target()) + QStringLiteral(".verify"),
                                   {{QStringLiteral("image"), part.partPath()}, {QStringLiteral("unwrapped"), true}}, &checking);
            if (!result.ok() && ctx.token.keepFinishedWork()) {
                // Cancel while the finished image is checked (GitHub #97): it
                // is saved as with verification turned off, and not called
                // verified (not when the app is closing: the cancel then stands).
                checked.verification = Verification::Skipped;
                checked.verificationDetail = QStringLiteral("Verification was cancelled, so the image is not verified.");
                checked.details.insert(QStringLiteral("verificationCancelled"), true);
                ctx.log.warn(checked.verificationDetail);
            } else {
                FW_TRY_ASSIGN(checked, std::move(result));
                if (checked.verification == Verification::Failed) {
                    checked.summary = QStringLiteral("The image inside %1 did not verify; nothing was written.").arg(QFileInfo(image()).fileName());
                    return checked; // the .part is removed; an existing output stays
                }
            }
        } else {
            checked.verification = Verification::Skipped;
            checked.verificationDetail = QStringLiteral("Verification is turned off in Settings.");
        }
        FW_TRY(commitOrKeep(part, replaceExisting(),
                            checked.verification == Verification::Passed ? QStringLiteral("The image was unpacked and verified")
                                                                         : QStringLiteral("The image was unpacked")));
        JobOutcome out = checked;
        out.outputs = {output()};
        out.warnings = container->warnings() + checked.warnings;
        out.details.insert(QStringLiteral("convertedFrom"), image());
        out.summary = QStringLiteral("Unpacked %1 from %2.").arg(QFileInfo(output()).fileName(), QFileInfo(image()).fileName());
        if (!checked.summary.isEmpty())
            out.summary += u' ' + checked.summary;
        general::writeFingerprintAfterBuild(output(), ctx, out);
        return out;
    }

    QJsonObject m_p;
    const JobFactory* m_factory;
};

// ---- image.compare ------------------------------------------------------------------

class CompareJob final : public Job {
public:
    explicit CompareJob(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return kCompareJob; }
    QString title() const override
    {
        return QStringLiteral("%1 ↔ %2").arg(QFileInfo(a()).fileName(), QFileInfo(b()).fileName());
    }
    QString subtitle() const override
    {
        return depth() == CompareDepth::Full ? QStringLiteral("Compare names, sizes and contents")
                                             : QStringLiteral("Compare names and sizes");
    }
    QStringList phases() const override
    {
        return {QStringLiteral("Reading A"), QStringLiteral("Reading B"), QStringLiteral("Comparing")};
    }
    QList<double> phaseWeights() const override
    {
        return depth() == CompareDepth::Full ? QList<double>{1, 1, 18} : QList<double>{1, 1, 1};
    }
    QJsonObject parameters() const override { return m_p; }
    QStringList busyPaths() const override
    {
        QStringList out;
        for (const QString& p : {a(), b()})
            if (!p.isEmpty())
                out << QDir::cleanPath(QFileInfo(p).absoluteFilePath());
        return out;
    }

    Status validate(const SettingsValues&) const override
    {
        if (a().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the image to compare (A)."));
        if (b().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the image or folder to compare it with (B)."));
        for (const QString& p : {a(), b()}) {
            const QFileInfo fi(p);
            if (!fi.exists())
                return Error(ErrorCode::NotFound, QStringLiteral("%1 does not exist.").arg(QDir::toNativeSeparators(p)));
            if (!fi.isDir() && !isTreeImage(p))
                return Error(ErrorCode::InvalidArgument,
                             QStringLiteral("%1 is not an .exfat, .zstd, .ffpkg, .ffpfs or .ffpfsc image or a folder.").arg(QDir::toNativeSeparators(p)));
            if (!fi.isDir() && isZstdImageName(p))
                FW_TRY(checkZstdImage(p));
        }
        if (QDir::cleanPath(QFileInfo(a()).absoluteFilePath()) == QDir::cleanPath(QFileInfo(b()).absoluteFilePath()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose two different images (or an image and a folder)."));
        const QString d = m_p.value(QStringLiteral("depth")).toString();
        if (!d.isEmpty() && d != u"full" && d != u"structure")
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Unknown comparison depth \"%1\".").arg(d));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        const CompareDepth dep = depth();
        ctx.log.info(QStringLiteral("Comparing %1 (A) with %2 (B), %3")
                         .arg(QDir::toNativeSeparators(a()), QDir::toNativeSeparators(b()),
                              dep == CompareDepth::Full ? QStringLiteral("names, sizes and contents") : QStringLiteral("names and sizes")));
        ctx.progress->beginPhase(0, 0);
        ctx.progress->setCurrentItem(QFileInfo(a()).fileName());
        FW_TRY_ASSIGN(auto treeA, openFileTree(a(), ctx.token));
        ctx.log.info(QStringLiteral("A: %1").arg(treeLine(*treeA)));
        ctx.progress->beginPhase(1, 0);
        ctx.progress->setCurrentItem(QFileInfo(b()).fileName());
        FW_TRY_ASSIGN(auto treeB, openFileTree(b(), ctx.token));
        ctx.log.info(QStringLiteral("B: %1").arg(treeLine(*treeB)));

        CompareOptions opt;
        opt.depth = dep;
        opt.threads = general::readersAtOnce(ctx.settings, {a(), b()});
        FW_TRY_ASSIGN(CompareReport rep, compareTrees(*treeA, *treeB, opt, ctx.token, ctx.progress, 2));

        JobOutcome out;
        out.verification = Verification::NotRun; // a comparison is a report, not a build check
        out.summary = rep.summary();
        for (const QString& w : treeA->warnings())
            out.warnings << QStringLiteral("A: %1").arg(w);
        for (const QString& w : treeB->warnings())
            out.warnings << QStringLiteral("B: %1").arg(w);
        out.warnings << rep.warnings;
        out.details = rep.toJson();
        ctx.log.info(out.summary);
        int logged = 0;
        const auto logSome = [&](const QString& line) {
            if (logged++ < 20)
                ctx.log.info(line);
        };
        for (const QString& p : rep.missing)
            logSome(QStringLiteral("Only in A: %1").arg(p));
        for (const QString& p : rep.missingDirs)
            logSome(QStringLiteral("Folder only in A: %1").arg(p));
        for (const QString& p : rep.extra)
            logSome(QStringLiteral("Only in B: %1").arg(p));
        for (const QString& p : rep.extraDirs)
            logSome(QStringLiteral("Folder only in B: %1").arg(p));
        for (const SizeDifference& d : rep.sizeDifferent)
            logSome(QStringLiteral("Different size: %1 (A %2 bytes, B %3 bytes)").arg(d.path, formatCount(d.a), formatCount(d.b)));
        for (const ContentDifference& d : rep.contentDifferent)
            logSome(QStringLiteral("Different content: %1 (first difference at byte %2)").arg(d.path, formatCount(d.offset)));
        for (const UnreadableFile& u : rep.unreadable)
            logSome(QStringLiteral("Could not read %1: %2").arg(u.path, u.message));
        // The lists are capped; the count of all differences is not.
        if (const qint64 more = std::max<qint64>(rep.differenceCount(), logged) - 20; logged > 20 && more > 0)
            ctx.log.info(QStringLiteral("… %1 more difference%2 (see the job's result).")
                             .arg(formatCount(more), more == 1 ? QString() : QStringLiteral("s")));
        return out;
    }

private:
    // "exFAT image, 1 file, 12 folders, 48.2 GB"
    static QString treeLine(const FileTree& t)
    {
        return QStringLiteral("%1, %2 file%3, %4 folder%5, %6")
            .arg(t.describe(), formatCount(t.fileCount()), t.fileCount() == 1 ? QString() : QStringLiteral("s"),
                 formatCount(t.dirCount()), t.dirCount() == 1 ? QString() : QStringLiteral("s"), formatBytes(t.totalBytes()));
    }
    QString a() const { return m_p.value(QStringLiteral("a")).toString(); }
    QString b() const { return m_p.value(QStringLiteral("b")).toString(); }
    CompareDepth depth() const
    {
        return m_p.value(QStringLiteral("depth")).toString() == u"structure" ? CompareDepth::Structure : CompareDepth::Full;
    }
    QJsonObject m_p;
};

// The jobs whose verified image is uploaded. A packed folder (ampr.pack) is
// not an image and is never uploaded automatically.
const QStringList& buildKinds()
{
    static const QStringList k = {QStringLiteral("image.exfat.build"), QStringLiteral("image.ffpkg.build"),
                                  QStringLiteral("image.pfs.build"), kZstdBuildJob, kConvertJob};
    return k;
}

} // namespace

// ---- post-build upload -------------------------------------------------------------

PostBuildActions::PostBuildActions(JobQueue& queue, SettingsStore& settings, QObject* parent)
    : QObject(parent), m_queue(queue), m_settings(settings)
{
    connect(&m_queue, &JobQueue::jobFinished, this, &PostBuildActions::onFinished);
}

void PostBuildActions::onFinished(const QString& id)
{
    const auto rec = m_queue.record(id);
    if (!rec || rec->state != JobState::Succeeded || !rec->outcome || !buildKinds().contains(rec->kind))
        return;
    const bool enabled = rec->overrides.contains(keys::kAutoUpload) ? rec->overrides.value(keys::kAutoUpload).toBool()
                                                                    : m_settings.value(keys::kAutoUpload).toBool();
    if (!enabled)
        return;
    Log log(QStringLiteral("integration"), id);
    if (rec->outcome->verification != Verification::Passed) {
        log.warn(QStringLiteral("Not uploading to the PS5: the image was not verified."));
        return;
    }
    QJsonArray files;
    for (const QString& out : rec->outcome->outputs)
        if (QFileInfo(out).isFile())
            files.append(out);
    if (files.isEmpty())
        return;
    auto up = m_queue.enqueue(ps5::jobkinds::kUpload, QJsonObject{{QStringLiteral("sources"), files}});
    if (up.ok()) {
        log.info(QStringLiteral("Queued the upload of %1 to the PS5.").arg(QFileInfo(files.first().toString()).fileName()));
        emit uploadQueued(id, up.value());
    } else {
        log.warn(QStringLiteral("Could not queue the PS5 upload: %1").arg(up.error().message));
    }
}

void registerModule(ModuleContext& ctx)
{
    // FPKG builds from images and packed folders stage only what the package keeps.
    registerFpkgGameStager();
    registerImageLister(); // conversions build from the files of another image
    registerPackedGameReader();
    registerGameJobs(ctx);

    const JobFactory* factory = &ctx.jobs;
    ctx.jobs.add(kConvertJob, QStringLiteral("Convert image"),
                 [factory](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
                     return std::unique_ptr<Job>(new ConvertJob(p, factory));
                 });
    ctx.jobs.add(kCompareJob, QStringLiteral("Compare images"), [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new CompareJob(p));
    });

    SettingDef d;
    d.key = keys::kAutoUpload;
    d.section = QStringLiteral("PS5 connection");
    d.group = QStringLiteral("After building");
    d.label = QStringLiteral("Upload new images to the PS5");
    d.description = QStringLiteral("After an image is built and verified, queue its upload to the console's games folder over FTP. Unverified images are never uploaded.");
    d.type = SettingType::Bool;
    d.defaultValue = false;
    d.perJob = true;
    d.order = 90;
    ctx.settings.add(d);
    ctx.settings.addLegacyKey(QStringLiteral("adv_auto_upload"), keys::kAutoUpload);

    registerAmprFtpJob(ctx);
    registerSmallerJob(ctx);
    registerRuntimeJob(ctx);
    registerOneShotJob(ctx);
}

} // namespace fw::integration
