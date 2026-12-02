// Offscreen tests of "Make smaller…" (GitHub #101): the button on the Image
// tools strip and in the Library's selection bars opens MakeSmallerSheet,
// which looks inside each source on a worker thread and shows the languages
// with their sizes (English ticked), the compression level only where the
// format has one, the format of a game folder, the room it needs and the
// package size note; Make smaller queues image.smaller with those choices,
// and the job's smaller image is there afterwards.

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/pages/ImageToolsPage.h"
#include "app/pages/LibraryPage.h"
#include "app/pages/MakeSmallerSheet.h"
#include "app/services/JobSubmit.h"
#include "app/ui/Sheet.h"
#include "app/ui/Theme.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/Smaller.h"
#include "support/TestSupport.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;

namespace {

const QByteArray kParam = R"({"titleId":"PPSA00003","contentVersion":"01.000.000","localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Smaller UI"}}})";

bool waitTerminal(JobQueue& q, const QString& id, int ms = 120000)
{
    return QTest::qWaitFor([&] {
        auto r = q.record(id);
        return r && isTerminal(r->state);
    }, ms);
}

QString newJob(JobQueue& q, const std::function<void()>& fn)
{
    QSet<QString> before;
    for (const JobRecord& r : q.records())
        before.insert(r.id);
    fn();
    QStringList added;
    for (const JobRecord& r : q.records())
        if (!before.contains(r.id))
            added << r.id;
    return added.size() == 1 ? added.first() : QString();
}

QStringList strings(const QJsonValue& v)
{
    QStringList out;
    for (const QJsonValue& x : v.toArray())
        out << x.toString();
    return out;
}

} // namespace

class TstMakeSmallerUi : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;
    QString m_game, m_exfat, m_ffpfsc;

    QString build(const QString& format, const QString& name)
    {
        auto r = jobs::submitImageBuild(*m_ctx, format, m_game, m_root.filePath(QStringLiteral("images")), name, {});
        if (!r.ok())
            return {};
        m_ctx->queue().holdQueue(false);
        if (!waitTerminal(m_ctx->queue(), r.value()) || m_ctx->queue().record(r.value())->state != JobState::Succeeded)
            return {};
        return m_root.filePath(QStringLiteral("images/") + name + jobs::outputExtension(format));
    }

    pages::MakeSmallerSheet* waitScanned(pages::MakeSmallerSheet* s)
    {
        if (s && !QTest::qWaitFor([s] { return !s->isScanning(); }, 20000))
            return nullptr;
        return s;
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
        QVERIFY(jobs::isAvailable(*m_ctx, integration::kSmallerJob));

        m_game = m_root.filePath(QStringLiteral("dumps/PPSA00003"));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/sce_sys/param.json"), kParam));
        QVERIFY(fwtest::writeRandomFile(m_game + QStringLiteral("/eboot.bin"), 150000, 1));
        QVERIFY(fwtest::writeRandomFile(m_game + QStringLiteral("/data/level.bin"), 200000, 2));
        QVERIFY(fwtest::writeRandomFile(m_game + QStringLiteral("/data/en-US/text.bin"), 100000, 3));
        QVERIFY(fwtest::writeRandomFile(m_game + QStringLiteral("/data/ja-JP/text.bin"), 900000, 4));
        QVERIFY(fwtest::writeRandomFile(m_game + QStringLiteral("/data/de-DE/text.bin"), 700000, 5));
        m_exfat = build(jobs::kFormatExfat, QStringLiteral("game"));
        QVERIFY(!m_exfat.isEmpty());
        m_ffpfsc = build(jobs::kFormatFfpfsc, QStringLiteral("game"));
        QVERIFY(!m_ffpfsc.isEmpty());
        m_ctx->queue().clearFinished();
    }

    // Image tools: the strip's button, the sheet's choices for an .exfat
    // (no compression), and the job it queues, which makes the image smaller.
    void imageToolsQueuesTheJob()
    {
        auto* page = qobject_cast<pages::ImageToolsPage*>(m_window->page(QStringLiteral("imagetools")));
        QVERIFY(page);
        m_window->navigate(QStringLiteral("imagetools"), {{QStringLiteral("image"), m_exfat}});
        QTRY_VERIFY_WITH_TIMEOUT(!page->makeSmallerButton()->isHidden(), 10000);
        QCOMPARE(page->makeSmallerButton()->text(), QStringLiteral("Make smaller…"));

        auto* s = waitScanned(page->openMakeSmaller());
        QVERIFY(s);
        QVERIFY(s->problems().isEmpty());
        // Language removal is a beta: the sheet says so and asks for reports.
        QVERIFY2(s->betaNote().startsWith(QStringLiteral("Beta:")), qPrintable(s->betaNote()));
        QVERIFY(s->betaNote().contains(QStringLiteral("report problems")));
        QCOMPARE(s->shownCodes(), (QStringList{QStringLiteral("en"), QStringLiteral("de"), QStringLiteral("ja")})); // by name
        QCOMPARE(s->keepCodes(), QStringList{QStringLiteral("en")});
        QVERIFY(s->levelBox()->isHidden() || !s->levelBox()->isVisibleTo(s)); // .exfat has no compression
        QVERIFY2(s->estimateText().contains(QStringLiteral("Needs about")), qPrintable(s->estimateText()));
        QVERIFY2(s->estimateText().contains(QStringLiteral("1.6 MB")) || s->estimateText().contains(QStringLiteral("1.5 MB")),
                 qPrintable(s->estimateText())); // ja + de
        QVERIFY(!s->packageWarningShown());
        QVERIFY(s->startButton()->isEnabled());
        // Nothing to keep: nothing to start.
        s->setKeep({});
        QVERIFY(!s->startButton()->isEnabled());
        s->setKeep({QStringLiteral("en")});

        const QString outDir = m_root.filePath(QStringLiteral("smaller"));
        s->setOutputFolder(outDir);
        const auto params = s->jobParams();
        QCOMPARE(params.size(), 1);
        QCOMPARE(params.first().value(QStringLiteral("output")).toString(), QDir(outDir).filePath(QStringLiteral("game.exfat")));
        QVERIFY(!params.first().contains(QStringLiteral("level")));
        QCOMPARE(strings(params.first().value(QStringLiteral("keep"))), QStringList{QStringLiteral("en")});

        auto& q = m_ctx->queue();
        const QString id = newJob(q, [s] { s->close(1); }); // Make smaller
        QVERIFY(!id.isEmpty());
        QCOMPARE(q.record(id)->kind, integration::kSmallerJob);
        q.holdQueue(false);
        QVERIFY(waitTerminal(q, id));
        const auto rec = q.record(id);
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(rec->error ? rec->error->toLogString() : QString()));
        const QString out = QDir(outDir).filePath(QStringLiteral("game.exfat"));
        QVERIFY(QFileInfo(out).size() < QFileInfo(m_exfat).size());
        auto tree = integration::openFileTree(out, CancellationToken());
        QVERIFY(tree.ok());
        QVERIFY((*tree)->find(QStringLiteral("data/en-US/text.bin")) >= 0);
        QVERIFY((*tree)->find(QStringLiteral("data/ja-JP/text.bin")) < 0);
        QVERIFY(QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("game (removed languages).zip"))));
        q.clearFinished();
        page->openImage({});
    }

    // The Library: images with and without compression together, a game
    // folder (its format), a .zstd image left out.
    void libraryBulkAction()
    {
        auto* lib = qobject_cast<pages::LibraryPage*>(m_window->page(QStringLiteral("library")));
        QVERIFY(lib);
        QVERIFY(fwtest::writeTextFile(m_root.filePath(QStringLiteral("images/packed.zstd")), "zstd"));
        QVERIFY(!lib->makeSmaller({m_root.filePath(QStringLiteral("images/packed.zstd"))}));

        auto* s = waitScanned(lib->makeSmaller({m_exfat, m_ffpfsc, m_game, m_root.filePath(QStringLiteral("images/packed.zstd"))}));
        QVERIFY(s);
        QCOMPARE(int(s->scans().size()), 3); // the .zstd is not offered
        QVERIFY(s->levelBox()->isVisibleTo(s));
        QCOMPARE(s->level(), 9);
        s->setLevel(6);
        s->setFolderFormat(QStringLiteral("ffpkg"));
        s->setKeepBackup(false);
        s->setOutputFolder(m_root.filePath(QStringLiteral("bulk")));
        const auto params = s->jobParams();
        QCOMPARE(params.size(), 3);
        QCOMPARE(params[0].value(QStringLiteral("source")).toString(), m_exfat);
        QVERIFY(!params[0].contains(QStringLiteral("level")));
        QCOMPARE(params[1].value(QStringLiteral("level")).toInt(), 6);
        QCOMPARE(params[1].value(QStringLiteral("output")).toString(), m_root.filePath(QStringLiteral("bulk/game.ffpfsc")));
        QCOMPARE(params[2].value(QStringLiteral("format")).toString(), QStringLiteral("ffpkg"));
        QCOMPARE(params[2].value(QStringLiteral("output")).toString(), m_root.filePath(QStringLiteral("bulk/PPSA00003.ffpkg")));
        for (const auto& p : params)
            QCOMPARE(p.value(QStringLiteral("keepBackup")).toBool(true), false);
        s->close(0); // Cancel: nothing queued
        QTest::qWait(50);
        const auto records = m_ctx->queue().records();
        QVERIFY(std::none_of(records.begin(), records.end(), [](const JobRecord& r) { return r.kind == integration::kSmallerJob; }));
    }

    // A package: every language the stripper knows (what it holds is known
    // once it is extracted), English ticked, and the note above ~162.5 GB.
    void packageShowsEveryLanguageAndTheSizeNote()
    {
        integration::SmallerScan pkg;
        pkg.source = m_root.filePath(QStringLiteral("big.pkg"));
        pkg.format = QStringLiteral("pkg");
        pkg.sourceBytes = 170LL * 1000 * 1000 * 1000;
        pkg.contentBytes = 2 * pkg.sourceBytes;
        auto* s = new pages::MakeSmallerSheet(*m_ctx, m_window.get(), {pkg.source}, {pkg});
        s->open();
        QCOMPARE(s->shownCodes().size(), int(tools::knownLanguageCodes().size()));
        QCOMPARE(s->keepCodes(), QStringList{QStringLiteral("en")});
        QVERIFY(s->packageWarningShown());
        QVERIFY(s->levelBox()->isVisibleTo(s));
        s->close(0);

        // Screenshot specimen: the demo image's six languages, English kept.
        auto* demo = new pages::MakeSmallerSheet(*m_ctx, m_window.get(), {QStringLiteral("D:/x.exfat")},
                                                 {pages::MakeSmallerSheet::demoScan(QStringLiteral("D:/x.exfat"))});
        demo->open();
        QCoreApplication::processEvents();
        // The panel is as tall as its content (measured once its labels are
        // styled: no empty band around the title), and the language boxes
        // never make it wider than it is.
        for (QWidget* w : demo->findChildren<QWidget*>(Qt::FindDirectChildrenOnly))
            if (QLayout* outer = w->layout()) {
                QVERIFY2(outer->totalMinimumSize().width() <= w->width(),
                         qPrintable(QStringLiteral("%1 > %2").arg(outer->totalMinimumSize().width()).arg(w->width())));
                QCOMPARE(w->height(), outer->totalHeightForWidth(w->width()));
            }
        QCOMPARE(demo->shownCodes().size(), 6);
        QCOMPARE(demo->keepCodes(), QStringList{QStringLiteral("en")});
        demo->close(0);
    }

    void cleanupTestCase()
    {
        m_window.reset();
        m_ctx.reset();
    }
};

QTEST_MAIN(TstMakeSmallerUi)
#include "tst_make_smaller_ui.moc"
