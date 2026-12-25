// One Shot in the app, with a stand-in PS5 Backport engine worker
// (fake_backport_engine.cpp) and the stand-in prospero-pub-cmd of the FPKG
// tests. MOCK throughout: nothing here is evidence of what the real engine,
// Sony's tools or a console do.
//
//  * backport.export: the job file the worker gets (Apply off, a ZIP, the
//    options), the ZIP next to the output, no work folder left, the game
//    unchanged; an engine failure, the Target SDK ceiling and the standalone
//    program refused; a cancel ends the worker.
//  * The engine lock: while a queue job's worker runs, the Backport tab's
//    selftest waits and Start Backport is refused; while the tab runs, a
//    queue job waits; never two workers at once.
//  * oneshot.run through the real queue (its worker thread runs the engine
//    host's event loop): exFAT and FFPFSC images, FPKG base + backport
//    packages for both firmware groups; a cancel while the engine works.
//  * The page: the parameters it queues for a few formats; language removal
//    is off by default and says it is a beta when it is turned on.
//
// The engine's own folders (D97BETA_*) and the app's data are the test's.

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/backport/BackportCore.h"
#include "app/backport/BackportHost.h"
#include "app/backport/BackportJobs.h"
#include "app/backport/EngineLock.h"
#include "app/pages/BackportPage.h"
#include "app/pages/FormatHelperSheet.h"
#include "app/pages/GameRoots.h"
#include "app/pages/OneShotPage.h"
#include "app/pages/SpaceNote.h"
#include "app/ui/Sheet.h"
#include "app/ui/Theme.h"
#include "app/ui/Widgets.h"
#include "core/FsLinks.h"
#include "core/Zip.h"
#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/general/Module.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/OneShot.h"
#include "support/TestSupport.h"

#include <QAbstractButton>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QPushButton>
#include <QScopeGuard>
#include <QSettings>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <atomic>

using namespace fw;

namespace {

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray be32(quint32 v)
{
    QByteArray b(4, '\0');
    b[0] = char(v >> 24);
    b[1] = char(v >> 16);
    b[2] = char(v >> 8);
    b[3] = char(v);
    return b;
}

QByteArray makePng()
{
    QByteArray ihdr = be32(1) + be32(1);
    ihdr += char(8);
    ihdr += char(2);
    ihdr += QByteArray(3, '\0');
    QByteArray png("\x89PNG\r\n\x1A\n", 8);
    png += be32(13) + QByteArray("IHDR") + ihdr + be32(0);
    png += be32(0) + QByteArray("IEND") + be32(0);
    return png;
}

// A small PS5-style dump with its own SDK `sdk` (major).
bool makeDump(const QString& d, const QString& titleId, int sdk)
{
    const QString param = QStringLiteral(
                              "{\"titleId\":\"%1\",\"contentId\":\"UP9000-%1_00-ONESHOTAPPTEST00\",\"contentVersion\":\"01.000.000\","
                              "\"applicationCategoryType\":0,\"applicationDrmType\":\"free\","
                              "\"requiredSystemSoftwareVersion\":\"0x%2000000000000\",\"sdkVersion\":\"0x%2000000\","
                              "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"One Shot App\"}}}")
                              .arg(titleId)
                              .arg(sdk, 2, 10, QLatin1Char('0'));
    bool ok = fwtest::writeTextFile(d + QStringLiteral("/sce_sys/param.json"), param.toUtf8());
    ok = ok && fwtest::writeTextFile(d + QStringLiteral("/eboot.bin"), QByteArray("\x7F" "ELF", 4) + QByteArray(70000, '\x02'));
    ok = ok && fwtest::writeTextFile(d + QStringLiteral("/sce_module/libc.prx"), QByteArray("\x7F" "ELF", 4) + QByteArray(900, 'c'));
    ok = ok && fwtest::writeTextFile(d + QStringLiteral("/sce_sys/keystone"), QByteArray(96, 'K'));
    ok = ok && fwtest::writeTextFile(d + QStringLiteral("/sce_sys/icon0.png"), makePng());
    ok = ok && fwtest::writeRandomFile(d + QStringLiteral("/Data/a.pak"), 300 * 1024, 11);
    ok = ok && fwtest::writeRandomFile(d + QStringLiteral("/Data/en-US/text.bin"), 40 * 1024, 12);
    ok = ok && fwtest::writeRandomFile(d + QStringLiteral("/Data/ja-JP/text.bin"), 60 * 1024, 13);
    ok = ok && fwtest::writeTextFile(d + QStringLiteral("/Data/readme.txt"), QByteArray(4000, 'r'));
    return ok;
}

QMap<QString, QByteArray> treeHashes(const QString& root)
{
    QMap<QString, QByteArray> out;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        out.insert(QDir(root).relativeFilePath(it.filePath()),
                   QCryptographicHash::hash(readAll(it.filePath()), QCryptographicHash::Sha256));
    }
    return out;
}

QStringList linkedFiles(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        if (hardLinkCount(it.filePath()) != 1)
            out << it.filePath();
    }
    return out;
}

QStringList entriesOf(const QString& dir)
{
    return QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
}

QByteArray imageFile(const QString& image, const QString& path)
{
    auto data = integration::readFileSlice(image, path, 0, 1 << 20, CancellationToken());
    return data.ok() ? data.value().data : QByteArray("<unreadable>");
}

// The FPKG backport job runs only a publisher whose files are in the table of
// verified SDK Fix releases: for as long as this lives, the stand-in's pair is.
class TrustedStandIn {
public:
    TrustedStandIn(const QString& pubCmd, const QString& library)
    {
        const auto sha256 = [](const QString& path) {
            return QString::fromLatin1(QCryptographicHash::hash(readAll(path), QCryptographicHash::Sha256).toHex()).toUpper();
        };
        table().append(fpkg::SdkFixRelease{QStringLiteral("stand-in"), sha256(pubCmd), sha256(library), true});
    }
    ~TrustedStandIn() { table().removeLast(); }
    TrustedStandIn(const TrustedStandIn&) = delete;
    TrustedStandIn& operator=(const TrustedStandIn&) = delete;

private:
    static QList<fpkg::SdkFixRelease>& table() { return const_cast<QList<fpkg::SdkFixRelease>&>(fpkg::sdkFixReleases()); }
};

} // namespace

class TstOneShotApp : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;
    std::unique_ptr<TrustedStandIn> m_trusted;
    QString m_engineDir, m_game, m_game9;
    QMap<QString, QByteArray> m_gameHashes;
    QTimer m_sheetWatch;
    QStringList m_sheetsSeen;

    QString path(const QString& rel) const { return m_root.filePath(rel); }
    QString freshDir(const QString& rel)
    {
        const QString d = path(rel);
        QDir(d).removeRecursively();
        QDir().mkpath(d);
        return d;
    }
    void setMode(const QByteArray& mode) { QVERIFY(fwtest::writeTextFile(QDir(m_engineDir).filePath(QStringLiteral("mode")), mode)); }
    QStringList starts() const
    {
        QStringList out;
        for (const QByteArray& l : readAll(QDir(m_engineDir).filePath(QStringLiteral("starts.log"))).split('\n'))
            if (!l.trimmed().isEmpty())
                out << QString::fromUtf8(l.trimmed());
        return out;
    }
    QJsonObject lastJob() const { return QJsonDocument::fromJson(readAll(QDir(m_engineDir).filePath(QStringLiteral("last-job.json")))).object(); }
    void go() { QVERIFY(fwtest::writeTextFile(QDir(m_engineDir).filePath(QStringLiteral("go.flag")), "go")); }
    bool noOverlap() const { return !QFileInfo::exists(QDir(m_engineDir).filePath(QStringLiteral("overlap.log"))); }

    pages::OneShotPage* page() { return qobject_cast<pages::OneShotPage*>(m_window->page(QStringLiteral("oneshot"))); }
    pages::BackportPage* backportPage() { return qobject_cast<pages::BackportPage*>(m_window->page(QStringLiteral("backport"))); }

    // Runs a job of the app's factory on this thread, as the queue would.
    Result<JobOutcome> runDirect(const QString& kind, const QJsonObject& params, const CancellationToken& token = {})
    {
        FW_TRY_ASSIGN(auto job, m_ctx->jobFactory().create(kind, params));
        const QString temp = freshDir(QStringLiteral("direct-temp"));
        ProgressReporter reporter({}, 0);
        JobContext ctx{QStringLiteral("direct"), token, &reporter, Log(QStringLiteral("test")), m_ctx->settings().snapshot(), temp};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
        FW_TRY(job->validate(ctx.settings));
        return job->run(ctx);
    }
    QString enqueue(const QString& kind, const QJsonObject& params)
    {
        auto id = m_ctx->queue().enqueue(kind, params, {});
        if (!id.ok()) {
            qWarning() << id.error().toLogString();
            return {};
        }
        m_ctx->queue().startNow(id.value());
        return id.value();
    }
    bool waitFinished(const QString& id, int ms = 120000)
    {
        return QTest::qWaitFor([&] {
            auto r = m_ctx->queue().record(id);
            return r && r->isTerminal();
        }, ms);
    }
    QString describe(const QString& id)
    {
        auto r = m_ctx->queue().record(id);
        if (!r)
            return QStringLiteral("<no record>");
        return QStringLiteral("%1 %2 %3").arg(jobStateName(r->state), r->error ? r->error->toLogString() : QString(),
                                              r->outcome ? r->outcome->summary : QString());
    }
    ui::Sheet* openSheet()
    {
        ui::Sheet* top = nullptr;
        for (auto* s : m_window->findChildren<ui::Sheet*>())
            if (s->isVisible())
                top = s;
        return top;
    }
    void checkGame()
    {
        QCOMPARE(treeHashes(m_game), m_gameHashes);
        QCOMPARE(linkedFiles(m_game), QStringList());
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, path(QStringLiteral("qsettings")));
        m_engineDir = path(QStringLiteral("engine"));
        QVERIFY(QDir().mkpath(m_engineDir));
        qputenv("FW_FAKE_ENGINE_DIR", QDir::toNativeSeparators(m_engineDir).toUtf8());
        qputenv("FW_BACKPORT_ENGINE", QDir::toNativeSeparators(QStringLiteral(FW_FAKE_BACKPORT_ENGINE)).toUtf8());
        bp::setLockPollMsForTests(50);
        // A PS5 Backport GUI at work on this PC (the owner's, another test's) does not stop these jobs.
        bp::setForeignEngineCheckForTests([] { return false; });
        // The FPKG engine's work folders and ASCII links: folders of this test.
        qunsetenv("SCE_PROSPERO_PUBTOOLS");
        const QString sysTemp = path(QStringLiteral("sys-temp")), programData = path(QStringLiteral("program-data"));
        QVERIFY(QDir().mkpath(sysTemp) && QDir().mkpath(programData));
        for (const char* name : {"TMP", "TEMP", "TMPDIR"})
            qputenv(name, QDir::toNativeSeparators(sysTemp).toLocal8Bit());
        qputenv("ProgramData", QDir::toNativeSeparators(programData).toLocal8Bit());
        // The user's own Sony Publishing Tools, played by the FPKG tests' stand-in.
        const QString toolkit = path(QStringLiteral("toolkit"));
        const QString bin = QDir(toolkit).filePath(QStringLiteral("toolchain"));
        QVERIFY(QDir().mkpath(bin));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), QDir(bin).filePath(QStringLiteral("prospero-pub-cmd.exe"))));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), QDir(toolkit).filePath(QStringLiteral("prospero-dds2png.exe"))));
        QVERIFY(fwtest::writeTextFile(QDir(bin).filePath(QStringLiteral("libScePubTools.dll")), "the stand-in's library"));
        for (const QString& helper : fpkg::sdkFixExtFiles())
            QVERIFY(fwtest::writeTextFile(QDir(bin).filePath(QStringLiteral("ext/") + helper), "x"));
        m_trusted = std::make_unique<TrustedStandIn>(QDir(bin).filePath(QStringLiteral("prospero-pub-cmd.exe")),
                                                     QDir(bin).filePath(QStringLiteral("libScePubTools.dll")));

        m_game = path(QStringLiteral("dumps/PPSA05555-app"));
        QVERIFY(makeDump(m_game, QStringLiteral("PPSA05555"), 4));
        m_gameHashes = treeHashes(m_game);
        m_game9 = path(QStringLiteral("dumps9/PPSA05559-app"));
        QVERIFY(makeDump(m_game9, QStringLiteral("PPSA05559"), 9));

        // As for a user: the Backport tab prepares its engine when shown (it
        // does nothing on its own under FW_OFFLINE). The update check is off
        // below, and nothing else here goes online.
        qunsetenv("FW_OFFLINE");
        theme::apply(qApp);
        m_ctx = std::make_unique<AppContext>();
        QVERIFY(m_ctx->initialize().ok());
        auto& s = m_ctx->settings();
        QVERIFY(s.setValue(QStringLiteral("general.checkForUpdatesOnStart"), false).ok());
        QVERIFY(s.setValue(general::keys::kFreeSpaceMarginMiB, 0).ok());
        QVERIFY(s.setValue(fpkg::keys::kPubToolsPath, toolkit).ok());
        QVERIFY(s.setValue(fpkg::keys::kPlayGoChunkCount, 4).ok());
        m_window = std::make_unique<MainWindow>(*m_ctx);
        m_window->resize(1440, 920);
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
        QVERIFY(page());
        QVERIFY(m_ctx->jobFactory().contains(bp::kExportJob));
        QVERIFY(m_ctx->jobFactory().contains(integration::kOneShotJob));

        // Sheets nobody waits for are answered with OK (and remembered).
        m_sheetWatch.setInterval(100);
        connect(&m_sheetWatch, &QTimer::timeout, this, [this] {
            ui::Sheet* sh = openSheet();
            if (!sh)
                return;
            QStringList texts;
            for (auto* l : sh->findChildren<QLabel*>())
                if (!l->text().isEmpty())
                    texts << l->text();
            for (const QString& safe : {QStringLiteral("OK"), QStringLiteral("No"), QStringLiteral("Close")})
                for (auto* b : sh->findChildren<QPushButton*>())
                    if (b->text() == safe) {
                        m_sheetsSeen << texts.join(QStringLiteral(" | "));
                        b->click();
                        return;
                    }
        });
        m_sheetWatch.start();
    }

    void cleanupTestCase()
    {
        if (auto* p = backportPage(); p && p->isBusy())
            p->cancelAndWait(30000);
        m_sheetWatch.stop();
        m_window.reset();
        m_ctx.reset();
        m_trusted.reset();
        bp::setForeignEngineCheckForTests({});
    }

    void init() { setMode("done"); }

    // ---- backport.export ---------------------------------------------------------------

    void exportRunsTheEngineWithApplyOff()
    {
        const QString out = freshDir(QStringLiteral("export-out"));
        const int before = int(starts().size());
        auto r = runDirect(bp::kExportJob, {{QStringLiteral("game"), m_game},
                                            {QStringLiteral("targetSdk"), 4},
                                            {QStringLiteral("output"), out},
                                            {QStringLiteral("proFix"), true},
                                            {QStringLiteral("offline"), true}});
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().toLogString()));
        QCOMPARE(starts().size(), before + 1);
        QCOMPARE(starts().last(), QStringLiteral("backport 4"));
        const QJsonObject job = lastJob();
        QCOMPARE(job.value(QStringLiteral("cmd")).toString(), QStringLiteral("backport"));
        const QJsonObject opts = job.value(QStringLiteral("options")).toObject();
        QCOMPARE(opts.value(QStringLiteral("apply")).toBool(true), false); // the dump is never changed
        QCOMPARE(opts.value(QStringLiteral("zip")).toBool(), true);
        QCOMPARE(opts.value(QStringLiteral("target_sdk")).toInt(), 4);
        QCOMPARE(opts.value(QStringLiteral("pro_fix")).toBool(), true);
        QCOMPARE(opts.value(QStringLiteral("pssr2")).toBool(), false);
        QCOMPARE(opts.value(QStringLiteral("offline_mode")).toBool(), true);
        const QJsonObject game = job.value(QStringLiteral("game")).toObject();
        QCOMPARE(game.value(QStringLiteral("title_id")).toString(), QStringLiteral("PPSA05555"));
        QCOMPARE(QDir::cleanPath(QDir::fromNativeSeparators(game.value(QStringLiteral("path")).toString())), QDir::cleanPath(m_game));
        // The engine wrote into a work folder of the job's own inside the output folder.
        const QString outRoot = QDir::fromNativeSeparators(job.value(QStringLiteral("output_root")).toString());
        QVERIFY2(outRoot.startsWith(out + QStringLiteral("/.fw-stage-backport-")), qPrintable(outRoot));
        // Only the ZIP is left, under the engine's own name.
        const QString zip = QDir(out).filePath(QStringLiteral("FW 4xx PPSA05555 One Shot App (01.000.000) backport files.zip"));
        QCOMPARE(entriesOf(out), QStringList{QFileInfo(zip).fileName()});
        QCOMPARE(r->outputs, QStringList{zip});
        QCOMPARE(r->details.value(QStringLiteral("zip")).toString(), zip);
        QCOMPARE(r->details.value(QStringLiteral("status")).toString(), QStringLiteral("DONE"));
        QCOMPARE(r->details.value(QStringLiteral("titleId")).toString(), QStringLiteral("PPSA05555"));
        QVERIFY(!bp::isEngineLocked());
        checkGame();

        // Without Offline mode the key is not sent at all.
        auto again = runDirect(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}});
        QVERIFY(again.ok());
        QVERIFY(!lastJob().value(QStringLiteral("options")).toObject().contains(QStringLiteral("offline_mode")));
        QVERIFY(QFileInfo(QDir(out).filePath(QStringLiteral("FW 4xx PPSA05555 One Shot App (01.000.000) backport files (2).zip"))).isFile());
        QVERIFY(noOverlap());
    }

    // One Shot does not stop for the import question: what the engine found is
    // a warning of the finished job, in the engine's own words.
    void whatTheEngineFoundIsAWarning()
    {
        const QString out = freshDir(QStringLiteral("export-findings"));
        const QJsonObject params{{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}};
        auto plain = runDirect(bp::kExportJob, params);
        QVERIFY(plain.ok());
        const QStringList usual = plain->warnings;
        setMode("findings");
        auto r = runDirect(bp::kExportJob, params);
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().toLogString()));
        QVERIFY(!lastJob().contains(QStringLiteral("ask_import_risk"))); // nobody is there to answer
        QCOMPARE(r->warnings, usual + QStringList({QStringLiteral("Import check: 2 functions are missing on FW 4.03"),
                                                   QStringLiteral("1 possible module was not converted")}));
    }

    // Apply off is the engine's promise. An engine that writes into the game
    // folder all the same is caught: the job fails and says what changed, and
    // nothing is built from the changed folder.
    void anEngineThatChangesTheGameIsCaught()
    {
        const QString game = path(QStringLiteral("dumps-meddle/PPSA05556-app"));
        QVERIFY(makeDump(game, QStringLiteral("PPSA05556"), 4));
        setMode("meddle");
        const QString out = freshDir(QStringLiteral("meddle-out"));
        auto r = runDirect(integration::kOneShotJob, {{QStringLiteral("game"), game},
                                                      {QStringLiteral("targetSdk"), 4},
                                                      {QStringLiteral("format"), QStringLiteral("exfat")},
                                                      {QStringLiteral("output"), out}});
        QVERIFY(!r.ok());
        QCOMPARE(r.error().code, ErrorCode::ExternalToolFailed);
        QVERIFY2(r.error().message.contains(QStringLiteral("changed the game folder")), qPrintable(r.error().message));
        QVERIFY2(r.error().message.contains(QStringLiteral("left-by-the-engine.txt was added")), qPrintable(r.error().message));
        QCOMPARE(entriesOf(out), QStringList()); // no ZIP, no image, no work folder
        QVERIFY(!bp::isEngineLocked());
    }

    void exportRefusals()
    {
        const QString out = freshDir(QStringLiteral("export-refused"));
        const int before = int(starts().size());
        // The worker's own Target SDK rule, said before it runs.
        auto ceiling = runDirect(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 7}, {QStringLiteral("output"), out}});
        QVERIFY(!ceiling.ok());
        QVERIFY2(ceiling.error().message.contains(QStringLiteral("own SDK")), qPrintable(ceiling.error().message));
        // The standalone program shares the engine's work folders.
        bp::setForeignEngineCheckForTests([] { return true; });
        auto foreign = runDirect(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}});
        bp::setForeignEngineCheckForTests([] { return false; });
        QVERIFY(!foreign.ok());
        QVERIFY(foreign.error().message.contains(QStringLiteral("PS5 Backport GUI is running")));
        QCOMPARE(starts().size(), before);
        // The engine fails: no ZIP, no work folder.
        setMode("fail");
        auto failed = runDirect(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}});
        QVERIFY(!failed.ok());
        QCOMPARE(failed.error().code, ErrorCode::ExternalToolFailed);
        QVERIFY(failed.error().message.contains(QStringLiteral("BuildRefused")));
        QCOMPARE(entriesOf(out), QStringList());
        // A cancel ends the worker.
        setMode("hold");
        CancellationSource cancel;
        QTimer::singleShot(1500, this, [&] { cancel.cancel(); });
        auto cancelled = runDirect(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}},
                                   cancel.token());
        QVERIFY(!cancelled.ok());
        QVERIFY(cancelled.error().isCancelled());
        QCOMPARE(entriesOf(out), QStringList());
        QVERIFY(!bp::isEngineLocked());
        checkGame();
    }

    // ---- the engine lock ----------------------------------------------------------------

    void pageAndJobNeverRunWorkersTogether()
    {
        // 1. A queue job holds the engine: the tab's selftest waits, Start is refused.
        setMode("hold");
        const QString out = freshDir(QStringLiteral("lock-out"));
        const int before = int(starts().size());
        const QString j1 = enqueue(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}});
        QVERIFY(!j1.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), before + 1, 30000);
        QVERIFY(bp::engineLockOwner().startsWith(QStringLiteral("job:")));

        m_window->navigate(QStringLiteral("backport"));
        auto* bpPage = backportPage();
        QVERIFY(bpPage);
        QTRY_VERIFY_WITH_TIMEOUT(bpPage->statusContext().contains(QStringLiteral("Engine in use by the queue")), 10000);
        QTest::qWait(500);
        QVERIFY(!starts().contains(QStringLiteral("selftest")));

        // The game listed and ticked, then Start Backport.
        bpPage->navigateWith({{QStringLiteral("folders"), QStringList{QFileInfo(m_game).absolutePath()}}, {QStringLiteral("select"), m_game}});
        auto* table = [&]() -> QTableView* {
            for (auto* t : bpPage->findChildren<QTableView*>())
                if (t->accessibleName() == QLatin1String("Games"))
                    return t;
            return nullptr;
        }();
        QVERIFY(table);
        QTRY_VERIFY_WITH_TIMEOUT(table->model()->rowCount() >= 1, 30000);
        QPushButton* start = nullptr;
        for (auto* b : bpPage->findChildren<QPushButton*>())
            if (b->text() == QLatin1String("Start Backport"))
                start = b;
        QVERIFY(start);
        m_sheetsSeen.clear();
        QMetaObject::invokeMethod(start, &QPushButton::click, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u' ').contains(QStringLiteral("busy with a job in the queue")), 15000);
        QVERIFY(!bpPage->isBusy());
        QCOMPARE(starts().size(), before + 1);

        // The job ends: the selftest runs now.
        go();
        QVERIFY(waitFinished(j1));
        QCOMPARE(m_ctx->queue().record(j1)->state, JobState::Succeeded);
        QTRY_VERIFY_WITH_TIMEOUT(starts().contains(QStringLiteral("selftest")), 30000);
        QTRY_VERIFY_WITH_TIMEOUT(bpPage->statusContext().contains(QStringLiteral("Ready")), 30000);
        QVERIFY(!bp::isEngineLocked());

        // 2. The tab runs: a queue job waits for it.
        pages::BackportPage::setPreflightForTests([](const QString&, const QString&, const QStringList&) { return bp::Preflight{}; });
        const int beforeRun = int(starts().size());
        QMetaObject::invokeMethod(start, &QPushButton::click, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(bpPage->isBusy(), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), beforeRun + 1, 30000); // the tab's worker
        QCOMPARE(bp::engineLockOwner(), QStringLiteral("page"));
        const QString j2 = enqueue(bp::kExportJob, {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), 4}, {QStringLiteral("output"), out}});
        QTRY_VERIFY_WITH_TIMEOUT(m_ctx->queue().record(j2)->progress.currentItem.contains(QStringLiteral("Waiting for the backport engine")), 15000);
        QTest::qWait(800);
        QCOMPARE(starts().size(), beforeRun + 1); // still only the tab's
        // The tab's run is cancelled: the job goes on.
        QPushButton* cancel = nullptr;
        for (auto* b : bpPage->findChildren<QPushButton*>())
            if (b->text() == QLatin1String("Cancel") && b->isVisible())
                cancel = b;
        QVERIFY(cancel);
        QMetaObject::invokeMethod(cancel, &QPushButton::click, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(!bpPage->isBusy(), 30000);
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), beforeRun + 2, 30000);
        go();
        QVERIFY(waitFinished(j2));
        QVERIFY2(m_ctx->queue().record(j2)->state == JobState::Succeeded, qPrintable(describe(j2)));
        pages::BackportPage::setPreflightForTests({});
        QVERIFY(noOverlap());
        QVERIFY(!bp::isEngineLocked());
        checkGame();
        m_window->navigate(QStringLiteral("oneshot"));
    }

    // ---- oneshot.run through the queue ------------------------------------------------------

    void imagesThroughTheQueue_data()
    {
        QTest::addColumn<QString>("format");
        QTest::newRow("exfat") << QStringLiteral("exfat");
        QTest::newRow("ffpfsc") << QStringLiteral("ffpfsc");
    }

    void imagesThroughTheQueue()
    {
        QFETCH(QString, format);
        const QString out = freshDir(QStringLiteral("oneshot-%1").arg(format));
        const QString id = enqueue(integration::kOneShotJob, {{QStringLiteral("game"), m_game},
                                                              {QStringLiteral("targetSdk"), 4},
                                                              {QStringLiteral("format"), format},
                                                              {QStringLiteral("output"), out},
                                                              {QStringLiteral("name"), QStringLiteral("One Shot App")}});
        QVERIFY(!id.isEmpty());
        QVERIFY(waitFinished(id));
        auto rec = m_ctx->queue().record(id);
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(describe(id)));
        QCOMPARE(rec->outcome->verification, Verification::Passed);
        const QString image = QDir(out).filePath(QStringLiteral("One Shot App (backport 4.xx).%1").arg(format));
        QCOMPARE(entriesOf(out),
                 (QStringList{QStringLiteral("FW 4xx PPSA05555 One Shot App (01.000.000) backport files.zip"), QFileInfo(image).fileName()}));
        QVERIFY(imageFile(image, QStringLiteral("eboot.bin")).startsWith("FAKE BACKPORT EBOOT sdk=4"));
        QVERIFY(imageFile(image, QStringLiteral("fakelib/libSceFakeBackport.sprx")).startsWith("fake library"));
        QCOMPARE(imageFile(image, QStringLiteral("Data/readme.txt")), QByteArray(4000, 'r'));
        checkGame();
        QVERIFY(noOverlap());
    }

    void fpkgBaseAndBothBackportPackages()
    {
        const QString out = freshDir(QStringLiteral("oneshot-fpkg"));
        const int before = int(starts().size());
        const QString id = enqueue(integration::kOneShotJob, {{QStringLiteral("game"), m_game9},
                                                              {QStringLiteral("targetSdk"), 9},
                                                              {QStringLiteral("format"), QStringLiteral("fpkg")},
                                                              {QStringLiteral("output"), out},
                                                              {QStringLiteral("bothFpkgGroups"), true}});
        QVERIFY(!id.isEmpty());
        QVERIFY(waitFinished(id, 300000));
        auto rec = m_ctx->queue().record(id);
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(describe(id)));
        // Two engine runs: the chosen firmware, then the other group's (SDK 4).
        QCOMPARE(starts().mid(before), (QStringList{QStringLiteral("backport 9"), QStringLiteral("backport 4")}));
        const QStringList pkgs = QDir(out).entryList({QStringLiteral("*.pkg")}, QDir::Files, QDir::Name);
        QVERIFY2(pkgs.contains(QStringLiteral("PPSA05559-backport-4xx.pkg")), qPrintable(pkgs.join(u',')));
        QVERIFY2(pkgs.contains(QStringLiteral("PPSA05559-backport-5xxplus.pkg")), qPrintable(pkgs.join(u',')));
        QCOMPARE(pkgs.size(), 3); // and the clean base package
        QVERIFY(QFileInfo(QDir(out).filePath(QStringLiteral("FW 9xx PPSA05559 One Shot App (01.000.000) backport files.zip"))).isFile());
        QVERIFY(QFileInfo(QDir(out).filePath(QStringLiteral("FW 4xx PPSA05559 One Shot App (01.000.000) backport files.zip"))).isFile());
        QVERIFY(rec->outcome->summary.contains(QStringLiteral("base package")));
        QCOMPARE(linkedFiles(m_game9), QStringList());
        QVERIFY(noOverlap());
    }

    // "Both backport packages": the second engine run (the other firmware
    // group's) fails. That package is an extra: the chosen one and the base
    // package are still made, with a warning.
    void fpkgTheOtherGroupFailing()
    {
        setMode("hold");
        const QString out = freshDir(QStringLiteral("oneshot-fpkg-second-fails"));
        const int before = int(starts().size());
        const QMap<QString, QByteArray> game9 = treeHashes(m_game9);
        const QString id = enqueue(integration::kOneShotJob, {{QStringLiteral("game"), m_game9},
                                                              {QStringLiteral("targetSdk"), 9},
                                                              {QStringLiteral("format"), QStringLiteral("fpkg")},
                                                              {QStringLiteral("output"), out},
                                                              {QStringLiteral("bothFpkgGroups"), true}});
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), before + 1, 30000);
        setMode("fail"); // what the second run reads when it starts
        go();            // the first run finishes
        QVERIFY(waitFinished(id, 300000));
        auto rec = m_ctx->queue().record(id);
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(describe(id)));
        QCOMPARE(starts().mid(before), (QStringList{QStringLiteral("backport 9"), QStringLiteral("backport 4")}));
        QVERIFY2(rec->outcome->warnings.join(u' ').contains(QStringLiteral("The other backport package (firmware 4.xx) could not be made")),
                 qPrintable(rec->outcome->warnings.join(u';')));
        const QStringList pkgs = QDir(out).entryList({QStringLiteral("*.pkg")}, QDir::Files, QDir::Name);
        QVERIFY2(pkgs.contains(QStringLiteral("PPSA05559-backport-5xxplus.pkg")), qPrintable(pkgs.join(u',')));
        QVERIFY2(!pkgs.contains(QStringLiteral("PPSA05559-backport-4xx.pkg")), qPrintable(pkgs.join(u',')));
        QCOMPARE(pkgs.size(), 2); // the chosen firmware's and the base package
        const QStringList zips = QDir(out).entryList({QStringLiteral("*.zip")}, QDir::Files, QDir::Name);
        QCOMPARE(zips, QStringList{QStringLiteral("FW 9xx PPSA05559 One Shot App (01.000.000) backport files.zip")});
        QVERIFY2(entriesOf(out).filter(QStringLiteral(".fw-stage")).isEmpty(), qPrintable(entriesOf(out).join(u',')));
        QCOMPARE(treeHashes(m_game9), game9);
        QCOMPARE(linkedFiles(m_game9), QStringList());
        QVERIFY(!bp::isEngineLocked());
        QVERIFY(noOverlap());
    }

    // The same, cancelled while the second run works: the first run's ZIP,
    // already in the output folder, goes again; nothing is left.
    void fpkgCancelledInTheSecondEngineRun()
    {
        setMode("hold");
        const QString out = freshDir(QStringLiteral("oneshot-fpkg-second-cancel"));
        const int before = int(starts().size());
        const QMap<QString, QByteArray> game9 = treeHashes(m_game9);
        const QString id = enqueue(integration::kOneShotJob, {{QStringLiteral("game"), m_game9},
                                                              {QStringLiteral("targetSdk"), 9},
                                                              {QStringLiteral("format"), QStringLiteral("fpkg")},
                                                              {QStringLiteral("output"), out},
                                                              {QStringLiteral("bothFpkgGroups"), true}});
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), before + 1, 30000);
        go(); // the first run finishes; the second one holds too
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), before + 2, 60000);
        QVERIFY(QFileInfo(QDir(out).filePath(QStringLiteral("FW 9xx PPSA05559 One Shot App (01.000.000) backport files.zip"))).isFile());
        m_ctx->queue().cancel(id);
        QVERIFY(waitFinished(id));
        QCOMPARE(m_ctx->queue().record(id)->state, JobState::Cancelled);
        QCOMPARE(entriesOf(out), QStringList());
        QVERIFY(!bp::isEngineLocked());
        QCOMPARE(treeHashes(m_game9), game9);
        QCOMPARE(linkedFiles(m_game9), QStringList());
        QVERIFY(noOverlap());
    }

    // FPKG with "Remove languages (beta)": the base package is built from a
    // staging tree without the removed languages; the dump keeps them.
    void fpkgWithLanguagesRemoved()
    {
        const QString out = freshDir(QStringLiteral("oneshot-fpkg-lang"));
        const QMap<QString, QByteArray> game9 = treeHashes(m_game9);
        QVERIFY(game9.contains(QStringLiteral("Data/ja-JP/text.bin")));
        const QString id = enqueue(integration::kOneShotJob, {{QStringLiteral("game"), m_game9},
                                                              {QStringLiteral("targetSdk"), 9},
                                                              {QStringLiteral("format"), QStringLiteral("fpkg")},
                                                              {QStringLiteral("output"), out},
                                                              {QStringLiteral("keepLanguages"), QJsonArray{QStringLiteral("en")}}});
        QVERIFY(!id.isEmpty());
        QVERIFY(waitFinished(id, 300000));
        auto rec = m_ctx->queue().record(id);
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(describe(id)));
        const QJsonObject languages = rec->outcome->details.value(QStringLiteral("languages")).toObject();
        QCOMPARE(languages.value(QStringLiteral("removedItems")).toInt(), 1);
        QVERIFY2(languages.value(QStringLiteral("removed")).toArray().at(0).toString().contains(QStringLiteral("ja-JP")),
                 qPrintable(QString::fromUtf8(QJsonDocument(languages).toJson(QJsonDocument::Compact))));
        QCOMPARE(rec->outcome->details.value(QStringLiteral("staging")).toString(), QStringLiteral("linked"));
        const QStringList pkgs = QDir(out).entryList({QStringLiteral("*.pkg")}, QDir::Files, QDir::Name);
        QVERIFY2(pkgs.contains(QStringLiteral("PPSA05559-backport-5xxplus.pkg")), qPrintable(pkgs.join(u',')));
        QCOMPARE(pkgs.size(), 2);
        // No staging tree left, in the output folder or anywhere a link could be.
        QVERIFY2(entriesOf(out).filter(QStringLiteral(".fw-stage")).isEmpty(), qPrintable(entriesOf(out).join(u',')));
        QCOMPARE(treeHashes(m_game9), game9);
        QCOMPARE(linkedFiles(m_game9), QStringList());
        QVERIFY(noOverlap());
    }

    void cancelWhileTheEngineWorks()
    {
        setMode("hold");
        const QString out = freshDir(QStringLiteral("oneshot-cancel"));
        const int before = int(starts().size());
        const QString id = enqueue(integration::kOneShotJob, {{QStringLiteral("game"), m_game},
                                                              {QStringLiteral("targetSdk"), 4},
                                                              {QStringLiteral("format"), QStringLiteral("exfat")},
                                                              {QStringLiteral("output"), out}});
        QTRY_COMPARE_WITH_TIMEOUT(starts().size(), before + 1, 30000);
        m_ctx->queue().cancel(id);
        QVERIFY(waitFinished(id));
        QCOMPARE(m_ctx->queue().record(id)->state, JobState::Cancelled);
        QCOMPARE(entriesOf(out), QStringList());
        QVERIFY(!bp::isEngineLocked());
        checkGame();
    }

    // ---- the page ------------------------------------------------------------------------

    void pageQueuesWhatItShows()
    {
        m_window->navigate(QStringLiteral("oneshot"));
        auto* p = page();
        p->setGameFolder(m_game);
        QTRY_VERIFY_WITH_TIMEOUT(p->hasGame(), 15000);
        QCOMPARE(p->game().titleId, QStringLiteral("PPSA05555"));
        // Defaults: firmware 4.xx, exFAT, language removal off, the ZIP kept.
        QJsonObject params = p->jobParameters();
        QCOMPARE(params.value(QStringLiteral("game")).toString(), m_game);
        QCOMPARE(params.value(QStringLiteral("targetSdk")).toInt(), 4);
        QCOMPARE(params.value(QStringLiteral("format")).toString(), QStringLiteral("exfat"));
        QCOMPARE(params.value(QStringLiteral("keepBackportZip")).toBool(), true);
        QVERIFY(!params.contains(QStringLiteral("keepLanguages")));
        QVERIFY(!params.contains(QStringLiteral("offline")));
        QVERIFY(!params.value(QStringLiteral("name")).toString().isEmpty());
        QCOMPARE(QDir::cleanPath(params.value(QStringLiteral("output")).toString()), QFileInfo(m_game).absolutePath());
        QVERIFY(!p->languagesOn());
        QVERIFY(p->betaNote().isEmpty());

        p->setFormat(QStringLiteral("ffpfs"));
        QCOMPARE(p->jobParameters().value(QStringLiteral("format")).toString(), QStringLiteral("ffpfs"));
        p->setFormat(QStringLiteral("zstdimage"));
        QCOMPARE(p->jobParameters().value(QStringLiteral("format")).toString(), QStringLiteral("zstdimage"));
        p->setFormat(QStringLiteral("fpkg"));
        params = p->jobParameters();
        QCOMPARE(params.value(QStringLiteral("format")).toString(), QStringLiteral("fpkg"));
        QCOMPARE(params.value(QStringLiteral("bothFpkgGroups")).toBool(true), false);
        QVERIFY(!params.contains(QStringLiteral("name"))); // the publisher names packages
        QVERIFY2(p->explanation().contains(QStringLiteral("base package")), qPrintable(p->explanation()));

        // The beta option: off by default, the beta text when on, the languages kept.
        QAbstractButton* langs = nullptr;
        for (auto* b : p->findChildren<QAbstractButton*>())
            if (b->accessibleName() == QLatin1String("Remove languages (beta)"))
                langs = b;
        QVERIFY(langs);
        QVERIFY(!langs->isChecked());
        langs->click();
        QVERIFY(p->languagesOn());
        QVERIFY2(p->betaNote().startsWith(QStringLiteral("Beta:")), qPrintable(p->betaNote()));
        QVERIFY(p->betaNote().contains(QStringLiteral("GitHub")));
        QTRY_VERIFY_WITH_TIMEOUT(!p->languageCodes().isEmpty(), 15000);
        QCOMPARE(p->languageCodes(), (QStringList{QStringLiteral("en"), QStringLiteral("ja")}));
        QCOMPARE(p->jobParameters().value(QStringLiteral("keepLanguages")).toArray(), QJsonArray{QStringLiteral("en")});
        langs->click();
        QVERIFY(p->betaNote().isEmpty());
        QVERIFY(!p->jobParameters().contains(QStringLiteral("keepLanguages")));

        // A firmware above the game's own SDK needs no backport: nothing is queued.
        p->setFormat(QStringLiteral("exfat"));
        p->setTargetSdk(7);
        const int jobsBefore = int(m_ctx->queue().records().size());
        p->primaryButton()->click();
        QCOMPARE(int(m_ctx->queue().records().size()), jobsBefore);
        p->setTargetSdk(4);

        // One Shot: the job the page shows, then its result.
        const QString out = freshDir(QStringLiteral("page-out"));
        p->setOutputFolder(out);
        const QJsonObject shown = p->jobParameters();
        p->primaryButton()->click();
        QTRY_COMPARE_WITH_TIMEOUT(int(m_ctx->queue().records().size()), jobsBefore + 1, 5000);
        const JobRecord rec = m_ctx->queue().records().back();
        QCOMPARE(rec.kind, integration::kOneShotJob);
        QCOMPARE(rec.parameters, shown);
        QVERIFY(waitFinished(rec.id));
        QVERIFY2(m_ctx->queue().record(rec.id)->state == JobState::Succeeded, qPrintable(describe(rec.id)));
        QVERIFY(QFileInfo(QDir(out).filePath(shown.value(QStringLiteral("name")).toString() + QStringLiteral(" (backport 4.xx).exfat"))).isFile());
        checkGame();
    }

    // The page says what is free and what the result needs, and refuses at
    // once what cannot fit; room made since is noticed without a new form.
    void aFullDriveIsRefusedOnThePage()
    {
        m_window->navigate(QStringLiteral("oneshot"));
        auto* p = page();
        p->showForm();
        p->setTargetSdk(4);
        p->setFormat(QStringLiteral("exfat"));
        p->setGameFolder(m_game);
        QTRY_VERIFY_WITH_TIMEOUT(p->hasGame(), 15000);
        std::atomic<qint64> free{1000};
        pages::setDriveSpaceHookForTests([&](const QString&) { return pages::DriveSpace{true, free.load(), QStringLiteral("X:")}; });
        const auto unhook = qScopeGuard([] { pages::setDriveSpaceHookForTests({}); });
        p->setOutputFolder(freshDir(QStringLiteral("full-out")));
        QTRY_VERIFY_WITH_TIMEOUT(!p->freeSpaceNote()->problem().isEmpty(), 5000);
        QVERIFY2(p->freeSpaceNote()->text().startsWith(QStringLiteral("Not enough space on X:. About ")), qPrintable(p->freeSpaceNote()->text()));
        const auto jobs = [&] { return int(m_ctx->queue().records().size()); };
        const int before = jobs();
        p->primaryButton()->click();
        QCOMPARE(jobs(), before);
        // Compressed as packs it may still fit: said, not refused.
        p->setFormat(QStringLiteral("zstdimage"));
        QTRY_VERIFY_WITH_TIMEOUT(p->freeSpaceNote()->text().contains(QStringLiteral("Up to ")), 5000);
        QVERIFY(p->freeSpaceNote()->problem().isEmpty());
        p->setFormat(QStringLiteral("exfat"));
        QTRY_VERIFY_WITH_TIMEOUT(!p->freeSpaceNote()->problem().isEmpty(), 5000);
        // Room was made: the button asks the drive again before it refuses.
        free = 500LL << 30;
        p->primaryButton()->click();
        QCOMPARE(jobs(), before + 1);
        const QString id = m_ctx->queue().records().back().id;
        QVERIFY(waitFinished(id));
        QVERIFY2(m_ctx->queue().record(id)->state == JobState::Succeeded, qPrintable(describe(id)));
        p->showForm();
        QVERIFY2(p->freeSpaceNote()->text().startsWith(QStringLiteral("500.0 GB free on X:. About ")), qPrintable(p->freeSpaceNote()->text()));
        checkGame();
    }

    // A folder with several games lists them, as Build image does.
    void aFolderWithSeveralGamesOffersThem()
    {
        const QString shelf = freshDir(QStringLiteral("shelf"));
        QVERIFY(makeDump(shelf + QStringLiteral("/PPSA05551-app"), QStringLiteral("PPSA05551"), 9));
        QVERIFY(makeDump(shelf + QStringLiteral("/PPSA05552-app"), QStringLiteral("PPSA05552"), 9));
        m_window->navigate(QStringLiteral("oneshot"));
        auto* p = page();
        p->showForm();
        p->setGameFolder(shelf);
        QTRY_VERIFY_WITH_TIMEOUT(p->gameRoots()->isVisibleTo(p), 15000);
        QVERIFY(!p->hasGame());
        const auto rows = p->gameRoots()->findChildren<QAbstractButton*>(Qt::FindDirectChildrenOnly);
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows.at(1)->accessibleName(), QStringLiteral("Use PPSA05552-app"));
        rows.at(1)->click();
        QTRY_VERIFY_WITH_TIMEOUT(p->hasGame(), 15000);
        QCOMPARE(p->game().titleId, QStringLiteral("PPSA05552"));
        QVERIFY(!p->gameRoots()->isVisibleTo(p));
    }

    void pageDemoStates()
    {
        auto* p = page();
        QCOMPARE(p->demoStates(), (QStringList{QStringLiteral("ready"), QStringLiteral("fpkg-beta")}));
        p->applyDemoState(QStringLiteral("fpkg-beta"));
        QVERIFY(p->languagesOn());
        QVERIFY(p->betaNote().startsWith(QStringLiteral("Beta:")));
        QCOMPARE(p->format(), QStringLiteral("fpkg"));
        p->clearDemoState();
        QVERIFY(!p->languagesOn());
        QVERIFY(!p->hasGame());
    }

    // "Which format do I need?" is on One Shot's Format card too and selects
    // One Shot's tiles (its packed folder has another value than Build image's).
    void theFormatHelperSelectsTheTile()
    {
        using namespace pages::formathelp;
        using pages::FormatHelperSheet;
        m_window->navigate(QStringLiteral("oneshot"));
        pages::OneShotPage* p = page();
        QVERIFY(p);
        p->setFormat(QStringLiteral("exfat"));
        const auto sheet = [p] { return qobject_cast<FormatHelperSheet*>(p->formatHelperSheet()); };
        const auto gone = [p] { return p->formatHelperSheet() == nullptr; };
        QVERIFY(p->formatHelpLink() && !p->formatHelpLink()->isHidden());
        emit p->formatHelpLink()->activated();
        QVERIFY(sheet());
        QCOMPARE(sheet()->use(), Use::MountImage);
        sheet()->close(0);
        QVERIFY(QTest::qWaitFor(gone, 3000));
        QCOMPARE(p->format(), QStringLiteral("exfat"));
        const QList<std::pair<Use, QString>> cases = {{Use::Folder, QStringLiteral("zstdfolder")},
                                                      {Use::InstallPackage, QStringLiteral("fpkg")},
                                                      {Use::KrakenMod, QStringLiteral("zstdimage")},
                                                      {Use::MountImage, QStringLiteral("ffpfsc")}};
        for (const auto& [use, format] : cases) {
            p->openFormatHelper();
            QVERIFY(sheet());
            sheet()->setUse(use);
            sheet()->setWish(Wish::SmallestFile);
            sheet()->close(FormatHelperSheet::kUseButton);
            QVERIFY(QTest::qWaitFor(gone, 3000));
            QCOMPARE(p->format(), format);
            p->openFormatHelper();
            QVERIFY(sheet());
            QCOMPARE(sheet()->use(), use);
            sheet()->close(0);
            QVERIFY(QTest::qWaitFor(gone, 3000));
        }
        p->setFormat(QStringLiteral("exfat"));
    }
};

QTEST_MAIN(TstOneShotApp)
#include "tst_oneshot_app.moc"
