// The Backport tab's own rules, driven through the real page in the real main
// window with a stand-in engine (a small command script that speaks the worker
// protocol and waits to be cancelled), so no real engine and no real game is
// involved. The PS5 Backport settings, ledger and data folders are temporary
// ones (D97BETA_CONFIG_DIR / D97BETA_DATA_DIR), never the user's.
//
//  * one worker at a time: a second start while the destinations are checked
//    is ignored, the shortcut never cancels, and a scan that ends during a run
//    leaves the run alone;
//  * the shared settings.json is merged, not replaced; a damaged one is left
//    as it is; folders are written with native separators;
//  * the AMPR / PlayGo sheet checks the choice without closing;
//  * "Clear list" asks before it forgets the scan locations, also when the
//    list is empty; ticks survive a scan that is restarted.

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/backport/BackportCore.h"
#include "app/backport/BackportHost.h"
#include "app/backport/EngineLock.h"
#include "app/pages/AboutPage.h"
#include "app/pages/BackportPage.h"
#include "app/pages/DumpCheckSheet.h"
#include "app/services/LiveKlog.h"
#include "app/ui/Components.h"
#include "app/ui/Sheet.h"
#include "app/ui/Theme.h"
#include "app/ui/Widgets.h"
#include "core/Paths.h"
#include "support/TestSupport.h"

#include <QAbstractButton>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QClipboard>
#include <QUrlQuery>
#include <QPushButton>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QSortFilterProxyModel>
#include <QSpinBox>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTextEdit>
#include <QTimer>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

using namespace fw;

namespace {

const char* const kFakeEngine =
    "@echo off\r\n"
    "findstr /c:\"selftest\" \"%~2\" >nul 2>&1\r\n"
    "if not errorlevel 1 goto selftest\r\n"
    "copy /y \"%~2\" \"%~dp0last-job.json\" >nul 2>&1\r\n"
    "type \"%~2\">>\"%~dp0jobs.log\"\r\n"
    "echo.>>\"%~dp0jobs.log\"\r\n"
    "echo start>>\"%~dp0starts.log\"\r\n"
    "echo {\"event\":\"progress\",\"stage\":\"BASELINE\",\"label\":\"Working\",\"detail\":\"\",\"pct\":10,\"phase\":\"engine\"}\r\n"
    "if exist \"%~dp0question.json\" goto ask\r\n"
    "if exist \"%~dp0results\\*.json\" goto queued\r\n"
    "if exist \"%~dp0result.json\" goto canned\r\n"
    "if exist \"%~dp0hold.flag\" goto hold\r\n"
    "set /p LINE=\r\n"
    "echo {\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Cancelled by the test\"}\r\n"
    "exit /b 0\r\n"
    // question.json: a job that asks for the import check question sends it,
    // notes the answer in answers.log and ends as the real worker does.
    ":ask\r\n"
    "findstr /c:\"ask_import_risk\" \"%~2\" >nul 2>&1\r\n"
    "if errorlevel 1 goto built\r\n"
    "type \"%~dp0question.json\"\r\n"
    "set LINE=\r\n"
    "set /p LINE=\r\n"
    "echo %LINE%>>\"%~dp0answers.log\"\r\n"
    "if \"%LINE%\"==\"answer build\" goto built\r\n"
    "if \"%LINE%\"==\"answer skip\" goto skipped\r\n"
    "echo {\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Cancelled at the question\"}\r\n"
    "exit /b 0\r\n"
    ":skipped\r\n"
    "echo {\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Skipped at the question\",\"import_risk\":{\"answer\":\"skip\"}}\r\n"
    "exit /b 0\r\n"
    ":built\r\n"
    "echo {\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Built after the question\"}\r\n"
    "exit /b 0\r\n"
    // hold.flag: this job waits for go.flag instead of stdin and then ends DONE
    // (the next job of the run starts as usual).
    ":hold\r\n"
    "if not exist \"%~dp0go.flag\" goto hold\r\n"
    "del \"%~dp0hold.flag\" \"%~dp0go.flag\" >nul 2>&1\r\n"
    "echo {\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Done by the test\"}\r\n"
    "exit /b 0\r\n"
    // result.json: this job's result line, given by the test (used once).
    ":canned\r\n"
    "type \"%~dp0result.json\"\r\n"
    "del \"%~dp0result.json\" >nul 2>&1\r\n"
    "exit /b 0\r\n"
    // results\<n>.json: the next jobs' result lines, one file per job, in name order.
    ":queued\r\n"
    "for %%f in (\"%~dp0results\\*.json\") do (\r\n"
    "type \"%%f\"\r\n"
    "del \"%%f\"\r\n"
    "exit /b 0\r\n"
    ")\r\n"
    "exit /b 0\r\n"
    ":selftest\r\n"
    "echo {\"event\":\"result\",\"status\":\"DONE\",\"revision\":\"fake-0001\"}\r\n"
    "exit /b 0\r\n";

// The same stand-in for Linux and macOS (a /bin/sh script).
const char* const kFakeEngineSh =
    "#!/bin/sh\n"
    "d=$(dirname \"$0\")\n"
    "if grep -q selftest \"$2\" 2>/dev/null; then\n"
    "  echo '{\"event\":\"result\",\"status\":\"DONE\",\"revision\":\"fake-0001\"}'\n"
    "  exit 0\n"
    "fi\n"
    "cp \"$2\" \"$d/last-job.json\"\n"
    "cat \"$2\" >> \"$d/jobs.log\"\n"
    "echo >> \"$d/jobs.log\"\n"
    "echo start >> \"$d/starts.log\"\n"
    "echo '{\"event\":\"progress\",\"stage\":\"BASELINE\",\"label\":\"Working\",\"detail\":\"\",\"pct\":10,\"phase\":\"engine\"}'\n"
    "if [ -f \"$d/question.json\" ]; then\n"
    "  LINE='answer build'\n"
    "  if grep -q ask_import_risk \"$2\"; then\n"
    "    cat \"$d/question.json\"\n"
    "    read LINE\n"
    "    echo \"$LINE\" >> \"$d/answers.log\"\n"
    "  fi\n"
    "  case \"$LINE\" in\n"
    "  'answer build') echo '{\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Built after the question\"}' ;;\n"
    "  'answer skip') echo '{\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Skipped at the question\",\"import_risk\":{\"answer\":\"skip\"}}' ;;\n"
    "  *) echo '{\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Cancelled at the question\"}' ;;\n"
    "  esac\n"
    "  exit 0\n"
    "fi\n"
    "for f in \"$d\"/results/*.json; do\n"
    "  if [ -f \"$f\" ]; then cat \"$f\"; rm -f \"$f\"; exit 0; fi\n"
    "done\n"
    "if [ -f \"$d/result.json\" ]; then\n"
    "  cat \"$d/result.json\"\n"
    "  rm -f \"$d/result.json\"\n"
    "  exit 0\n"
    "fi\n"
    "if [ -f \"$d/hold.flag\" ]; then\n"
    "  while [ ! -f \"$d/go.flag\" ]; do sleep 0.05; done\n"
    "  rm -f \"$d/hold.flag\" \"$d/go.flag\"\n"
    "  echo '{\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Done by the test\"}'\n"
    "  exit 0\n"
    "fi\n"
    "read LINE\n"
    "echo '{\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Cancelled by the test\"}'\n"
    "exit 0\n";

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QJsonObject readJson(const QString& path) { return QJsonDocument::fromJson(readAll(path)).object(); }

QStringList rootsOf(const QJsonObject& settings)
{
    QStringList out;
    for (const QJsonValue& v : settings.value(QStringLiteral("scan_roots")).toArray())
        out << v.toString();
    return out;
}

void makeGame(const QString& folder)
{
    QDir().mkpath(folder);
    QFile e(folder + QStringLiteral("/eboot.bin"));
    if (e.open(QIODevice::WriteOnly))
        e.write(QByteArray("\x7f" "ELF", 4) + QByteArray(64, 0));
}

} // namespace

class TstPagesbBackport : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;
    QString m_games, m_many, m_out, m_bak, m_settingsFile, m_startsLog;
    QTimer m_sheetWatch;
    QStringList m_sheetsSeen;
    // A sheet runs its own event loop, so whatever a test does with one is
    // done from the watcher: the next sheet that has a button `m_expectButton`
    // is handed to `m_expectDo`.
    QString m_expectButton;
    std::function<void(ui::Sheet*)> m_expectDo;
    bool m_expectMet = false;
    void expectSheet(const QString& button, std::function<void(ui::Sheet*)> then)
    {
        m_expectButton = button;
        m_expectDo = std::move(then);
        m_expectMet = false;
    }
    static constexpr int kMany = 1200;

    pages::BackportPage* page() { return m_window->findChild<pages::BackportPage*>(); }
    QTableView* table()
    {
        for (auto* t : page()->findChildren<QTableView*>())
            if (t->accessibleName() == QLatin1String("Games"))
                return t;
        return nullptr;
    }
    pages::BackportGameModel* model()
    {
        auto* proxy = qobject_cast<QSortFilterProxyModel*>(table()->model());
        return proxy ? qobject_cast<pages::BackportGameModel*>(proxy->sourceModel()) : nullptr;
    }
    int rows() { return model() ? model()->rowCount() : -1; }
    pages::BackportRow* rowOf(const QString& titleId)
    {
        if (!model())
            return nullptr;
        for (auto& r : model()->rows())
            if (r.game.titleId == titleId)
                return &r;
        return nullptr;
    }
    // Only these games are ticked.
    void tickOnly(const QStringList& titleIds)
    {
        for (auto& r : model()->rows())
            r.checked = titleIds.contains(r.game.titleId);
        model()->allChanged();
    }
    QComboBox* sdkBox()
    {
        for (auto* c : page()->findChildren<QComboBox*>())
            if (c->accessibleName() == QLatin1String("Target SDK"))
                return c;
        return nullptr;
    }
    QAbstractButton* offlineSwitch()
    {
        for (auto* b : page()->findChildren<QAbstractButton*>())
            if (b->accessibleName() == QLatin1String("Offline mode (skip PSN sign-in)"))
                return b;
        return nullptr;
    }
    QAbstractButton* sdkRaiseSwitch()
    {
        for (auto* b : page()->findChildren<QAbstractButton*>())
            if (b->accessibleName() == QLatin1String("Allow a Target SDK above a game's own SDK (experimental)"))
                return b;
        return nullptr;
    }
    QString activity()
    {
        for (auto* t : page()->findChildren<QTextEdit*>())
            if (t->accessibleName() == QLatin1String("Activity"))
                return t->toPlainText();
        return {};
    }
    int starts() { return int(readAll(m_startsLog).count('\n')); }
    QPushButton* headerButton(const QString& text)
    {
        for (auto* b : page()->findChildren<QPushButton*>())
            if (b->text() == text)
                return b;
        return nullptr;
    }
    ui::Sheet* openSheet()
    {
        ui::Sheet* top = nullptr;
        for (auto* s : m_window->findChildren<ui::Sheet*>())
            if (s->isVisible())
                top = s;
        return top;
    }
    static QStringList texts(ui::Sheet* s)
    {
        QStringList out;
        for (auto* l : s->findChildren<QLabel*>())
            if (!l->text().isEmpty())
                out << l->text();
        return out;
    }
    static QPushButton* sheetButton(ui::Sheet* s, const QString& text)
    {
        for (auto* b : s->findChildren<QPushButton*>())
            if (b->text() == text)
                return b;
        return nullptr;
    }
    // Clicks from the event loop, as a user does (a sheet runs its own loop).
    static void clickLater(QPushButton* b) { QMetaObject::invokeMethod(b, &QPushButton::click, Qt::QueuedConnection); }
    bool waitIdle(int ms = 30000)
    {
        return QTest::qWaitFor([this] { return !page()->isBusy(); }, ms);
    }
    bool cancelRun()
    {
        QPushButton* cancel = headerButton(QStringLiteral("Cancel"));
        if (!cancel)
            return false;
        clickLater(cancel);
        return waitIdle();
    }
    // Every job the stand-in engine was given, in order.
    QList<QJsonObject> jobs()
    {
        QList<QJsonObject> out;
        for (const QByteArray& line : readAll(m_root.filePath(QStringLiteral("engine/jobs.log"))).split('\n'))
            if (!line.trimmed().isEmpty())
                out << QJsonDocument::fromJson(line.trimmed()).object();
        return out;
    }
    // The next jobs' results (one per job, in this order).
    void queueResults(const QList<QJsonObject>& results)
    {
        QDir(m_root.filePath(QStringLiteral("engine/results"))).removeRecursively();
        int n = 0;
        for (QJsonObject r : results) {
            r.insert(QStringLiteral("event"), QStringLiteral("result"));
            QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("engine/results/%1.json").arg(++n)),
                                          QJsonDocument(r).toJson(QJsonDocument::Compact) + '\n'));
        }
    }
    // Opens a menu, notes its entries and chooses `text` in it (false when it
    // has no such entry).
    bool chooseInMenu(const std::function<void()>& open, const QString& text, QStringList* entries = nullptr)
    {
        bool found = false;
        QTimer poll;
        poll.setInterval(20);
        connect(&poll, &QTimer::timeout, this, [&] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!menu)
                return;
            poll.stop();
            QAction* chosen = nullptr;
            for (QAction* a : menu->actions()) {
                if (entries && !a->isSeparator())
                    *entries << a->text();
                if (!text.isEmpty() && a->text() == text && a->isEnabled())
                    chosen = a;
            }
            found = chosen;
            if (!chosen) {
                menu->close();
                return;
            }
            menu->setActiveAction(chosen); // as a user chooses it with the keyboard
            QTest::keyClick(menu, Qt::Key_Return);
        });
        poll.start();
        open();
        return found;
    }
    bool chooseInRowMenu(const QString& titleId, const QString& text, QStringList* entries = nullptr)
    {
        const int i = model()->indexOfKey(rowOf(titleId)->game.key);
        auto* proxy = qobject_cast<QSortFilterProxyModel*>(table()->model());
        const QModelIndex at = proxy->mapFromSource(model()->index(i, pages::BackportGameModel::TitleCol));
        table()->setCurrentIndex(at);
        table()->selectionModel()->select(at, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        return chooseInMenu([this, at] { emit table()->customContextMenuRequested(table()->visualRect(at).center()); }, text, entries);
    }
    bool chooseInToolsMenu(const QString& text, QStringList* entries = nullptr)
    {
        return chooseInMenu([this] { headerButton(QStringLiteral("More tools"))->click(); }, text, entries);
    }
    template <typename W> W* named(const char* accessibleName)
    {
        for (auto* w : page()->findChildren<W*>())
            if (w->accessibleName() == QLatin1String(accessibleName))
                return w;
        return nullptr;
    }
    // The dump check says this of every folder unless a test says otherwise.
    static void cleanDumps()
    {
        pages::BackportPage::setDumpCheckForTests([](const QString&, const QString&) {
            bp::dumpcheck::Report r;
            r.verdict = QStringLiteral("OK");
            r.summary = QStringLiteral("Dump check: fine");
            return r;
        });
    }
    QStringList answers()
    {
        QStringList out;
        for (const QByteArray& l : readAll(m_root.filePath(QStringLiteral("engine/answers.log"))).split('\n'))
            if (!l.trimmed().isEmpty())
                out << QString::fromLatin1(l.trimmed());
        return out;
    }
    // The games of the scan locations listed again (a demo state clears the list).
    bool listed()
    {
        m_window->navigate(QStringLiteral("backport"));
        if (!rowOf(QStringLiteral("PPSA10001")) || !rowOf(QStringLiteral("PPSA10002")))
            page()->refresh();
        return QTest::qWaitFor([this] { return rowOf(QStringLiteral("PPSA10001")) && rowOf(QStringLiteral("PPSA10002")); }, 60000)
            && QTest::qWaitFor([this] { return headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(); }, 30000);
    }
    ui::IconButton* extraButton()
    {
        for (auto* b : page()->findChildren<ui::IconButton*>())
            if (b->accessibleName() == QLatin1String("Extra builds (other SDKs, PS5 Pro)"))
                return b;
        return nullptr;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        bp::setForeignEngineCheckForTests([] { return false; }); // whatever else runs on this PC
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_root.filePath(QStringLiteral("qsettings")));
        qputenv("D97BETA_CONFIG_DIR", QDir::toNativeSeparators(m_root.filePath(QStringLiteral("bp-config"))).toUtf8());
        qputenv("D97BETA_DATA_DIR", QDir::toNativeSeparators(m_root.filePath(QStringLiteral("bp-data"))).toUtf8());
        qputenv("D97BETA_ENGINE_HOME", QDir::toNativeSeparators(m_root.filePath(QStringLiteral("bp-engine-home"))).toUtf8());
        QVERIFY(bp::folders().configDir.startsWith(QDir::fromNativeSeparators(m_root.path()), Qt::CaseInsensitive));
        m_settingsFile = bp::folders().settingsPath;

#ifdef Q_OS_WIN
        const QString engine = m_root.filePath(QStringLiteral("engine/fake-engine.cmd"));
        QVERIFY(fwtest::writeTextFile(engine, kFakeEngine));
#else
        const QString engine = m_root.filePath(QStringLiteral("engine/fake-engine.sh"));
        QVERIFY(fwtest::writeTextFile(engine, kFakeEngineSh));
        QVERIFY(QFile::setPermissions(engine, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
#endif
        qputenv("FW_BACKPORT_ENGINE", QDir::toNativeSeparators(engine).toUtf8());
        m_startsLog = m_root.filePath(QStringLiteral("engine/starts.log"));
        cleanDumps(); // the games here are a few bytes, which the real check would stop

        m_games = m_root.filePath(QStringLiteral("games"));
        m_many = m_root.filePath(QStringLiteral("many"));
        m_out = m_root.filePath(QStringLiteral("out/Backports"));
        m_bak = m_root.filePath(QStringLiteral("out/Originals"));
        for (int i = 1; i <= 3; ++i)
            makeGame(QDir(m_games).filePath(QStringLiteral("PPSA1000%1 Game %1").arg(i)));
        // One game folder already carries a backport's libraries (not this
        // program's own set): the AMPR / PlayGo switch accepts it as a source.
        QVERIFY(fwtest::writeTextFile(QDir(m_games).filePath(QStringLiteral("PPSA10001 Game 1/fakelib/libSceAgc.sprx")), "not the canonical library"));
        for (int i = 0; i < kMany; ++i)
            makeGame(QDir(m_many).filePath(QStringLiteral("PPSA2%1 Filler").arg(i, 4, 10, QLatin1Char('0'))));

        QVERIFY(fwtest::writeTextFile(
            m_settingsFile,
            QJsonDocument(QJsonObject{{QStringLiteral("scan_roots"), QJsonArray{QDir::toNativeSeparators(m_games)}},
                                      {QStringLiteral("output_dir"), QDir::toNativeSeparators(m_out)},
                                      {QStringLiteral("backup_dir"), QDir::toNativeSeparators(m_bak)},
                                      {QStringLiteral("scan_depth"), 6},
                                      {QStringLiteral("klog_ip"), QStringLiteral("10.0.0.9")},
                                      {QStringLiteral("future_key"), QJsonObject{{QStringLiteral("keep"), true}}}})
                .toJson()));

        // Game 3 has a backport applied (ledger and journal say so), and the
        // Library knows that game: it must hear about it.
        const QString game3 = QDir(m_games).filePath(QStringLiteral("PPSA10003 Game 3"));
        const QString journal = m_root.filePath(QStringLiteral("out/Originals/_backport_details/PPSA10003/APPLY_JOURNAL.json"));
        QVERIFY(fwtest::writeTextFile(journal, R"({"state":"APPLIED"})"));
        QVERIFY(fwtest::writeTextFile(
            bp::folders().ledgerPath,
            QJsonDocument(QJsonObject{{QStringLiteral("applied"),
                                       QJsonArray{QJsonObject{{QStringLiteral("game_dir"), QDir::toNativeSeparators(game3)},
                                                              {QStringLiteral("state"), QStringLiteral("APPLIED")},
                                                              {QStringLiteral("journal"), QDir::toNativeSeparators(journal)},
                                                              {QStringLiteral("started_at"), QStringLiteral("2026-01-01T10:00:00")},
                                                              {QStringLiteral("applied_at"), QStringLiteral("2026-01-01 10:05")}}}}})
                .toJson()));
        QVERIFY(fwtest::writeTextFile(
            QDir(Paths::dataDir()).filePath(QStringLiteral("library.json")),
            QJsonDocument(QJsonObject{{QStringLiteral("folders"), QJsonArray{}},
                                      {QStringLiteral("games"),
                                       QJsonArray{QJsonObject{{QStringLiteral("info"), QJsonObject{{QStringLiteral("folder"), game3},
                                                                                                   {QStringLiteral("title"), QStringLiteral("Game 3")},
                                                                                                   {QStringLiteral("isGame"), true}}},
                                                              {QStringLiteral("status"), QString()},
                                                              {QStringLiteral("lastSeen"), QStringLiteral("2026-01-01T09:00:00")}}}}})
                .toJson()));

        qunsetenv("FW_OFFLINE"); // the page behaves as for a user: it scans, prepares the engine and saves its settings
        theme::apply(qApp);
        m_ctx = std::make_unique<AppContext>();
        QVERIFY(m_ctx->initialize().ok());
        // With FW_OFFLINE gone this setting is what keeps the window off the network.
        QVERIFY(m_ctx->settings().setValue(QStringLiteral("general.checkForUpdatesOnStart"), false).ok());
        m_window = std::make_unique<MainWindow>(*m_ctx);
        m_window->resize(1440, 920);
        m_window->show();

        // Sheets nobody is waiting for are answered the careful way (never
        // "Save logs ZIP": that writes to the Desktop).
        m_sheetWatch.setInterval(100);
        connect(&m_sheetWatch, &QTimer::timeout, this, [this] {
            ui::Sheet* s = openSheet();
            if (!s)
                return;
            if (m_expectDo && sheetButton(s, m_expectButton)) {
                const auto then = std::move(m_expectDo);
                m_expectDo = nullptr;
                m_expectMet = true;
                then(s);
                return;
            }
            for (const QString& safe : {QStringLiteral("Continue"), QStringLiteral("No"), QStringLiteral("OK")})
                if (QPushButton* b = sheetButton(s, safe)) {
                    m_sheetsSeen << texts(s).join(QStringLiteral(" | "));
                    b->click();
                    return;
                }
        });
        m_sheetWatch.start();
    }

    void cleanupTestCase()
    {
        if (auto* p = page(); p && p->isBusy())
            p->cancelAndWait(30000);
        m_sheetWatch.stop();
        m_window.reset();
        m_ctx.reset();
        if (!m_sheetsSeen.isEmpty())
            qInfo().noquote() << "sheets answered by the watcher:\n " << m_sheetsSeen.join(QStringLiteral("\n  "));
    }

    // A test that failed half-way must not leave its run to the next one.
    void init()
    {
        if (!m_window)
            return;
        if (auto* p = page(); p && p->isBusy())
            p->cancelAndWait(30000);
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 5000);
    }

    void scansAndPreparesTheEngine()
    {
        m_window->navigate(QStringLiteral("backport"));
        QVERIFY(page());
        QTRY_COMPARE_WITH_TIMEOUT(rows(), 3, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(page()->statusContext().contains(QStringLiteral("Ready")), 30000);
        QVERIFY(!page()->isBusy());
        QCOMPARE(starts(), 0); // the self-test is not a run

        // The applied backport is seen, and the Library is told.
        const pages::BackportRow* applied = nullptr;
        for (const auto& r : model()->rows())
            if (r.game.titleId == QLatin1String("PPSA10003"))
                applied = &r;
        QVERIFY(applied);
        QCOMPARE(applied->status, QStringLiteral("Backport applied"));
        QVERIFY(!applied->checked);
        const QString library = QDir(Paths::dataDir()).filePath(QStringLiteral("library.json"));
        QTRY_COMPARE_WITH_TIMEOUT(readJson(library).value(QStringLiteral("games")).toArray().first().toObject().value(QStringLiteral("status")).toString(),
                                  QStringLiteral("Backported"), 10000);
        QCOMPARE(readJson(library).value(QStringLiteral("games")).toArray().first().toObject().value(QStringLiteral("lastSeen")).toString(),
                 QStringLiteral("2026-01-01T09:00:00")); // not "recently added" because of it
    }

    void settingsFileIsMergedNotReplaced()
    {
        // The standalone program adds a location and a key after this app loaded the file.
        const QString theirs = m_root.filePath(QStringLiteral("their-location"));
        QDir().mkpath(theirs);
        QJsonObject o = readJson(m_settingsFile);
        QJsonArray roots = o.value(QStringLiteral("scan_roots")).toArray();
        roots.append(QDir::toNativeSeparators(theirs));
        o.insert(QStringLiteral("scan_roots"), roots);
        o.insert(QStringLiteral("geometry"), QStringLiteral("900x700+10+10"));
        QVERIFY(fwtest::writeTextFile(m_settingsFile, QJsonDocument(o).toJson()));

        // A folder is added here (as Library › Backport... does, with a list).
        const QString mine = m_root.filePath(QStringLiteral("my-location"));
        QDir().mkpath(mine);
        page()->navigateWith({{QStringLiteral("folders"), QStringList{mine}}});
        o = readJson(m_settingsFile);
        const QStringList now = rootsOf(o);
        QVERIFY2(now.contains(QDir::toNativeSeparators(theirs)), qPrintable(now.join(u'|'))); // not rolled back
        QVERIFY(now.contains(QDir::toNativeSeparators(mine)));
        QVERIFY(now.contains(QDir::toNativeSeparators(m_games)));
        QCOMPARE(o.value(QStringLiteral("geometry")).toString(), QStringLiteral("900x700+10+10"));
        QCOMPARE(o.value(QStringLiteral("klog_ip")).toString(), QStringLiteral("10.0.0.9"));
        QVERIFY(o.value(QStringLiteral("future_key")).toObject().value(QStringLiteral("keep")).toBool()); // unknown key kept
        QTRY_COMPARE_WITH_TIMEOUT(rows(), 3, 30000);

        // The same folder again: nothing is written and nothing is scanned again.
        // The file is dated an hour back first: a rewrite then shows on every
        // file system, however coarse its clock.
        {
            QFile f(m_settingsFile);
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
        }
        const QDateTime stamp = QFileInfo(m_settingsFile).lastModified();
        QVERIFY(stamp.secsTo(QDateTime::currentDateTime()) > 3000);
        page()->navigateWith({{QStringLiteral("folder"), mine}});
        QCOMPARE(QFileInfo(m_settingsFile).lastModified(), stamp);

        // A folder typed with forward slashes is stored the way the standalone program stores it.
        const auto fields = page()->findChildren<ui::PathField*>();
        QVERIFY(fields.size() >= 2);
        const QString newOut = m_root.filePath(QStringLiteral("out/Backports 2"));
        QVERIFY(newOut.contains(u'/'));
        fields.first()->setPath(newOut);
        o = readJson(m_settingsFile);
        QCOMPARE(o.value(QStringLiteral("output_dir")).toString(), QDir::toNativeSeparators(newOut));
        QCOMPARE(o.value(QStringLiteral("backup_dir")).toString(), QDir::toNativeSeparators(m_bak));
        QVERIFY(rootsOf(o).contains(QDir::toNativeSeparators(theirs)));
        m_out = newOut;
    }

    // A damaged file is kept under another name and a new one is written (as
    // PS5 Backport GUI 0.3.6 does); nothing in it is lost.
    void aDamagedSettingsFileIsSetAside()
    {
        const QByteArray good = readAll(m_settingsFile);
        const QByteArray damaged = good.left(good.size() / 2); // cut short, as after a crash
        QVERIFY(fwtest::writeTextFile(m_settingsFile, damaged));
        const QString other = m_root.filePath(QStringLiteral("another-location"));
        QDir().mkpath(other);
        page()->navigateWith({{QStringLiteral("folder"), other}});
        const QFileInfo settings(m_settingsFile);
        const QFileInfoList kept = settings.dir().entryInfoList({settings.fileName() + QStringLiteral(".damaged-*")}, QDir::Files);
        QCOMPARE(kept.size(), 1);
        QCOMPARE(readAll(kept.first().absoluteFilePath()), damaged);
        QVERIFY(QFile::remove(kept.first().absoluteFilePath()));
        QVERIFY(rootsOf(readJson(m_settingsFile)).contains(QDir::toNativeSeparators(other)));
        QVERIFY(rootsOf(readJson(m_settingsFile)).contains(QDir::toNativeSeparators(m_games))); // written whole
        bool told = false;
        QTRY_COMPARE_WITH_TIMEOUT(rows(), 3, 30000);

        // The next change is saved too and no notice is left.
        QVERIFY(fwtest::writeTextFile(m_settingsFile, good));
        const QString third = m_root.filePath(QStringLiteral("third-location"));
        QDir().mkpath(third);
        page()->navigateWith({{QStringLiteral("folder"), third}});
        QVERIFY(rootsOf(readJson(m_settingsFile)).contains(QDir::toNativeSeparators(third)));
        told = false;
        for (auto* l : page()->findChildren<QLabel*>())
            told = told || (l->isVisible() && l->text().contains(QStringLiteral("settings were not saved")));
        QVERIFY(!told);
        QTRY_COMPARE_WITH_TIMEOUT(rows(), 3, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000); // the scan is over
    }

    // "Make the package" with nothing chosen keeps the sheet open and says so;
    // it used to re-open a sheet that had already closed.
    void switchSheetChecksTheChoiceWithoutClosing()
    {
        const int before = starts();
        int combosSeen = 0;
        bool stayedOpen = false, hintShown = false, hintGone = false, idleUnderTheSheet = false;
        expectSheet(QStringLiteral("Make the package"), [&](ui::Sheet* sheet) {
            QPushButton* make = sheetButton(sheet, QStringLiteral("Make the package"));
            const auto combos = sheet->findChildren<QComboBox*>();
            combosSeen = int(combos.size());
            if (combosSeen != 2)
                return;
            const QString hint = QStringLiteral("Choose an AMPR library, a PlayGo library, or both.");
            make->click(); // both lists still on "Keep ..."
            stayedOpen = sheet->isVisible() && openSheet() == sheet;
            hintShown = texts(sheet).contains(hint);
            idleUnderTheSheet = !page()->isBusy();
            combos[0]->setCurrentIndex(1); // the first known-good AMPR
            hintGone = !texts(sheet).contains(hint);
            make->click();
        });
        clickLater(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026")));
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QCOMPARE(combosSeen, 2);
        QVERIFY(stayedOpen); // the same sheet, still open
        QVERIFY(hintShown);
        QVERIFY(idleUnderTheSheet);
        QVERIFY(hintGone);
        QTRY_VERIFY_WITH_TIMEOUT(page()->isBusy(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 10000);
        const QJsonObject job = readJson(m_root.filePath(QStringLiteral("engine/last-job.json")));
        QCOMPARE(job.value(QStringLiteral("cmd")).toString(), QStringLiteral("fakelib"));
        QCOMPARE(job.value(QStringLiteral("ampr")).toString(), bp::variants().front().id);
        QVERIFY(job.value(QStringLiteral("playgo")).isNull());
        QCOMPARE(job.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(m_out)); // native separators
        QVERIFY(cancelRun());
        QCOMPARE(starts(), before + 1);
        // A cancelled batch is reported as cancelled, not as "finished" with a logs question.
        QTest::qWait(300);
        QVERIFY2(!m_sheetsSeen.join(u'\n').contains(QStringLiteral("switch finished")), qPrintable(m_sheetsSeen.join(u'\n')));
    }

    // Add DLC (0.3.5-test5): the ticked game's backported folder, its DLC
    // found offline (dlc.onlineLookup off: the web is never asked; this test
    // runs without FW_OFFLINE) from its dlc_emu.ini,
    // ticked, and the "dlc" job the worker gets. MOCK (fake engine).
    void addDlcFindsAndSendsTheDlcJob()
    {
        if (!pages::BackportPage::engineHasDlc())
            QSKIP("the bundled engine has no Add DLC (0.3.5-test5 and later)");
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Add DLC…")) && headerButton(QStringLiteral("Add DLC…"))->isEnabled(), 30000);
        const QString game1 = QDir(m_games).filePath(QStringLiteral("PPSA10001 Game 1"));
        const QString cid = QStringLiteral("EP0000-PPSA10001_00-TESTDLC000000001");
        QVERIFY(fwtest::writeTextFile(QDir(game1).filePath(QStringLiteral("dlc_emu.ini")),
                                      QStringLiteral("# Test DLC\n[PSAC]\ncontent_id=%1\nmountable=false\n").arg(cid).toUtf8()));
        const auto removeIni = qScopeGuard([&] { QFile::remove(QDir(game1).filePath(QStringLiteral("dlc_emu.ini"))); });
        QVERIFY(m_ctx->settings().setValue(QStringLiteral("dlc.onlineLookup"), false).ok());
        const auto lookupBack = qScopeGuard([&] { (void)m_ctx->settings().setValue(QStringLiteral("dlc.onlineLookup"), true); });
        tickOnly({QStringLiteral("PPSA10001")});
        const int before = starts();
        bool listed = false, hasAppContentBox = false, offlineSaid = false;
        QString sheetText;
        expectSheet(QStringLiteral("Make the package"), [&](ui::Sheet* sheet) {
            if (!sheet->findChild<QLineEdit*>())
                return; // not the Add DLC sheet
            listed = QTest::qWaitFor([&] {
                for (auto* cb : sheet->findChildren<QCheckBox*>())
                    if (cb->text().startsWith(QLatin1String("Test DLC")) && cb->isChecked())
                        return true;
                return false;
            }, 10000);
            for (auto* cb : sheet->findChildren<QCheckBox*>())
                hasAppContentBox = hasAppContentBox || cb->text() == QLatin1String("Leave out libSceAppContent.sprx");
            sheetText = texts(sheet).join(u'\n');
            offlineSaid = sheetText.contains(QStringLiteral("Online lookups are off")) && !sheetText.contains(QStringLiteral("ProsperoPatches answered"));
            sheetButton(sheet, QStringLiteral("Make the package"))->click();
        });
        clickLater(headerButton(QStringLiteral("Add DLC…")));
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 20000);
        QVERIFY(listed);
        QVERIFY(hasAppContentBox);
        QVERIFY2(offlineSaid, qPrintable(sheetText));
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 10000);
        const QJsonObject job = readJson(m_root.filePath(QStringLiteral("engine/last-job.json")));
        QCOMPARE(job.value(QStringLiteral("cmd")).toString(), QStringLiteral("dlc"));
        QCOMPARE(job.value(QStringLiteral("package")).toString(), QDir::toNativeSeparators(game1));
        QCOMPARE(job.value(QStringLiteral("title_id")).toString(), QStringLiteral("PPSA10001"));
        QCOMPARE(job.value(QStringLiteral("appcontent")).toBool(), true);
        QCOMPARE(job.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(m_out));
        const QJsonArray entries = job.value(QStringLiteral("entries")).toArray();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().toObject().value(QStringLiteral("content_id")).toString(), cid);
        QCOMPARE(entries.first().toObject().value(QStringLiteral("name")).toString(), QStringLiteral("Test DLC"));
        QVERIFY(cancelRun());
    }

    // A second start while the first is still checking its destinations must
    // not lead to two workers; the shortcut never cancels a run.
    void oneWorkerAtATime()
    {
        const int before = starts();
        page()->primaryAction(); // Ctrl+B
        page()->primaryAction(); // ...pressed again: "nothing happened"
        QPushButton* start = headerButton(QStringLiteral("Start Backport"));
        QVERIFY(start && !start->isEnabled()); // the check is running
        start->click();
        QTRY_VERIFY_WITH_TIMEOUT(page()->isBusy(), 20000);
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 10000);
        QTest::qWait(700);
        QCOMPARE(starts(), before + 1); // one preflight, one worker

        const QJsonObject job = readJson(m_root.filePath(QStringLiteral("engine/last-job.json")));
        QCOMPARE(job.value(QStringLiteral("cmd")).toString(), QStringLiteral("backport"));
        QCOMPARE(job.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(m_out));
        QCOMPARE(job.value(QStringLiteral("backup_root")).toString(), QDir::toNativeSeparators(m_bak));

        // Ctrl+B during the run: still running, not "Cancelling...".
        page()->primaryAction();
        QCoreApplication::processEvents();
        QVERIFY(page()->isBusy());
        QVERIFY(headerButton(QStringLiteral("Cancel")));
        // The other entry points stand down too (a rescan, a dropped folder).
        page()->refresh();
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u'\n').contains(QStringLiteral("Wait for the current run to finish.")), 5000);
        QCOMPARE(rows(), 3);
        QVERIFY(page()->isBusy());

        QVERIFY(cancelRun());
        QCOMPARE(starts(), before + 1); // the games after the cancelled one were not started
        QVERIFY(headerButton(QStringLiteral("Start Backport")));
    }

    // A scan that is restarted before it listed every game must not reset the
    // rows it had not reached yet.
    void ticksSurviveARestartedScan()
    {
        auto* m = model();
        QVERIFY(m);
        QString unticked;
        for (auto& r : m->rows())
            if (r.game.titleId == QLatin1String("PPSA10002")) {
                r.checked = false;
                unticked = r.game.key;
                m->rowChanged(unticked);
            }
        QVERIFY(!unticked.isEmpty());
        page()->navigateWith({{QStringLiteral("folders"), QStringList{m_many}}}); // a scan of 1,200 more folders...
        page()->refresh();                                                         // ...restarted at once
        page()->refresh();
        QTRY_COMPARE_WITH_TIMEOUT(rows(), kMany + 3, 120000);
        const pages::BackportRow* row = m->rowByKey(unticked);
        QVERIFY(row);
        QVERIFY(!row->checked);
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000); // the scan is over
    }

    // Start while the game folders are still being scanned is refused with the
    // reason, as in the standalone window: the games found so far would run and
    // the ones still to come would not. After the scan the same press starts.
    void startWaitsForTheScan()
    {
        auto* m = model();
        for (auto& r : m->rows())
            r.checked = r.game.titleId.startsWith(QLatin1String("PPSA1000"));
        m->allChanged();
        const int before = starts();
        page()->refresh(); // the scan goes on in the background: it cannot end before the next line
        m_sheetsSeen.clear();
        page()->primaryAction();
        QVERIFY2(m_sheetsSeen.join(u'|').contains(QStringLiteral("still being scanned")), qPrintable(m_sheetsSeen.join(u'|')));
        QVERIFY(!page()->isBusy());
        QCOMPARE(starts(), before);

        QTRY_COMPARE_WITH_TIMEOUT(rows(), kMany + 3, 120000);
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000);
        for (auto& r : m->rows())
            r.checked = r.game.titleId.startsWith(QLatin1String("PPSA1000"));
        m->allChanged();
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        QVERIFY(headerButton(QStringLiteral("Cancel")));
        QVERIFY(cancelRun());
        QVERIFY(!page()->isBusy());
    }

    // Every game of a run goes to the folders its check approved: a folder
    // changed on the page or in the shared settings while the run goes on is
    // not used for the games still to come (it was never checked).
    void aRunKeepsTheDestinationsItChecked()
    {
        auto* m = model();
        int ticked = 0;
        QString second;
        for (auto& r : m->rows()) {
            r.checked = r.game.titleId == QLatin1String("PPSA10001") || r.game.titleId == QLatin1String("PPSA10002");
            ticked += r.checked ? 1 : 0;
            if (r.game.titleId == QLatin1String("PPSA10002"))
                second = r.game.path;
        }
        m->allChanged();
        QCOMPARE(ticked, 2);
        const QString hold = m_root.filePath(QStringLiteral("engine/hold.flag"));
        const QString go = m_root.filePath(QStringLiteral("engine/go.flag"));
        QVERIFY(fwtest::writeTextFile(hold, "1"));
        const int before = starts();
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        const auto fields = page()->findChildren<ui::PathField*>();
        QVERIFY(fields.size() >= 2);
        QVERIFY(!fields[0]->isEnabled()); // nothing to edit while the run goes on
        QVERIFY(!fields[1]->isEnabled());
        QSpinBox* depth = nullptr;
        for (auto* s : page()->findChildren<QSpinBox*>())
            if (s->accessibleName() == QLatin1String("Subfolder depth"))
                depth = s;
        QVERIFY(depth);

        // Changed anyway: on the page, and by the standalone program (re-read on the next save).
        fields[0]->setPath(m_root.filePath(QStringLiteral("elsewhere/Backports")));
        QJsonObject o = readJson(m_settingsFile);
        o.insert(QStringLiteral("backup_dir"), QDir::toNativeSeparators(m_root.filePath(QStringLiteral("elsewhere/Originals"))));
        QVERIFY(fwtest::writeTextFile(m_settingsFile, QJsonDocument(o).toJson()));
        depth->setValue(7);

        QVERIFY(fwtest::writeTextFile(go, "1")); // the first game ends
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 2, 30000);
        const QJsonObject job = readJson(m_root.filePath(QStringLiteral("engine/last-job.json")));
        QCOMPARE(job.value(QStringLiteral("game")).toObject().value(QStringLiteral("path")).toString(), second);
        QCOMPARE(job.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(m_out));
        QCOMPARE(job.value(QStringLiteral("backup_root")).toString(), QDir::toNativeSeparators(m_bak));
        QVERIFY(cancelRun());
        QVERIFY(fields[0]->isEnabled());

        // Back as the tests that follow expect them.
        fields[0]->setPath(m_out);
        fields[1]->setPath(m_bak);
        depth->setValue(6);
        o = readJson(m_settingsFile);
        QCOMPARE(o.value(QStringLiteral("output_dir")).toString(), QDir::toNativeSeparators(m_out));
        QCOMPARE(o.value(QStringLiteral("backup_dir")).toString(), QDir::toNativeSeparators(m_bak));
    }

    // BP-01: the standalone PS5 Backport GUI shares the engine's work folder,
    // which every job clears. While it runs, no job starts here: not a run, not
    // a batch tool; started during a run, the next game is not started.
    void aStandaloneEngineHoldsBackEveryJob()
    {
        tickOnly({QStringLiteral("PPSA10001"), QStringLiteral("PPSA10002")});
        std::atomic_bool foreign{true};
        bp::setForeignEngineCheckForTests([&foreign] { return foreign.load(); });
        const auto unhook = qScopeGuard([] { bp::setForeignEngineCheckForTests([] { return false; }); });
        const int before = starts();
        m_sheetsSeen.clear();
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u'\n').contains(QStringLiteral("PS5 Backport GUI is running. Close it, or let it finish, "
                                                                                 "before starting a backport.")),
                                 5000);
        QVERIFY(!page()->isBusy());
        clickLater(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026")));
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u'\n').contains(QStringLiteral("before this job.")), 5000);
        QTest::qWait(300);
        QCOMPARE(starts(), before);
        QVERIFY(!page()->isBusy());

        // Not running at the start, started during the first game.
        foreign = false;
        QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("engine/hold.flag")), "1"));
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        foreign = true;
        QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("engine/go.flag")), "1")); // the first game ends
        QVERIFY(waitIdle());
        QTest::qWait(300);
        QCOMPARE(starts(), before + 1); // the second game was not started
        QCOMPARE(rowOf(QStringLiteral("PPSA10002"))->status, QStringLiteral("Cancelled"));
    }

    // BP-03: a Target SDK above a game's own SDK is said in the list and
    // before the run (the worker refuses it at once); the others still build.
    void aTargetSdkAboveTheGameIsSaidBeforeTheRun()
    {
        const QString folder = m_root.filePath(QStringLiteral("sdk-games/PPSA30001 Sdk Five"));
        makeGame(folder);
        QVERIFY(fwtest::writeTextFile(folder + QStringLiteral("/sce_sys/param.json"),
                                      R"({"titleId":"PPSA30001","contentVersion":"01.000.000","sdkVersion":"0x0500000000000000",)"
                                      R"("localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Sdk Five"}}})"));
        page()->navigateWith({{QStringLiteral("folder"), QFileInfo(folder).absolutePath()}});
        QTRY_COMPARE_WITH_TIMEOUT(rows(), kMany + 4, 60000);
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000);
        const auto gone = qScopeGuard([this, folder] {
            sdkBox()->setCurrentIndex(sdkBox()->findData(4));
            QDir(QFileInfo(folder).absolutePath()).removeRecursively();
            page()->refresh();
            QTRY_COMPARE_WITH_TIMEOUT(rows(), kMany + 3, 60000);
            QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000);
        });
        QCOMPARE(rowOf(QStringLiteral("PPSA30001"))->game.sdk, QStringLiteral("5.00"));
        auto shown = [this] {
            const int i = model()->indexOfKey(rowOf(QStringLiteral("PPSA30001"))->game.key);
            return model()->index(i, pages::BackportGameModel::StatusCol).data().toString();
        };
        QCOMPARE(shown(), QStringLiteral("Ready"));
        sdkBox()->setCurrentIndex(sdkBox()->findData(7));
        QCOMPARE(shown(), QStringLiteral("Needs SDK \u2264 5"));
        sdkBox()->setCurrentIndex(sdkBox()->findData(5));
        QCOMPARE(shown(), QStringLiteral("Ready")); // allowed again
        sdkBox()->setCurrentIndex(sdkBox()->findData(7));

        const int before = starts();
        tickOnly({QStringLiteral("PPSA30001")});
        m_sheetsSeen.clear();
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u'\n').contains(QStringLiteral("1 of 1 ticked games cannot be built with Target SDK 7")), 5000);
        QVERIFY(!page()->isBusy());
        // With a game it allows: asked whether to build the others ("No" here).
        tickOnly({QStringLiteral("PPSA30001"), QStringLiteral("PPSA10001")});
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u'\n').contains(QStringLiteral("1 of 2 ticked games cannot be built")), 5000);
        QVERIFY(m_sheetsSeen.last().contains(QStringLiteral("Build the others?")));
        QTest::qWait(300);
        QCOMPARE(starts(), before);
        QVERIFY(!page()->isBusy());
    }

    // BP-09: Offline mode (PS5 Backport GUI 0.3.5) reaches the job only when
    // it is ticked; a job without it is the job of before.
    void offlineModeReachesTheJobOnlyWhenTicked()
    {
        if (!pages::BackportPage::engineHasOfflineMode())
            QSKIP("the bundled engine is 0.3.4: no Offline mode");
        QAbstractButton* offline = offlineSwitch();
        QVERIFY(offline && offline->isVisible());
        QVERIFY(!offline->isChecked()); // off at every start
        tickOnly({QStringLiteral("PPSA10001")});
        for (const bool on : {true, false}) {
            offline->setChecked(on);
            const int before = starts();
            page()->primaryAction();
            QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
            const QJsonObject options = readJson(m_root.filePath(QStringLiteral("engine/last-job.json"))).value(QStringLiteral("options")).toObject();
            QCOMPARE(options.contains(QStringLiteral("offline_mode")), on);
            if (on)
                QVERIFY(options.value(QStringLiteral("offline_mode")).toBool());
            QVERIFY(cancelRun());
        }
    }

    // PS5 Backport GUI 0.3.5-test6 and later (#34, #39): "Allow a Target SDK
    // above a game's own SDK" is off at every start; while it is on, a game
    // whose own SDK is lower is Ready and built, the job carries
    // allow_sdk_raise (backport options, and the sdk job at its top level), and
    // the engine's answer (sdk_raised_above_own, the dump's notes) is shown.
    // Off again, the job is the job of before. MOCK: a stand-in engine.
    void aTargetSdkAboveTheGameIsBuiltWhenAllowed()
    {
        if (!pages::BackportPage::engineHasSdkRaise()) {
            QAbstractButton* hidden = sdkRaiseSwitch();
            QVERIFY(!hidden || !hidden->isVisible());
            QSKIP("the bundled engine has no allow_sdk_raise (0.3.5-test6 and later)");
        }
        const QString folder = m_root.filePath(QStringLiteral("raise-games/PPSA30002 Sdk Two"));
        makeGame(folder);
        QVERIFY(fwtest::writeTextFile(folder + QStringLiteral("/sce_sys/param.json"),
                                      R"({"titleId":"PPSA30002","contentVersion":"01.000.000","sdkVersion":"0x0200000000000000",)"
                                      R"("localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Sdk Two"}}})"));
        m_window->navigate(QStringLiteral("backport"));
        page()->navigateWith({{QStringLiteral("folder"), QFileInfo(folder).absolutePath()}});
        QTRY_VERIFY_WITH_TIMEOUT(rowOf(QStringLiteral("PPSA30002")), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000);
        QAbstractButton* raise = sdkRaiseSwitch();
        QVERIFY(raise);
        // Under Backport settings, Troubleshooting: folded away until opened.
        for (QWidget* w = raise->parentWidget(); w; w = w->parentWidget())
            if (auto* d = qobject_cast<ui::Disclosure*>(w))
                d->setExpanded(true);
        QVERIFY(raise->isVisible());
        QVERIFY(!raise->isChecked()); // off at every start
        const auto gone = qScopeGuard([this, folder, raise] {
            if (page()->isBusy()) // a check that failed half-way
                page()->cancelAndWait(30000);
            raise->setChecked(false);
            sdkBox()->setCurrentIndex(sdkBox()->findData(4));
            QDir(QFileInfo(folder).absolutePath()).removeRecursively();
            page()->refresh();
            QTRY_VERIFY_WITH_TIMEOUT(!rowOf(QStringLiteral("PPSA30002")), 60000);
            QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 30000);
        });
        QCOMPARE(rowOf(QStringLiteral("PPSA30002"))->game.sdk, QStringLiteral("2.00"));
        auto shown = [this] {
            const int i = model()->indexOfKey(rowOf(QStringLiteral("PPSA30002"))->game.key);
            return model()->index(i, pages::BackportGameModel::StatusCol).data().toString();
        };
        sdkBox()->setCurrentIndex(sdkBox()->findData(7));
        QCOMPARE(shown(), QStringLiteral("Needs SDK \u2264 4"));
        raise->setChecked(true);
        QCOMPARE(shown(), QStringLiteral("Ready")); // the rule is lifted
        QVERIFY(activity().contains(QStringLiteral("Target SDK above a game's own SDK: allowed until the program is closed (its one console test did not start)")));

        // The run builds it, with the key, and shows what the engine says.
        const QString cannedResult =
            QString::fromUtf8(QJsonDocument(QJsonObject{
                                                {QStringLiteral("event"), QStringLiteral("result")},
                                                {QStringLiteral("status"), QStringLiteral("DONE")},
                                                {QStringLiteral("headline"), QStringLiteral("Built by the test")},
                                                {QStringLiteral("target_sdk"), 7},
                                                {QStringLiteral("sdk_raised_above_own"),
                                                 QJsonObject{{QStringLiteral("own"), QStringLiteral("2.00")}, {QStringLiteral("target"), 7}}},
                                                {QStringLiteral("dump"), QJsonObject{{QStringLiteral("sdk_raise_note"), QStringLiteral("Own SDK below 4: labelled higher")},
                                                                                     {QStringLiteral("other_tool_note"), QStringLiteral("Another tool's backups are here")}}}})
                                  .toJson(QJsonDocument::Compact))
            + u'\n';
        QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("engine/result.json")), cannedResult.toUtf8()));
        const auto noCanned = qScopeGuard([this] { QFile::remove(m_root.filePath(QStringLiteral("engine/result.json"))); });
        tickOnly({QStringLiteral("PPSA30002")});
        int before = starts();
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        QJsonObject options = readJson(m_root.filePath(QStringLiteral("engine/last-job.json"))).value(QStringLiteral("options")).toObject();
        QCOMPARE(options.value(QStringLiteral("target_sdk")).toInt(), 7);
        QVERIFY(options.value(QStringLiteral("allow_sdk_raise")).toBool());
        QVERIFY(waitIdle());
        QCOMPARE(rowOf(QStringLiteral("PPSA30002"))->status, QStringLiteral("Done"));
        const QString log = activity();
        QVERIFY2(log.contains(QStringLiteral("Target SDK above the game's own: SDK 7 (the game's own SDK 2.00)")), qPrintable(log.right(2000)));
        QVERIFY(log.contains(QStringLiteral("Own SDK below 4: labelled higher")));
        QVERIFY(log.contains(QStringLiteral("Another tool's backups are here")));

        // The SDK rebuild of its ZIP carries the key at the top level.
        pages::BackportRow row;
        row.game.sdk = QStringLiteral("2.00");
        QVERIFY(pages::BackportPage::sdkJob(7, QStringLiteral("E:/out/a.zip"), QString(), &row, true).value(QStringLiteral("allow_sdk_raise")).toBool());
        QVERIFY(!pages::BackportPage::sdkJob(7, QStringLiteral("E:/out/a.zip"), QString(), &row).contains(QStringLiteral("allow_sdk_raise")));

        // Off again: the row says so, and a job without the key is the job of before.
        raise->setChecked(false);
        QVERIFY(activity().contains(QStringLiteral("Target SDK above a game's own SDK: not allowed")));
        tickOnly({QStringLiteral("PPSA10001")}); // a game with no known SDK: allowed either way
        before = starts();
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        options = readJson(m_root.filePath(QStringLiteral("engine/last-job.json"))).value(QStringLiteral("options")).toObject();
        QVERIFY(!options.contains(QStringLiteral("allow_sdk_raise")));
        QVERIFY(cancelRun());
    }

    // A5: the destination check before a run counts as busy, and a close
    // during it (cancelAndWait) leaves the page idle with no worker started.
    void theDestinationCheckCountsAsBusy()
    {
        tickOnly({QStringLiteral("PPSA10001")});
        auto release = std::make_shared<std::atomic_bool>(false);
        pages::BackportPage::setPreflightForTests([release](const QString&, const QString&, const QStringList&) {
            while (!release->load())
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return bp::Preflight{};
        });
        const auto unhook = qScopeGuard([release] {
            release->store(true);
            pages::BackportPage::setPreflightForTests({});
        });
        const int before = starts();
        page()->primaryAction();
        QVERIFY(page()->isBusy()); // checking the destinations
        QTest::qWait(200);
        QVERIFY(page()->isBusy());
        QTimer::singleShot(200, this, [release] { release->store(true); });
        page()->cancelAndWait(5000);
        QVERIFY(!page()->isBusy());
        QTest::qWait(300);
        QCOMPARE(starts(), before);
        QVERIFY(headerButton(QStringLiteral("Start Backport")));
    }

    // F8 (#26): Dump check › Backport… opens the game in the Backport tab,
    // ticked and selected; for a folder whose applied backport has a backup it
    // offers "Restore originals…", which asks before anything is restored.
    void dumpCheckOpensTheGameInTheBackportTab()
    {
        tickOnly({});
        const QString game2 = QDir::toNativeSeparators(QDir(m_games).filePath(QStringLiteral("PPSA10002 Game 2")));
        const QString game3 = QDir::toNativeSeparators(QDir(m_games).filePath(QStringLiteral("PPSA10003 Game 3")));
        auto details = [](const QString& folder, const QString& state) {
            QJsonObject d = pages::DumpCheckSheet::demoDetails();
            d.insert(QStringLiteral("folder"), folder);
            QJsonObject facts = d.value(QStringLiteral("facts")).toObject();
            facts.insert(QStringLiteral("backportState"), state);
            d.insert(QStringLiteral("facts"), facts);
            return d;
        };
        m_window->navigate(QStringLiteral("library"));
        {
            pages::DumpCheckSheet sheet(m_window.get(), details(game2, QStringLiteral("original")), QString(), QStringLiteral("Game 2"), game2);
            QVERIFY(!sheet.offersRestore());
            auto* b = sheet.findChild<QPushButton*>(QStringLiteral("dump-check-backport"));
            QVERIFY(b);
            QCOMPARE(b->text(), QStringLiteral("Backport\u2026"));
            connect(&sheet, &pages::DumpCheckSheet::backportRequested, this,
                    [this, game2] { m_window->navigate(QStringLiteral("backport"), pages::DumpCheckSheet::backportArgs(game2, false)); });
            b->click();
        }
        QTRY_VERIFY_WITH_TIMEOUT(rowOf(QStringLiteral("PPSA10002")) && rowOf(QStringLiteral("PPSA10002"))->checked, 60000);
        QTRY_VERIFY_WITH_TIMEOUT(table()->currentIndex().isValid()
                                     && table()->currentIndex().siblingAtColumn(pages::BackportGameModel::PpsaCol).data().toString()
                                         == QLatin1String("PPSA10002"),
                                 10000);
        QVERIFY(!rowOf(QStringLiteral("PPSA10001"))->checked);

        const int before = starts();
        QString asked;
        expectSheet(QStringLiteral("Restore"), [&](ui::Sheet* s) {
            asked = texts(s).join(u'|');
            sheetButton(s, QStringLiteral("Cancel"))->click();
        });
        m_window->navigate(QStringLiteral("library"));
        {
            pages::DumpCheckSheet sheet(m_window.get(), details(game3, QStringLiteral("backported")), QString(), QStringLiteral("Game 3"), game3);
            QVERIFY(sheet.offersRestore()); // the ledger has its apply, with the journal of its backup
            auto* b = sheet.findChild<QPushButton*>(QStringLiteral("dump-check-backport"));
            QCOMPARE(b->text(), QStringLiteral("Restore originals\u2026"));
            connect(&sheet, &pages::DumpCheckSheet::restoreRequested, this,
                    [this, game3] { m_window->navigate(QStringLiteral("backport"), pages::DumpCheckSheet::backportArgs(game3, true)); });
            b->click();
        }
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 60000);
        QVERIFY2(asked.contains(QStringLiteral("Restore the original files of")) && asked.contains(game3), qPrintable(asked));
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        QTest::qWait(300);
        QCOMPARE(starts(), before); // nothing was restored
        QVERIFY(!page()->isBusy());
        QVERIFY(!rowOf(QStringLiteral("PPSA10003"))->checked); // an applied game is not ticked
        QCOMPARE(table()->currentIndex().siblingAtColumn(pages::BackportGameModel::PpsaCol).data().toString(), QStringLiteral("PPSA10003"));
    }

    // BP-07 / F3: the pinned engine's version is the one the app names
    // (About, the engine line), a testing build says so, and the Target SDK
    // caption says which games need a backport at all.
    void theEngineNamedIsThePinnedOne()
    {
        bool about = false;
        for (const QStringList& r : pages::AboutPage::thirdPartyComponents())
            if (r[0] == QStringLiteral("PS5 Backport engine %1 (Deckerr97)").arg(QLatin1String(bp::kEngineVersion)))
                about = r[1].contains(QStringLiteral("testing build")) == bp::kEngineIsTestingBuild;
        QVERIFY(about);
        m_window->navigate(QStringLiteral("backport"));
        page()->applyDemoState(QStringLiteral("library"));
        const auto leave = qScopeGuard([this] { page()->clearDemoState(); });
        QStringList labels;
        for (auto* l : page()->findChildren<QLabel*>())
            labels << l->text();
        const QString all = labels.join(u'\n');
        QVERIFY2(all.contains(QStringLiteral("PS5 Backport engine %1 by Deckerr97").arg(QLatin1String(bp::kEngineVersion))), qPrintable(all));
        QVERIFY(all.contains(QLatin1String(bp::kEngineRevision)));
        QCOMPARE(all.contains(QStringLiteral("(testing build)")), bp::kEngineIsTestingBuild);
        QVERIFY(all.contains(QStringLiteral("Only games whose Required FW is higher than your console's firmware need a backport.")));
    }

    // BP-05: a rebuild of the row's own ZIP names the game folder and what the
    // build left unchanged (0.3.5 rebuilds those too); a chosen ZIP does not.
    void theSdkRebuildJobNamesTheGameFolder()
    {
        pages::BackportRow row;
        row.game.path = QStringLiteral("D:/Games/PPSA40001 Game");
        row.game.titleId = QStringLiteral("PPSA40001");
        row.game.sdk = QStringLiteral("7.00");
        row.result = QJsonObject{{QStringLiteral("unchanged_not_exported"), QJsonArray{QStringLiteral("sce_module/libA.prx")}},
                                 {QStringLiteral("source"), QJsonObject{{QStringLiteral("files_read_by_engine"), QJsonObject{{QStringLiteral("eboot.bin"), 1}}}}}};
        const QJsonObject own = pages::BackportPage::sdkJob(6, QStringLiteral("E:/out/a.zip"), QStringLiteral("E:\\out"), &row);
        QCOMPARE(own.value(QStringLiteral("cmd")).toString(), QStringLiteral("sdk"));
        QCOMPARE(own.value(QStringLiteral("pair")).toInt(), 6);
        QCOMPARE(own.value(QStringLiteral("source_sdk")).toString(), QStringLiteral("7.00"));
        QCOMPARE(own.value(QStringLiteral("game_dir")).toString(), QDir::toNativeSeparators(row.game.path));
        QCOMPARE(own.value(QStringLiteral("unchanged")).toArray(), QJsonArray{QStringLiteral("sce_module/libA.prx")});
        QVERIFY(own.value(QStringLiteral("source_files")).toObject().contains(QStringLiteral("eboot.bin")));
#ifdef Q_OS_WIN
        const QString outDir = QStringLiteral("E:/out");
#else
        const QString outDir = QStringLiteral("/media/e/out");
#endif
        const QJsonObject chosen = pages::BackportPage::sdkJob(6, outDir + QStringLiteral("/a.zip"), QString(), nullptr);
        QVERIFY(!chosen.contains(QStringLiteral("game_dir")) && !chosen.contains(QStringLiteral("unchanged")) && !chosen.contains(QStringLiteral("source_files")));
        QCOMPARE(chosen.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(outDir));
        QCOMPARE(chosen.value(QStringLiteral("source_sdk")).toString(), QString());
    }

    // BP-06: the result keys PS5 Backport GUI 0.3.5-test4 adds are shown; a
    // 0.3.4 result adds nothing.
    void newerEngineResultsAreShown()
    {
        QVERIFY(pages::BackportPage::newerEngineDetails(QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")}}).isEmpty());
        const QJsonObject r{
            {QStringLiteral("engine"),
             QJsonObject{{QStringLiteral("missing_functions"),
                          QJsonArray{QJsonObject{{QStringLiteral("nid"), QStringLiteral("abc")}, {QStringLiteral("library"), QStringLiteral("libSceNet")},
                                                 {QStringLiteral("name"), QStringLiteral("sceNetFoo")}, {QStringLiteral("missing_from"), QStringLiteral("4.00")},
                                                 {QStringLiteral("missing_to"), QStringLiteral("6.50")}},
                                     QJsonObject{{QStringLiteral("nid"), QStringLiteral("def")}, {QStringLiteral("library"), QStringLiteral("libSceX")},
                                                 {QStringLiteral("name"), QString()}, {QStringLiteral("missing_from"), QStringLiteral("4.00")},
                                                 {QStringLiteral("missing_to"), QStringLiteral("4.50")}, {QStringLiteral("unknown_from"), QStringLiteral("5.00")},
                                                 {QStringLiteral("unknown_until"), QStringLiteral("6.00")}}}}}},
            {QStringLiteral("offline_mode"), QJsonObject{{QStringLiteral("requested"), true}, {QStringLiteral("applied"), false},
                                                         {QStringLiteral("note"), QStringLiteral("Offline mode not applied: no check")}}},
            {QStringLiteral("no_sdk_field_note"), QStringLiteral("2 library files have no SDK field")},
            {QStringLiteral("sdk_ceiling_note"), QStringLiteral("not checked")},
            {QStringLiteral("notes"), QStringLiteral("These files were left in place")},
            {QStringLiteral("leftover_dirs"), QJsonArray{QStringLiteral("E:/out/run1")}}};
        QHash<QString, QString> got;
        for (const auto& [label, text] : pages::BackportPage::newerEngineDetails(r))
            got.insert(label, text);
        QVERIFY2(got.value(QStringLiteral("Functions without a replacement")).contains(QStringLiteral("sceNetFoo (libSceNet): missing on FW 4.00 to 6.50")),
                 qPrintable(got.value(QStringLiteral("Functions without a replacement"))));
        QVERIFY(got.value(QStringLiteral("Functions without a replacement")).contains(QStringLiteral("def (libSceX): not known for FW 5.00 up to 6.00")));
        QCOMPARE(got.value(QStringLiteral("Offline mode")), QStringLiteral("Offline mode not applied: no check"));
        QCOMPARE(got.value(QStringLiteral("Libraries without an SDK field")), QStringLiteral("2 library files have no SDK field"));
        QCOMPARE(got.value(QStringLiteral("Target SDK check")), QStringLiteral("not checked"));
        QCOMPARE(got.value(QStringLiteral("Left as they are by the restore")), QStringLiteral("These files were left in place"));
        QCOMPARE(got.value(QStringLiteral("Run folders that could not be removed")), QStringLiteral("E:/out/run1"));
        // A restore without the engine's sentence: the files it names.
        const auto files = pages::BackportPage::newerEngineDetails(QJsonObject{{QStringLiteral("left_in_place"), QJsonArray{QStringLiteral("eboot.bin")}}});
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.first().second, QStringLiteral("eboot.bin"));
        // 0.3.5-test6 and later: a Target SDK above the game's own, built because
        // the option allowed it (an unknown own SDK is named as such).
        const auto raised = pages::BackportPage::newerEngineDetails(
            QJsonObject{{QStringLiteral("sdk_raised_above_own"), QJsonObject{{QStringLiteral("own"), QString()}, {QStringLiteral("target"), 6}}}});
        QCOMPARE(raised.size(), 1);
        QCOMPARE(raised.first().first, QStringLiteral("Target SDK above the game's own"));
        QVERIFY2(raised.first().second.startsWith(QStringLiteral("SDK 6 (the game's own SDK (unknown)): every executable is labelled SDK 6, "
                                                                 "so the build loads on FW 6.00 and later only.")),
                 qPrintable(raised.first().second));
    }

    // 0.3.5-test8 "Extra builds": the + beside Target SDK opens the chooser
    // (off at every start); after a game's backport the run makes each
    // chosen build of its FW 4xx ZIP as its own job (the sdk job with the
    // game's folder, then the pssr2 job), the backport job never sees the
    // choice, and the results stay on the row. The skip rules of the
    // window's extra_jobs. MOCK: a stand-in engine.
    void extraBuildsFollowEachBackport()
    {
        using Page = pages::BackportPage;
        // The rules first (gui.extra_jobs).
        Page::ExtraBuilds pick;
        pick.sdks = {12, 9, 9, 4};
        pick.pro = true;
        Page::ExtraPlan plan = Page::extraJobs(pick, 4, false, QStringLiteral("10.00"), false);
        QCOMPARE(plan.run.size(), 2);
        QCOMPARE(plan.run[0].what, QStringLiteral("SDK 9"));
        QCOMPARE(plan.run[1].what, QStringLiteral("PS5 Pro build"));
        QCOMPARE(plan.skipped.size(), 1);
        QCOMPARE(plan.skipped[0].second, QStringLiteral("above this game's own SDK (10.00)"));
        QCOMPARE(Page::extraJobs(pick, 4, false, QStringLiteral("10.00"), true).run.size(), 3); // allowed above its own SDK
        plan = Page::extraJobs(pick, 9, true, QString(), false);
        QVERIFY(plan.run.isEmpty());
        QCOMPARE(plan.skipped.size(), 2); // SDK 12 not from a FW 4xx build; the main build is already a PS5 Pro build
        QCOMPARE(plan.skipped[0].second, QStringLiteral("extra SDK builds are made from a Target SDK 4 (FW 4xx) build"));
        QCOMPARE(Page::extraParts(pick), (QStringList{QStringLiteral("also SDK 4, SDK 9, SDK 9, SDK 12"), QStringLiteral("also a PS5 Pro build")}));

        QVERIFY(listed());
        ui::IconButton* plus = extraButton();
        if (!Page::engineHasTest8Tools()) {
            QVERIFY(!plus || !plus->isVisible());
            QSKIP("the bundled engine has no Extra builds (0.3.5-test8 and later)");
        }
        QVERIFY(plus && plus->isVisible());
        QVERIFY(!plus->isChecked()); // off at every start
        QTRY_VERIFY_WITH_TIMEOUT(plus->isEnabled(), 30000);
        expectSheet(QStringLiteral("Use these"), [&](ui::Sheet* s) {
            for (auto* c : s->findChildren<QCheckBox*>())
                if (c->text() == QLatin1String("SDK 9  (FW 9.00+)") || c->text().startsWith(QLatin1String("Also a PS5 Pro build")))
                    c->setChecked(true);
            sheetButton(s, QStringLiteral("Use these"))->click();
        });
        QMetaObject::invokeMethod(plus, &QAbstractButton::click, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        QVERIFY(plus->isChecked());
        QVERIFY(activity().contains(QStringLiteral("Extra builds: also SDK 9, also a PS5 Pro build")));
        const auto off = qScopeGuard([this, plus] {
            expectSheet(QStringLiteral("None"), [this](ui::Sheet* s) { sheetButton(s, QStringLiteral("None"))->click(); });
            QMetaObject::invokeMethod(plus, &QAbstractButton::click, Qt::QueuedConnection);
            QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
            QTRY_VERIFY_WITH_TIMEOUT(!plus->isChecked(), 10000);
        });

        const QString zip = m_root.filePath(QStringLiteral("made/FW 4xx PPSA10001 Game 1 (01.000.000) backport files.zip"));
        QVERIFY(fwtest::writeTextFile(zip, "PK"));
        queueResults({QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")},
                                  {QStringLiteral("headline"), QStringLiteral("Backport built by the test")},
                                  {QStringLiteral("options"), QJsonObject{{QStringLiteral("target_sdk"), 4}}},
                                  {QStringLiteral("zip"), QJsonObject{{QStringLiteral("path"), QDir::toNativeSeparators(zip)}}}},
                      QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")},
                                  {QStringLiteral("headline"), QStringLiteral("SDK 9 build made")},
                                  {QStringLiteral("output"), m_root.filePath(QStringLiteral("made/SDK 9 build.zip"))}},
                      QJsonObject{{QStringLiteral("status"), QStringLiteral("FAILED")},
                                  {QStringLiteral("headline"), QStringLiteral("No Pro support declared")}}});
        tickOnly({QStringLiteral("PPSA10001")});
        const int before = int(jobs().size());
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(int(jobs().size()), before + 3, 30000);
        QVERIFY(waitIdle());
        const QList<QJsonObject> made = jobs().mid(before);
        QCOMPARE(made[0].value(QStringLiteral("cmd")).toString(), QStringLiteral("backport"));
        QVERIFY(!made[0].value(QStringLiteral("options")).toObject().contains(QStringLiteral("extra_builds")));
        QCOMPARE(made[1].value(QStringLiteral("cmd")).toString(), QStringLiteral("sdk"));
        QCOMPARE(made[1].value(QStringLiteral("pair")).toInt(), 9);
        QCOMPARE(made[1].value(QStringLiteral("package")).toString(), QDir::toNativeSeparators(zip));
        QCOMPARE(made[1].value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(m_out));
        QCOMPARE(made[1].value(QStringLiteral("game_dir")).toString(), QDir::toNativeSeparators(rowOf(QStringLiteral("PPSA10001"))->game.path));
        QVERIFY(!made[1].contains(QStringLiteral("allow_sdk_raise")));
        QCOMPARE(made[2].value(QStringLiteral("cmd")).toString(), QStringLiteral("pssr2"));
        QCOMPARE(made[2].value(QStringLiteral("package")).toString(), QDir::toNativeSeparators(zip));
        const pages::BackportRow* row = rowOf(QStringLiteral("PPSA10001"));
        QCOMPARE(row->status, QStringLiteral("Done")); // the game's own result, not the last extra build's
        const QJsonArray extra = row->result.value(QStringLiteral("extra_builds")).toArray();
        QCOMPARE(extra.size(), 2);
        QCOMPARE(extra[0].toObject().value(QStringLiteral("what")).toString(), QStringLiteral("SDK 9"));
        QCOMPARE(extra[1].toObject().value(QStringLiteral("status")).toString(), QStringLiteral("FAILED"));
        const QString log = activity();
        QVERIFY2(log.contains(QStringLiteral("Starting 1 game: SDK 4 (FW 4.00+), also SDK 9, also a PS5 Pro build")), qPrintable(log.right(2000)));
        QVERIFY(log.contains(QStringLiteral("Extra build SDK 9: SDK 9 build made")));
        QVERIFY(log.contains(QStringLiteral("Extra build PS5 Pro build: No Pro support declared")));
        rowOf(QStringLiteral("PPSA10001"))->result = {};
    }

    // 0.3.5-test8 ShadowMountPlus 1.7 package from a game's menu: asked first,
    // the smplus job with the game's ZIP, run under the engine lock like
    // every job of the tab. MOCK.
    void aShadowMountPlusPackageIsAJobOfTheTab()
    {
        if (!pages::BackportPage::engineHasTest8Tools())
            QSKIP("the bundled engine has no smplus job (0.3.5-test8 and later)");
#ifdef Q_OS_WIN
        const QString outDir = QStringLiteral("E:/out");
#else
        const QString outDir = QStringLiteral("/media/e/out");
#endif
        const QJsonObject job = pages::BackportPage::smplusJob(outDir + QStringLiteral("/a.zip"), QString(), QStringLiteral("PPSA1"), QStringLiteral("T"));
        QCOMPARE(job.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(outDir)); // beside the ZIP
        QVERIFY(listed());
        pages::BackportRow* row = rowOf(QStringLiteral("PPSA10002"));
        QVERIFY(row);
        const QString zip = m_root.filePath(QStringLiteral("made/FW 4xx PPSA10002 Game 2 (01.000.000) backport files.zip"));
        QVERIFY(fwtest::writeTextFile(zip, "PK"));
        row->result = QJsonObject{{QStringLiteral("zip"), QJsonObject{{QStringLiteral("path"), zip}}}};
        const auto clear = qScopeGuard([this] { rowOf(QStringLiteral("PPSA10002"))->result = {}; });
        QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("engine/hold.flag")), "1"));
        QString asked;
        expectSheet(QStringLiteral("Make the package"), [&](ui::Sheet* s) {
            asked = texts(s).join(u'|');
            sheetButton(s, QStringLiteral("Make the package"))->click();
        });
        const int before = int(jobs().size());
        QVERIFY(chooseInRowMenu(QStringLiteral("PPSA10002"), QStringLiteral("Make a ShadowMountPlus 1.7 package of its ZIP\u2026")));
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QVERIFY2(asked.contains(QStringLiteral("/data/homebrew/backports/")) && asked.contains(QStringLiteral("BackPork")), qPrintable(asked));
        QTRY_COMPARE_WITH_TIMEOUT(int(jobs().size()), before + 1, 30000);
        QCOMPARE(bp::engineLockOwner(), QStringLiteral("page")); // the tab's, as for every worker it starts
        const QJsonObject sent = jobs().last();
        QCOMPARE(sent.value(QStringLiteral("cmd")).toString(), QStringLiteral("smplus"));
        QCOMPARE(sent.value(QStringLiteral("package")).toString(), QDir::toNativeSeparators(zip));
        QCOMPARE(sent.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(m_out));
        QCOMPARE(sent.value(QStringLiteral("title_id")).toString(), QStringLiteral("PPSA10002"));
        QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("engine/go.flag")), "1"));
        QVERIFY(waitIdle());
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000); // the summary, answered by the watcher
        QVERIFY(bp::engineLockOwner().isEmpty());
        QVERIFY(row->result.value(QStringLiteral("zip")).isObject()); // the game's build is unchanged
    }

    // 0.3.5-test8 "Explain a console crash" from Backups & support with PS5
    // connect's kernel log: the log is written for the engine's explain job
    // (and removed afterwards), the build is found in the engine's run
    // records with its ZIP, and the explanation combines the log, that record
    // and the engine's answer, in a sheet whose text can be copied. MOCK.
    void explainACrashFromTheKernelLog()
    {
        m_window->navigate(QStringLiteral("backport"));
        QPushButton* tools = headerButton(QStringLiteral("More tools"));
        QVERIFY(tools);
        QTRY_VERIFY_WITH_TIMEOUT(tools->isEnabled(), 30000);
        if (!pages::BackportPage::engineHasTest8Tools()) {
            QVERIFY(!chooseInToolsMenu(QStringLiteral("Explain a console crash\u2026")));
            QSKIP("the bundled engine has no explain job (0.3.5-test8 and later)");
        }
        const QStringList klog{QStringLiteral("<118>[Syscore App] createApp PPSA10001"),
                               QStringLiteral("# A user thread receives a fatal signal"),
                               QStringLiteral("# exception: 0xa0020101 (PRX_NOT_RESOLVED_FUNCTION)"),
                               QStringLiteral("# thread name: Main"),
                               QStringLiteral("# proc name: eboot.bin"),
                               QStringLiteral("# backtrace:"),
                               QStringLiteral("# 0000000800000100"),
                               QStringLiteral("# dynamic libraries:"),
                               QStringLiteral("# /app0/eboot.bin"),
                               QStringLiteral("#   xotext: 0000000800000000:0000000800100000")};
        services::setLiveKlogSource(this, [klog] { return klog; });
        const auto noSource = qScopeGuard([this] { services::clearLiveKlogSource(this); });
        const QString zip = m_root.filePath(QStringLiteral("made/FW 4xx PPSA10001 crash build.zip"));
        QVERIFY(fwtest::writeTextFile(zip, "PK"));
        const QString record = QDir(bp::folders().runsDir).filePath(QStringLiteral("run-explain/result.json"));
        QVERIFY(fwtest::writeTextFile(
            record, QJsonDocument(QJsonObject{
                                      {QStringLiteral("source"), QJsonObject{{QStringLiteral("title_id"), QStringLiteral("PPSA10001")},
                                                                             {QStringLiteral("title"), QStringLiteral("Game 1")}}},
                                      {QStringLiteral("options"), QJsonObject{{QStringLiteral("target_sdk"), 4}}},
                                      {QStringLiteral("zip"), QJsonObject{{QStringLiteral("path"), zip}}},
                                      {QStringLiteral("engine"),
                                       QJsonObject{{QStringLiteral("missing_functions"),
                                                    QJsonArray{QJsonObject{{QStringLiteral("nid"), QStringLiteral("AAA")},
                                                                           {QStringLiteral("name"), QStringLiteral("sceFooGet")},
                                                                           {QStringLiteral("library"), QStringLiteral("libSceFoo")},
                                                                           {QStringLiteral("missing_from"), QStringLiteral("4.00")},
                                                                           {QStringLiteral("missing_to"), QStringLiteral("9.00")},
                                                                           {QStringLiteral("used_by"), QJsonArray{QStringLiteral("eboot.bin")}}}}}}}})
                        .toJson()));
        const auto noRecord = qScopeGuard([record] { QDir(QFileInfo(record).absolutePath()).removeRecursively(); });
        queueResults({QJsonObject{
            {QStringLiteral("status"), QStringLiteral("DONE")},
            {QStringLiteral("headline"), QStringLiteral("Console log read")},
            {QStringLiteral("identity"), QJsonObject{{QStringLiteral("firmware"), QJsonObject{{QStringLiteral("value"), QStringLiteral("7.61")}}},
                                                     {QStringLiteral("model"), QJsonObject{{QStringLiteral("value"), QStringLiteral("BASE")}}}}},
            {QStringLiteral("named"), QJsonArray{QJsonObject{{QStringLiteral("nid"), QStringLiteral("AAA")},
                                                             {QStringLiteral("name"), QStringLiteral("sceFooGet")},
                                                             {QStringLiteral("member"), QStringLiteral("eboot.bin")}}}}}});
        QString explained, clip;
        bool sheetShown = false;
        expectSheet(QStringLiteral("Use the kernel log"), [&](ui::Sheet* s) {
            expectSheet(QStringLiteral("Copy text"), [&](ui::Sheet* sheet) {
                sheetShown = true;
                for (auto* t : sheet->findChildren<QTextEdit*>())
                    if (t->accessibleName() == QLatin1String("Explanation"))
                        explained = t->toPlainText();
                sheetButton(sheet, QStringLiteral("Copy text"))->click();
                clip = QApplication::clipboard()->text();
                sheetButton(sheet, QStringLiteral("Close"))->click();
            });
            sheetButton(s, QStringLiteral("Use the kernel log"))->click();
        });
        const int before = int(jobs().size());
        QVERIFY(chooseInToolsMenu(QStringLiteral("Explain a console crash\u2026")));
        QTRY_VERIFY_WITH_TIMEOUT(sheetShown, 30000);
        QVERIFY(waitIdle());
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        QCOMPARE(int(jobs().size()), before + 1);
        const QJsonObject sent = jobs().last();
        QCOMPARE(sent.value(QStringLiteral("cmd")).toString(), QStringLiteral("explain"));
        const QString written = sent.value(QStringLiteral("logs")).toArray().first().toString();
        QVERIFY2(QFileInfo(written).fileName().startsWith(QLatin1String("live_klog_")), qPrintable(written));
        QVERIFY(!QFileInfo::exists(written)); // removed after the job
        QCOMPARE(sent.value(QStringLiteral("package")).toString(), QDir::toNativeSeparators(zip));
        QVERIFY2(explained.contains(QStringLiteral("Function: sceFooGet (libSceFoo, NID AAA). The call stack reaches it directly")),
                 qPrintable(explained));
        QVERIFY(explained.contains(QStringLiteral("Console: FW 7.61 \u00b7 original or Slim PS5")));
        QVERIFY(!explained.contains(QStringLiteral("live_klog")) && !explained.contains(QDir::fromNativeSeparators(m_root.path()))
                && !explained.contains(QDir::toNativeSeparators(m_root.path())));
        QVERIFY(clip.startsWith(explained));
        QVERIFY(clip.endsWith(QStringLiteral("(Explained by exFAT Image Builder with the PS5 Backport engine %1)").arg(QLatin1String(bp::kEngineVersion))));
        QVERIFY2(activity().contains(QStringLiteral("Console crash explained: The game called a system function that this firmware does not have.")),
                 qPrintable(activity().right(1500)));
    }

    // Backups & support › Report a problem: the bug report form's values are
    // percent-encoded, so "FW 4.00+" keeps its '+' (QUrlQuery left it bare
    // and GitHub read it as a space). MOCK.
    void bugReportKeepsThePlusSign()
    {
        pages::BackportPage* p = page();
        QVERIFY(p);
        const QUrl url = p->bugReportUrl();
        QCOMPARE(url.host(), QStringLiteral("github.com"));
        const QString encoded = url.toString(QUrl::FullyEncoded);
        QVERIFY2(encoded.contains(QStringLiteral(".00%2B")), qPrintable(encoded));
        QVERIFY2(!encoded.contains(QStringLiteral(".00+")), qPrintable(encoded));
        const QUrlQuery q(url);
        QCOMPARE(q.queryItemValue(QStringLiteral("template")), QStringLiteral("bug_report.yml"));
        QVERIFY(q.queryItemValue(QStringLiteral("sdk"), QUrl::FullyDecoded).contains(QStringLiteral(".00+)")));
    }

    // 0.3.5-test8 "Report a test result…": the GitHub Test result form with
    // the game, the engine and the options its build was made with, every
    // value encoded ('+' too), no path; opened from the game's menu. MOCK.
    void aTestResultReportHasTheGameAndNoPath()
    {
        pages::BackportRow r;
        r.game.path = QStringLiteral("C:/Users/someone/Games/PPSA10001 Game 1");
        r.game.title = QStringLiteral("Game 1");
        r.game.titleId = QStringLiteral("PPSA10001");
        r.game.version = QStringLiteral("01.000.000");
        r.result = QJsonObject{{QStringLiteral("engine"), QJsonObject{}},
                               {QStringLiteral("options"), QJsonObject{{QStringLiteral("target_sdk"), 4}, {QStringLiteral("pro_fix"), true},
                                                                       {QStringLiteral("pssr2"), true}, {QStringLiteral("offline_mode"), true}}},
                               {QStringLiteral("dlc"), QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")}}},
                               {QStringLiteral("fakelib_swap"), QJsonObject{{QStringLiteral("status"), QStringLiteral("FAILED")}}}};
        const QUrl url = pages::BackportPage::testResultUrl(r, QStringLiteral("rev-1"));
        QCOMPARE(url.host(), QStringLiteral("github.com"));
        QCOMPARE(url.path(), QStringLiteral("/kerrdec97/PS5-Backport-GUI/issues/new"));
        const QString encoded = url.toString(QUrl::FullyEncoded);
        QVERIFY2(encoded.contains(QStringLiteral("4.00%2B")), qPrintable(encoded));
        QVERIFY(!encoded.contains(QStringLiteral("someone")));
        const QUrlQuery q(url);
        QCOMPARE(q.queryItemValue(QStringLiteral("template")), QStringLiteral("test_result.yml"));
        QCOMPARE(q.queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded), QStringLiteral("[Result]: Game 1 (PPSA10001)"));
        QCOMPARE(q.queryItemValue(QStringLiteral("options"), QUrl::FullyDecoded),
                 QStringLiteral("Target SDK 4 (FW 4.00+), PS5 Pro GPU fix, PS5 Pro console (Pro FW 9.00+ only), Offline mode (skip PSN sign-in) "
                                "+ DLC added"));
        QCOMPARE(q.queryItemValue(QStringLiteral("tool_version"), QUrl::FullyDecoded),
                 QStringLiteral("%1 (backend rev-1) in exFAT Image Builder").arg(QLatin1String(bp::kEngineVersion)));
        QCOMPARE(q.queryItemValue(QStringLiteral("ppsa")), QStringLiteral("PPSA10001"));
        QCOMPARE(q.queryItemValue(QStringLiteral("game_version")), QStringLiteral("01.000.000"));
        r.game.title.clear();
        r.game.titleId.clear(); // never the folder's name
        QCOMPARE(QUrlQuery(pages::BackportPage::testResultUrl(r, {})).queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded),
                 QStringLiteral("[Result]: unknown game"));

        if (!pages::BackportPage::engineHasTest8Tools())
            QSKIP("the bundled engine is older than 0.3.5-test8: no menu entry");
        QVERIFY(listed());
        pages::BackportRow* row = rowOf(QStringLiteral("PPSA10002"));
        QVERIFY(row);
        QVERIFY(!chooseInRowMenu(QStringLiteral("PPSA10002"), QStringLiteral("Report a test result\u2026"))); // nothing built yet
        row->result = QJsonObject{{QStringLiteral("engine"), QJsonObject{}}, {QStringLiteral("options"), QJsonObject{{QStringLiteral("target_sdk"), 6}}}};
        const auto clear = qScopeGuard([this] { rowOf(QStringLiteral("PPSA10002"))->result = {}; });
        m_opened.clear();
        QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "recordOpened");
        const auto unhook = qScopeGuard([] { QDesktopServices::unsetUrlHandler(QStringLiteral("https")); });
        QVERIFY(chooseInRowMenu(QStringLiteral("PPSA10002"), QStringLiteral("Report a test result\u2026")));
        QTRY_COMPARE_WITH_TIMEOUT(m_opened.size(), 1, 5000);
        QCOMPARE(QUrlQuery(m_opened.first()).queryItemValue(QStringLiteral("ppsa")), QStringLiteral("PPSA10002"));
        QVERIFY(QUrlQuery(m_opened.first()).queryItemValue(QStringLiteral("options"), QUrl::FullyDecoded).startsWith(QStringLiteral("Target SDK 6")));
    }

    // The screenshots of the new sheets open them without a worker and close
    // them again with the demo.
    void theTest8DemoSheets()
    {
        if (!pages::BackportPage::engineHasTest8Tools())
            QSKIP("the bundled engine is older than 0.3.5-test8");
        m_window->navigate(QStringLiteral("backport"));
        QVERIFY(page()->demoStates().contains(QStringLiteral("crash-explained")));
        const int before = starts();
        page()->applyDemoState(QStringLiteral("crash-explained"));
        ui::Sheet* s = openSheet();
        QVERIFY(s && sheetButton(s, QStringLiteral("Copy text")));
        QString text;
        for (auto* t : s->findChildren<QTextEdit*>())
            text += t->toPlainText();
        QVERIFY2(text.contains(QStringLiteral("Function: sceKernelGetLowEnergyCpuMask (libkernel, NID La9uyZv4Kvw)")), qPrintable(text));
        page()->applyDemoState(QStringLiteral("extra-builds"));
        QTRY_VERIFY_WITH_TIMEOUT(openSheet() && sheetButton(openSheet(), QStringLiteral("Use these")), 5000);
        QVERIFY(extraButton()->isChecked());
        page()->clearDemoState();
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 5000);
        QVERIFY(!extraButton()->isChecked());
        QCOMPARE(starts(), before);
    }

    // The question guards the scan locations: it is asked although no game is listed.
    void clearListAsksWhenTheListIsEmpty()
    {
        // Nothing to find any more (as with a drive that is not connected).
        QVERIFY(QDir().rename(m_games, m_games + QStringLiteral(".off")));
        QVERIFY(QDir().rename(m_many, m_many + QStringLiteral(".off")));
        page()->refresh();
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo\u2026"))->isEnabled(), 60000);
        QCOMPARE(rows(), 0);
        QVERIFY(!rootsOf(readJson(m_settingsFile)).isEmpty());

        ui::Link* clear = nullptr;
        for (auto* l : page()->findChildren<ui::Link*>())
            if (l->text() == QLatin1String("Clear list"))
                clear = l;
        QVERIFY(clear);
        QString asked;
        expectSheet(QStringLiteral("Keep"), [&](ui::Sheet* sheet) {
            asked = texts(sheet).join(u'|');
            sheetButton(sheet, QStringLiteral("Keep"))->click();
        });
        QMetaObject::invokeMethod(clear, &ui::Link::activated, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QVERIFY2(asked.contains(QStringLiteral("forget all scan locations")), qPrintable(asked));
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        QVERIFY(!rootsOf(readJson(m_settingsFile)).isEmpty()); // kept

        expectSheet(QStringLiteral("Clear list"), [&](ui::Sheet* sheet) { sheetButton(sheet, QStringLiteral("Clear list"))->click(); });
        QMetaObject::invokeMethod(clear, &ui::Link::activated, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        const QJsonObject o = readJson(m_settingsFile);
        QVERIFY(rootsOf(o).isEmpty());
        QVERIFY(o.value(QStringLiteral("future_key")).toObject().value(QStringLiteral("keep")).toBool()); // only the locations went
        QCOMPARE(o.value(QStringLiteral("output_dir")).toString(), QDir::toNativeSeparators(m_out));

        // The games come back for the tests below.
        QVERIFY(QDir().rename(m_games + QStringLiteral(".off"), m_games));
        page()->navigateWith({{QStringLiteral("folders"), QStringList{m_games}}});
        QVERIFY(listed());
    }

    // The options column is the 400 px aside of the other pages; the
    // black-screen tip is one sentence, its details a click away.
    void theAsideIsTheUsualOne()
    {
        m_window->navigate(QStringLiteral("backport"));
        auto* tip = page()->findChild<ui::InfoBar*>(QStringLiteral("black-screen-tip"));
        QVERIFY(tip);
        // Side by side on a wide window (this platform's stand-in fonts are
        // wider than the app's, so 1440 px may stack the columns here).
        m_window->resize(1920, 1000);
        const auto back = qScopeGuard([this] { m_window->resize(1440, 920); });
        QTRY_COMPARE(tip->parentWidget()->width(), theme::size::dock);
        QStringList shown;
        for (auto* l : tip->findChildren<QLabel*>())
            shown << l->text();
        QVERIFY2(shown.contains(QStringLiteral("Set Target SDK to 5 or higher and backport the unmodified game again.")), qPrintable(shown.join(u'|')));
        QVERIFY2(tip->toolTip().contains(QStringLiteral("Keep the FW 4xx ZIP")), qPrintable(tip->toolTip()));
        ui::Link* details = nullptr;
        for (auto* l : tip->findChildren<ui::Link*>())
            if (l->text() == QLatin1String("Show details"))
                details = l;
        QVERIFY(details);
        QString said;
        expectSheet(QStringLiteral("OK"), [&](ui::Sheet* sheet) {
            said = texts(sheet).join(u'|');
            sheetButton(sheet, QStringLiteral("OK"))->click();
        });
        QMetaObject::invokeMethod(details, &ui::Link::activated, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QVERIFY2(said.contains(QStringLiteral("A rebuild of an old FW 4xx ZIP (More tools)")), qPrintable(said));
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
    }

    // A game's details are an information sheet: Close is its plain default
    // button, and Esc closes it without opening anything (Esc used to answer
    // its first button, "Open game folder").
    void gameDetailsCloseQuietly()
    {
        m_window->navigate(QStringLiteral("backport"));
        page()->applyDemoState(QStringLiteral("library"));
        const auto leave = qScopeGuard([this] { page()->clearDemoState(); });
        m_opened.clear();
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "recordOpened");
        const auto unhook = qScopeGuard([] { QDesktopServices::unsetUrlHandler(QStringLiteral("file")); });
        QVERIFY(rows() > 0);
        QString closeVariant = QStringLiteral("none");
        expectSheet(QStringLiteral("Open game folder"), [&](ui::Sheet* sheet) {
            if (QPushButton* close = sheetButton(sheet, QStringLiteral("Close")))
                closeVariant = close->property("variant").toString();
            QTest::keyClick(sheet, Qt::Key_Escape);
        });
        const QModelIndex first = table()->model()->index(0, pages::BackportGameModel::TitleCol);
        QMetaObject::invokeMethod(table(), [this, first] { emit table()->doubleClicked(first); }, Qt::QueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        QTest::qWait(100);
        QVERIFY2(closeVariant != QLatin1String("primary") && closeVariant != QLatin1String("none"), qPrintable(closeVariant));
        QVERIFY2(m_opened.isEmpty(), qPrintable(m_opened.isEmpty() ? QString() : m_opened.first().toString()));
    }

    // The tab offers what PS5 Backport GUI 0.3.6 offers and nothing else: its
    // options, its header buttons and tools menu, and a game's menu with only
    // what can be done with that game now. (The update package of GitHub #102
    // is made under Build image › FPKG › Backport.)
    void theTabHasTheChoicesOfTheStandaloneWindow()
    {
        if (!pages::BackportPage::engineHasImportCheck())
            QSKIP("the bundled engine is older than 0.3.6");
        QVERIFY(listed());
        sdkBox()->setCurrentIndex(sdkBox()->findData(4));
        auto switchesIn = [this](const char* card) {
            QStringList out;
            if (auto* c = page()->findChild<QWidget*>(QLatin1String(card)))
                for (auto* s : c->findChildren<ui::Switch*>())
                    out << s->accessibleName();
            return out;
        };
        QCOMPARE(switchesIn("backport-options"),
                 (QStringList{QStringLiteral("Apply to game folders"), QStringLiteral("PS5 Pro console (Pro FW 9.00+)"),
                              QStringLiteral("Offline mode (skip PSN sign-in)")}));
        QCOMPARE(switchesIn("backport-troubleshooting"),
                 (QStringList{QStringLiteral("PS5 Pro GPU fix (Pro firmware below 12)"),
                              QStringLiteral("Allow a Target SDK above a game's own SDK (experimental)")}));
        for (auto* s : page()->findChildren<ui::Switch*>())
            QVERIFY2(!s->isChecked(), qPrintable(s->accessibleName())); // all off at every start
        QCOMPARE(page()->findChildren<ui::Switch*>().size(), 6); // those five and the update package of game packages
        for (auto* b : page()->findChildren<QPushButton*>())
            QVERIFY2(b->text() != QStringLiteral("Make a package…") && b->text() != QStringLiteral("Explain a console crash…"), qPrintable(b->text()));

        QStringList tools;
        (void)chooseInToolsMenu(QString(), &tools);
        const QStringList ownTools{QStringLiteral("Rebuild a FW 4xx backport ZIP with another SDK…"),
                                   QStringLiteral("Make a PS5 Pro build from a backport ZIP or folder…"),
                                   QStringLiteral("Switch AMPR / PlayGo in a backport ZIP or folder…"),
                                   QStringLiteral("Add DLC to a backport ZIP or folder…"),
                                   QStringLiteral("Make a ShadowMountPlus 1.7 package of a backport ZIP…"),
                                   QStringLiteral("Explain a console crash…"),
                                   QStringLiteral("Check the ticked games' folders (no build)…"),
                                   QStringLiteral("Check the ticked games' imports for Target SDK 4 (no build)…"),
                                   QStringLiteral("Copy this session's results (text)")};
        QCOMPARE(tools, ownTools);

        QStringList plain, own;
        (void)chooseInRowMenu(QStringLiteral("PPSA10002"), QString(), &plain);
        QCOMPARE(plain, (QStringList{QStringLiteral("Show details"), QStringLiteral("Open game folder"),
                                     QStringLiteral("Check its game folder (no build)…"),
                                     QStringLiteral("Check its imports for Target SDK 4 (no build)…"), QStringLiteral("Copy source path"),
                                     QStringLiteral("Remove from list")}));
        (void)chooseInRowMenu(QStringLiteral("PPSA10001"), QString(), &own); // its folder has backport libraries
        QCOMPARE(own, (QStringList{QStringLiteral("Show details"), QStringLiteral("Open game folder"),
                                   QStringLiteral("Check its game folder (no build)…"),
                                   QStringLiteral("Rebuild its backport ZIP with another SDK…"),
                                   QStringLiteral("Make a PS5 Pro build from its backport…"),
                                   QStringLiteral("Switch its AMPR / PlayGo library (known-good libraries)…"),
                                   QStringLiteral("Add DLC to its backport…"), QStringLiteral("Copy source path"),
                                   QStringLiteral("Remove from list")}));
        // A game with a result: its ZIP and its record can be opened, and only
        // a FW 4xx ZIP is offered for the SDK rebuild.
        const QString made = m_root.filePath(QStringLiteral("made/FW 9xx+ PPSA10002 Game 2 backport files.zip"));
        QVERIFY(fwtest::writeTextFile(made, "PK"));
        sdkBox()->setCurrentIndex(sdkBox()->findData(9));
        rowOf(QStringLiteral("PPSA10002"))->result = QJsonObject{{QStringLiteral("zip"), QJsonObject{{QStringLiteral("path"), made}}}};
        const auto back = qScopeGuard([this, made] {
            rowOf(QStringLiteral("PPSA10002"))->result = {};
            sdkBox()->setCurrentIndex(sdkBox()->findData(4));
            QFile::remove(made);
        });
        QStringList built;
        (void)chooseInRowMenu(QStringLiteral("PPSA10002"), QString(), &built);
        QVERIFY(built.contains(QStringLiteral("Open ZIP folder")));
        QVERIFY(built.contains(QStringLiteral("Make a ShadowMountPlus 1.7 package of its ZIP…")));
        QVERIFY(built.contains(QStringLiteral("Rebuild a FW 4xx backport ZIP with SDK 9 (choose the ZIP)…")));
        QVERIFY(!built.join(u'\n').contains(QStringLiteral("installable update")));
    }

    // 0.3.6: the worker asks before it patches a game whose imports a firmware
    // lacks. Skip leaves the game out (Skipped, not failed, not retried); Build
    // anyway builds it; "Build all" also stops the asking for the rest of the
    // run; Esc is Skip; Cancel answers "cancel". MOCK: a stand-in engine.
    void theImportCheckAsksBeforeItBuilds()
    {
        if (!pages::BackportPage::engineHasImportCheck())
            QSKIP("the bundled engine is older than 0.3.6");
        QVERIFY(listed());
        const QString question = m_root.filePath(QStringLiteral("engine/question.json"));
        const QString answersLog = m_root.filePath(QStringLiteral("engine/answers.log"));
        QVERIFY(fwtest::writeTextFile(question, R"({"event":"question","kind":"import_risk","title":"Game","verdict":"AT_RISK",)"
                                                R"("summary":"Import check: 2 functions are missing on FW 4.03","sdk_hint":{}})" "\n"));
        const auto noQuestion = qScopeGuard([question, answersLog] {
            QFile::remove(question);
            QFile::remove(answersLog);
        });
        const QStringList two{QStringLiteral("PPSA10001"), QStringLiteral("PPSA10002")};
        QStringList said;
        auto run = [&](const QStringList& ids, const QString& button) {
            tickOnly(ids);
            said.clear();
            expectSheet(QStringLiteral("Skip this game"), [&, button](ui::Sheet* s) {
                said = texts(s);
                if (button.isEmpty())
                    QTest::keyClick(s, Qt::Key_Escape);
                else if (QPushButton* b = sheetButton(s, button))
                    b->click();
            });
            page()->primaryAction();
            return QTest::qWaitFor([this] { return m_expectMet; }, 30000);
        };

        // One game, skipped: "Build all" is not offered.
        QVERIFY(run({QStringLiteral("PPSA10001")}, QStringLiteral("Skip this game")));
        QVERIFY(waitIdle());
        QCOMPARE(answers(), QStringList{QStringLiteral("answer skip")});
        QVERIFY2(said.join(u'|').contains(QStringLiteral("2 functions are missing on FW 4.03")), qPrintable(said.join(u'|')));
        QVERIFY(!said.join(u'|').contains(QStringLiteral("Import check: 2"))); // the title says it
        QCOMPARE(rowOf(QStringLiteral("PPSA10001"))->status, QStringLiteral("Skipped"));
        QVERIFY2(activity().contains(QStringLiteral("Run finished: 0 done · 1 skipped")), qPrintable(activity().right(1500)));
        QPushButton* retry = headerButton(QStringLiteral("Retry failed"));
        QVERIFY(retry);
        for (const auto& r : model()->rows())
            QVERIFY2(r.game.titleId != QLatin1String("PPSA10001") || r.status != QLatin1String("Failed"), qPrintable(r.status));

        // Esc is Skip.
        QFile::remove(answersLog);
        QVERIFY(run({QStringLiteral("PPSA10001")}, QString()));
        QVERIFY(waitIdle());
        QCOMPARE(answers(), QStringList{QStringLiteral("answer skip")});

        // Build anyway: this game only.
        QFile::remove(answersLog);
        QVERIFY(run({QStringLiteral("PPSA10001")}, QStringLiteral("Build anyway")));
        QVERIFY(waitIdle());
        QCOMPARE(answers(), QStringList{QStringLiteral("answer build")});
        QCOMPARE(rowOf(QStringLiteral("PPSA10001"))->status, QStringLiteral("Done"));

        // Build all: the second game's job does not ask any more.
        QFile::remove(answersLog);
        int before = int(jobs().size());
        QVERIFY(run(two, QStringLiteral("Build all, don't ask again in this run")));
        QVERIFY(waitIdle());
        QCOMPARE(answers(), QStringList{QStringLiteral("answer build")});
        QCOMPARE(int(jobs().size()), before + 2);
        QVERIFY(jobs().at(before).value(QStringLiteral("ask_import_risk")).toBool());
        QVERIFY(!jobs().at(before + 1).contains(QStringLiteral("ask_import_risk")));
        QCOMPARE(rowOf(QStringLiteral("PPSA10002"))->status, QStringLiteral("Done"));

        // Cancel while it is open: the worker hears "cancel", the question goes.
        QFile::remove(answersLog);
        before = int(jobs().size());
        tickOnly(two);
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(m_window->findChild<ui::Sheet*>(QStringLiteral("import-question")), 30000);
        QVERIFY(cancelRun());
        QTRY_VERIFY_WITH_TIMEOUT(!openSheet(), 10000);
        QCOMPARE(answers().value(0).section(u' ', 0, 0), QStringLiteral("answer"));
        QVERIFY(!answers().contains(QStringLiteral("answer build")) && !answers().contains(QStringLiteral("answer skip")));
        QCOMPARE(int(jobs().size()), before + 1);
        QCOMPARE(rowOf(QStringLiteral("PPSA10001"))->status, QStringLiteral("Cancelled"));
    }

    // 0.3.6: every ticked folder is checked before a run. A dump no build can
    // be made from is named, and the others are built when the user says so.
    void aBrokenDumpIsNamedBeforeTheRun()
    {
        QVERIFY(listed());
        pages::BackportPage::setDumpCheckForTests([](const QString& folder, const QString&) {
            bp::dumpcheck::Report r;
            const bool bad = folder.contains(QStringLiteral("PPSA10002"));
            r.verdict = bad ? QStringLiteral("STOP") : QStringLiteral("OK");
            r.summary = bad ? QStringLiteral("Dump check: 1 file is cut off") : QStringLiteral("Dump check: fine");
            if (bad)
                r.findings.push_back({QStringLiteral("STOP"), QStringLiteral("CUT_OFF"), QStringLiteral("eboot.bin is cut off"),
                                      {QStringLiteral("eboot.bin")}, true});
            return r;
        });
        const auto back = qScopeGuard([this] {
            cleanDumps();
            tickOnly({});
        });
        const int before = starts();
        rowOf(QStringLiteral("PPSA10002"))->status = QStringLiteral("Ready"); // whatever an earlier test built
        rowOf(QStringLiteral("PPSA10002"))->tone = QStringLiteral("idle");
        tickOnly({QStringLiteral("PPSA10002")});
        m_sheetsSeen.clear();
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(m_sheetsSeen.join(u'\n').contains(QStringLiteral("This game cannot be built as it is")), 10000);
        QVERIFY(m_sheetsSeen.join(u'\n').contains(QStringLiteral("eboot.bin is cut off")));
        QVERIFY(waitIdle());
        QCOMPARE(starts(), before);
        QCOMPARE(rowOf(QStringLiteral("PPSA10002"))->tone, QStringLiteral("warn"));
        QVERIFY(rowOf(QStringLiteral("PPSA10002"))->dumpStop);
        QVERIFY(activity().contains(QStringLiteral("Dump check: 1 file is cut off")));

        // With another game: only that one is built.
        tickOnly({QStringLiteral("PPSA10001"), QStringLiteral("PPSA10002")});
        queueResults({QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")}, {QStringLiteral("headline"), QStringLiteral("Built")}}});
        expectSheet(QStringLiteral("Build the others"), [](ui::Sheet* s) { sheetButton(s, QStringLiteral("Build the others"))->click(); });
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(m_expectMet, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        QVERIFY(waitIdle());
        QVERIFY(jobs().last().value(QStringLiteral("game")).toObject().value(QStringLiteral("path")).toString().contains(QStringLiteral("PPSA10001")));

        // Fixed meanwhile: the folder check on its own makes the row Ready again.
        cleanDumps();
        bool shown = false;
        expectSheet(QStringLiteral("Copy text"), [&](ui::Sheet* s) {
            shown = true;
            sheetButton(s, QStringLiteral("Close"))->click();
        });
        QVERIFY(chooseInRowMenu(QStringLiteral("PPSA10002"), QStringLiteral("Check its game folder (no build)…")));
        QTRY_VERIFY_WITH_TIMEOUT(shown, 10000);
        QVERIFY(waitIdle());
        QCOMPARE(rowOf(QStringLiteral("PPSA10002"))->status, QStringLiteral("Ready"));
        QCOMPARE(starts(), before + 1); // no engine for it
    }

    // The console's firmware (Settings › Your console): kept in the shared
    // settings file, said under Target SDK, sent with the job, asked about when
    // the build would not load there. "4.3" is asked, never guessed.
    void yourConsolesFirmwareIsKeptAndChecked()
    {
        if (!pages::BackportPage::engineHasImportCheck())
            QSKIP("the bundled engine is older than 0.3.6");
        QVERIFY(listed());
        auto* fw = named<QLineEdit>("Your console's firmware");
        auto* model_ = named<QComboBox>("Your console's model");
        QVERIFY(fw && model_);
        auto type = [fw](const QString& t) {
            fw->setText(t);
            emit fw->editingFinished();
        };
        const auto back = qScopeGuard([&] {
            type(QString());
            sdkBox()->setCurrentIndex(sdkBox()->findData(4));
            tickOnly({});
        });
        type(QStringLiteral("4.3"));
        QVERIFY(!readJson(m_settingsFile).value(QStringLiteral("console_fw")).toString().startsWith(u'4'));
        type(QStringLiteral(" 9.60 "));
        QCOMPARE(fw->text(), QStringLiteral("9.60"));
        model_->setCurrentIndex(model_->findData(QStringLiteral("pro")));
        emit model_->activated(model_->currentIndex());
        QCOMPARE(readJson(m_settingsFile).value(QStringLiteral("console_fw")).toString(), QStringLiteral("9.60"));
        QCOMPARE(readJson(m_settingsFile).value(QStringLiteral("console_model")).toString(), QStringLiteral("pro"));
        QVERIFY(readJson(m_settingsFile).contains(QStringLiteral("future_key"))); // the rest of the file stays

        // SDK 12 does not load on 9.60: asked, "No" here.
        sdkBox()->setCurrentIndex(sdkBox()->findData(12));
        tickOnly({QStringLiteral("PPSA10001")});
        const int before = starts();
        bool asked = false;
        expectSheet(QStringLiteral("Build anyway"), [&](ui::Sheet* s) {
            asked = true;
            sheetButton(s, QStringLiteral("No"))->click();
        });
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(asked, 5000);
        QVERIFY(waitIdle());
        QCOMPARE(starts(), before);
        // SDK 9 does: no question, and the job names the console.
        sdkBox()->setCurrentIndex(sdkBox()->findData(9));
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        const QJsonObject job = readJson(m_root.filePath(QStringLiteral("engine/last-job.json")));
        QVERIFY(job.value(QStringLiteral("ask_import_risk")).toBool());
        QCOMPARE(job.value(QStringLiteral("console_fw")).toString(), QStringLiteral("9.60"));
        QVERIFY(cancelRun());
    }

    // More tools › Check the ticked games' imports: the "check" job (no build),
    // its report in a sheet, and the report in the game's menu afterwards.
    void theImportCheckRunsWithoutABuild()
    {
        if (!pages::BackportPage::engineHasImportCheck())
            QSKIP("the bundled engine is older than 0.3.6");
        QVERIFY(listed());
        sdkBox()->setCurrentIndex(sdkBox()->findData(4));
        tickOnly({QStringLiteral("PPSA10002")});
        const auto back = qScopeGuard([this] {
            rowOf(QStringLiteral("PPSA10002"))->importCheck = {};
            rowOf(QStringLiteral("PPSA10002"))->proInfo.clear();
            tickOnly({});
        });
        const QString before = rowOf(QStringLiteral("PPSA10002"))->status;
        queueResults({QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")},
                                  {QStringLiteral("headline"), QStringLiteral("Checked")},
                                  {QStringLiteral("import_check"), QJsonObject{{QStringLiteral("verdict"), QStringLiteral("COMPLETE")},
                                                                               {QStringLiteral("summary"), QStringLiteral("Import check: every function is there")},
                                                                               {QStringLiteral("target_sdk"), 4},
                                                                               {QStringLiteral("fw_all"), QJsonArray{QStringLiteral("4.03"), QStringLiteral("9.00")}},
                                                                               {QStringLiteral("missing"), QJsonArray{}}}},
                                  {QStringLiteral("pro"), QJsonObject{{QStringLiteral("text"), QStringLiteral("PS5 Pro: this game declares Pro support")}}}}});
        QString report;
        expectSheet(QStringLiteral("Check imports"), [&](ui::Sheet* s) {
            expectSheet(QStringLiteral("Copy text"), [&](ui::Sheet* r) {
                for (auto* t : r->findChildren<QTextEdit*>())
                    report = t->toPlainText();
                sheetButton(r, QStringLiteral("Close"))->click();
            });
            sheetButton(s, QStringLiteral("Check imports"))->click();
        });
        QVERIFY(chooseInToolsMenu(QStringLiteral("Check the ticked games' imports for Target SDK 4 (no build)…")));
        QVERIFY2(QTest::qWaitFor([&report] { return !report.isEmpty(); }, 30000),
                 qPrintable(activity().right(1500) + u'\n' + (openSheet() ? texts(openSheet()).join(u'|') : QStringLiteral("no sheet"))));
        QVERIFY(waitIdle());
        const QJsonObject job = jobs().last();
        QCOMPARE(job.value(QStringLiteral("cmd")).toString(), QStringLiteral("check"));
        QVERIFY(!job.contains(QStringLiteral("output_root")));
        QCOMPARE(job.value(QStringLiteral("options")).toObject().value(QStringLiteral("target_sdk")).toInt(), 4);
        QVERIFY2(report.contains(QStringLiteral("this game declares Pro support")), qPrintable(report));
        QCOMPARE(rowOf(QStringLiteral("PPSA10002"))->status, before); // nothing was built
        QStringList entries;
        (void)chooseInRowMenu(QStringLiteral("PPSA10002"), QString(), &entries);
        QVERIFY2(entries.contains(QStringLiteral("Show its import report (per firmware)")), qPrintable(entries.join(u'\n')));
    }

    // 0.3.6: what the engine says about a build that is not a plain success is
    // on the row (amber) and in the log; the run's last line counts it.
    void aBuildThatMayBeIncompleteIsNotGreen()
    {
        QVERIFY(listed());
        tickOnly({QStringLiteral("PPSA10002")});
        const auto back = qScopeGuard([this] {
            rowOf(QStringLiteral("PPSA10002"))->result = {};
            rowOf(QStringLiteral("PPSA10002"))->status = QStringLiteral("Ready");
            tickOnly({});
        });
        queueResults({QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")},
                                  {QStringLiteral("headline"), QStringLiteral("Backport files created")},
                                  {QStringLiteral("duration_s"), 125.2},
                                  {QStringLiteral("dump"), QJsonObject{{QStringLiteral("incomplete"), true},
                                                                       {QStringLiteral("possible_modules"), QJsonArray{QStringLiteral("a.prx"), QStringLiteral("b.prx")}},
                                                                       {QStringLiteral("incomplete_note"), QStringLiteral("2 module files were not converted")}}}}});
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(rowOf(QStringLiteral("PPSA10002"))->status == QLatin1String("Done"), 30000);
        QVERIFY(waitIdle());
        const pages::BackportRow* row = rowOf(QStringLiteral("PPSA10002"));
        QCOMPARE(row->tone, QStringLiteral("warn"));
        QVERIFY2(row->detail.contains(QStringLiteral("may be incomplete: 2 module files not converted")), qPrintable(row->detail));
        const QString log = activity();
        QVERIFY(log.contains(QStringLiteral("(took 2:05)")));
        QVERIFY(log.contains(QStringLiteral("    2 module files were not converted")));
        QVERIFY2(log.contains(QStringLiteral("Run finished: 1 done · 1 may be incomplete")), qPrintable(log.right(1200)));
        // The text for a report: the game and its result, no folder.
        const QString text = pages::BackportPage::sessionResultsText(model()->rows());
        QVERIFY2(text.contains(QStringLiteral("(PPSA10002)")) && text.contains(QStringLiteral("Done: Backport files created (took 2:05)")), qPrintable(text));
        QVERIFY(!text.contains(QDir::toNativeSeparators(m_root.path())) && !text.contains(m_root.path()));
        QVERIFY(pages::BackportPage::sessionResultsText({}).isEmpty());
    }

    // 0.3.6: a game package (.pkg) as a source, read with the user's own
    // fpkg-cli; its update package only when the setting asks for it, and never
    // applied to a folder.
    void aGamePackageIsBuiltFromLikeAFolder()
    {
        if (!pages::BackportPage::engineHasImportCheck())
            QSKIP("the bundled engine is older than 0.3.6");
        QVERIFY(listed());
        const QString pkg = m_root.filePath(QStringLiteral("packages/My game.pkg"));
        QVERIFY(fwtest::writeTextFile(pkg, "not a real package"));
        QVERIFY(page()->acceptsDrop({QUrl::fromLocalFile(pkg)}));
        QVERIFY(!page()->acceptsDrop({QUrl::fromLocalFile(m_settingsFile)}));
        pages::BackportPage::setPreflightForTests([](const QString&, const QString&, const QStringList&) { return bp::Preflight{}; });
        page()->dropUrls({QUrl::fromLocalFile(pkg)});
        auto rowOfPackage = [this]() -> pages::BackportRow* {
            for (auto& r : model()->rows())
                if (r.game.isPackage)
                    return &r;
            return nullptr;
        };
        QTRY_VERIFY_WITH_TIMEOUT(rowOfPackage(), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo…"))->isEnabled(), 30000);
        auto* update = named<ui::Switch>("Also make an installable update package (.pkg) for game packages");
        auto* apply = named<ui::Switch>("Apply to game folders");
        QVERIFY(update && apply);
        const auto back = qScopeGuard([&] {
            if (page()->isBusy())
                page()->cancelAndWait(30000);
            pages::BackportPage::setPreflightForTests({});
            update->setChecked(false);
            apply->setChecked(false);
            QFile::remove(pkg);
            page()->refresh();
            QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo…"))->isEnabled(), 60000);
        });
        update->setChecked(true);
        QVERIFY(readJson(m_settingsFile).value(QStringLiteral("update_pkg")).toBool());
        // No fpkg-cli in the Backport settings: the one chosen under Settings >
        // Tools (for DLC) is used, so it is not asked for twice.
#ifdef Q_OS_WIN
        const QString cli = m_root.filePath(QStringLiteral("tools/fpkg-cli/fpkg-cli.exe"));
#else
        const QString cli = m_root.filePath(QStringLiteral("tools/fpkg-cli/fpkg-cli"));
#endif
        QVERIFY(fwtest::writeTextFile(cli, QByteArray(1 << 20, '\0')));
        QVERIFY(QFile::setPermissions(cli, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(m_ctx->settings().setValue(QStringLiteral("dlc.fpkgCliPath"), cli).ok());
        const auto noCli = qScopeGuard([this] { (void)m_ctx->settings().setValue(QStringLiteral("dlc.fpkgCliPath"), QString()); });
        apply->setChecked(true); // no question for it: there is no folder to change
        for (auto& r : model()->rows())
            r.checked = r.game.isPackage;
        model()->allChanged();
        const int before = starts();
        m_sheetsSeen.clear();
        page()->primaryAction();
        QTRY_COMPARE_WITH_TIMEOUT(starts(), before + 1, 30000);
        const QJsonObject job = readJson(m_root.filePath(QStringLiteral("engine/last-job.json")));
        QCOMPARE(job.value(QStringLiteral("fpkg_cli")).toString(), QDir::toNativeSeparators(cli));
        QVERIFY(job.value(QStringLiteral("options")).toObject().value(QStringLiteral("update_pkg")).toBool());
        QVERIFY2(m_sheetsSeen.isEmpty(), qPrintable(m_sheetsSeen.join(u'\n')));
        QVERIFY(activity().contains(QStringLiteral("Apply does not apply to game packages (.pkg)")));
        QVERIFY(cancelRun());
    }

    // A worker that ended while it wrote to the game folder: the restore of
    // the originals is offered at the end of the run, not only at the next start.
    void anApplyThatStoppedHalfWayIsOfferedForRestore()
    {
        QVERIFY(listed());
        const QByteArray ledger = readAll(bp::folders().ledgerPath);
        const QString journal = m_root.filePath(QStringLiteral("out/Originals/_backport_details/PPSA10002/APPLY_JOURNAL.json"));
        QVERIFY(fwtest::writeTextFile(journal, R"({"state":"IN_PROGRESS"})"));
        QJsonObject doc = QJsonDocument::fromJson(ledger).object();
        QJsonArray applied = doc.value(QStringLiteral("applied")).toArray();
        applied.append(QJsonObject{{QStringLiteral("game_dir"), rowOf(QStringLiteral("PPSA10002"))->game.path},
                                   {QStringLiteral("state"), QStringLiteral("IN_PROGRESS")},
                                   {QStringLiteral("journal"), QDir::toNativeSeparators(journal)},
                                   {QStringLiteral("backup_dir"), QDir::toNativeSeparators(QFileInfo(journal).absolutePath())}});
        doc.insert(QStringLiteral("applied"), applied);
        const auto back = qScopeGuard([this, ledger, journal] {
            QVERIFY(fwtest::writeTextFile(bp::folders().ledgerPath, ledger));
            QFile::remove(journal);
            rowOf(QStringLiteral("PPSA10002"))->result = {};
            page()->refresh();
            QTRY_VERIFY_WITH_TIMEOUT(headerButton(QStringLiteral("Switch AMPR / PlayGo…"))->isEnabled(), 60000);
        });
        tickOnly({QStringLiteral("PPSA10002")});
        queueResults({QJsonObject{{QStringLiteral("status"), QStringLiteral("FAILED")}, {QStringLiteral("headline"), QStringLiteral("Stopped")}}});
        bool offered = false;
        expectSheet(QStringLiteral("Save logs ZIP"), [&](ui::Sheet* s) {
            expectSheet(QStringLiteral("Restore originals"), [&](ui::Sheet* r) {
                offered = texts(r).join(u'|').contains(QStringLiteral("PPSA10002 Game 2"));
                sheetButton(r, QStringLiteral("Not now"))->click();
            });
            sheetButton(s, QStringLiteral("No"))->click();
        });
        // The record appears while the worker runs.
        QVERIFY(fwtest::writeTextFile(bp::folders().ledgerPath, QJsonDocument(doc).toJson()));
        page()->primaryAction();
        QTRY_VERIFY_WITH_TIMEOUT(offered, 30000);
        QVERIFY(waitIdle());
        QVERIFY(activity().contains(QStringLiteral("so the folder is only partly changed")));
    }

    // The time left of a run, from what its finished games took.
    void theTimeLeftIsAnEstimate()
    {
        using P = pages::BackportPage;
        QCOMPARE(P::batchLeft({}, 3), QString());
        QCOMPARE(P::batchLeft({60000}, 0), QString());
        QCOMPARE(P::batchLeft({20000}, 2), QStringLiteral("under a minute left"));
        QCOMPARE(P::batchLeft({60000, 120000}, 4), QStringLiteral("about 6 min left"));
        QCOMPARE(P::batchLeft({3600000}, 2), QStringLiteral("about 2 h 00 min left"));
        QVERIFY(P::skippedByUser({{QStringLiteral("status"), QStringLiteral("CANCELLED")},
                                  {QStringLiteral("import_risk"), QJsonObject{{QStringLiteral("answer"), QStringLiteral("skip")}}}}));
        QVERIFY(!P::skippedByUser({{QStringLiteral("status"), QStringLiteral("CANCELLED")}}));
    }

    // The "running" screenshot is a run as the page shows one (Cancel in the
    // header, the run's line in the status bar) without a worker: nothing is
    // started or written, and the page is idle again afterwards. Before a run
    // the Progress card and the Activity well say what will appear in them.
    void theRunningDemoIsARunWithoutAWorker()
    {
        m_window->navigate(QStringLiteral("backport"));
        const int before = starts();
        const QByteArray settings = readAll(m_settingsFile);
        const QString idleLine = page()->statusContext(); // the engine badge between runs
        QVERIFY2(!idleLine.endsWith(QLatin1String("Running")), qPrintable(idleLine));
        page()->applyDemoState(QStringLiteral("running"));
        auto leave = qScopeGuard([this] { page()->clearDemoState(); });
        QVERIFY(headerButton(QStringLiteral("Cancel")));
        QVERIFY(!headerButton(QStringLiteral("Start Backport")));
        QVERIFY(page()->isBusy());
        QVERIFY2(page()->statusContext().startsWith(QStringLiteral("Processing: Ghost Song (PPSA09232)")), qPrintable(page()->statusContext()));
        // Another demo state starts from idle.
        page()->applyDemoState(QStringLiteral("library"));
        QVERIFY(headerButton(QStringLiteral("Start Backport")));
        QVERIFY(!page()->isBusy());
        QVERIFY2(!page()->statusContext().endsWith(QLatin1String("Running")), qPrintable(page()->statusContext()));
        page()->applyDemoState(QStringLiteral("running"));
        QVERIFY(page()->isBusy());
        leave.dismiss();
        page()->clearDemoState();
        QVERIFY(!page()->isBusy());
        QVERIFY(headerButton(QStringLiteral("Start Backport")));
        // The engine badge (and the status bar's line with it) says again what
        // it said before the run, as after a real run.
        QCOMPARE(page()->statusContext(), idleLine);
        for (auto* b : page()->findChildren<ui::Badge*>())
            QVERIFY2(b->text() != QLatin1String("Running"), qPrintable(b->text()));
        QTest::qWait(300);
        QCOMPARE(starts(), before);
        QCOMPARE(readAll(m_settingsFile), settings);

        bool progressSaysWhatComes = false;
        for (auto* l : page()->findChildren<ui::ElideLabel*>())
            progressSaysWhatComes = progressSaysWhatComes || l->fullText() == QLatin1String("Each game's progress appears here once a run starts.");
        QVERIFY(progressSaysWhatComes);
        QTextEdit* activity = nullptr;
        for (auto* t : page()->findChildren<QTextEdit*>())
            if (t->accessibleName() == QLatin1String("Activity"))
                activity = t;
        QVERIFY(activity);
        QCOMPARE(activity->placeholderText(), QStringLiteral("Each run's steps and results appear here."));
    }

public slots:
    // QDesktopServices hands a file URL here while a test listens.
    void recordOpened(const QUrl& url) { m_opened << url; }

private:
    QList<QUrl> m_opened;
};

QTEST_MAIN(TstPagesbBackport)
#include "tst_pagesb_backport.moc"
