// The DLC page (the ppr-pkg Companion's DLC Converter) in the real main
// window: an INI is imported (one row per content_id), rows are retargeted to
// another region (each keeps its own _NN and suffix), the plan lists the
// outputs, updated INIs are written next to the originals' names without
// touching them, and Convert DLC queues a dlc.convert job. With FW_DLC_E2E_CLI
// naming fpkg-cli.exe the job runs for real and the package is read back.

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/models/JobQueueModel.h"
#include "app/pages/DlcPage.h"
#include "app/ui/Sheet.h"
#include "app/ui/Theme.h"
#include "app/ui/Widgets.h"
#include "core/Tr.h"
#include "engines/dlc/DlcIdentity.h"
#include "engines/dlc/DlcPackage.h"
#include "engines/dlc/DlcSettings.h"
#include "engines/dlc/FpkgCli.h"
#include "support/TestSupport.h"

#include <QAction>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QPushButton>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;

namespace {

QByteArray readAll(const QString& p)
{
    QFile f(p);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// An expected text with the program's name on this system (fpkg-cli off Windows).
QString cliText(QString s)
{
    return s.replace(QStringLiteral("fpkg-cli.exe"), dlc::kFpkgCliExeName);
}

} // namespace

class TstDlcPage : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;
    pages::DlcPage* m_page = nullptr;
    QString m_ini;
    QByteArray m_iniBytes;
    QString m_realCli; // fpkg-cli for the opt-in real conversion (FW_DLC_E2E_CLI)

    // The list as two functions need it: both rows of the INI, retargeted to
    // another region's game, with an output folder. Each sets it up itself.
    bool retargetedRows()
    {
        m_page->clearList();
        m_page->addInputs({m_ini});
        if (m_page->rowCount() != 2)
            return false;
        const QString err = m_page->applyTarget({0, 1}, QStringLiteral("PPSA05678"), QStringLiteral("EP1004-PPSA05678_00-SEASONPASS000001"),
                                                QStringLiteral("Manual target; compatibility unverified"), QString(), false);
        m_page->setOutputFolder(m_root.filePath(QStringLiteral("DLC out")));
        return err.isEmpty();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        // The real tool runs only when the test's own variable names it. The
        // app's FW_FPKG_CLI is taken away: a developer who uses the app with
        // it set would otherwise have every run of this test start the tool.
        m_realCli = qEnvironmentVariable("FW_DLC_E2E_CLI");
        qunsetenv("FW_FPKG_CLI");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_root.filePath(QStringLiteral("qsettings")));
        qputenv("FW_TEST_AUTO_ACCEPT", "1"); // the review sheet answers itself
        theme::apply(qApp);
        m_ctx = std::make_unique<AppContext>();
        QVERIFY(m_ctx->initialize().ok());
        if (!m_realCli.isEmpty())
            QVERIFY(m_ctx->settings().setValue(dlc::keys::kFpkgCliPath, m_realCli).ok());

        m_ini = m_root.filePath(QStringLiteral("Game/dlc_emu.ini"));
        m_iniBytes = "; DLC of the test game\r\n[PSAC]\r\n# Season Pass\r\ncontent_id=UP9000-PPSA01234_00-SEASONPASS000001\r\n"
                     "mount_point=/app0/addcont0\r\n\r\n[PSAC]\r\ncontent_id=UP9000-PPSA01234_00-ARTBOOK000000002\r\n"
                     "name=Art Book\r\n";
        QVERIFY(fwtest::writeTextFile(m_ini, m_iniBytes));

        m_window = std::make_unique<MainWindow>(*m_ctx);
        m_window->resize(1440, 920);
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
        m_page = qobject_cast<pages::DlcPage*>(m_window->page(QStringLiteral("dlc")));
        QVERIFY(m_page);
        m_window->navigate(QStringLiteral("dlc"));
    }

    void cleanupTestCase()
    {
        m_window.reset();
        m_ctx.reset();
    }

    void importRetargetAndPlan()
    {
        m_window->navigate(QStringLiteral("dlc"), {{QStringLiteral("files"), QStringList{m_ini}}});
        QCOMPARE(m_page->rowCount(), 2);
        auto items = m_page->items();
        QCOMPARE(items[0].contentId, QStringLiteral("UP9000-PPSA01234_00-SEASONPASS000001"));
        QCOMPARE(items[0].title, QStringLiteral("Season Pass"));
        QCOMPARE(items[1].title, QStringLiteral("Art Book"));
        // The same file again adds nothing.
        m_page->addInputs({m_ini});
        QCOMPARE(m_page->rowCount(), 2);

        // Retarget both rows to another region's game: prefix and title change, suffixes stay.
        const QString err = m_page->applyTarget({0, 1}, QStringLiteral("PPSA05678"), QStringLiteral("EP1004-PPSA05678_00-SEASONPASS000001"),
                                                QStringLiteral("Manual target; compatibility unverified"), QString(), false);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        items = m_page->items();
        QCOMPARE(items[0].contentId, QStringLiteral("EP1004-PPSA05678_00-SEASONPASS000001"));
        QCOMPARE(items[1].contentId, QStringLiteral("EP1004-PPSA05678_00-ARTBOOK000000002"));
        QCOMPARE(items[1].titleId, QStringLiteral("PPSA05678"));
        // PS5 -> PS4 is refused.
        QVERIFY(!m_page->applyTarget({0}, QStringLiteral("CUSA05678"), QStringLiteral("EP1004-CUSA05678_00-SEASONPASS000001"),
                                     QString(), QString(), false).isEmpty());

        const QString out = m_root.filePath(QStringLiteral("DLC out"));
        m_page->setOutputFolder(out);
        const QString plan = m_page->previewText(false);
        QVERIFY(plan.contains(QStringLiteral("OUTPUT: ") + QDir::toNativeSeparators(out)));
        QVERIFY(plan.contains(QStringLiteral("EP1004-PPSA05678_00-SEASONPASS000001.pkg")));
        QVERIFY(!plan.contains(QStringLiteral("BLOCKED")));
    }

    // A18: closing the page stops the "Change region…" lookup at once, so the
    // app does not wait for its network time-outs at exit.
    void closingThePageStopsTheRegionLookup()
    {
        auto started = std::make_shared<std::atomic<bool>>(false);
        auto ended = std::make_shared<std::atomic<bool>>(false);
        auto byCancel = std::make_shared<std::atomic<bool>>(false);
        pages::DlcPage::setRegionLookupForTests([started, ended, byCancel](const CancellationToken& token) {
            *started = true;
            QElapsedTimer t;
            t.start();
            while (!token.isCancelled() && t.elapsed() < 15000) // the stand-in for a slow Store
                QThread::msleep(10);
            *byCancel = token.isCancelled();
            *ended = true;
            return dlc::DlcLookupResult{};
        });
        const auto restore = qScopeGuard([] { pages::DlcPage::setRegionLookupForTests({}); });
        JobQueueModel model(m_ctx->queue());
        auto page = std::make_unique<pages::DlcPage>(*m_ctx, model);
        page->resize(1200, 800);
        page->show();
        page->addInputs({m_ini});
        QCOMPARE(page->rowCount(), 2);
        page->table()->selectRow(0);
        QPushButton* change = nullptr;
        for (auto* b : page->findChildren<QPushButton*>())
            if (b->text() == QStringLiteral("Change region…"))
                change = b;
        QVERIFY(change);
        QVERIFY(change->isEnabled());
        // The sheet waits in its own event loop: closed from a timer once the lookup runs.
        auto* poll = new QTimer(page.get());
        poll->setInterval(20);
        connect(poll, &QTimer::timeout, page.get(), [&page, started, poll] {
            if (!*started)
                return;
            for (auto* s : page->findChildren<ui::Sheet*>())
                if (s->isOpen()) {
                    poll->stop();
                    s->close(0);
                }
        });
        poll->start();
        change->click(); // returns when the sheet is closed
        QVERIFY(*started);
        QVERIFY(!*ended); // still at work after the sheet closed
        QElapsedTimer clock;
        clock.start();
        page.reset();
        QTRY_VERIFY_WITH_TIMEOUT(*ended, 1000);
        QVERIFY(*byCancel);
        QVERIFY2(clock.elapsed() < 1000, qPrintable(QString::number(clock.elapsed())));
    }

    void saveUpdatedInis()
    {
        QVERIFY(retargetedRows());
        QStringList log;
        const auto results = m_page->saveUpdatedInis(&log);
        QCOMPARE(results.size(), size_t(1));
        QVERIFY2(results[0].error.isEmpty(), qPrintable(results[0].error));
        const QByteArray written = readAll(results[0].path);
        QVERIFY(written.contains("content_id=EP1004-PPSA05678_00-SEASONPASS000001\r\n"));
        QVERIFY(written.contains("content_id=EP1004-PPSA05678_00-ARTBOOK000000002\r\n"));
        QVERIFY(written.contains("mount_point=/app0/addcont0\r\n"));
        QCOMPARE(readAll(m_ini), m_iniBytes); // the original is untouched
        // The results report.
        QVERIFY(!QDir(m_page->outputFolder()).entryList({QStringLiteral("DLC-results-*.json")}).isEmpty());
    }

    void convertQueuesJob()
    {
        QVERIFY(retargetedRows());
        auto& q = m_ctx->queue();
        const bool real = !m_realCli.isEmpty();
        if (!real)
            q.holdQueue(true);
        QStringList before;
        for (const auto& r : q.records())
            before << r.id;
        m_page->queueButton()->click();
        QString id;
        for (const auto& r : q.records())
            if (!before.contains(r.id))
                id = r.id;
        if (!real) {
            // The click does one of two things, and says which. Without the
            // DLC engine the job is refused by its own check and the page
            // shows why; with one in reach the job waits in the held queue.
            if (id.isEmpty()) {
                bool told = false;
                for (auto* bar : m_page->findChildren<ui::InfoBar*>())
                    told = told || bar->isVisibleTo(m_page);
                QVERIFY2(told, "nothing was queued and the page did not say why");
            } else {
                QCOMPARE(q.record(id)->kind, QStringLiteral("dlc.convert"));
                QCOMPARE(q.record(id)->state, JobState::Queued);
                QVERIFY(q.remove(id)); // never run: that needs the real tool
            }
            q.holdQueue(false);
            return;
        }
        QVERIFY2(!id.isEmpty(), "no dlc.convert job was added");
        QCOMPARE(q.record(id)->kind, QStringLiteral("dlc.convert"));
        QVERIFY(QTest::qWaitFor([&] {
            auto r = q.record(id);
            return r && isTerminal(r->state);
        }, 120000));
        auto rec = q.record(id);
        QVERIFY2(rec->state == JobState::Succeeded, rec->error ? qPrintable(rec->error->message) : "failed");
        QVERIFY(rec->outcome);
        QCOMPARE(rec->outcome->outputs.size(), 2);
        CancellationSource cs;
        auto info = dlc::inspectDlcPackage(dlc::locateFpkgCli(m_realCli), rec->outcome->outputs[0],
                                           dlc::kZeroKey, cs.token());
        QVERIFY(info.ok());
        QCOMPARE(info->contentId, QStringLiteral("EP1004-PPSA05678_00-SEASONPASS000001"));
        QCOMPARE(info->title, QStringLiteral("Season Pass"));
    }

    // Removing the first of two rows: the table reports the selection change
    // while it still has one row more than the page's own list.
    void removingTheFirstRowKeepsTheListInStep()
    {
        m_page->clearList();
        m_page->addInputs({m_ini});
        QCOMPARE(m_page->rowCount(), 2);
        QAction* remove = nullptr;
        for (QAction* a : m_page->table()->actions())
            if (a->text() == QLatin1String("Remove from the list"))
                remove = a;
        QVERIFY(remove);
        m_page->table()->setFocus();
        m_page->table()->selectRow(0);
        remove->trigger();
        QCOMPARE(m_page->rowCount(), 1);
        QCOMPARE(m_page->table()->rowCount(), 1);
        QCOMPARE(m_page->items()[0].title, QStringLiteral("Art Book"));
        // Both rows at once.
        m_page->clearList();
        m_page->addInputs({m_ini});
        m_page->table()->selectAll();
        remove->trigger();
        QCOMPARE(m_page->rowCount(), 0);
        QCOMPARE(m_page->table()->rowCount(), 0);
    }

    // A package read while fpkg-cli cannot be used: the page's line says why
    // in the interface language, as the DLC engine row does; the log keeps the
    // English text.
    // The missing engine is said above the list, with the way to its setting,
    // and not only after a click on the start button.
    void aMissingEngineIsSaidBeforeTheClick()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto* bar = m_page->findChild<ui::InfoBar*>(QStringLiteral("dlc-engine-missing"));
        QVERIFY(bar);
        const QString old = m_ctx->settings().value(dlc::keys::kFpkgCliPath).toString();
        const auto back = qScopeGuard([&] { (void)m_ctx->settings().setValue(dlc::keys::kFpkgCliPath, old); });
        const QString without = dir.filePath(QStringLiteral("without"));
        QVERIFY(QDir().mkpath(without));
        QVERIFY(m_ctx->settings().setValue(dlc::keys::kFpkgCliPath, without).ok());
        m_page->clearList();
        m_page->addInputs({m_ini});
        const auto said = [&] {
            QStringList texts;
            for (auto* l : bar->findChildren<QLabel*>())
                texts << l->text();
            return texts.join(u'|');
        };
        // (The bar may still show the answer to the setting before this one.)
        (void)QTest::qWaitFor([&] { return !bar->isHidden() && said().contains(QDir::toNativeSeparators(without)); }, 15000);
        QVERIFY(!bar->isHidden());
        QVERIFY2(said().contains(QDir::toNativeSeparators(without)), qPrintable(said()));
        QString asked;
        const auto c = connect(m_page, &pages::Page::navigateRequested, this, [&](const pages::NavRequest& r) { asked = r.page; });
        QVERIFY(!bar->findChildren<ui::Link*>().isEmpty());
        emit bar->findChildren<ui::Link*>().first()->activated();
        disconnect(c);
        QCOMPARE(asked, QStringLiteral("settings"));
        m_page->clearList();
    }

    void packageWithoutTheEngineSaysWhyInTheInterfaceLanguage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString res = dir.filePath(QStringLiteral("res")), user = dir.filePath(QStringLiteral("user"));
        QVERIFY(QDir().mkpath(res) && QDir().mkpath(user));
        const QJsonObject strings{
            {QStringLiteral("%1 could not be read: %2"), QStringLiteral("%1 konnte nicht gelesen werden: %2")},
            {QStringLiteral("%1 was not found at %2 (%3). Choose your own copy in Settings › Tools."), QStringLiteral("%1 fehlt in %2 (%3).")},
            {QStringLiteral("Settings › Tools"), QStringLiteral("Einstellungen > Tools")}};
        const QJsonObject catalogue{{QStringLiteral("code"), QStringLiteral("de")}, {QStringLiteral("name"), QStringLiteral("Deutsch")},
                                    {QStringLiteral("englishName"), QStringLiteral("German")}, {QStringLiteral("strings"), strings}};
        QVERIFY(fwtest::writeTextFile(res + QStringLiteral("/de.json"), QJsonDocument(catalogue).toJson()));
        const QString oldRes = i18n::resourceDir(), oldUser = i18n::userDir();
        i18n::configure(res, user);
        const auto english = qScopeGuard([&] {
            i18n::load(QStringLiteral("en"));
            i18n::configure(oldRes, oldUser);
        });
        QVERIFY(i18n::load(QStringLiteral("de")));

        // fpkg-cli is looked for in a folder without it; a package that is not
        // a PS4 one is read with it.
        const QString noCli = dir.filePath(QStringLiteral("no-cli"));
        QVERIFY(QDir().mkpath(noCli));
        const QString oldCli = m_ctx->settings().value(dlc::keys::kFpkgCliPath).toString();
        QVERIFY(m_ctx->settings().setValue(dlc::keys::kFpkgCliPath, noCli).ok());
        const auto cli = qScopeGuard([&] { (void)m_ctx->settings().setValue(dlc::keys::kFpkgCliPath, oldCli); });
        const QString pkg = dir.filePath(QStringLiteral("Extra content.pkg"));
        QVERIFY(fwtest::writeTextFile(pkg, QByteArray("not a package")));

        m_page->clearList();
        m_page->addInputs({pkg});
        ui::MessageRow* line = nullptr;
        QVERIFY(QTest::qWaitFor([&] {
            for (auto* row : m_page->findChildren<ui::MessageRow*>())
                if (row->text().startsWith(QStringLiteral("Extra content.pkg")))
                    line = row;
            return line != nullptr;
        }, 10000));
        const QString where = QDir::toNativeSeparators(noCli);
        QCOMPARE(line->text(),
                 cliText(QStringLiteral("Extra content.pkg konnte nicht gelesen werden: fpkg-cli.exe fehlt in %1 (Einstellungen > Tools).")).arg(where));
        QCOMPARE(m_page->rowCount(), 0);
        const QString logLine = cliText(QStringLiteral("LOAD FAILED: %1 — fpkg-cli.exe was not found at %2 (Settings › Tools). Choose your own "
                                               "copy in Settings › Tools."))
                                    .arg(QDir::toNativeSeparators(pkg), where);
        bool logged = false;
        for (auto* log : m_page->findChildren<QPlainTextEdit*>())
            logged = logged || log->toPlainText().contains(logLine);
        QVERIFY2(logged, "the log has no English line for the package");
    }
};

QTEST_MAIN(TstDlcPage)
#include "tst_dlc_page.moc"
