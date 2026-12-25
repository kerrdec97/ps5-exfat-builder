#include "engines/integration/OneShot.h"

#include "core/FileUtil.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/exfat/SourceScan.h"
#include "engines/fpkg/BackportUpdate.h"
#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/Jobs.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/general/Module.h"
#include "engines/integration/BackportStage.h"
#include "engines/integration/ChildStage.h"
#include "engines/integration/GameSources.h"
#include "engines/pfs/Module.h"
#include "engines/tools/LanguageStripper.h"
#include "engines/ufs2/Module.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>

#include <algorithm>
#include <mutex>

namespace fw::integration {

namespace {

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

bool isPfs(const QString& f) { return f == u"ffpfs" || f == u"ffpfsc"; }

QString buildKindOf(const QString& format)
{
    if (format == u"exfat")
        return exfat::kJobBuild;
    if (format == u"ffpkg")
        return ufs2::kinds::kBuild;
    if (isPfs(format))
        return pfs::kinds::kBuild;
    if (format == u"zstdimage")
        return kZstdBuildJob;
    if (format == u"zstdfolder")
        return ampr::kPackJob;
    if (format == u"fpkg")
        return fpkg::kJobBackport;
    return {};
}

QString extensionOf(const QString& format)
{
    if (format == u"zstdimage")
        return QStringLiteral(".zstd");
    if (format == u"zstdfolder" || format == u"fpkg")
        return {};
    return u'.' + format;
}

// The child build's bar as two of the parent's stages: its verification
// (a child phase whose name starts with "Verif") fills the parent's Verifying
// stage, everything before it the Building stage. A child that never verifies
// leaves the Verifying stage to the caller.
class BuildStage {
public:
    BuildStage(ProgressReporter* parent, int buildPhase, int verifyPhase)
        : m_parent(parent), m_verifyPhase(verifyPhase), m_reporter([this](const ProgressSnapshot& s) { forward(s); }, 100)
    {
        m_parent->beginMappedPhase(buildPhase, kUnits);
    }
    ProgressReporter* reporter() { return &m_reporter; }
    bool verified() const { return m_inVerify; }
    // The Verifying stage, entered (and filled) when the child had none.
    void finishVerify()
    {
        std::lock_guard lock(m_mutex);
        if (m_verifyPhase < 0)
            return;
        if (!m_inVerify) {
            m_inVerify = true;
            m_parent->beginMappedPhase(m_verifyPhase, kUnits);
        }
        m_parent->setDone(kUnits);
    }

private:
    static constexpr qint64 kUnits = 1000;
    void forward(const ProgressSnapshot& s)
    {
        std::lock_guard lock(m_mutex);
        if (s.sequence != 0 && s.sequence <= m_sequence)
            return;
        m_sequence = s.sequence;
        m_parent->showFiguresOf(s);
        const bool verifying = m_verifyPhase >= 0 && s.phase.startsWith(QStringLiteral("Verif"));
        if (verifying && !m_inVerify) {
            m_inVerify = true;
            m_done = 0;
            m_parent->beginMappedPhase(m_verifyPhase, kUnits);
        }
        const double f = m_inVerify ? s.phaseProgress : s.overallFraction;
        const qint64 at = qint64(std::clamp(f, 0.0, 1.0) * double(kUnits));
        if (at > m_done) {
            m_done = at;
            m_parent->setDone(at);
        }
        QString item = s.phase;
        if (!s.currentItem.isEmpty())
            item += QStringLiteral(" · ") + s.currentItem;
        m_parent->setCurrentItem(item);
    }
    ProgressReporter* m_parent;
    int m_verifyPhase;
    std::mutex m_mutex;
    qint64 m_done = 0;
    quint64 m_sequence = 0;
    bool m_inVerify = false;
    ProgressReporter m_reporter;
};

// What the files of a folder add up to, without those the build leaves out
// (an older image of the game kept in its folder, say).
Result<qint64> bytesBelow(const QString& folder, const exfat::ScanRules& leftOut, const CancellationToken& token)
{
    const exfat::ExcludeMatcher matcher(leftOut);
    const QDir top(folder);
    const auto excluded = [&](const QFileInfo& fi) {
        if (matcher.isEmpty())
            return false;
        const QString rel = top.relativeFilePath(fi.filePath());
        for (qsizetype at = rel.indexOf(u'/'); at > 0; at = rel.indexOf(u'/', at + 1))
            if (const QString dir = rel.left(at); matcher.excludesDir(dir.section(u'/', -1), dir))
                return true;
        return matcher.excludesFile(fi.fileName(), rel, fi.isHidden());
    };
    qint64 sum = 0, n = 0;
    QDirIterator it(folder, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        if (!excluded(it.fileInfo()))
            sum += it.fileInfo().size();
        if (++n % 100 == 0 && !token.checkpoint())
            return Error::cancelled();
    }
    return sum;
}

// Files this run made that go again unless the job ends well.
struct MadeFiles {
    QStringList paths;
    bool keep = false;
    QString scratch; // a folder of the job's own (the ZIPs when they are not kept), removed always
    ~MadeFiles()
    {
        if (!keep)
            for (const QString& p : std::as_const(paths))
                QFile::remove(p);
        if (!scratch.isEmpty())
            removeTreeNoFollow(scratch);
    }
};

class OneShotJob final : public Job {
public:
    OneShotJob(QJsonObject p, const JobFactory* factory) : m_p(std::move(p)), m_factory(factory) {}

    QString kind() const override { return kOneShotJob; }
    QString title() const override { return QStringLiteral("One Shot: %1").arg(QFileInfo(game()).fileName()); }
    QString subtitle() const override
    {
        return QStringLiteral("FW %1.xx · %2 → %3").arg(targetSdk()).arg(format(), native(output()));
    }
    QStringList phases() const override
    {
        QStringList p{QStringLiteral("Backporting")};
        if (staged())
            p << QStringLiteral("Preparing the game");
        if (removesLanguages())
            p << QStringLiteral("Removing languages");
        if (isFpkg()) {
            p << QStringLiteral("Building and checking the packages");
        } else {
            p << QStringLiteral("Building") << QStringLiteral("Verifying");
        }
        return p;
    }
    QList<double> phaseWeights() const override
    {
        QList<double> w{bothGroups() ? 2.0 : 1.0};
        if (staged())
            w << 0.3;
        if (removesLanguages())
            w << 0.1;
        if (isFpkg())
            w << 6.0;
        else
            w << 3.0 << 1.0;
        return w;
    }
    QJsonObject parameters() const override { return m_p; }
    QStringList busyPaths() const override
    {
        return {QDir::cleanPath(QFileInfo(game()).absoluteFilePath()), QDir::cleanPath(QFileInfo(output()).absoluteFilePath())};
    }

    Status validate(const SettingsValues& settings) const override
    {
        const QFileInfo g(game());
        if (game().isEmpty() || !g.isDir())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose the game folder."));
        if (!QFileInfo(QDir(game()).filePath(QStringLiteral("sce_sys/param.json"))).isFile())
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("%1 has no sce_sys/param.json: choose the folder of a PS5 game.").arg(native(game())));
        if (targetSdk() < 4 || targetSdk() > 13)
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose your console's firmware: 4.xx to 13.xx."));
        if (!oneShotFormats().contains(format()))
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("Choose the format: exFAT, FFPKG, PFS, ZSTD image, packed folder or FPKG."));
        if (output().isEmpty() || QDir::isRelativePath(output()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the folder to save into."));
        const QFileInfo out(output());
        if (out.exists() && !out.isDir())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The output folder is a file: %1").arg(native(output())));
        if (isSameOrInside(out.absoluteFilePath(), g.absoluteFilePath()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The output folder cannot be inside the game folder."));
        if (!writableFolder(output()))
            return Error(ErrorCode::PermissionDenied, QStringLiteral("The output folder cannot be written: %1").arg(native(output())));
        if (m_p.contains(QStringLiteral("keepLanguages")) && keepLanguages().isEmpty())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose at least one language to keep."));
        if (!m_factory || !m_factory->contains(kBackportExportJob))
            return Error(ErrorCode::Unsupported, QStringLiteral("The backport engine is not available in this build."));
        if (!m_factory->contains(buildKindOf(format())) || (isFpkg() && !m_factory->contains(fpkg::kJobBuild)))
            return Error(ErrorCode::Unsupported, QStringLiteral("This format is not available in this build."));
        if (isFpkg()) {
            // The user's own Sony Publishing Tools build the packages.
            const fpkg::FpkgSettings s = fpkg::FpkgSettings::from(settings);
            const fpkg::PubToolchain tc = fpkg::locatePublisher(s.pubToolsPath, s.wineExecutable);
            if (!tc.ok())
                return Error(ErrorCode::DependencyMissing, tc.problems.join(u' '));
        }
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        ProgressReporter* pr = ctx.progress;
        pr->setPhases(phases(), phaseWeights());
        pr->beginPhase(0, 0);
        const QString gameName = QFileInfo(game()).fileName();
        pr->setCurrentItem(gameName);
        const qint64 margin = general::freeSpaceMarginBytes(ctx.settings);
        ctx.log.info(QStringLiteral("One Shot: %1 for firmware %2.xx as %3 into %4. The game folder is only read.")
                         .arg(gameName)
                         .arg(targetSdk())
                         .arg(format(), native(output())));
        if (!QDir().mkpath(output()))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(output())));
        if (!ctx.token.checkpoint())
            return Error::cancelled();
        // Room for the result, before minutes of backporting: these builds
        // refuse with less than the game's own size free. (How much zstd packs
        // or fewer languages save is only known on the way.)
        if (!removesLanguages() && format() != QLatin1String("zstdimage") && format() != QLatin1String("zstdfolder")) {
            removeWhatACrashLeft(ctx);
            exfat::ScanRules leftOut;
            if (format() == u"exfat")
                leftOut = {ctx.settings.stringList(exfat::keys::kExcludePatterns), ctx.settings.boolean(exfat::keys::kExcludeHidden)};
            else if (isPfs(format()))
                leftOut.excludePatterns = ctx.settings.stringList(pfs::keys::kExcludes);
            FW_TRY_ASSIGN(const qint64 gameBytes, bytesBelow(game(), leftOut, ctx.token));
            FW_TRY(ensureFreeSpace(output(), gameBytes, margin));
        }

        // 1. The backport ZIP(s): the bundled engine, Apply off.
        MadeFiles made;
        struct Backport {
            int sdk = 0;
            QString group, zip, status, headline;
        };
        std::vector<Backport> backports;
        QList<int> sdks{targetSdk()};
        if (isFpkg() && bothGroups())
            sdks << oneShotOtherGroupSdk(targetSdk());
        const QString zipDir = keepZip() ? output() : QDir(ctx.tempDir).filePath(QStringLiteral("backport"));
        if (!keepZip())
            made.scratch = zipDir;
        QStringList warnings;
        QJsonObject gameFacts;
        for (int i = 0; i < sdks.size(); ++i) {
            const double from = double(i) / double(sdks.size()), to = double(i + 1) / double(sdks.size());
            Result<JobOutcome> run = Error(ErrorCode::Internal, QStringLiteral("not run"));
            {
                ChildStage stage(pr, 0, from, to);
                run = runChild(ctx, ctx.settings, kBackportExportJob,
                               {{QStringLiteral("game"), game()},
                                {QStringLiteral("targetSdk"), sdks[i]},
                                {QStringLiteral("output"), zipDir},
                                {QStringLiteral("proFix"), m_p.value(QStringLiteral("proFix")).toBool()},
                                {QStringLiteral("pssr2"), m_p.value(QStringLiteral("pssr2")).toBool()},
                                {QStringLiteral("offline"), m_p.value(QStringLiteral("offline")).toBool()}},
                               stage.reporter());
            }
            if (ctx.token.isCancelled())
                return Error::cancelled();
            if (!run.ok()) {
                // The other firmware group's package is an extra: without it
                // the chosen one is still made (a game whose own SDK is below
                // that group's, for one).
                if (i == 0)
                    return run.takeError();
                const QString w = QStringLiteral("The other backport package (firmware %1.xx) could not be made: %2")
                                      .arg(sdks[i])
                                      .arg(run.error().message);
                ctx.log.warn(w);
                warnings << w;
                continue;
            }
            const JobOutcome exported = run.value();
            if (ctx.token.isCancelled())
                return Error::cancelled();
            Backport b;
            b.sdk = sdks[i];
            b.group = oneShotFpkgGroup(sdks[i]);
            b.zip = exported.details.value(QStringLiteral("zip")).toString();
            b.status = exported.details.value(QStringLiteral("status")).toString();
            b.headline = exported.details.value(QStringLiteral("headline")).toString();
            if (!b.zip.isEmpty()) {
                made.paths << b.zip;
                if (!QFileInfo(b.zip).isFile())
                    return Error(ErrorCode::ExternalToolFailed, QStringLiteral("The backport ZIP is missing: %1").arg(native(b.zip)));
            } else {
                const QString w = QStringLiteral("The backport engine found nothing to change for firmware %1.xx (%2): the game is "
                                                 "built as it is.")
                                      .arg(b.sdk)
                                      .arg(b.headline);
                ctx.log.warn(w);
                warnings << w;
            }
            warnings << exported.warnings;
            if (gameFacts.isEmpty())
                gameFacts = exported.details;
            backports.push_back(b);
        }
        QStringList zips;
        for (const Backport& b : backports)
            if (!b.zip.isEmpty())
                zips << b.zip;
        const bool backported = !zips.isEmpty();

        // 2. The staging tree (images; FPKG only when languages go).
        int phase = 1;
        StagedGame stagedGame;
        StageGuard stageGuard;
        QString source = game();
        if (staged()) {
            // Images: only a backport or a language removal needs the tree;
            // FPKG comes here only to remove languages.
            if (isFpkg() || backported || removesLanguages()) {
                StageRequest req;
                req.game = game();
                if (!isFpkg())
                    req.overlays = zips;
                req.tempDir = ctx.tempDir;
                req.outputDir = output();
                req.marginBytes = margin;
                req.phase = phase;
                FW_TRY_ASSIGN(stagedGame, stageBackportedGame(req, ctx.token, pr));
                stageGuard.staged = &stagedGame;
                ctx.log.info(stagedGame.note);
                ctx.log.info(QStringLiteral("Staged %1 file(s): %2 linked, %3 copied; backport: %4 replaced, %5 added.")
                                 .arg(stagedGame.files)
                                 .arg(stagedGame.linked)
                                 .arg(stagedGame.copied)
                                 .arg(stagedGame.replaced)
                                 .arg(stagedGame.added));
                if (stagedGame.mode == StageMode::Copied)
                    warnings << QStringLiteral("No hard link from the game's drive worked in the temporary or the output folder: "
                                               "the game was copied first (%1).")
                                    .arg(formatBytes(stagedGame.copiedBytes));
                source = stagedGame.root;
            } else {
                pr->beginPhase(phase, 0);
                ctx.log.info(QStringLiteral("Nothing to lay over the game: it is built from its own folder."));
            }
            ++phase;
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        // 3. Languages (beta), on the staging tree only.
        QJsonObject languages;
        if (removesLanguages()) {
            pr->beginPhase(phase, 0);
            FW_TRY_ASSIGN(languages, removeLanguages(source, ctx));
            ++phase;
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        // 4 + 5. Build and verify.
        JobOutcome built;
        QString target;
        if (isFpkg()) {
            ChildStage building(pr, phase);
            if (backported) {
                QJsonObject params{{QStringLiteral("game"), source},
                                   {QStringLiteral("buildBase"), true},
                                   {QStringLiteral("output"), output()}};
                for (const Backport& b : backports)
                    if (!b.zip.isEmpty())
                        params.insert(b.group == u"4xx" ? QStringLiteral("backport4xx") : QStringLiteral("backport5xx"), b.zip);
                FW_TRY_ASSIGN(built, runChild(ctx, childSettings(ctx), fpkg::kJobBackport, params, building.reporter()));
            } else {
                FW_TRY_ASSIGN(built, runChild(ctx, childSettings(ctx), fpkg::kJobBuild,
                                              {{QStringLiteral("source"), source}, {QStringLiteral("output"), output()}},
                                              building.reporter()));
            }
            target = output();
        } else {
            const QString fileName = oneShotOutputName(m_p.value(QStringLiteral("name")).toString(), game(), format(),
                                                       backported ? targetSdk() : 0);
            target = uniquePath(QDir(output()).filePath(fileName));
            QJsonObject params{{QStringLiteral("source"), source}, {QStringLiteral("output"), target}};
            if (format() == u"zstdimage")
                params.insert(QStringLiteral("format"), QStringLiteral("exfat"));
            else if (isPfs(format()))
                params.insert(QStringLiteral("format"), format());
            if (format() != u"zstdfolder") {
                params.insert(QStringLiteral("findGameRoot"), false);
                params.insert(QStringLiteral("replaceExisting"), false);
            }
            BuildStage building(pr, phase, phase + 1);
            FW_TRY_ASSIGN(built, runChild(ctx, childSettings(ctx), buildKindOf(format()), params, building.reporter()));
            building.finishVerify();
        }

        // What it came to.
        built.warnings = warnings + built.warnings;
        QJsonArray bpList;
        for (const Backport& b : backports)
            bpList.append(QJsonObject{{QStringLiteral("targetSdk"), b.sdk},
                                      {QStringLiteral("group"), b.group},
                                      {QStringLiteral("zip"), keepZip() ? b.zip : QString()},
                                      {QStringLiteral("status"), b.status},
                                      {QStringLiteral("headline"), b.headline}});
        built.details.insert(QStringLiteral("game"), game());
        built.details.insert(QStringLiteral("targetSdk"), targetSdk());
        built.details.insert(QStringLiteral("format"), format());
        built.details.insert(QStringLiteral("output"), target);
        built.details.insert(QStringLiteral("backports"), bpList);
        built.details.insert(QStringLiteral("titleId"), gameFacts.value(QStringLiteral("titleId")));
        if (!stagedGame.root.isEmpty())
            built.details.insert(QStringLiteral("staging"), stagedGame.mode == StageMode::Linked ? QStringLiteral("linked")
                                                                                                 : QStringLiteral("copied"));
        if (!languages.isEmpty())
            built.details.insert(QStringLiteral("languages"), languages);
        if (built.verification == Verification::Failed)
            return built; // the queue fails it; the ZIPs go with the guard (and are not listed as made)
        made.keep = keepZip();
        if (keepZip())
            for (const QString& z : zips)
                if (!built.outputs.contains(z))
                    built.outputs << z;
        const QString what = isFpkg() ? (backported ? QStringLiteral("a base package and %1 backport package(s)").arg(zips.size())
                                                    : QStringLiteral("a package"))
                                      : QFileInfo(target).fileName();
        const QString line = backported ? QStringLiteral("One Shot for FW %1.xx: %2.").arg(targetSdk()).arg(what)
                                        : QStringLiteral("One Shot: %1 (no backport was needed for FW %2.xx).").arg(what).arg(targetSdk());
        built.summary = built.summary.isEmpty() ? line : line + u' ' + built.summary;
        ctx.log.info(line);
        if (isFpkg() && backported)
            ctx.log.info(QStringLiteral("Install the base package first, then the backport package that fits your firmware."));
        return built;
    }

private:
    QString game() const { return QDir::cleanPath(m_p.value(QStringLiteral("game")).toString()); }
    QString output() const { return QDir::cleanPath(m_p.value(QStringLiteral("output")).toString()); }
    QString format() const { return m_p.value(QStringLiteral("format")).toString().toLower(); }
    int targetSdk() const { return m_p.value(QStringLiteral("targetSdk")).toInt(0); }
    bool isFpkg() const { return format() == u"fpkg"; }
    // The unfinished image of a run that a crash or a power cut ended: the
    // build takes a free name (uniquePath()) and would leave it there for good,
    // as large as the game. Jobs with this output folder never run at once.
    void removeWhatACrashLeft(JobContext& ctx) const
    {
        if (isFpkg())
            return;
        for (const int sdk : {targetSdk(), 0}) {
            const QString image = QDir(output()).filePath(
                oneShotOutputName(m_p.value(QStringLiteral("name")).toString(), game(), format(), sdk));
            const QString part = PartFile::partPathFor(image);
            if (!QFileInfo::exists(image) && QFileInfo(part).isFile() && QFile::remove(part))
                ctx.log.info(QStringLiteral("Removed %1, which an earlier run that was cut off had left.").arg(native(part)));
        }
    }
    bool bothGroups() const { return isFpkg() && m_p.value(QStringLiteral("bothFpkgGroups")).toBool(); }
    bool keepZip() const { return m_p.value(QStringLiteral("keepBackportZip")).toBool(true); }
    bool removesLanguages() const { return m_p.contains(QStringLiteral("keepLanguages")); }
    // A staging tree: always for images (the backport is laid over the game),
    // for FPKG only when languages leave it (fpkg.backport lays the backport
    // over the game by itself).
    bool staged() const { return !isFpkg() || removesLanguages(); }
    QStringList keepLanguages() const
    {
        QStringList out;
        for (const QJsonValue& v : m_p.value(QStringLiteral("keepLanguages")).toArray())
            if (const QString c = v.toString().trimmed().toLower(); !c.isEmpty() && !out.contains(c))
                out << c;
        return out;
    }

    static bool writableFolder(const QString& dir)
    {
        QString p = QDir::cleanPath(QFileInfo(dir).absoluteFilePath());
        while (!QFileInfo::exists(p)) {
            const QString up = QFileInfo(p).absolutePath();
            if (up == p)
                return false;
            p = up;
        }
        return QFileInfo(p).isDir() && QFileInfo(p).isWritable();
    }

    // The settings every child build runs with: the user's, with the safety
    // ones this flow needs whatever they say.
    SettingsValues childSettings(const JobContext& ctx) const
    {
        QVariantMap o{{general::keys::kDeleteSource, false},
                      {general::keys::kVerifyAfterBuild, true},
                      {exfat::keys::kDeleteSourceAfterVerify, false},
                      {exfat::keys::kOverwriteExisting, false},
                      {ufs2::keys::kDeleteSourceAfterBuild, false},
                      {pfs::keys::kDeleteSourceAfterConvert, false}};
        if (format() == u"zstdimage" || format() == u"zstdfolder")
            o.insert(ampr::keys::kZstdPack, true);
        if (isFpkg())
            o.insert(fpkg::keys::kOutputConflict, fpkg::outputConflictName(fpkg::OutputConflict::KeepBoth));
        return ctx.settings.withOverrides(o);
    }

    Result<JobOutcome> runChild(JobContext& ctx, const SettingsValues& settings, const QString& kind, const QJsonObject& params,
                                ProgressReporter* reporter)
    {
        FW_TRY_ASSIGN(auto job, m_factory->create(kind, params));
        FW_TRY(job->validate(settings));
        JobContext sub = ctx;
        sub.settings = settings;
        sub.progress = reporter;
        sub.progress->setPhases(job->phases(), job->phaseWeights(settings));
        auto result = job->run(sub);
        sub.progress->flush();
        return result;
    }

    // Removes every language item whose code is not kept from the staged
    // tree (links and copies only: the dump keeps every file).
    Result<QJsonObject> removeLanguages(const QString& root, JobContext& ctx)
    {
        const QStringList keep = keepLanguages();
        FW_TRY_ASSIGN(const tools::LanguageScan scan, tools::scanLanguages(root, ctx.token));
        const QStringList codes = scan.codes();
        const auto kept = [&](const QString& c) { return keep.contains(c, Qt::CaseInsensitive); };
        if (!codes.isEmpty() && std::none_of(codes.begin(), codes.end(), kept)) {
            QStringList names;
            for (const QString& c : codes)
                names << tools::languageName(c);
            return Error(ErrorCode::InvalidArgument, QStringLiteral("None of the languages to keep is in this game. It has: %1.")
                                                         .arg(names.join(QStringLiteral(", "))));
        }
        int removed = 0;
        qint64 bytes = 0;
        QJsonArray items;
        for (const tools::LanguageItem& i : scan.items) {
            if (kept(i.code))
                continue;
            if (!ctx.token.checkpoint())
                return Error::cancelled();
            const QString p = QDir(root).filePath(i.relativePath);
            const bool ok = QFileInfo(p).isDir() ? removeTreeNoFollow(p) : QFile::remove(p);
            if (!ok) {
                ctx.log.warn(QStringLiteral("Could not remove %1 from the staged copy; it stays in the build.").arg(i.relativePath));
                continue;
            }
            ++removed;
            bytes += i.bytes;
            items.append(i.relativePath);
        }
        QStringList shown;
        for (int k = 0; k < items.size() && k < 20; ++k)
            shown << items.at(k).toString();
        const QString line = removed == 0 ? QStringLiteral("No language files to remove.")
                                          : QStringLiteral("Removed %1 language item(s), %2, from the staged copy (the game folder "
                                                           "keeps them): %3")
                                                .arg(removed)
                                                .arg(formatBytes(bytes), shown.join(QStringLiteral(", ")));
        ctx.log.info(line);
        return QJsonObject{{QStringLiteral("keep"), QJsonArray::fromStringList(keep)},
                           {QStringLiteral("removedItems"), removed},
                           {QStringLiteral("removedBytes"), double(bytes)},
                           {QStringLiteral("removed"), items}};
    }

    QJsonObject m_p;
    const JobFactory* m_factory;
};

} // namespace

QStringList oneShotFormats()
{
    return {QStringLiteral("exfat"),     QStringLiteral("ffpkg"),      QStringLiteral("ffpfsc"), QStringLiteral("ffpfs"),
            QStringLiteral("zstdimage"), QStringLiteral("zstdfolder"), QStringLiteral("fpkg")};
}

QString oneShotOutputName(const QString& name, const QString& game, const QString& format, int targetSdk)
{
    if (format == u"fpkg")
        return {};
    QString stem = name.trimmed().isEmpty() ? QString() : sanitizeFileName(name.trimmed());
    if (stem.isEmpty())
        stem = QFileInfo(QDir::cleanPath(game)).fileName();
    if (targetSdk >= 4)
        stem += QStringLiteral(" (backport %1.xx)").arg(targetSdk);
    return stem + extensionOf(format);
}

QString oneShotFpkgGroup(int targetSdk) { return targetSdk <= 4 ? QStringLiteral("4xx") : QStringLiteral("5xxplus"); }

int oneShotOtherGroupSdk(int targetSdk) { return targetSdk <= 4 ? 5 : 4; }

void registerOneShotJob(ModuleContext& ctx)
{
    const JobFactory* factory = &ctx.jobs;
    ctx.jobs.add(kOneShotJob, QStringLiteral("One Shot"), [factory](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new OneShotJob(p, factory));
    });
}

} // namespace fw::integration
