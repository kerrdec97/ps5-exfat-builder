// One-click dump repair (GitHub #26), through the real Library and Backport
// pages in the real main window: Library › Check dump › Repair… plans,
// confirms once, moves the junk to the trash (a stand-in: MOCK), hands the
// restore and the backport to the Backport tab, which runs them through a
// stand-in engine (a small script that speaks the worker protocol and records
// every job it is given: MOCK), and then checks the dump again and shows the
// new result. The PS5 Backport settings, ledger and data folders are
// temporary ones (D97BETA_*), never the user's; no real engine, game or
// Recycle Bin is involved. What a real engine does to a real game: HARDWARE
// REQUIRED.
//
//  * a dump with junk: the trash is given exactly those files, nothing else
//    changes, no engine job runs (the firmware runs the game);
//  * a half-backported dump with the app's backup: restore, then backport
//    with the chosen firmware's Target SDK, in that order, applied;
//  * a dump without eboot.bin: no backport, the sheet names the file;
//  * a cancel during the junk step or the backport leaves the dump as the
//    last finished step left it and starts nothing else.

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/backport/BackportCore.h"
#include "app/backport/BackportHost.h"
#include "app/pages/BackportPage.h"
#include "app/pages/DumpCheckSheet.h"
#include "app/pages/DumpRepairSheet.h"
#include "app/pages/LibraryPage.h"
#include "app/services/AppStores.h"
#include "app/ui/Sheet.h"
#include "app/ui/Theme.h"
#include "core/Paths.h"
#include "engines/backport/ElfImage.h"
#include "engines/backport/SceParam.h"
#include "engines/tools/DumpRepair.h"
#include "support/TestSupport.h"

#include <QComboBox>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QLabel>
#include <QTest>
#include <QTimer>
#include <QtEndian>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

using namespace fw;
namespace elf = fw::backport::elf;

namespace {

const char* const kFakeEngineCmd =
    "@echo off\r\n"
    "findstr /c:\"selftest\" \"%~2\" >nul 2>&1\r\n"
    "if not errorlevel 1 goto selftest\r\n"
    "type \"%~2\" >> \"%~dp0jobs.log\"\r\n"
    "echo.>> \"%~dp0jobs.log\"\r\n"
    "echo {\"event\":\"progress\",\"stage\":\"BASELINE\",\"label\":\"Working\",\"detail\":\"\",\"pct\":10,\"phase\":\"engine\"}\r\n"
    "findstr /c:\"restore\" \"%~2\" >nul 2>&1\r\n"
    "if not errorlevel 1 goto restore\r\n"
    "if exist \"%~dp0wait.flag\" goto wait\r\n"
    "echo {\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Backported by the test\"}\r\n"
    "exit /b 0\r\n"
    ":wait\r\n"
    "set /p LINE=\r\n"
    "echo {\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Cancelled by the test\"}\r\n"
    "exit /b 0\r\n"
    ":restore\r\n"
    "echo {\"state\":\"RESTORED\"}> \"@JOURNAL@\"\r\n"
    "echo {\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Restored by the test\"}\r\n"
    "exit /b 0\r\n"
    ":selftest\r\n"
    "echo {\"event\":\"result\",\"status\":\"DONE\",\"revision\":\"fake-0001\"}\r\n"
    "exit /b 0\r\n";

const char* const kFakeEngineSh =
    "#!/bin/sh\n"
    "d=$(dirname \"$0\")\n"
    "if grep -q selftest \"$2\" 2>/dev/null; then\n"
    "  echo '{\"event\":\"result\",\"status\":\"DONE\",\"revision\":\"fake-0001\"}'\n"
    "  exit 0\n"
    "fi\n"
    "cat \"$2\" >> \"$d/jobs.log\"\n"
    "echo >> \"$d/jobs.log\"\n"
    "echo '{\"event\":\"progress\",\"stage\":\"BASELINE\",\"label\":\"Working\",\"detail\":\"\",\"pct\":10,\"phase\":\"engine\"}'\n"
    "if grep -q restore \"$2\"; then\n"
    "  printf '{\"state\":\"RESTORED\"}' > \"@JOURNAL@\"\n"
    "  echo '{\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Restored by the test\"}'\n"
    "  exit 0\n"
    "fi\n"
    "if [ -f \"$d/wait.flag\" ]; then\n"
    "  read LINE\n"
    "  echo '{\"event\":\"result\",\"status\":\"CANCELLED\",\"headline\":\"Cancelled by the test\"}'\n"
    "  exit 0\n"
    "fi\n"
    "echo '{\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"Backported by the test\"}'\n"
    "exit 0\n";

template <typename T>
void put(QByteArray& b, qsizetype at, T v)
{
    qToLittleEndian<T>(v, b.data() + at);
}

// A plain PS5 ELF whose process param says SDK 9.00: an eboot.bin the check
// reads as a usable executable.
QByteArray plainElf()
{
    constexpr quint64 kSegmentAt = 0x4000, kParamAt = 0x100;
    QByteArray seg(0x400, '\x5A');
    std::memset(seg.data() + kParamAt, 0, 0x40);
    put<quint64>(seg, kParamAt + 0x00, 0x40);
    put<quint32>(seg, kParamAt + 0x08, backport::kProcParamMagic);
    put<quint32>(seg, kParamAt + 0x10, 0x09008001);
    put<quint32>(seg, kParamAt + 0x14, 0x09000001);
    struct Seg {
        quint32 type;
        quint64 offset, filesz;
    };
    const Seg segs[] = {{elf::PT_LOAD, kSegmentAt, quint64(seg.size())}, {elf::PT_SCE_PROCPARAM, kSegmentAt + kParamAt, 0x40}};
    QByteArray h(elf::kEhdrSize + 2 * elf::kPhdrSize, '\0');
    std::memcpy(h.data(), "\x7F" "ELF", 4);
    h[4] = 2;
    h[5] = 1;
    h[6] = 1;
    put<quint16>(h, 0x10, elf::ET_SCE_EXEC);
    put<quint16>(h, 0x12, elf::EM_X86_64);
    put<quint32>(h, 0x14, 1);
    put<quint64>(h, 0x20, elf::kEhdrSize);
    put<quint16>(h, 0x34, elf::kEhdrSize);
    put<quint16>(h, 0x36, elf::kPhdrSize);
    put<quint16>(h, 0x38, 2);
    for (int i = 0; i < 2; ++i) {
        const qsizetype p = elf::kEhdrSize + i * elf::kPhdrSize;
        put<quint32>(h, p + 0x00, segs[i].type);
        put<quint64>(h, p + 0x08, segs[i].offset);
        put<quint64>(h, p + 0x20, segs[i].filesz);
        put<quint64>(h, p + 0x28, segs[i].filesz);
        put<quint64>(h, p + 0x30, 0x4000);
    }
    h.resize(qsizetype(kSegmentAt), '\0');
    return h + seg;
}

QByteArray paramJson(const QString& titleId, const QString& title)
{
    return QStringLiteral(R"({"titleId":"%1","contentId":"UP9000-%1_00-ABCDEFGHIJKLMNOP","contentVersion":"01.000.000",)"
                          R"("sdkVersion":"0x0900000000000000","requiredSystemSoftwareVersion":"0x0900000000000000",)"
                          R"("localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"%2"}}})")
        .arg(titleId, title)
        .toUtf8();
}

bool write(const QString& path, const QByteArray& bytes) { return fwtest::writeTextFile(path, bytes); }

// A PS5 dump with a usable eboot.bin (SDK 9.00, needs firmware 9.00).
QString makeGame(const QString& folder, const QString& titleId, const QString& title)
{
    write(folder + QStringLiteral("/eboot.bin"), plainElf());
    write(folder + QStringLiteral("/sce_sys/param.json"), paramJson(titleId, title));
    write(folder + QStringLiteral("/sce_sys/icon0.png"), "png");
    fwtest::writeRandomFile(folder + QStringLiteral("/data/assets.bin"), 9000, 5);
    return folder;
}

// Every file of `dir` with its size and content.
QMap<QString, QByteArray> contents(const QString& dir)
{
    QMap<QString, QByteArray> out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        QFile f(p);
        out.insert(QDir(dir).relativeFilePath(p), f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("?"));
    }
    return out;
}

} // namespace

class TstDumpRepair : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;
    QString m_engineDir, m_journal, m_bin, m_out, m_bak;
    // The stand-in trash: every path it was given, in order. It runs on the
    // job's thread; `m_holdAfter` > 0 makes it wait after that many items
    // until the test lets it go (a cancel in between).
    std::mutex m_trashMutex;
    QStringList m_trashed;
    std::atomic_int m_holdAfter{0};
    std::atomic_bool m_held{false}, m_release{false};

    pages::LibraryPage* library() { return m_window->findChild<pages::LibraryPage*>(); }
    pages::BackportPage* backport() { return m_window->findChild<pages::BackportPage*>(); }
    QStringList trashed()
    {
        const std::lock_guard<std::mutex> lock(m_trashMutex);
        return m_trashed;
    }
    // The jobs the stand-in engine was given, in order.
    QList<QJsonObject> engineJobs()
    {
        QList<QJsonObject> out;
        QFile f(QDir(m_engineDir).filePath(QStringLiteral("jobs.log")));
        if (!f.open(QIODevice::ReadOnly))
            return out;
        for (const QByteArray& line : f.readAll().split('\n'))
            if (const QByteArray t = line.trimmed(); !t.isEmpty())
                out << QJsonDocument::fromJson(t).object();
        return out;
    }
    QStringList jobKinds(const QString& kind)
    {
        QStringList ids;
        for (const JobRecord& r : m_ctx->queue().records())
            if (r.kind == kind)
                ids << r.id;
        return ids;
    }
    // Checks `folder` through the Library and waits for the result.
    bool checked(const QString& folder)
    {
        if (library()->checkDumps({folder}) != 1)
            return false;
        return QTest::qWaitFor([&] { return library()->hasDumpCheck(folder); }, 60000);
    }
    // The open check result that follows a repair, if any.
    pages::DumpCheckSheet* resultAfterRepair()
    {
        for (auto* s : m_window->findChildren<pages::DumpCheckSheet*>())
            if (s->isOpen() && s->afterRepair())
                return s;
        return nullptr;
    }
    // Waits for the check that ends a repair. A message in the middle of it
    // waits for the user in an event loop of its own: a timer names it and
    // closes it, or the test would hang until it is killed.
    bool repairEnds()
    {
        QTimer watch;
        QStringList stuck;
        connect(&watch, &QTimer::timeout, this, [this, &stuck] {
            for (auto* s : m_window->findChildren<ui::Sheet*>())
                if (s->isOpen() && !qobject_cast<pages::DumpCheckSheet*>(s)) {
                    QStringList said;
                    for (auto* l : s->findChildren<QLabel*>())
                        said << l->text();
                    stuck << said.join(u'|');
                    s->close(-1);
                }
        });
        watch.start(15000);
        const bool ended = QTest::qWaitFor([this] { return resultAfterRepair() != nullptr; }, 60000);
        if (!stuck.isEmpty())
            qWarning().noquote() << "The repair stopped at a message:" << stuck.join(u'\n');
        return ended && stuck.isEmpty();
    }
    void closeSheets()
    {
        for (auto* s : m_window->findChildren<ui::Sheet*>())
            if (s->isOpen())
                s->close(-1);
        QTest::qWait(400); // they fade away
    }
    static QStringList stepStatuses(const QJsonObject& details)
    {
        QStringList out;
        for (const QJsonValue& v : details.value(QStringLiteral("afterRepair")).toObject().value(QStringLiteral("steps")).toArray())
            out << v.toObject().value(QStringLiteral("step")).toString() + u':' + v.toObject().value(QStringLiteral("status")).toString();
        return out;
    }
    // The details of the newest check of `folder` that followed a repair.
    QJsonObject lastCheckDetails(const QString& folder)
    {
        QJsonObject best;
        for (const JobRecord& r : m_ctx->queue().records())
            if (r.kind == QLatin1String("tools.dump.check") && r.parameters.value(QStringLiteral("folder")).toString() == folder && r.outcome
                && r.parameters.contains(QStringLiteral("repair")))
                best = r.outcome->details;
        return best;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root); // FW_OFFLINE and temporary D97BETA_* folders
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_root.filePath(QStringLiteral("qsettings")));
        QVERIFY(bp::folders().configDir.startsWith(QDir::fromNativeSeparators(m_root.path()), Qt::CaseInsensitive));
        QVERIFY(bp::folders().dataDir.startsWith(QDir::fromNativeSeparators(m_root.path()), Qt::CaseInsensitive));

        m_out = m_root.filePath(QStringLiteral("out/Backports"));
        m_bak = m_root.filePath(QStringLiteral("out/Originals"));
        m_bin = m_root.filePath(QStringLiteral("bin"));
        m_engineDir = m_root.filePath(QStringLiteral("engine"));
        m_journal = m_root.filePath(QStringLiteral("out/Originals/_backport_details/PPSA30002/APPLY_JOURNAL.json"));
#ifdef Q_OS_WIN
        const QString engine = QDir(m_engineDir).filePath(QStringLiteral("fake-engine.cmd"));
        QVERIFY(fwtest::writeTextFile(engine, QString::fromLatin1(kFakeEngineCmd).replace(QStringLiteral("@JOURNAL@"), QDir::toNativeSeparators(m_journal)).toUtf8()));
#else
        const QString engine = QDir(m_engineDir).filePath(QStringLiteral("fake-engine.sh"));
        QVERIFY(fwtest::writeTextFile(engine, QString::fromLatin1(kFakeEngineSh).replace(QStringLiteral("@JOURNAL@"), m_journal).toUtf8()));
        QVERIFY(QFile::setPermissions(engine, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
#endif
        qputenv("FW_BACKPORT_ENGINE", QDir::toNativeSeparators(engine).toUtf8());
        QVERIFY(fwtest::writeTextFile(bp::folders().settingsPath,
                                      QJsonDocument(QJsonObject{{QStringLiteral("scan_roots"), QJsonArray{}},
                                                                {QStringLiteral("output_dir"), QDir::toNativeSeparators(m_out)},
                                                                {QStringLiteral("backup_dir"), QDir::toNativeSeparators(m_bak)},
                                                                {QStringLiteral("scan_depth"), 2}})
                                          .toJson()));
        // No PS5 Backport GUI of the user's is ever looked at, no free space measured.
        bp::setForeignEngineCheckForTests([] { return false; });
        pages::BackportPage::setPreflightForTests([](const QString&, const QString&, const QStringList&) { return bp::Preflight{}; });
        tools::setTrashFunctionForTests([this](const QString& path, QString* error) {
            const QString p = QDir::fromNativeSeparators(path);
            int n = 0;
            {
                const std::lock_guard<std::mutex> lock(m_trashMutex);
                m_trashed << p;
                n = int(m_trashed.size());
            }
            QDir().mkpath(m_bin);
            const bool ok = QDir().rename(p, QDir(m_bin).filePath(QStringLiteral("%1-%2").arg(n).arg(QFileInfo(p).fileName())));
            if (!ok)
                *error = QStringLiteral("rename failed");
            if (m_holdAfter > 0 && n == m_holdAfter) {
                m_held = true;
                for (int i = 0; i < 400 && !m_release; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            return ok;
        });

        theme::apply(qApp);
        m_ctx = std::make_unique<AppContext>();
        QVERIFY(m_ctx->initialize().ok());
        m_window = std::make_unique<MainWindow>(*m_ctx);
        m_window->resize(1440, 920);
        m_window->show();
        QVERIFY(library() && backport());
    }

    void cleanupTestCase()
    {
        if (auto* p = backport(); p && p->isBusy())
            p->cancelAndWait(30000);
        m_window.reset();
        m_ctx.reset();
        tools::setTrashFunctionForTests({});
        bp::setForeignEngineCheckForTests({});
        pages::BackportPage::setPreflightForTests({});
    }

    void init()
    {
        closeSheets();
        QFile::remove(QDir(m_engineDir).filePath(QStringLiteral("jobs.log")));
        QFile::remove(QDir(m_engineDir).filePath(QStringLiteral("wait.flag")));
        const std::lock_guard<std::mutex> lock(m_trashMutex);
        m_trashed.clear();
    }

    // Junk only: the firmware runs the game, so no engine job; the trash gets
    // exactly the junk, nothing else in the dump changes, and the dump is
    // checked again with the result shown.
    void aDumpWithJunkHasExactlyItsJunkMoved()
    {
        const QString game = makeGame(m_root.filePath(QStringLiteral("games/PPSA30001 Junk Game")), QStringLiteral("PPSA30001"), QStringLiteral("Junk Game"));
        QVERIFY(write(game + QStringLiteral("/Thumbs.db"), "x"));
        QVERIFY(write(game + QStringLiteral("/data/.DS_Store"), "x"));
        QVERIFY(write(game + QStringLiteral("/__MACOSX/data/._assets.bin"), "x"));
        QVERIFY(write(game + QStringLiteral("/data/keep.tmp.bin"), "game data")); // named like junk, but not junk
        auto before = contents(game);
        QVERIFY(checked(game));
        QCOMPARE(contents(game), before); // the check changed nothing

        // The Backport tab's Target SDK (4 at every start) is where the sheet starts.
        pages::DumpRepairSheet* sheet = library()->openRepair(game);
        QVERIFY(sheet);
        QCOMPARE(sheet->firmware(), 4);
        QVERIFY(sheet->plan().backport); // 4.xx is older than the 9.00 the game needs
        // On a console that runs it, only the junk goes.
        sheet->firmwareBox()->setCurrentIndex(sheet->firmwareBox()->findData(10));
        const tools::DumpRepairPlan plan = sheet->plan();
        QVERIFY(!plan.backport && !plan.restore);
        QCOMPARE(plan.junk.size(), 3);
        const QString shown = sheet->shownTexts().join(u'\n');
        QVERIFY2(shown.contains(QStringLiteral("Thumbs.db")) && shown.contains(QStringLiteral("__MACOSX")), qPrintable(shown));
        QVERIFY(shown.contains(QStringLiteral("No backport needed")));
        QCOMPARE(trashed(), QStringList()); // nothing before the confirmation
        QVERIFY(sheet->repairButton()->isEnabled());
        sheet->repairButton()->click();

        QVERIFY(repairEnds());
        QStringList expected{game + QStringLiteral("/Thumbs.db"), game + QStringLiteral("/data/.DS_Store"), game + QStringLiteral("/__MACOSX")};
        QStringList got = trashed();
        expected.sort();
        got.sort();
        QCOMPARE(got, expected);
        for (const QString& k : {QStringLiteral("Thumbs.db"), QStringLiteral("data/.DS_Store"), QStringLiteral("__MACOSX/data/._assets.bin")})
            QVERIFY(before.remove(k) == 1);
        QCOMPARE(contents(game), before); // everything else as it was
        QVERIFY(engineJobs().isEmpty());  // no restore, no backport

        pages::DumpCheckSheet* result = resultAfterRepair();
        QVERIFY(result->buildButton());
        QVERIFY(!result->repairButton());
        QVERIFY2(result->repairLines().join(u'\n').contains(QStringLiteral("3 of 3 junk items moved")), qPrintable(result->repairLines().join(u'\n')));
        QVERIFY(result->report().contains(QStringLiteral("REPAIR")));
        const QJsonObject d = lastCheckDetails(game);
        QCOMPARE(stepStatuses(d), QStringList{QStringLiteral("junk:done")});
        QVERIFY(d.value(QStringLiteral("repair")).toObject().value(QStringLiteral("junk")).toArray().isEmpty()); // the new check finds none
        // Build image… is the next step, one click away.
        result->buildButton()->click();
        QTRY_COMPARE(m_window->currentPage(), QStringLiteral("build"));
    }

    // Half backported, with the app's backup: restore, then backport with the
    // chosen firmware's Target SDK, in that order, applied to the folder.
    void aHalfBackportedDumpIsRestoredThenBackported()
    {
        const QString game = makeGame(m_root.filePath(QStringLiteral("games/PPSA30002 Half Game")), QStringLiteral("PPSA30002"), QStringLiteral("Half Game"));
        QVERIFY(write(game + QStringLiteral("/fakelib/libSceAgc.sprx"), plainElf())); // another tool's library
        QVERIFY(fwtest::writeTextFile(m_journal, R"({"state":"APPLIED"})"));
        QVERIFY(fwtest::writeTextFile(
            bp::folders().ledgerPath,
            QJsonDocument(QJsonObject{{QStringLiteral("applied"),
                                       QJsonArray{QJsonObject{{QStringLiteral("game_dir"), QDir::toNativeSeparators(game)},
                                                              {QStringLiteral("state"), QStringLiteral("APPLIED")},
                                                              {QStringLiteral("journal"), QDir::toNativeSeparators(m_journal)},
                                                              {QStringLiteral("applied_at"), QStringLiteral("2026-01-01 10:05")}}}}})
                .toJson()));
        QVERIFY(checked(game));
        pages::DumpRepairSheet* sheet = library()->openRepair(game);
        QVERIFY(sheet);
        sheet->firmwareBox()->setCurrentIndex(sheet->firmwareBox()->findData(6));
        const tools::DumpRepairPlan plan = sheet->plan();
        QVERIFY(plan.restore);
        QCOMPARE(QDir::fromNativeSeparators(plan.backupRun), QFileInfo(m_journal).absolutePath());
        QVERIFY(plan.backport);
        QCOMPARE(plan.targetSdk, 6);
        QVERIFY(engineJobs().isEmpty());
        sheet->repairButton()->click();

        QVERIFY(repairEnds());
        const QList<QJsonObject> jobs = engineJobs();
        QCOMPARE(jobs.size(), 2);
        QCOMPARE(jobs[0].value(QStringLiteral("cmd")).toString(), QStringLiteral("restore"));
        QCOMPARE(QDir::fromNativeSeparators(jobs[0].value(QStringLiteral("backup_run")).toString()), QFileInfo(m_journal).absolutePath());
        QCOMPARE(jobs[1].value(QStringLiteral("cmd")).toString(), QStringLiteral("backport"));
        QCOMPARE(bp::normKey(jobs[1].value(QStringLiteral("game")).toObject().value(QStringLiteral("path")).toString()), bp::normKey(game));
        const QJsonObject options = jobs[1].value(QStringLiteral("options")).toObject();
        QCOMPARE(options.value(QStringLiteral("target_sdk")).toInt(), 6);
        QVERIFY(options.value(QStringLiteral("apply")).toBool());
        QCOMPARE(QDir::fromNativeSeparators(jobs[1].value(QStringLiteral("backup_root")).toString()), m_bak);
        const QJsonObject d = lastCheckDetails(game);
        QCOMPARE(stepStatuses(d), (QStringList{QStringLiteral("restore:done"), QStringLiteral("backport:done")}));
        QVERIFY(trashed().isEmpty());
        QVERIFY(!backport()->isRepairing());
        QVERIFY(!backport()->isBusy());
    }

    // A dump the engine would refuse (an earlier backport copied into the game folder): the
    // repair ends with the reason in its report. No message waits for an
    // answer in the Backport tab, and no backport job is sent.
    void aDumpNoBuildCanBeMadeFromEndsTheRepairWithTheReason()
    {
        const QString game = makeGame(m_root.filePath(QStringLiteral("games/PPSA30009 Cut Game")), QStringLiteral("PPSA30009"), QStringLiteral("Cut Game"));
        QVERIFY(write(game + QStringLiteral("/FW 4xx backport files/fakelib/libSceAgc.sprx"), plainElf()));
        QVERIFY(checked(game));
        pages::DumpRepairSheet* sheet = library()->openRepair(game);
        QVERIFY(sheet);
        sheet->firmwareBox()->setCurrentIndex(sheet->firmwareBox()->findData(6));
        QVERIFY(sheet->plan().backport && !sheet->plan().restore);
        sheet->repairButton()->click();
        QVERIFY(repairEnds());
        QCOMPARE(stepStatuses(lastCheckDetails(game)), QStringList{QStringLiteral("backport:failed")});
        const QString said = resultAfterRepair()->repairLines().join(u'\n');
        QVERIFY2(said.contains(QStringLiteral("FW 4xx backport files")), qPrintable(said));
        QVERIFY(engineJobs().isEmpty());
        QVERIFY(!backport()->isBusy() && !backport()->isRepairing());
    }

    // eboot.bin missing: the sheet names it, there is no backport, and with
    // nothing else to do Repair cannot be pressed.
    void aDumpWithoutEbootIsNotBackported()
    {
        const QString game = m_root.filePath(QStringLiteral("games/PPSA30003 Broken Game"));
        QVERIFY(write(game + QStringLiteral("/sce_sys/param.json"), paramJson(QStringLiteral("PPSA30003"), QStringLiteral("Broken Game"))));
        QVERIFY(fwtest::writeRandomFile(game + QStringLiteral("/data/assets.bin"), 4000, 9));
        QVERIFY(checked(game));
        const int checksBefore = int(jobKinds(QStringLiteral("tools.dump.check")).size());
        pages::DumpRepairSheet* sheet = library()->openRepair(game);
        QVERIFY(sheet);
        const tools::DumpRepairPlan plan = sheet->plan();
        QVERIFY(plan.blocked());
        QVERIFY(!plan.backport);
        QVERIFY(!sheet->backportSwitch()->parentWidget()->isEnabled());
        const QString shown = sheet->shownTexts().join(u'\n');
        QVERIFY2(shown.contains(QStringLiteral("Needs a new copy of these files from the original dump")), qPrintable(shown));
        QVERIFY2(shown.contains(QStringLiteral("eboot.bin is missing")) && !shown.contains(QStringLiteral("eboot.bin · eboot.bin")) /* named once */, qPrintable(shown));
        QVERIFY(shown.contains(QStringLiteral("Not backported")));
        QVERIFY(!sheet->repairButton()->isEnabled());
        // Every firmware: still none.
        for (int i = 0; i < sheet->firmwareBox()->count(); ++i) {
            sheet->firmwareBox()->setCurrentIndex(i);
            QVERIFY(!sheet->plan().backport);
        }
        sheet->close(0);
        QTest::qWait(200);
        QCOMPARE(int(jobKinds(QStringLiteral("tools.dump.check")).size()), checksBefore);
        QVERIFY(engineJobs().isEmpty());
    }

    // A cancel in the junk step: what was moved stays moved, the rest of the
    // dump is unchanged, and nothing else starts (no engine job, no check).
    void aCancelDuringTheJunkStepStopsTheRepair()
    {
        const QString game = makeGame(m_root.filePath(QStringLiteral("games/PPSA30004 Cancel Game")), QStringLiteral("PPSA30004"), QStringLiteral("Cancel Game"));
        for (int i = 0; i < 4; ++i)
            QVERIFY(write(game + QStringLiteral("/data/x%1.tmp").arg(i), "t"));
        QVERIFY(checked(game));
        const int checksBefore = int(jobKinds(QStringLiteral("tools.dump.check")).size());
        pages::DumpRepairSheet* sheet = library()->openRepair(game);
        QVERIFY(sheet);
        QVERIFY(sheet->plan().backport); // 4.xx: a backport would follow
        m_holdAfter = 1;
        m_held = false;
        m_release = false;
        sheet->repairButton()->click();
        QTRY_VERIFY_WITH_TIMEOUT(m_held, 30000);
        QVERIFY(library()->isRepairing(game));
        QString tidy;
        for (const JobRecord& r : m_ctx->queue().records())
            if (r.kind == QLatin1String("tools.dump.tidy") && r.state == JobState::Running)
                tidy = r.id;
        QVERIFY(!tidy.isEmpty());
        m_ctx->queue().cancel(tidy);
        m_release = true;
        QTRY_VERIFY_WITH_TIMEOUT(m_ctx->queue().record(tidy)->state == JobState::Cancelled, 30000);
        m_holdAfter = 0;
        QTest::qWait(500);
        QCOMPARE(trashed().size(), 1);
        int left = 0;
        for (int i = 0; i < 4; ++i)
            left += QFileInfo::exists(game + QStringLiteral("/data/x%1.tmp").arg(i)) ? 1 : 0;
        QCOMPARE(left, 3);
        QVERIFY(engineJobs().isEmpty());
        QCOMPARE(int(jobKinds(QStringLiteral("tools.dump.check")).size()), checksBefore); // not checked again on its own
        QVERIFY(!library()->isRepairing(game));
        QVERIFY(!backport()->isRepairing());
    }

    // A cancel during the backport: the run stops, the repair ends there, and
    // the dump is not checked again on its own.
    void aCancelDuringTheBackportStopsTheRepair()
    {
        const QString game = makeGame(m_root.filePath(QStringLiteral("games/PPSA30005 Long Game")), QStringLiteral("PPSA30005"), QStringLiteral("Long Game"));
        QVERIFY(checked(game));
        const int checksBefore = int(jobKinds(QStringLiteral("tools.dump.check")).size());
        QVERIFY(fwtest::writeTextFile(QDir(m_engineDir).filePath(QStringLiteral("wait.flag")), "wait"));
        pages::DumpRepairSheet* sheet = library()->openRepair(game);
        QVERIFY(sheet);
        sheet->firmwareBox()->setCurrentIndex(sheet->firmwareBox()->findData(5));
        QVERIFY(sheet->plan().backport && !sheet->plan().restore && sheet->plan().junk.isEmpty());
        sheet->repairButton()->click();
        QTRY_VERIFY_WITH_TIMEOUT(backport()->isBusy(), 30000);
        QTRY_COMPARE_WITH_TIMEOUT(engineJobs().size(), 1, 30000);
        QVERIFY(backport()->isRepairing());
        QPushButton* cancel = nullptr;
        for (auto* b : backport()->findChildren<QPushButton*>())
            if (b->text() == QLatin1String("Cancel") && b->isVisible())
                cancel = b;
        QVERIFY(cancel);
        cancel->click();
        QTRY_VERIFY_WITH_TIMEOUT(!backport()->isBusy(), 30000);
        QTRY_VERIFY(!backport()->isRepairing());
        QTest::qWait(500);
        QCOMPARE(engineJobs().first().value(QStringLiteral("options")).toObject().value(QStringLiteral("target_sdk")).toInt(), 5);
        QCOMPARE(int(jobKinds(QStringLiteral("tools.dump.check")).size()), checksBefore);
        QVERIFY(!resultAfterRepair());
    }

    // The screenshot state of the confirmation shows the three parts.
    void theRepairSheetHasADemoState()
    {
        QVERIFY(library()->demoStates().contains(QStringLiteral("games-repair")));
        library()->applyDemoState(QStringLiteral("games-repair"));
        pages::DumpRepairSheet* s = nullptr;
        for (auto* x : m_window->findChildren<pages::DumpRepairSheet*>())
            if (x->isOpen())
                s = x;
        QVERIFY(s);
        const QString shown = s->shownTexts().join(u'\n');
        QVERIFY(shown.contains(QStringLiteral("1 · Junk and leftovers")));
        QVERIFY(shown.contains(QStringLiteral("Restore the original files")));
        QVERIFY(shown.contains(QStringLiteral("Then backport for firmware 7.xx")));
        QVERIFY(shown.contains(QStringLiteral("3 · Not repaired here")));
        library()->clearDemoState();
    }
};

QTEST_MAIN(TstDumpRepair)
#include "tst_dump_repair.moc"
