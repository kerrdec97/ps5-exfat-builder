#include "engines/integration/Smaller.h"

#include "core/FileUtil.h"
#include "engines/ampr/GameFiles.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/Jobs.h"
#include "engines/fpkg/ParamJson.h"
#include "engines/fpkg/SourceStager.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/general/Module.h"
#include "engines/integration/ChildStage.h"
#include "engines/integration/GameSources.h"
#include "engines/integration/ZstdImage.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QRandomGenerator>
#include <QSet>

#include <algorithm>
#include <map>

namespace fw::integration {

namespace {

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

const QStringList& targetFormats()
{
    static const QStringList f = {QStringLiteral("exfat"), QStringLiteral("ffpkg"), QStringLiteral("ffpfs"),
                                  QStringLiteral("ffpfsc"), QStringLiteral("pkg")};
    return f;
}

bool isPfs(const QString& format) { return format == u"ffpfs" || format == u"ffpfsc"; }

QString buildKindOf(const QString& format)
{
    if (format == u"exfat")
        return QStringLiteral("image.exfat.build");
    if (format == u"ffpkg")
        return QStringLiteral("image.ffpkg.build");
    if (isPfs(format))
        return QStringLiteral("image.pfs.build");
    if (format == u"pkg")
        return fpkg::kJobBuild;
    return {};
}

// img_extract writes a tree that is usually larger than the package (its
// files are Kraken-compressed): the FPKG engine reserves twice its size.
constexpr qint64 kPackageTreeFactor = 2;

bool keeps(const QStringList& keep, const QString& code)
{
    return keep.contains(code, Qt::CaseInsensitive);
}

QStringList languageNames(const QStringList& codes)
{
    QStringList out;
    for (const QString& c : codes)
        out << tools::languageName(c);
    return out;
}

// What the scan of the game says about the plan, before anything is written
// (and again on the extracted copy, the first look into a package).
Status checkPlan(const tools::LanguageScan& scan, const QStringList& keep, const QString& target, const QString& sourceName,
                 bool packed)
{
    const QStringList codes = scan.codes();
    if (!codes.isEmpty() && std::none_of(codes.begin(), codes.end(), [&](const QString& c) { return keeps(keep, c); }))
        return Error(ErrorCode::InvalidArgument,
                     QStringLiteral("None of the languages to keep is in %1. It has: %2.")
                         .arg(sourceName, languageNames(codes).join(QStringLiteral(", "))));
    const bool removesSomething = std::any_of(scan.items.begin(), scan.items.end(),
                                              [&](const tools::LanguageItem& i) { return !keeps(keep, i.code); });
    if (!removesSomething && !smallerFormatCompresses(target))
        return Error(ErrorCode::InvalidArgument,
                     QStringLiteral("Nothing would make %1 smaller: %2, and .%3 has no compression.")
                         .arg(sourceName,
                              packed ? QStringLiteral("its files are in packs, whose languages cannot be removed")
                              : scan.items.empty() ? QStringLiteral("it has no separate language files")
                                                   : QStringLiteral("it holds only the languages you keep"),
                              target));
    return success();
}

// Removes a work folder of the job's own (and what is in it) when it goes.
struct WorkFolder {
    QString path, parent;
    ~WorkFolder()
    {
        if (!path.isEmpty())
            (void)removeTreeSafely(path, parent);
    }
};

// The size and file count of a folder on disk.
std::pair<qint64, qint64> folderSize(const QString& dir, const CancellationToken& token)
{
    qint64 bytes = 0, files = 0;
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        bytes += it.fileInfo().size();
        if (++files % 100 == 0 && !token.checkpoint())
            break;
    }
    return {bytes, files};
}

class SmallerJob final : public Job {
public:
    SmallerJob(QJsonObject p, const JobFactory* factory) : m_p(std::move(p)), m_factory(factory) {}
    QString kind() const override { return kSmallerJob; }
    QString title() const override { return QFileInfo(source()).fileName(); }
    QString subtitle() const override
    {
        return QStringLiteral("Make smaller (.%1) → %2").arg(target(), native(outputDir()));
    }
    QStringList phases() const override
    {
        return {QStringLiteral("Extracting"), QStringLiteral("Removing languages"), QStringLiteral("Building")};
    }
    // The extraction and the build each read or write the whole game (with
    // their own checks); the languages are a part of it, written once to the
    // ZIP and read back.
    QList<double> phaseWeights() const override { return {1, 0.3, 1.2}; }
    QJsonObject parameters() const override { return m_p; }
    QStringList busyPaths() const override
    {
        return {QDir::cleanPath(QFileInfo(source()).absoluteFilePath()), QDir::cleanPath(QFileInfo(output()).absoluteFilePath())};
    }

    Status validate(const SettingsValues& settings) const override
    {
        const QFileInfo src(source());
        if (source().isEmpty() || !src.exists())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose the image, package or game folder to make smaller."));
        const QString from = smallerSourceFormat(source());
        if (from.isEmpty()) {
            if (isZstdImageName(source()))
                return Error(ErrorCode::Unsupported,
                             QStringLiteral("A .zstd image keeps the game's files in zstd packs, so its languages cannot be "
                                            "removed. Extract it with its packs unpacked, then make the folder smaller."));
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("Choose a .pkg, .exfat, .ffpkg, .ffpfs or .ffpfsc file, or a game folder."));
        }
        const QString f = m_p.value(QStringLiteral("format")).toString().toLower();
        if (from != u"folder" && !f.isEmpty() && f != from)
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("Make smaller keeps the format of the file. Use Convert to change it."));
        if (!targetFormats().contains(target()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the format to build: .exfat, .ffpkg, .ffpfs, .ffpfsc or .pkg."));
        if (keep().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose at least one language to keep."));
        if (m_p.contains(QStringLiteral("level")) && smallerFormatCompresses(target())) {
            const int lo = target() == u"pkg" ? 0 : 1;
            if (level() < lo || level() > 9)
                return Error(ErrorCode::InvalidArgument, QStringLiteral("The compression level must be %1 to 9.").arg(lo));
        }
        if (output().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose where to save the smaller copy."));
        const QString out = QFileInfo(output()).absoluteFilePath();
        if (from == u"folder" && isSameOrInside(out, src.absoluteFilePath()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The output cannot be inside the game folder."));
        if (target() == u"pkg") {
            if (QFileInfo(out).exists() && !QFileInfo(out).isDir())
                return Error(ErrorCode::InvalidArgument,
                             QStringLiteral("Choose a folder for the package: the publishing tool names the file."));
            // The user's own Sony Publishing Tools extract and build the package.
            const fpkg::FpkgSettings s = fpkg::FpkgSettings::from(settings);
            const fpkg::PubToolchain tc = fpkg::locatePublisher(s.pubToolsPath, s.wineExecutable);
            if (!tc.ok())
                return Error(ErrorCode::DependencyMissing, tc.problems.join(u' '));
        } else {
            if (QFileInfo(out).suffix().toLower() != target())
                return Error(ErrorCode::InvalidArgument, QStringLiteral("The smaller image must end in .%1.").arg(target()));
            if (isSameOrInside(out, src.absoluteFilePath())) // also in other letters, where the drive ignores case
                return Error(ErrorCode::InvalidArgument, QStringLiteral("The smaller image cannot replace its source."));
            if (QFileInfo(out).isDir())
                return Error(ErrorCode::InvalidArgument, QStringLiteral("The output must be a file name, not a folder."));
            if (QFileInfo::exists(out) && !replaceExisting())
                return Error(ErrorCode::AlreadyExists,
                             QStringLiteral("%1 already exists. Choose another name or allow replacing it.").arg(QFileInfo(out).fileName()));
        }
        const QString extractKind = from == u"pkg" ? fpkg::kJobExtract : kGameExtractJob;
        if (!m_factory || !m_factory->contains(extractKind) || !m_factory->contains(buildKindOf(target())))
            return Error(ErrorCode::Unsupported, QStringLiteral("Making this kind of file smaller is not available in this build."));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        ctx.progress->setPhases(phases(), phaseWeights());
        ctx.progress->beginPhase(0, 0);
        ctx.progress->setCurrentItem(QFileInfo(source()).fileName());
        const QString name = QFileInfo(source()).fileName();
        const QString to = target();
        ctx.log.info(QStringLiteral("Making %1 smaller as .%2, keeping %3%4")
                         .arg(name, to, languageNames(keep()).join(QStringLiteral(", ")),
                              smallerFormatCompresses(to) ? QStringLiteral(", compression level %1").arg(level()) : QString()));

        // 1. A look inside (no file is read), the plan's checks and the room it needs.
        FW_TRY_ASSIGN(const SmallerScan pre, scanForSmaller(source(), ctx.token));
        if (pre.contentKnown) {
            FW_TRY(checkPlan(pre.languages, keep(), to, name, pre.packed));
            ctx.log.info(QStringLiteral("%1 holds %2 in %3 file(s); the languages not kept hold %4.")
                             .arg(name, formatBytes(pre.contentBytes), formatCount(pre.contentFiles),
                                  formatBytes(pre.bytesToRemove(keep()))));
        }
        const SmallerEstimate est = estimateSmaller(pre, keep(), to, outputDir(), ctx.tempDir, keepBackup());
        const qint64 margin = general::freeSpaceMarginBytes(ctx.settings);
        for (const SpaceNeed& d : est.drives) {
            ctx.log.info(QStringLiteral("Needs about %1 free on %2.").arg(formatBytes(d.bytes), native(d.drive.isEmpty() ? d.path : d.drive)));
            // The temp drive's remedy is another temporary folder (Settings › Storage).
            FW_TRY(d.path == ctx.tempDir ? ensureFreeTempSpace(d.path, d.bytes, margin) : ensureFreeSpace(d.path, d.bytes, margin));
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        // 2. The game's files into the temp folder (the source is only read).
        const QString stage = QDir(ctx.tempDir).filePath(QStringLiteral("game"));
        JobOutcome extracted;
        {
            ChildStage extracting(ctx.progress, 0);
            if (pre.format == u"pkg") {
                FW_TRY_ASSIGN(extracted, runChild(ctx, ctx.settings, fpkg::kJobExtract,
                                                  {{QStringLiteral("package"), source()}, {QStringLiteral("destination"), stage}},
                                                  &extracting));
            } else {
                // Packs stay packs: the rebuilt game is packed as the source is.
                FW_TRY_ASSIGN(extracted, runChild(ctx, ctx.settings, kGameExtractJob,
                                                  {{QStringLiteral("source"), source()},
                                                   {QStringLiteral("output"), stage},
                                                   {QStringLiteral("unpackPacks"), false}},
                                                  &extracting));
            }
        }
        // An extraction keeps its files when its own check is cancelled; here
        // that is only the first step: the cancel stands.
        if (ctx.token.isCancelled())
            return Error::cancelled();
        if (extracted.verification == Verification::Failed)
            return Error(ErrorCode::VerificationFailed,
                         QStringLiteral("%1 could not be read back correctly. %2").arg(name, extracted.verificationDetail));
        QString root = fpkg::findAppRoot(stage, 3);
        if (root.isEmpty())
            root = tools::isGameRoot(stage) ? stage : QString();
        if (root.isEmpty())
            return Error(ErrorCode::CorruptData, QStringLiteral("No game was found in %1 (no sce_sys folder).").arg(name));

        // 3. The languages that are not kept leave the copy (backed up first).
        ChildStage stripping(ctx.progress, 1);
        FW_TRY_ASSIGN(const tools::LanguageScan scan, tools::scanLanguages(root, ctx.token));
        FW_TRY(checkPlan(scan, keep(), to, name, pre.packed));
        QStringList remove;
        qint64 removeBytes = 0;
        for (const tools::LanguageItem& i : scan.items)
            if (!keeps(keep(), i.code)) {
                remove << i.relativePath;
                removeBytes += i.bytes;
            }
        WorkFolder work;
        tools::StripResult stripped;
        QStringList warnings = extracted.warnings;
        if (remove.isEmpty()) {
            ctx.log.info(QStringLiteral("No language files to remove; the game is built again at the chosen compression level."));
        } else {
            ctx.log.info(QStringLiteral("Removing %1 language item(s), %2: %3")
                             .arg(remove.size())
                             .arg(formatBytes(removeBytes), remove.mid(0, 20).join(QStringLiteral(", "))));
            tools::StripPlan plan;
            plan.gameRoot = root;
            plan.remove = remove;
            plan.freeSpaceMarginBytes = margin;
            if (keepBackup()) {
                // Next to the output under a working name, so a failure or a
                // cancel leaves no ZIP behind; it takes its own name at the end.
                const QString dir = QFileInfo(output()).absoluteFilePath();
                const QString parent = to == u"pkg" ? dir : QFileInfo(dir).absolutePath();
                if (!QDir().mkpath(parent))
                    return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(parent)));
                work.parent = parent;
                work.path = uniquePath(QDir(parent).filePath(
                    QStringLiteral(".fw-languages-%1.part").arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'))));
                if (!QDir().mkpath(work.path))
                    return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(work.path)));
                plan.backupFolder = work.path;
            } else {
                plan.backupFolder = QDir(ctx.tempDir).filePath(QStringLiteral("removed-languages"));
                QDir().mkpath(plan.backupFolder);
            }
            FW_TRY_ASSIGN(stripped, tools::stripLanguages(plan, ctx.token, stripping.reporter()));
            stripping.reporter()->flush();
            for (const QString& f : stripped.failed)
                warnings << QStringLiteral("Could not remove %1 completely; it stays in the smaller copy.").arg(f);
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        // A package above the size Sony's tool has failed on: said before the build.
        if (to == u"pkg") {
            const auto [bytes, files] = folderSize(root, ctx.token);
            const qint64 estimate = fpkg::estimatePackageBytes(bytes, files);
            if (estimate > packageMayFailBytes()) {
                const QString w = QStringLiteral("The package will be about %1. Sony's publishing tool may fail on packages above "
                                                 "about %2 (seen by users, not confirmed).")
                                      .arg(formatBytes(estimate), formatBytes(packageMayFailBytes()));
                ctx.log.warn(w);
                warnings << w;
            }
        }

        // 4. The same format again, from the smaller copy as it is.
        JobOutcome built;
        {
            ChildStage building(ctx.progress, 2);
            FW_TRY_ASSIGN(built, build(ctx, root, &building));
        }
        built.warnings = warnings + built.warnings;
        const bool failed = built.verification == Verification::Failed;

        // 5. The ZIP of what was removed, next to the output under its own name.
        QString zip;
        if (!failed && keepBackup() && !stripped.backupZip.isEmpty()) {
            const QString base = to == u"pkg" ? QFileInfo(source()).completeBaseName() : QFileInfo(output()).completeBaseName();
            zip = uniquePath(QDir(work.parent).filePath(QStringLiteral("%1 (removed languages).zip").arg(base)));
            QString why;
            if (!renameWithoutCopying(stripped.backupZip, zip, &why)) {
                ctx.log.warn(why);
                zip.clear();
                built.warnings << QStringLiteral("The ZIP of the removed languages could not be kept next to the output.");
            } else {
                built.outputs << zip;
            }
        }

        // What it came to.
        QString newFile;
        for (const QString& o : built.outputs)
            if (o != zip && QFileInfo(o).isFile()) {
                newFile = o;
                break;
            }
        const qint64 before = pre.sourceBytes, after = newFile.isEmpty() ? 0 : QFileInfo(newFile).size();
        built.details.insert(QStringLiteral("source"), source());
        built.details.insert(QStringLiteral("format"), to);
        built.details.insert(QStringLiteral("keep"), QJsonArray::fromStringList(keep()));
        built.details.insert(QStringLiteral("removedItems"), stripped.removed);
        built.details.insert(QStringLiteral("removedBytes"), double(stripped.bytesFreed));
        built.details.insert(QStringLiteral("sourceBytes"), double(before));
        built.details.insert(QStringLiteral("outputBytes"), double(after));
        if (!zip.isEmpty())
            built.details.insert(QStringLiteral("backupZip"), zip);
        if (failed)
            return built;
        QString line;
        if (after > 0 && after < before)
            line = QStringLiteral("Made %1 smaller: %2 → %3 (%4 less).")
                       .arg(name, formatBytes(before), formatBytes(after), formatBytes(before - after));
        else if (after > 0) {
            line = QStringLiteral("Built %1 again: %2 → %3.").arg(name, formatBytes(before), formatBytes(after));
            built.warnings << QStringLiteral("The new copy is not smaller than the source.");
        } else
            line = QStringLiteral("Built %1 again.").arg(name);
        if (stripped.removed > 0)
            line += QStringLiteral(" Removed %1 language item(s), %2.").arg(stripped.removed).arg(formatBytes(stripped.bytesFreed));
        if (!zip.isEmpty())
            line += QStringLiteral(" Removed files: %1.").arg(QFileInfo(zip).fileName());
        built.summary = built.summary.isEmpty() ? line : line + u' ' + built.summary;
        ctx.log.info(line);
        return built;
    }

private:
    QString source() const { return m_p.value(QStringLiteral("source")).toString(); }
    QString output() const { return m_p.value(QStringLiteral("output")).toString(); }
    QString target() const { return smallerTargetFormat(source(), m_p.value(QStringLiteral("format")).toString()); }
    // The output's folder (the package's folder itself).
    QString outputDir() const
    {
        return target() == u"pkg" ? QFileInfo(output()).absoluteFilePath() : QFileInfo(output()).absolutePath();
    }
    QStringList keep() const
    {
        QStringList out;
        for (const QJsonValue& v : m_p.value(QStringLiteral("keep")).toArray())
            if (const QString c = v.toString().trimmed().toLower(); !c.isEmpty() && !out.contains(c))
                out << c;
        return out;
    }
    int level() const { return m_p.value(QStringLiteral("level")).toInt(9); }
    bool keepBackup() const { return m_p.value(QStringLiteral("keepBackup")).toBool(true); }
    bool replaceExisting() const { return m_p.value(QStringLiteral("replaceExisting")).toBool(false); }

    Result<JobOutcome> runChild(JobContext& ctx, const SettingsValues& settings, const QString& kind, const QJsonObject& params,
                                ChildStage* stage)
    {
        FW_TRY_ASSIGN(auto job, m_factory->create(kind, params));
        FW_TRY(job->validate(settings));
        JobContext sub = ctx;
        sub.settings = settings;
        sub.progress = stage->reporter();
        sub.progress->setPhases(job->phases(), job->phaseWeights(settings));
        auto result = job->run(sub);
        sub.progress->flush(); // its last progress, which the throttle may have held back
        return result;
    }

    // The build from the stripped copy: exactly that tree (no search for the
    // game folder, no exclusions, no index rebuilt, nothing deleted), at the
    // chosen level where the format has one.
    Result<JobOutcome> build(JobContext& ctx, const QString& root, ChildStage* stage)
    {
        const QString to = target();
        QVariantMap overrides{{general::keys::kDeleteSource, false}};
        if (to == u"pkg") {
            overrides.insert(fpkg::keys::kCompressionLevel, QString::number(level()));
            overrides.insert(fpkg::keys::kOutputConflict, fpkg::outputConflictName(fpkg::OutputConflict::KeepBoth));
            QDir().mkpath(outputDir());
            return runChild(ctx, ctx.settings.withOverrides(overrides), fpkg::kJobBuild,
                            {{QStringLiteral("source"), root}, {QStringLiteral("output"), outputDir()}}, stage);
        }
        overrides.insert(exfat::keys::kOverwriteExisting, replaceExisting());
        overrides.insert(pfs::keys::kAmprIndex, QStringLiteral("off"));
        overrides.insert(exfat::keys::kAmprIndex, QStringLiteral("off"));
        overrides.insert(ufs2::keys::kAmprIndex, QStringLiteral("off"));
        overrides.insert(pfs::keys::kExcludes, QStringList());
        overrides.insert(pfs::keys::kDeleteSourceAfterConvert, false);
        overrides.insert(exfat::keys::kExcludePatterns, QStringList());
        overrides.insert(exfat::keys::kExcludeHidden, false);
        overrides.insert(exfat::keys::kDeleteSourceAfterVerify, false);
        overrides.insert(ufs2::keys::kDeleteSourceAfterBuild, false);
        if (to == u"ffpfsc")
            overrides.insert(pfs::keys::kCompressionLevel, level());
        QJsonObject params{{QStringLiteral("source"), root},
                           {QStringLiteral("output"), output()},
                           {QStringLiteral("replaceExisting"), replaceExisting()},
                           {QStringLiteral("findGameRoot"), false}};
        if (isPfs(to))
            params.insert(QStringLiteral("format"), to);
        return runChild(ctx, ctx.settings.withOverrides(overrides), buildKindOf(to), params, stage);
    }

    QJsonObject m_p;
    const JobFactory* m_factory;
};

} // namespace

QString smallerSourceFormat(const QString& path)
{
    const QFileInfo fi(path);
    if (fi.isDir())
        return QStringLiteral("folder");
    const QString ext = fi.suffix().toLower();
    if (ext == u"pkg")
        return QStringLiteral("pkg");
    if (ext == u"zstd")
        return {};
    return imageFormatByName(path);
}

QString smallerTargetFormat(const QString& source, const QString& format)
{
    const QString from = smallerSourceFormat(source);
    if (from != u"folder")
        return from;
    return format.isEmpty() ? QStringLiteral("ffpfsc") : format.toLower();
}

bool smallerFormatCompresses(const QString& format) { return format == u"ffpfsc" || format == u"pkg"; }

QString smallerDefaultOutput(const QString& source, const QString& outputDir, const QString& format)
{
    const QString to = smallerTargetFormat(source, format);
    const QString dir = outputDir.isEmpty() ? QFileInfo(source).absolutePath() : outputDir;
    if (to == u"pkg")
        return QDir::cleanPath(dir);
    const QFileInfo fi(source);
    const QString base = fi.isDir() ? fi.fileName() : fi.completeBaseName();
    QString out = QDir(dir).filePath(base + u'.' + to);
    if (isSameOrInside(QFileInfo(out).absoluteFilePath(), fi.absoluteFilePath()))
        out = QDir(dir).filePath(QStringLiteral("%1 (smaller).%2").arg(base, to));
    return out;
}

qint64 packageMayFailBytes() { return fpkg::kSizeClass0Max; }

QStringList SmallerScan::toRemove(const QStringList& keep) const
{
    QStringList out;
    for (const tools::LanguageItem& i : languages.items)
        if (!keeps(keep, i.code))
            out << i.relativePath;
    return out;
}

qint64 SmallerScan::bytesToRemove(const QStringList& keep) const
{
    qint64 n = 0;
    for (const tools::LanguageItem& i : languages.items)
        if (!keeps(keep, i.code))
            n += i.bytes;
    return n;
}

QList<QPair<QString, qint64>> SmallerScan::bytesByCode() const
{
    std::map<QString, qint64> by;
    for (const tools::LanguageItem& i : languages.items)
        by[i.code] += i.bytes;
    QList<QPair<QString, qint64>> out;
    for (const auto& [code, bytes] : by)
        out.append({code, bytes});
    return out;
}

Result<SmallerScan> scanForSmaller(const QString& source, const CancellationToken& token)
{
    SmallerScan s;
    s.source = source;
    s.format = smallerSourceFormat(source);
    if (!QFileInfo::exists(source))
        return Error(ErrorCode::NotFound, QStringLiteral("%1 does not exist.").arg(native(source)));
    if (s.format.isEmpty())
        return Error(ErrorCode::Unsupported, QStringLiteral("Choose a .pkg, .exfat, .ffpkg, .ffpfs or .ffpfsc file, or a game folder."));
    if (s.format == u"pkg") {
        // Only Sony's tool reads a package; what it holds is known once it is extracted.
        s.sourceBytes = QFileInfo(source).size();
        s.contentBytes = kPackageTreeFactor * s.sourceBytes;
        return s;
    }
    FW_TRY_ASSIGN(auto files, openGameFiles(source, token));
    s.packed = ampr::detectPackKind(*files) != ampr::PackKind::None;
    const std::optional<QString> root = findGameRoot(*files);
    if (!root)
        return Error(ErrorCode::NotFound, QStringLiteral("No game was found in %1 (no sce_sys folder).").arg(QFileInfo(source).fileName()));
    s.gameRoot = *root;
    const QString prefix = root->isEmpty() ? QString() : *root + u'/';
    std::vector<tools::ListedFile> listed;
    for (const ampr::GameItem& it : files->items()) {
        if (!it.isDir) {
            s.contentBytes += it.size;
            ++s.contentFiles;
        }
        if (prefix.isEmpty() || it.path.startsWith(prefix))
            listed.push_back({it.path.mid(prefix.size()), it.isDir, it.size});
    }
    s.contentKnown = true;
    s.sourceBytes = QFileInfo(source).isDir() ? s.contentBytes : QFileInfo(source).size();
    if (QFileInfo(source).isDir()) {
        // A folder: the same scan as the Library's Languages tab.
        FW_TRY_ASSIGN(s.languages, tools::scanLanguages(QDir(source).filePath(*root), token));
    } else {
        FW_TRY_ASSIGN(s.languages, tools::scanLanguageList(root->isEmpty() ? source : source + u'/' + *root, listed, token));
    }
    return s;
}

SmallerEstimate estimateSmaller(const SmallerScan& scan, const QStringList& keep, const QString& targetFormat,
                                const QString& outputDir, const QString& tempDir, bool keepBackup)
{
    SmallerEstimate e;
    e.removed = scan.contentKnown ? scan.bytesToRemove(keep) : 0;
    e.extracted = scan.contentBytes;
    const qint64 left = std::max<qint64>(0, scan.contentBytes - e.removed);
    if (scan.format == u"folder")
        e.output = left; // a new image of what is left (a compressed one is smaller)
    else if (smallerFormatCompresses(targetFormat))
        e.output = scan.sourceBytes; // at most about the source (a higher level, fewer files)
    else
        e.output = std::max<qint64>(0, scan.sourceBytes - e.removed);
    e.backup = e.removed;
    if (targetFormat == u"pkg") {
        e.packageBytes = scan.format == u"pkg" ? scan.sourceBytes : fpkg::estimatePackageBytes(left, scan.contentFiles);
        e.packageMayFail = e.packageBytes > packageMayFailBytes();
    }
    const auto add = [&e](const QString& path, qint64 bytes) {
        if (bytes <= 0)
            return;
        auto d = diskSpace(path);
        const QString drive = d.ok() ? d->rootPath : QString();
        for (SpaceNeed& n : e.drives)
            if (!drive.isEmpty() && n.drive.compare(drive, Qt::CaseInsensitive) == 0) {
                n.bytes += bytes;
                return;
            }
        e.drives.push_back({path, drive, bytes});
    };
    add(tempDir, e.extracted + (keepBackup ? 0 : e.backup));
    add(outputDir, e.output + (keepBackup ? e.backup : 0));
    return e;
}

void registerSmallerJob(ModuleContext& ctx)
{
    const JobFactory* factory = &ctx.jobs;
    ctx.jobs.add(kSmallerJob, QStringLiteral("Make smaller"), [factory](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new SmallerJob(p, factory));
    });
}

} // namespace fw::integration
