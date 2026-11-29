// The dump repair of GitHub #26 (engines/tools/DumpRepair.h): the plan made
// from a dump check's details (junk to the trash; restore the originals when
// the app holds their backup; backport for the console's firmware; files that
// need a new copy from the original dump stop the backport), and the tidy
// step, with the system's trash replaced by a stand-in (MOCK): exactly the
// junk the check found is handed to it, nothing else is touched, and a
// cancel stops before the next item.

#include "core/FileUtil.h"
#include "core/FsLinks.h"
#include "engines/tools/DumpCheck.h"
#include "engines/tools/DumpRepair.h"
#include "engines/tools/Module.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <mutex>

using namespace fw;
using namespace fw::tools;

namespace {

bool write(const QString& path, const QByteArray& bytes) { return fwtest::writeTextFile(path, bytes); }

// Every file and folder of `dir` with its size and content hash.
QMap<QString, QString> fingerprint(const QString& dir)
{
    QMap<QString, QString> out;
    QDirIterator it(dir, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo fi = it.nextFileInfo();
        const QString rel = QDir(dir).relativeFilePath(fi.filePath());
        if (fi.isDir()) {
            out.insert(rel + u'/', QStringLiteral("dir"));
            continue;
        }
        QFile f(fi.filePath());
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (f.open(QIODevice::ReadOnly))
            hash.addData(&f);
        out.insert(rel, QStringLiteral("%1|%2").arg(fi.size()).arg(QString::fromLatin1(hash.result().toHex())));
    }
    return out;
}

QJsonObject finding(const char* severity, const char* code, const char* path, const char* message)
{
    QJsonObject f{{QStringLiteral("severity"), QString::fromLatin1(severity)},
                  {QStringLiteral("code"), QString::fromLatin1(code)},
                  {QStringLiteral("message"), QString::fromLatin1(message)}};
    if (*path)
        f.insert(QStringLiteral("path"), QString::fromLatin1(path));
    return f;
}

// Check details as tools.dump.check writes them, cut to what the plan reads.
QJsonObject details(const QJsonArray& findings, const QJsonObject& byCode, const QJsonObject& factsIn, const QStringList& junk = {})
{
    QJsonObject facts{{QStringLiteral("platform"), QStringLiteral("PS5")},
                      {QStringLiteral("titleId"), QStringLiteral("PPSA01325")},
                      {QStringLiteral("title"), QStringLiteral("Astro Bot")},
                      {QStringLiteral("paramSdk"), QStringLiteral("9.00")},
                      {QStringLiteral("requiredFirmware"), QStringLiteral("9.00")},
                      {QStringLiteral("backportState"), QStringLiteral("original")},
                      {QStringLiteral("gameFolder"), QString()}};
    for (auto it = factsIn.begin(); it != factsIn.end(); ++it)
        facts.insert(it.key(), it.value());
    return QJsonObject{{QStringLiteral("folder"), QStringLiteral("D:/Games/Astro Bot")},
                       {QStringLiteral("findings"), findings},
                       {QStringLiteral("counts"), QJsonObject{{QStringLiteral("byCode"), byCode}}},
                       {QStringLiteral("facts"), facts},
                       {QStringLiteral("repair"), QJsonObject{{QStringLiteral("junk"), QJsonArray::fromStringList(junk)},
                                                               {QStringLiteral("junkComplete"), true}}}};
}

QStringList codesOf(const std::vector<RepairIssue>& issues)
{
    QStringList out;
    for (const RepairIssue& i : issues)
        out << i.code;
    return out;
}

// The stand-in trash: records what it is given and moves it out of the dump
// into a folder of the test (so the item is gone, as from a real trash).
struct FakeTrash {
    QString bin;
    QStringList given;
    QStringList refuse; // names it will not take (a drive without a trash)
    std::function<void(int)> afterEach;
    TrashFunction fn()
    {
        return [this](const QString& path, QString* error) {
            const QString p = QDir::fromNativeSeparators(path);
            given << p;
            if (refuse.contains(QFileInfo(p).fileName())) {
                *error = QStringLiteral("this drive has no trash");
                return false;
            }
            QDir().mkpath(bin);
            const bool ok = QDir().rename(p, QDir(bin).filePath(QStringLiteral("%1-%2").arg(given.size()).arg(QFileInfo(p).fileName())));
            if (afterEach)
                afterEach(int(given.size()));
            return ok;
        };
    }
};

} // namespace

class TstDumpRepair : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    int m_n = 0;

    QString makeDump()
    {
        const QString g = m_root.filePath(QStringLiteral("dump%1").arg(++m_n));
        write(g + QStringLiteral("/eboot.bin"), QByteArray("\x7f" "ELF", 4) + QByteArray(60, '\0'));
        write(g + QStringLiteral("/sce_sys/param.json"), R"({"titleId":"PPSA00026","contentId":"UP9000-PPSA00026_00-ABCDEFGHIJKLMNOP","contentVersion":"01.000.000"})");
        write(g + QStringLiteral("/sce_sys/icon0.png"), "png");
        fwtest::writeRandomFile(g + QStringLiteral("/data/assets.bin"), 9000, 3);
        return g;
    }
    static DumpCheckResult check(const QString& folder)
    {
        auto r = checkDump(folder, CancellationToken());
        return r.ok() ? r.value() : DumpCheckResult{};
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
    }
    void cleanup() { setTrashFunctionForTests({}); }

    // ---- the plan ----------------------------------------------------------------------------
    void theTargetSdkFollowsTheFirmwareAndTheGame()
    {
        QCOMPARE(repairTargetSdk(4, QStringLiteral("9.00")), 4);
        QCOMPARE(repairTargetSdk(7, QStringLiteral("9.00")), 7);
        QCOMPARE(repairTargetSdk(11, QStringLiteral("9.00")), 9);  // never above the game's own SDK
        QCOMPARE(repairTargetSdk(11, QStringLiteral("2.00")), 4);  // and never below 4
        QCOMPARE(repairTargetSdk(8, QString()), 8);                // not known: the firmware's
        QCOMPARE(repairTargetSdk(99, QString()), kRepairMaxSdk);
        QCOMPARE(repairTargetSdk(1, QString()), kRepairMinSdk);
        QVERIFY(runsOnFirmware(QStringLiteral("7.00"), 7));
        QVERIFY(runsOnFirmware(QStringLiteral("6.50"), 7));
        QVERIFY(!runsOnFirmware(QStringLiteral("7.20"), 7)); // 7.xx may be 7.00
        QVERIFY(!runsOnFirmware(QStringLiteral("9.00"), 7));
        QVERIFY(!runsOnFirmware(QString(), 13));             // not known: backport
    }

    void anOriginalDumpWithJunkIsOnlyTidied()
    {
        const QJsonObject d = details({finding("info", "junk-files", "", "2 files the game does not need")},
                                      {{QStringLiteral("junk-files"), 2}}, {}, {QStringLiteral("Thumbs.db"), QStringLiteral("data/._a.bin")});
        RepairContext c;
        c.firmware = 10; // the game needs 9.00
        const DumpRepairPlan p = planDumpRepair(d, c);
        QCOMPARE(p.junk, (QStringList{QStringLiteral("Thumbs.db"), QStringLiteral("data/._a.bin")}));
        QCOMPARE(p.junkCount, qint64(2));
        QVERIFY(p.junkComplete);
        QVERIFY(!p.restore);
        QVERIFY(!p.backport);
        QVERIFY(p.backportNote.startsWith(QStringLiteral("No backport needed")));
        QVERIFY(p.hasWork());
        QVERIFY(!p.blocked());
        QCOMPARE(p.title, QStringLiteral("Astro Bot"));
        QCOMPARE(p.gameFolder, QStringLiteral("D:/Games/Astro Bot"));

        // On an older console the same dump is backported (nothing to restore).
        c.firmware = 7;
        const DumpRepairPlan old = planDumpRepair(d, c);
        QVERIFY(!old.restore);
        QVERIFY(old.backport);
        QCOMPARE(old.targetSdk, 7);
        QVERIFY(old.backportNote.isEmpty());
        // ...unless the user leaves it out.
        c.backport = false;
        QVERIFY(!planDumpRepair(d, c).backport);
    }

    void aHalfBackportedDumpIsRestoredThenBackported()
    {
        const QJsonObject d = details({finding("warning", "fakelib-eboot-not-signed", "eboot.bin", "half-finished")},
                                      {{QStringLiteral("fakelib-eboot-not-signed"), 1}},
                                      {{QStringLiteral("backportState"), QStringLiteral("backported")}});
        RepairContext c;
        c.backupRun = QStringLiteral("D:/Originals/_backport_details/PPSA01325");
        c.ledgerState = QStringLiteral("IN_PROGRESS");
        c.firmware = 6;
        const DumpRepairPlan p = planDumpRepair(d, c);
        QVERIFY(p.restore);
        QCOMPARE(p.backupRun, c.backupRun);
        QVERIFY(p.backport);
        QCOMPARE(p.targetSdk, 6);
        QVERIFY(!p.blocked());
        // When the firmware runs the game, the restore alone puts the dump back.
        c.firmware = 9;
        const DumpRepairPlan back = planDumpRepair(d, c);
        QVERIFY(back.restore);
        QVERIFY(!back.backport);
    }

    void aBackportWithoutABackupNeedsTheOriginalFiles()
    {
        for (const char* state : {"backported", "retagged"}) {
            const QJsonObject d = details({}, {}, {{QStringLiteral("backportState"), QString::fromLatin1(state)}});
            RepairContext c;
            c.firmware = 5;
            const DumpRepairPlan p = planDumpRepair(d, c);
            QVERIFY2(!p.restore, state);
            QVERIFY2(!p.backport, state);
            QVERIFY2(p.blocked(), state);
            QCOMPARE(codesOf(p.needsCopy), QStringList{QStringLiteral("backport-no-backup")});
            QVERIFY(p.needsCopy.front().message.contains(QStringLiteral("eboot.bin")));
            QVERIFY(p.backportNote.startsWith(QStringLiteral("Not backported")));
            QVERIFY(!p.hasWork());
        }
        // Emulator libraries (AMPR / PlayGo) are not a backport.
        const DumpRepairPlan emu = planDumpRepair(details({}, {}, {{QStringLiteral("backportState"), QStringLiteral("emulator-libraries")}}), RepairContext{});
        QVERIFY(!emu.blocked());
        QVERIFY(emu.backport);
    }

    void aMissingEbootIsNamedAndStopsTheBackport()
    {
        const QJsonObject d = details({finding("error", "eboot-missing", "eboot.bin", "eboot.bin is missing: the game cannot start without it."),
                                       finding("error", "exec-truncated", "sce_module/libfmod.prx", "The file is cut short."),
                                       finding("error", "bad-name", "data/aux.txt", "The name is reserved by Windows."),
                                       finding("warning", "icon-missing", "sce_sys/icon0.png", "icon0.png is missing"),
                                       finding("info", "junk-files", "", "1 file")},
                                      {{QStringLiteral("eboot-missing"), 1}, {QStringLiteral("exec-truncated"), 3}, {QStringLiteral("bad-name"), 1},
                                       {QStringLiteral("icon-missing"), 1}, {QStringLiteral("junk-files"), 1}},
                                      {{QStringLiteral("backportState"), QStringLiteral("unknown")}}, {QStringLiteral("desktop.ini")});
        const DumpRepairPlan p = planDumpRepair(d, RepairContext{});
        QVERIFY(p.blocked());
        QVERIFY(!p.backport);
        QCOMPARE(codesOf(p.needsCopy), (QStringList{QStringLiteral("eboot-missing"), QStringLiteral("exec-truncated"), QStringLiteral("icon-missing")}));
        QCOMPARE(p.needsCopy[0].path, QStringLiteral("eboot.bin"));
        QVERIFY(p.needsCopy[0].blocking);
        QCOMPARE(p.needsCopy[1].count, qint64(3)); // the check's count, more than it listed
        QVERIFY(!p.needsCopy[2].blocking);          // a missing cover does not stop a backport
        QCOMPARE(codesOf(p.byHand), QStringList{QStringLiteral("bad-name")});
        QCOMPARE(p.junk, QStringList{QStringLiteral("desktop.ini")}); // the junk still goes
        QVERIFY(p.hasWork());
        // A name to change by hand does not stop it.
        const DumpRepairPlan names = planDumpRepair(details({finding("error", "case-collision", "data/A.bin", "twins")},
                                                            {{QStringLiteral("case-collision"), 1}}, {}),
                                                    RepairContext{});
        QVERIFY(!names.blocked());
        QVERIFY(names.backport);
    }

    void severalGamesAndPs4DumpsAreNotRepaired()
    {
        const DumpRepairPlan many = planDumpRepair(details({}, {{QStringLiteral("several-games"), 1}}, {}, {QStringLiteral("Thumbs.db")}), RepairContext{});
        QVERIFY(many.severalGames);
        QVERIFY(!many.hasWork());
        const DumpRepairPlan ps4 = planDumpRepair(details({}, {}, {{QStringLiteral("platform"), QStringLiteral("PS4")}}), RepairContext{});
        QVERIFY(!ps4.backport);
        QCOMPARE(ps4.backportNote, QStringLiteral("Only PS5 games are backported."));
    }

    void aGameBelowTheFolderIsTheOneRepaired()
    {
        const DumpRepairPlan p = planDumpRepair(details({}, {}, {{QStringLiteral("gameFolder"), QStringLiteral("PPSA01325-app")}}), RepairContext{});
        QCOMPARE(p.gameFolder, QStringLiteral("D:/Games/Astro Bot/PPSA01325-app"));
    }

    void thePlanSurvivesJson()
    {
        RepairContext c;
        c.backupRun = QStringLiteral("D:/B/run");
        c.ledgerState = QStringLiteral("APPLIED");
        c.firmware = 8;
        const DumpRepairPlan p = planDumpRepair(details({finding("warning", "icon-missing", "sce_sys/icon0.png", "no icon")},
                                                        {{QStringLiteral("icon-missing"), 1}}, {{QStringLiteral("backportState"), QStringLiteral("backported")}},
                                                        {QStringLiteral("a/Thumbs.db")}),
                                                c);
        const DumpRepairPlan q = DumpRepairPlan::fromJson(p.toJson());
        QCOMPARE(q.toJson(), p.toJson());
        QCOMPARE(q.needsCopy.size(), size_t(1));
        QVERIFY(q.restore && q.backport);
        QCOMPARE(q.targetSdk, 8);
    }

    // ---- the check keeps every junk path for it ----------------------------------------------
    void theCheckListsEveryJunkPathForTheRepair()
    {
        const QString g = makeDump();
        QVERIFY(write(g + QStringLiteral("/Thumbs.db"), "x"));
        QVERIFY(write(g + QStringLiteral("/data/._assets.bin"), "x"));
        QVERIFY(write(g + QStringLiteral("/data/._eboot.bin"), "x"));             // a resource fork, not an executable
        QVERIFY(write(g + QStringLiteral("/__MACOSX/data/._x.prx"), "x"));        // a folder of junk: one item, not looked into
        QVERIFY(write(g + QStringLiteral("/__MACOSX/broken.prx"), "not an exec"));
        QVERIFY(QDir().mkpath(g + QStringLiteral("/.fseventsd")));
        for (int i = 0; i < 30; ++i)
            QVERIFY(write(g + QStringLiteral("/data/cache/c%1.tmp").arg(i), "t"));
        const DumpCheckResult r = check(g);
        QCOMPARE(r.byCode.value(QStringLiteral("junk-files")), qint64(35));
        QCOMPARE(r.junk.size(), 35); // all of them, where the finding lists 20
        QVERIFY(r.junkComplete);
        QVERIFY(r.junk.contains(QStringLiteral("__MACOSX")) && r.junk.contains(QStringLiteral(".fseventsd")));
        QVERIFY(r.junk.contains(QStringLiteral("data/._eboot.bin")));
        QVERIFY(!r.byCode.contains(QStringLiteral("exec-unknown"))); // nothing in __MACOSX or a ._ file was read as an executable
        const QJsonObject repair = r.toJson().value(QStringLiteral("repair")).toObject();
        QCOMPARE(repair.value(QStringLiteral("junk")).toArray().size(), 35);
        for (const char* n : {"._x", "._eboot.bin"})
            QVERIFY2(isJunkFileName(QString::fromLatin1(n)), n);
        QVERIFY(!isJunkFileName(QStringLiteral("._")));
        for (const char* n : {"__MACOSX", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems", ".AppleDouble"})
            QVERIFY2(isJunkFolderName(QString::fromLatin1(n)), n);
        QVERIFY(!isJunkFolderName(QStringLiteral("macosx")));

        // Capped: the repair is told that it has not got them all.
        DumpCheckOptions o;
        o.maxRepairPaths = 10;
        const DumpCheckResult capped = checkDump(g, CancellationToken(), nullptr, o).value();
        QCOMPARE(capped.junk.size(), 10);
        QVERIFY(!capped.junkComplete);
        const DumpRepairPlan p = planDumpRepair(capped.toJson(), RepairContext{});
        QCOMPARE(p.junk.size(), 10);
        QCOMPARE(p.junkCount, qint64(35));
        QVERIFY(!p.junkComplete);
    }

    // ---- the tidy step ---------------------------------------------------------------------------
    void theTrashGetsExactlyTheJunkAndNothingElseChanges()
    {
        const QString g = makeDump();
        QVERIFY(write(g + QStringLiteral("/Thumbs.db"), "x"));
        QVERIFY(write(g + QStringLiteral("/data/desktop.ini"), "x"));
        QVERIFY(write(g + QStringLiteral("/__MACOSX/._data"), "x"));
        const auto clean = fingerprint(g); // with the junk
        const DumpCheckResult r = check(g);
        FakeTrash trash{m_root.filePath(QStringLiteral("bin%1").arg(m_n))};
        setTrashFunctionForTests(trash.fn());
        const DumpRepairPlan p = planDumpRepair(r.toJson(), RepairContext{});
        auto t = moveJunkToTrash(g, p.junk, CancellationToken(), nullptr, Log(QStringLiteral("test")));
        QVERIFY(t.ok());
        QStringList expected{g + QStringLiteral("/Thumbs.db"), g + QStringLiteral("/data/desktop.ini"), g + QStringLiteral("/__MACOSX")};
        QStringList given = trash.given;
        expected.sort();
        given.sort();
        QCOMPARE(given, expected);
        QCOMPARE(t->moved.size(), 3);
        QVERIFY(t->left.isEmpty() && t->skipped.isEmpty());
        auto after = fingerprint(g);
        auto before = clean;
        for (const QString& k : {QStringLiteral("Thumbs.db"), QStringLiteral("data/desktop.ini"), QStringLiteral("__MACOSX/"), QStringLiteral("__MACOSX/._data")})
            QVERIFY(before.remove(k) == 1);
        QCOMPARE(after, before); // every other file as it was
        QVERIFY(check(g).junk.isEmpty());
    }

    void onlyJunkInsideTheFolderIsEverTouched()
    {
        const QString g = makeDump();
        const QString outside = m_root.filePath(QStringLiteral("outside%1").arg(m_n));
        QVERIFY(write(outside + QStringLiteral("/Thumbs.db"), "theirs"));
        QVERIFY(write(g + QStringLiteral("/data/keep.bin"), "game data"));
        QVERIFY(write(g + QStringLiteral("/data/Thumbs.db"), "junk"));
        QVERIFY(write(g + QStringLiteral("/data/refused.tmp"), "junk"));
        QVERIFY(write(g + QStringLiteral("/__MACOSX"), "a file, not the folder")); // a junk folder's name on a file
        FakeTrash trash{m_root.filePath(QStringLiteral("bin%1").arg(m_n))};
        trash.refuse << QStringLiteral("refused.tmp");
        setTrashFunctionForTests(trash.fn());
        QStringList asked{QStringLiteral("data/keep.bin"), QStringLiteral("../outside%1/Thumbs.db").arg(m_n), outside + QStringLiteral("/Thumbs.db"),
                          QStringLiteral("data/gone.tmp"), QStringLiteral("__MACOSX"), QStringLiteral("data/refused.tmp"), QStringLiteral("data/Thumbs.db")};
        bool linked = false;
        const QString link = g + QStringLiteral("/linked");
        if (createDirectoryJunction(link, outside).ok()) {
            linked = true;
            asked << QStringLiteral("linked/Thumbs.db");
        }
        const auto unlink = qScopeGuard([&] {
            if (linked)
                (void)removeDirectoryJunction(link);
        });
        auto t = moveJunkToTrash(g, asked, CancellationToken(), nullptr, Log(QStringLiteral("test")));
        QVERIFY(t.ok());
        QCOMPARE(trash.given, (QStringList{g + QStringLiteral("/data/refused.tmp"), g + QStringLiteral("/data/Thumbs.db")}));
        QCOMPARE(t->moved, QStringList{QStringLiteral("data/Thumbs.db")});
        QCOMPARE(t->left.size(), 1);
        QCOMPARE(t->left.first().first, QStringLiteral("data/refused.tmp"));
        QCOMPARE(t->left.first().second, QStringLiteral("this drive has no trash"));
        QCOMPARE(t->skipped.size(), qsizetype(linked ? 6 : 5));
        QVERIFY(QFileInfo::exists(g + QStringLiteral("/data/keep.bin")));
        QVERIFY(QFileInfo::exists(g + QStringLiteral("/data/refused.tmp"))); // left where it was, never deleted
        QVERIFY(QFileInfo(g + QStringLiteral("/__MACOSX")).isFile());
        QVERIFY(QFileInfo::exists(outside + QStringLiteral("/Thumbs.db")));
    }

    void aCancelStopsBeforeTheNextItem()
    {
        const QString g = makeDump();
        QStringList junk;
        for (int i = 0; i < 5; ++i) {
            QVERIFY(write(g + QStringLiteral("/data/x%1.tmp").arg(i), "t"));
            junk << QStringLiteral("data/x%1.tmp").arg(i);
        }
        CancellationSource cancel;
        FakeTrash trash{m_root.filePath(QStringLiteral("bin%1").arg(m_n))};
        trash.afterEach = [&](int n) {
            if (n == 2)
                cancel.cancel();
        };
        setTrashFunctionForTests(trash.fn());
        auto t = moveJunkToTrash(g, junk, cancel.token(), nullptr, Log(QStringLiteral("test")));
        QVERIFY(!t.ok());
        QVERIFY(t.error().isCancelled());
        QCOMPARE(trash.given.size(), 2);
        for (int i = 0; i < 5; ++i)
            QCOMPARE(QFileInfo::exists(g + QStringLiteral("/data/x%1.tmp").arg(i)), i >= 2);
    }

    void theTidyJobReportsInItsLog()
    {
        const QString g = makeDump();
        QVERIFY(write(g + QStringLiteral("/Thumbs.db"), "x"));
        QVERIFY(write(g + QStringLiteral("/data/a.part"), "x"));
        FakeTrash trash{m_root.filePath(QStringLiteral("bin%1").arg(m_n))};
        trash.refuse << QStringLiteral("a.part");
        setTrashFunctionForTests(trash.fn());
        auto schema = std::make_shared<SettingsSchema>();
        DependencyRegistry deps;
        JobFactory jobs;
        ModuleContext mc{*schema, deps, jobs};
        registerModule(mc);
        QVERIFY(jobs.contains(jobkinds::kDumpTidy));
        QVERIFY(!jobs.create(jobkinds::kDumpTidy, {{QStringLiteral("folder"), g}}).value()->validate(SettingsValues(schema, {}, {})).ok());
        auto job = jobs.create(jobkinds::kDumpTidy, {{QStringLiteral("folder"), g}, {QStringLiteral("title"), QStringLiteral("Astro Bot")},
                                                     {QStringLiteral("paths"), QJsonArray{QStringLiteral("Thumbs.db"), QStringLiteral("data/a.part")}}});
        QVERIFY(job.ok());
        QCOMPARE(job.value()->title(), QStringLiteral("Tidy Astro Bot"));
        QVERIFY(job.value()->validate(SettingsValues(schema, {}, {})).ok());
        QStringList lines;
        std::mutex linesMutex;
        auto sink = std::make_shared<CallbackSink>([&](const LogRecord& r) {
            if (r.jobId != QLatin1String("t"))
                return;
            const std::lock_guard<std::mutex> lock(linesMutex);
            lines << r.message;
        });
        Logger::instance().addSink(sink);
        const auto removeSink = qScopeGuard([&] { Logger::instance().removeSink(sink); });
        ProgressReporter progress([](const ProgressSnapshot&) {}, 0);
        JobContext ctx;
        ctx.jobId = QStringLiteral("t");
        ctx.progress = &progress;
        ctx.log = Log(QStringLiteral("test"), QStringLiteral("t"));
        ctx.settings = SettingsValues(schema, {}, {});
        auto o = job.value()->run(ctx);
        QVERIFY(o.ok());
        QCOMPARE(o->verification, Verification::Inconclusive);
        QCOMPARE(o->summary, QStringLiteral("Moved 1 of 2 junk item(s) to the trash; 1 left in place"));
        QCOMPARE(o->warnings.size(), 1);
        QCOMPARE(o->details.value(QStringLiteral("moved")).toArray(), QJsonArray{QStringLiteral("Thumbs.db")});
        QVERIFY(lines.contains(QStringLiteral("Moved to the trash: Thumbs.db")));
        QVERIFY(lines.join(u'\n').contains(QStringLiteral("Left in place: data/a.part")));
    }
};

QTEST_GUILESS_MAIN(TstDumpRepair)
#include "tst_dumprepair.moc"
