#include "app/backport/BackportJobs.h"

#include "app/backport/BackportCore.h"
#include "app/backport/BackportHost.h"
#include "app/backport/BackportImportCheck.h"
#include "app/backport/EngineLock.h"
#include "core/FileUtil.h"
#include "core/Tr.h"
#include "engines/fpkg/BackportUpdate.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QEvent>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QRandomGenerator>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <atomic>

namespace fw::bp {

namespace {

std::atomic<int> g_lockPollMs{250};

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

// The option and the newer ledger came with 0.3.5 (BackportPage::engineHasOfflineMode).
bool engineHasOfflineMode() { return QLatin1String(kEngineVersion) != QLatin1String("0.3.4"); }

QString randomHex(int chars)
{
    QString s;
    while (s.size() < chars)
        s += QString::number(QRandomGenerator::global()->generate(), 16);
    return s.left(chars);
}

// The names, sizes and times of everything in the game folder: what an engine
// run with Apply off must leave exactly as it is. No file is opened.
QStringList folderState(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo fi = it.fileInfo();
        const QString rel = QDir(root).relativeFilePath(fi.absoluteFilePath());
        out << (fi.isDir() ? rel + QStringLiteral("|folder")
                           : QStringLiteral("%1|%2|%3").arg(rel).arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch()));
    }
    out.sort();
    return out;
}

// What differs first between two folderState() lists, for the error text.
QString firstChange(const QStringList& before, const QStringList& after)
{
    const auto name = [](const QString& line) { return QDir::toNativeSeparators(line.left(line.indexOf(u'|'))); };
    QSet<QString> was(before.begin(), before.end()), is(after.begin(), after.end());
    QSet<QString> wasNames, isNames;
    for (const QString& l : before)
        wasNames.insert(name(l));
    for (const QString& l : after)
        isNames.insert(name(l));
    for (const QString& l : after)
        if (!was.contains(l))
            return wasNames.contains(name(l)) ? QStringLiteral("%1 was changed").arg(name(l)) : QStringLiteral("%1 was added").arg(name(l));
    for (const QString& l : before)
        if (!is.contains(l) && !isNames.contains(name(l)))
            return QStringLiteral("%1 was removed").arg(name(l));
    return {};
}

class ExportJob final : public Job {
public:
    explicit ExportJob(QJsonObject p) : m_p(std::move(p)) {}

    QString kind() const override { return kExportJob; }
    QString title() const override
    {
        return QStringLiteral("Backport %1 for FW %2.xx").arg(QFileInfo(game()).fileName()).arg(targetSdk());
    }
    QString subtitle() const override { return QStringLiteral("Backport ZIP → %1").arg(native(output())); }
    QStringList phases() const override { return {QStringLiteral("Backporting")}; }
    QJsonObject parameters() const override { return m_p; }

    Status validate(const SettingsValues& settings) const override
    {
        Q_UNUSED(settings);
        const QFileInfo g(game());
        if (game().isEmpty() || !g.isDir())
            return Error(ErrorCode::NotFound, QStringLiteral("Choose the game folder to backport."));
        if (!QFileInfo(QDir(game()).filePath(QStringLiteral("eboot.bin"))).isFile())
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("%1 has no eboot.bin: choose the game folder itself.").arg(native(game())));
        if (targetSdk() < 4 || targetSdk() > 13)
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The firmware must be 4.xx to 13.xx."));
        if (output().isEmpty() || QDir::isRelativePath(output()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose the folder for the backport ZIP."));
        if (QFileInfo(output()).isFile())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The output folder is a file: %1").arg(native(output())));
        if (isSameOrInside(QFileInfo(output()).absoluteFilePath(), g.absoluteFilePath()))
            return Error(ErrorCode::InvalidArgument, QStringLiteral("The output folder cannot be inside the game folder."));
        if (engineExecutable().isEmpty())
            return Error(ErrorCode::DependencyMissing,
                         QStringLiteral("The backport engine is missing from this installation (%1). Download the app again.")
                             .arg(native(engineRelativePath())));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        ProgressReporter* pr = ctx.progress;
        pr->setPhases(phases(), phaseWeights());
        pr->beginPhase(0, 100, 0, false);
        pr->setCurrentItem(QFileInfo(game()).fileName());

        // 1. The game as the Backport tab reads it.
        const Game g = readGame(game());
        if (!g.error.isEmpty())
            return Error(ErrorCode::InvalidArgument, g.error);
        if (!g.appliedRecord.isEmpty() || g.alreadyBackported)
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("%1 already carries backport files. Use the unmodified game folder, or restore its "
                                        "originals first (Backport tab › Backups & support).")
                             .arg(native(game())));
        if (const std::optional<int> top = sdkCeiling(g.sdk, targetSdk()))
            return Error(ErrorCode::InvalidArgument,
                         *top > 4 ? QStringLiteral("Firmware %1.xx is above this game's own SDK %2: a backport cannot be built for "
                                                   "it. Choose %3.xx or lower (the game may already run on your console).")
                                        .arg(targetSdk())
                                        .arg(g.sdk)
                                        .arg(*top)
                                  : QStringLiteral("Firmware %1.xx is above this game's own SDK %2: only a 4.xx backport can be "
                                                   "built for this game.")
                                        .arg(targetSdk())
                                        .arg(g.sdk));
        ctx.log.info(QStringLiteral("Backporting %1 (%2, version %3, SDK %4) for firmware %5.xx; the game folder is only read.")
                         .arg(g.title.isEmpty() ? QFileInfo(game()).fileName() : g.title,
                              g.titleId.isEmpty() ? QStringLiteral("no title ID") : g.titleId,
                              g.version.isEmpty() ? QStringLiteral("?") : g.version, g.sdk.isEmpty() ? QStringLiteral("?") : g.sdk)
                         .arg(targetSdk()));
        if (foreignEngineRunning())
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("PS5 Backport GUI is running. Close it, or let it finish, before this job: it shares the "
                                        "engine's work folders with the app."));

        // 2. A work folder of the job's own in the output folder (same drive:
        // the ZIP takes its name there without a copy).
        if (!QDir().mkpath(output()))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(output())));
        const QString work = QDir(output()).filePath(QStringLiteral(".fw-stage-backport-%1").arg(randomHex(8)));
        FW_TRY(fpkg::createTrackedWorkFolder(work));
        fpkg::TrackedWorkFolder workGuard(work);
        const QString outRoot = QDir(work).filePath(QStringLiteral("backport"));
        const QString bakRoot = QDir(work).filePath(QStringLiteral("originals"));
        {
            const Preflight pf = preflight(outRoot, bakRoot, {game()});
            if (!pf.errors.isEmpty())
                return Error(ErrorCode::InvalidArgument, pf.errors.join(u' '));
            for (const QString& w : pf.warnings) {
                ctx.log.warn(w);
                m_warnings << w;
            }
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        // 3. The engine lock: the Backport tab's run or another job first.
        const QString owner = QStringLiteral("job:%1").arg(ctx.jobId.isEmpty() ? randomHex(8) : ctx.jobId);
        EngineLease lease;
        {
            bool said = false;
            QString heldBy;
            while (!tryLockEngine(owner, title(), &heldBy)) {
                if (!said) {
                    ctx.log.info(QStringLiteral("Waiting for the backport engine: %1 is using it.").arg(heldBy));
                    pr->setCurrentItem(QStringLiteral("Waiting for the backport engine (%1)").arg(heldBy));
                    said = true;
                }
                if (!ctx.token.sleepFor(g_lockPollMs.load()))
                    return Error::cancelled();
            }
            lease.adopt(owner);
            pr->setCurrentItem(QFileInfo(game()).fileName());
        }
        // The standalone program may have started while the job waited.
        if (foreignEngineRunning())
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("PS5 Backport GUI is running. Close it, or let it finish, before this job: it shares the "
                                        "engine's work folders with the app."));

        // 4. One worker job, Apply off.
        QJsonObject options{{QStringLiteral("apply"), false},
                            {QStringLiteral("zip"), true},
                            {QStringLiteral("target_sdk"), targetSdk()},
                            {QStringLiteral("pro_fix"), m_p.value(QStringLiteral("proFix")).toBool()},
                            {QStringLiteral("pssr2"), m_p.value(QStringLiteral("pssr2")).toBool()}};
        if (m_p.value(QStringLiteral("offline")).toBool() && engineHasOfflineMode())
            options.insert(QStringLiteral("offline_mode"), true); // only when ticked, as the tab sends it
        const QJsonObject job{{QStringLiteral("cmd"), QStringLiteral("backport")},
                              {QStringLiteral("game"), QJsonObject{{QStringLiteral("path"), native(QFileInfo(game()).absoluteFilePath())},
                                                                   {QStringLiteral("title_id"), g.titleId},
                                                                   {QStringLiteral("title"), g.title},
                                                                   {QStringLiteral("version"), g.version},
                                                                   {QStringLiteral("sdk"), g.sdk},
                                                                   {QStringLiteral("fw"), g.fw}}},
                              {QStringLiteral("output_root"), native(outRoot)},
                              {QStringLiteral("backup_root"), native(bakRoot)},
                              {QStringLiteral("options"), options}};
        // Apply is off, so the engine only reads the game. That is a promise
        // of another program: it is checked, whatever the run's result.
        const QStringList gameBefore = folderState(game());
        const QJsonObject result = runWorker(job, ctx);
        lease.release();
        if (const QString change = firstChange(gameBefore, folderState(game())); !change.isEmpty()) {
            ctx.log.error(QStringLiteral("The game folder changed while the backport engine ran with Apply off: %1").arg(change));
            return Error(ErrorCode::ExternalToolFailed,
                         QStringLiteral("The backport engine changed the game folder although it was only to read it (%1). Nothing "
                                        "was built from it. Compare %2 with your own copy of the dump before you use it again.")
                             .arg(change, native(game())));
        }

        const QString status = result.value(QStringLiteral("status")).toString();
        const QString headline = result.value(QStringLiteral("headline")).toString();
        if (const QString tail = result.value(QStringLiteral("stderr")).toString(); !tail.isEmpty())
            ctx.log.debug(QStringLiteral("Engine output: %1").arg(tail.right(1500)));
        ctx.log.info(QStringLiteral("Engine result: %1%2").arg(status, headline.isEmpty() ? QString() : QStringLiteral(" — ") + headline));
        if (status == QLatin1String("CANCELLED") || (ctx.token.isCancelled() && status != QLatin1String("DONE")))
            return Error::cancelled();
        if (status != QLatin1String("DONE") && status != QLatin1String("PARTIAL") && status != QLatin1String("NO_CHANGE"))
            return Error(ErrorCode::ExternalToolFailed,
                         headline.isEmpty() ? QStringLiteral("The backport engine could not backport this game.")
                                            : QStringLiteral("The backport engine could not backport this game: %1").arg(headline));

        JobOutcome o;
        o.warnings = m_warnings;
        QString zip = result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
        QString kept;
        if (!zip.isEmpty()) {
            zip = QDir::fromNativeSeparators(zip);
            if (!QFileInfo(zip).isFile())
                return Error(ErrorCode::ExternalToolFailed,
                             QStringLiteral("The backport engine reported a ZIP that is not there: %1").arg(native(zip)));
            // Next to the work folder, under the engine's own name, never over a file.
            kept = uniquePath(QDir(output()).filePath(QFileInfo(zip).fileName()));
            QString why;
            if (!renameWithoutCopying(zip, kept, &why))
                return Error(ErrorCode::IoError, QStringLiteral("Could not move the backport ZIP to %1.").arg(native(kept)), why);
            o.outputs << kept;
        } else if (status != QLatin1String("NO_CHANGE")) {
            return Error(ErrorCode::ExternalToolFailed, QStringLiteral("The backport engine made no ZIP. %1").arg(headline).trimmed());
        }
        if (status == QLatin1String("PARTIAL"))
            o.warnings << QStringLiteral("The engine finished only part of the backport: %1").arg(headline);
        // Built without a question: what the engine found is said here instead
        // (0.3.6: imports a firmware lacks, module files it could not convert).
        const QJsonObject imports = result.value(QStringLiteral("engine")).toObject().value(QStringLiteral("import_check")).toObject();
        if (!imports.isEmpty())
            if (const auto seen = importcheck::seenInResult(result); seen && seen->ask) {
                const QString said = imports.value(QStringLiteral("summary")).toString();
                o.warnings << (said.isEmpty() ? QStringLiteral("Import check: %1").arg(seen->text) : said);
            }
        if (const QString note = result.value(QStringLiteral("dump")).toObject().value(QStringLiteral("incomplete_note")).toString(); !note.isEmpty())
            o.warnings << note;
        o.summary = kept.isEmpty() ? QStringLiteral("No backport needed for FW %1.xx: %2").arg(targetSdk()).arg(headline)
                                   : QStringLiteral("Backport ZIP for FW %1.xx: %2").arg(targetSdk()).arg(QFileInfo(kept).fileName());
        o.details = QJsonObject{{QStringLiteral("zip"), kept},
                                {QStringLiteral("status"), status},
                                {QStringLiteral("headline"), headline},
                                {QStringLiteral("targetSdk"), targetSdk()},
                                {QStringLiteral("titleId"), g.titleId},
                                {QStringLiteral("title"), g.title},
                                {QStringLiteral("version"), g.version},
                                {QStringLiteral("gameSdk"), g.sdk}};
        pr->setDone(100);
        ctx.log.info(o.summary);
        return o;
    }

private:
    QString game() const { return QDir::cleanPath(m_p.value(QStringLiteral("game")).toString()); }
    QString output() const { return QDir::cleanPath(m_p.value(QStringLiteral("output")).toString()); }
    int targetSdk() const { return m_p.value(QStringLiteral("targetSdk")).toInt(0); }

    // The worker in an event loop of this (queue) thread: progress onto the
    // job's bar, the token polled for a cancel. Returns the result line (or
    // the host's stand-in for a worker that ended without one).
    QJsonObject runWorker(const QJsonObject& job, JobContext& ctx)
    {
        QEventLoop loop;
        Worker worker;
        QJsonObject result;
        bool finished = false;
        QString lastLabel;
        QObject::connect(&worker, &Worker::progress, &loop, [&](const QJsonObject& ev) {
            const int pct = std::clamp(ev.value(QStringLiteral("pct")).toInt(), 0, 100);
            ctx.progress->setDone(pct);
            QString label = ev.value(QStringLiteral("label")).toString();
            if (label.isEmpty())
                label = ev.value(QStringLiteral("stage")).toString();
            if (!label.isEmpty() && label != lastLabel) {
                lastLabel = label;
                ctx.progress->setCurrentItem(label);
                ctx.log.info(label);
            }
            if (const QString d = ev.value(QStringLiteral("detail")).toString(); !d.isEmpty())
                ctx.log.debug(d);
        });
        QObject::connect(&worker, &Worker::finished, &loop, [&](const QJsonObject& r) {
            result = r;
            finished = true;
            loop.quit();
        });
        QString err;
        if (!worker.start(job, &err))
            return {{QStringLiteral("status"), QStringLiteral("FAILED")}, {QStringLiteral("headline"), err}};
        QTimer poll;
        poll.setInterval(100);
        QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
            if (ctx.token.isCancelled() && worker.isRunning())
                worker.cancel(); // idempotent
        });
        poll.start();
        if (!finished)
            loop.exec();
        poll.stop();
        // What the worker left for this thread's loop (a deleteLater) goes now:
        // a queue thread may not run a loop again for a long time.
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        return result;
    }

    QJsonObject m_p;
    QStringList m_warnings;
};

} // namespace

void setLockPollMsForTests(int ms) { g_lockPollMs = ms > 0 ? ms : 250; }

void registerBackportJobs(JobFactory& factory)
{
    factory.add(kExportJob, QStringLiteral("Backport (ZIP)"), [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> {
        return std::unique_ptr<Job>(new ExportJob(p));
    });
}

} // namespace fw::bp
