// The AMPR runtime in the interface: the label of what a game folder or an
// image carries (RuntimeProbe, ImageSummary::runtime), the Library's runtime
// chip, the Update / Remove runtime sheet (what is left out and why, a chosen
// .sprx identified before it can be used) and the jobs it queues, from the
// Library's selection bar through to the changed game. Synthetic games; the
// console side is HARDWARE REQUIRED.

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/pages/ImageToolsPage.h"
#include "app/pages/LibraryPage.h"
#include "app/pages/RuntimeSheet.h"
#include "app/services/ImageInfo.h"
#include "app/services/JobSubmit.h"
#include "app/services/RuntimeInfo.h"
#include "app/ui/LibraryGrid.h"
#include "app/ui/Sheet.h"
#include "app/ui/Theme.h"
#include "app/ui/Widgets.h"
#include "engines/ampr/Runtime.h"
#include "engines/integration/GameRuntime.h"
#include "support/TestSupport.h"

#include <QApplication>
#include <QFile>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>

using namespace fw;

namespace {

QByteArray fakeRuntime(const QByteArray& notice)
{
    QByteArray b = QByteArray::fromHex("4f153d1d00010112") + QByteArray(64, '\x01') + notice + QByteArray(1, '\0');
    while (b.size() < 30000)
        b.append(char(b.size() * 13));
    return b;
}

QByteArray fileBytes(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

bool waitTerminal(JobQueue& q, const QString& id, int ms = 120000)
{
    return QTest::qWaitFor([&] {
        auto r = q.record(id);
        return r && isTerminal(r->state);
    }, ms);
}

// Runs `act` on the next sheet that opens in `window` (from a timer inside its loop).
[[nodiscard]] std::shared_ptr<bool> onNextSheet(QWidget* window, std::function<void(ui::Sheet*)> act)
{
    auto met = std::make_shared<bool>(false);
    auto* watch = new QTimer(window);
    watch->setInterval(30);
    QObject::connect(watch, &QTimer::timeout, window, [watch, met, window, act = std::move(act)] {
        for (auto* s : window->findChildren<ui::Sheet*>()) {
            if (!s->isOpen())
                continue;
            watch->stop();
            watch->deleteLater();
            *met = true;
            const QPointer<ui::Sheet> open(s);
            act(s);
            if (open && open->isOpen())
                open->close(-1);
            return;
        }
    });
    watch->start();
    return met;
}

// Triggers the action called `text` of the next popup menu that opens.
void chooseInNextMenu(QObject* ctx, const QString& text)
{
    auto* watch = new QTimer(ctx);
    watch->setInterval(30);
    QObject::connect(watch, &QTimer::timeout, ctx, [watch, text] {
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu)
            return;
        watch->stop();
        watch->deleteLater();
        for (QAction* a : menu->actions())
            if (a->text() == text) {
                menu->setActiveAction(a);
                QTest::keyClick(menu, Qt::Key_Return);
                return;
            }
        menu->close();
    });
    watch->start();
}

} // namespace

class TstRuntimeUi : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;
    const QByteArray m_old = fakeRuntime("ampr-emu-ng 0.3.2");

    QString makeGame(const QString& name, bool runtime = true)
    {
        const QString g = m_root.filePath(QStringLiteral("dumps/") + name);
        (void)fwtest::writeTextFile(g + QStringLiteral("/sce_sys/param.json"),
                                    R"({"titleId":"PPSA00077","contentVersion":"01.000.000","localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Runtime Test"}}})");
        (void)fwtest::writeRandomFile(g + QStringLiteral("/eboot.bin"), 20000, 3);
        (void)fwtest::writeRandomFile(g + QStringLiteral("/data/a.bin"), 70000, 4);
        (void)fwtest::writeTextFile(g + QStringLiteral("/fakelib/libSceNpAuth.sprx"), "backport");
        if (runtime)
            (void)fwtest::writeTextFile(g + QStringLiteral("/fakelib/libSceAmpr.sprx"), m_old);
        return g;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_root.filePath(QStringLiteral("qsettings")));
        theme::apply(qApp);
        m_ctx = std::make_unique<AppContext>();
        QVERIFY(m_ctx->initialize().ok());
        m_window = std::make_unique<MainWindow>(*m_ctx);
        m_window->resize(1440, 920);
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
        QVERIFY(jobs::isAvailable(*m_ctx, integration::kRuntimeJob));
        QVERIFY2(ampr::bundledRuntimeProblem().isEmpty(), "FW_AMPR_RUNTIME must name the bundled runtime (CTest sets it).");
    }

    void labels()
    {
        QCOMPARE(ui::runtimeLabel({}), QString());
        QCOMPARE(ui::runtimeLabel(ampr::identifyRuntime(m_old)), QStringLiteral("ampr-emu-ng 0.3.2"));
        QCOMPARE(ui::runtimeLabel(ampr::identifyRuntime(fakeRuntime("[AMPR_EMU] 0.4.2.1 (c) Drakmor"))), QStringLiteral("ampr_emu 0.4.2.1"));
        QCOMPARE(ui::runtimeLabel(ampr::identifyRuntime(fakeRuntime("something else"))), QStringLiteral("Unknown runtime"));
    }

    void folderRuntimeAndProbe()
    {
        const QString g = makeGame(QStringLiteral("probe"));
        ui::FolderRuntime r = ui::readFolderRuntime(g);
        QVERIFY(r.hasRuntime);
        QCOMPARE(r.label, QStringLiteral("ampr-emu-ng 0.3.2"));
        QVERIFY(!r.packed && !r.bundled);
        QVERIFY(fwtest::writeTextFile(g + QStringLiteral("/ampr_zstd.index"), "x"));
        QVERIFY(ui::readFolderRuntime(g).packed);
        QVERIFY(QFile::remove(g + QStringLiteral("/ampr_zstd.index")));
        QVERIFY(!ui::readFolderRuntime(makeGame(QStringLiteral("probe-none"), false)).hasRuntime);

        ui::RuntimeProbe probe;
        QSignalSpy changed(&probe, &ui::RuntimeProbe::changed);
        probe.probe({g});
        QVERIFY(changed.wait(10000));
        QVERIFY(probe.cached(g));
        QCOMPARE(probe.cached(g)->label, QStringLiteral("ampr-emu-ng 0.3.2"));
        probe.forget({g});
        QVERIFY(!probe.cached(g));
    }

    void imageSummaryNamesTheRuntime()
    {
        const QString g = makeGame(QStringLiteral("image"));
        auto r = jobs::submitImageBuild(*m_ctx, jobs::kFormatExfat, g, m_root.filePath(QStringLiteral("images")), QStringLiteral("rt"), {});
        QVERIFY(r.ok());
        m_ctx->queue().startNow({r.value()});
        QVERIFY(waitTerminal(m_ctx->queue(), r.value()));
        QCOMPARE(m_ctx->queue().record(r.value())->state, JobState::Succeeded);
        const ui::ImageSummary s = ui::readImageSummary(m_root.filePath(QStringLiteral("images/rt.exfat")));
        QVERIFY2(s.error.isEmpty(), qPrintable(s.error));
        QCOMPARE(s.runtime, QStringLiteral("ampr-emu-ng 0.3.2"));
        QVERIFY(!s.runtimeBundled);
    }

    void sheetSaysWhatIsLeftOut()
    {
        using pages::RuntimeSheet;
        const QList<RuntimeSheet::Target> targets{
            {QStringLiteral("D:/g/with"), true, true, false, QStringLiteral("ampr-emu-ng 0.3.2")},
            {QStringLiteral("D:/g/without"), true, false, false, QString()},
            {QStringLiteral("D:/i/game.ffpfsc"), true, true, false, QStringLiteral("ampr-emu-ng 0.3.2")},
            {QStringLiteral("D:/g/packed"), true, true, true, QStringLiteral("ampr-emu-ng 0.5.0")},
            {QStringLiteral("D:/g/unknown"), false, false, false, QString()},
        };
        {
            auto* s = new RuntimeSheet(m_window.get(), RuntimeSheet::Mode::Update, targets);
            QCOMPARE(s->chosen(), (QStringList{QStringLiteral("D:/g/with"), QStringLiteral("D:/g/packed"), QStringLiteral("D:/g/unknown")}));
            const QString shown = s->shownTexts().join(u'\n');
            QVERIFY2(shown.contains(QStringLiteral("with · ampr-emu-ng 0.3.2")), qPrintable(shown));
            QVERIFY(shown.contains(QStringLiteral("without · no runtime: the game does not use one")));
            QVERIFY(shown.contains(QStringLiteral("game.ffpfsc · a PFS image cannot be changed in place")));
            QVERIFY(s->goButton()->isEnabled());
            QVERIFY(s->sprx().isEmpty());
            // A file of one's own: usable only once it was identified as a runtime.
            s->ownFileSwitch()->setChecked(true);
            QVERIFY(!s->goButton()->isEnabled());
            const QString wrong = m_root.filePath(QStringLiteral("mine/libSceNpAuth.sprx"));
            QVERIFY(fwtest::writeTextFile(wrong, fakeRuntime("libSceNpAuth")));
            s->fileField()->setPath(wrong);
            emit s->fileField()->pathChanged(wrong);
            QTRY_VERIFY(!s->fileField()->error().isEmpty());
            QVERIFY(!s->goButton()->isEnabled());
            const QString mine = m_root.filePath(QStringLiteral("mine/libSceAmpr.sprx"));
            QVERIFY(fwtest::writeTextFile(mine, fakeRuntime("ampr-emu-ng: v0.6.0 (zstd) running")));
            s->fileField()->setPath(mine);
            emit s->fileField()->pathChanged(mine);
            QTRY_VERIFY(s->goButton()->isEnabled());
            QVERIFY(s->fileField()->error().isEmpty());
            QCOMPARE(s->sprx(), mine);
            s->ownFileSwitch()->setChecked(false);
            QVERIFY(s->sprx().isEmpty());
            s->deleteLater();
        }
        {
            auto* s = new RuntimeSheet(m_window.get(), RuntimeSheet::Mode::Remove, targets);
            QCOMPARE(s->chosen(), (QStringList{QStringLiteral("D:/g/with"), QStringLiteral("D:/g/unknown")}));
            QVERIFY(s->shownTexts().join(u'\n').contains(QStringLiteral("packed · its files are in packs, so it cannot run without the runtime")));
            QVERIFY(!s->ownFileSwitch());
            s->deleteLater();
        }
        // Nothing left: nothing to confirm.
        auto* none = new RuntimeSheet(m_window.get(), RuntimeSheet::Mode::Remove, {targets[1]});
        QVERIFY(!none->goButton()->isEnabled());
        none->deleteLater();
    }

    // Library › Games: the chip shows the runtime; Runtime… › Update runtime…
    // queues the job, and the game then holds the bundled runtime.
    void libraryUpdatesAGame()
    {
        const QString g = makeGame(QStringLiteral("library"));
        auto* lib = qobject_cast<pages::LibraryPage*>(m_window->page(QStringLiteral("library")));
        QVERIFY(lib);
        m_window->navigate(QStringLiteral("library"));
        lib->setTab(pages::LibraryPage::GamesTab);
        lib->dropUrls({QUrl::fromLocalFile(g)});
        const auto chipsOf = [lib, g]() -> QStringList {
            for (const ui::GridItem& it : lib->gamesView()->items())
                if (it.key == g)
                    return it.chips;
            return {};
        };
        QTRY_VERIFY_WITH_TIMEOUT(chipsOf().contains(QStringLiteral("ampr-emu-ng 0.3.2")), 20000);

        lib->gamesView()->setSelectedKeys({g});
        auto* button = lib->findChild<QPushButton*>(QStringLiteral("library-games-runtime"));
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());
        QStringList shown;
        const auto met = onNextSheet(m_window.get(), [&](ui::Sheet* sheet) {
            auto* s = qobject_cast<pages::RuntimeSheet*>(sheet);
            QVERIFY(s);
            shown = s->shownTexts();
            QVERIFY(s->goButton()->isEnabled());
            s->goButton()->click();
        });
        chooseInNextMenu(m_window.get(), QStringLiteral("Update runtime…"));
        button->click();
        QTRY_VERIFY_WITH_TIMEOUT(*met, 10000);
        QVERIFY2(shown.join(u'\n').contains(QStringLiteral("library · ampr-emu-ng 0.3.2")), qPrintable(shown.join(u'\n')));
        QString id;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                     for (const JobRecord& r : m_ctx->queue().records())
                                         if (r.kind == integration::kRuntimeJob && r.parameters.value(QStringLiteral("target")).toString() == g)
                                             id = r.id;
                                     return !id.isEmpty();
                                 }()),
                                 10000);
        QVERIFY(waitTerminal(m_ctx->queue(), id));
        auto rec = m_ctx->queue().record(id);
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(rec->error ? rec->error->message : QString()));
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), ampr::loadBundledRuntime().value());
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceNpAuth.sprx")), QByteArray("backport"));
        // The chip follows.
        QTRY_VERIFY_WITH_TIMEOUT(chipsOf().contains(QStringLiteral("ampr-emu-ng %1").arg(QString::fromLatin1(ampr::kBundledRuntimeVersion))), 20000);
    }

    // queueRuntimeChanges: one job per game, and a toast for what could not be queued.
    void queueSaysWhatFailed()
    {
        const QString g = makeGame(QStringLiteral("queue-remove"));
        QStringList titles;
        const QStringList ids = pages::queueRuntimeChanges(*m_ctx, pages::RuntimeSheet::Mode::Remove,
                                                           {g, m_root.filePath(QStringLiteral("nowhere/game.ffpfsc"))}, {}, false,
                                                           [&](ui::Tone, const QString& title, const QString&) { titles << title; });
        QCOMPARE(ids.size(), 1);
        QVERIFY2(titles.contains(QStringLiteral("1 runtime job queued")), qPrintable(titles.join(u'|')));
        QVERIFY(titles.contains(QStringLiteral("1 game not changed")));
        QVERIFY(waitTerminal(m_ctx->queue(), ids.first()));
        QCOMPARE(m_ctx->queue().record(ids.first())->state, JobState::Succeeded);
        QVERIFY(!QFile::exists(g + QStringLiteral("/fakelib/libSceAmpr.sprx")));
        QVERIFY(QFile::exists(g + QStringLiteral("/fakelib/libSceNpAuth.sprx")));
    }

    // Image tools: the strip names the runtime and offers Runtime….
    void imageToolsStrip()
    {
        auto* page = qobject_cast<pages::ImageToolsPage*>(m_window->page(QStringLiteral("imagetools")));
        QVERIFY(page);
        const QString img = m_root.filePath(QStringLiteral("images/rt.exfat"));
        QVERIFY(QFile::exists(img));
        m_window->navigate(QStringLiteral("imagetools"), {{QStringLiteral("image"), img}});
        QTRY_COMPARE_WITH_TIMEOUT(page->imageSummary().runtime, QStringLiteral("ampr-emu-ng 0.3.2"), 10000);
        auto* button = page->findChild<QPushButton*>(QStringLiteral("imagetools-runtime"));
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());
        page->openImage({});
    }
};

QTEST_MAIN(TstRuntimeUi)
#include "tst_runtime_ui.moc"
