// Explain a console crash (PS5 Backport GUI 0.3.5-test8): the part this app
// runs natively (app/backport/BackportCrash.h) on synthetic console logs and
// build records made here. The engine's own part (firmware and model, the
// imports the call stack reaches) is given as its worker would answer. MOCK:
// no console log of a real crash is involved.

#include "app/backport/BackportCrash.h"
#include "core/Cancellation.h"
#include "core/Zip.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;
using namespace fw::bp::crash;

namespace {

// A console log with one crash of a game (0xa0020101 in eboot.bin's thread),
// one of a system process, and the usual noise of a console without PSN.
QString crashLog(const QString& code = QStringLiteral("0xa0020101 (PRX_NOT_RESOLVED_FUNCTION)"))
{
    return QStringLiteral("<118>[Syscore App] createApp PPSA01234\n"
                          "<118>SDK vesion: PS4:00000000 PPR:04000031\n"
                          "[PFAuthClient][ERROR] 0x80410131\n"
                          "<118>no m.2 is connected\n"
                          "# A user thread receives a fatal signal\n"
                          "# signal: 11 (SIGSEGV)\n"
                          "# exception: %1\n"
                          "# thread name: GameMain\n"
                          "# thread id: 101\n"
                          "# proc id: 77\n"
                          "# proc name: eboot.bin\n"
                          "# registers:\n"
                          "# rax: 0000000000000001 rip: 0000000800012345\n"
                          "# backtrace:\n"
                          "# 0000000800012345\n"
                          "<118>an unrelated line between the block's lines\n"
                          "# 0000000901000010\n"
                          "# 0000000000000000\n"
                          "# dynamic libraries:\n"
                          "# /app0/eboot.bin\n"
                          "#   xotext: 0000000800000000:0000000800100000\n"
                          "# /app0/sce_module/libfmod.prx\n"
                          "#   xotext: 0000000901000000:0000000901100000\n"
                          "# /system/common/lib/libkernel.sprx\n"
                          "# A user thread receives a fatal signal\n"
                          "# exception: 0xa0d0c005 (GPU_PAGE_FAULT)\n"
                          "# proc name: SceShellUI\n"
                          "# dynamic libraries:\n"
                          "# /system/vsh/app/shell.self\n"
                          "#   xotext: 0000000700000000:0000000700100000\n")
        .arg(code);
}

QJsonObject missing(const QString& nid, const QString& name, const QString& lib, const QString& from, const QString& to,
                    const QStringList& usedBy)
{
    return QJsonObject{{QStringLiteral("nid"), nid},           {QStringLiteral("name"), name},
                       {QStringLiteral("library"), lib},       {QStringLiteral("missing_from"), from},
                       {QStringLiteral("missing_to"), to},     {QStringLiteral("used_by"), QJsonArray::fromStringList(usedBy)}};
}

QJsonObject result(const QString& titleId, int sdk, const QJsonArray& mf, const QString& zip = {})
{
    QJsonObject r{{QStringLiteral("status"), QStringLiteral("DONE")},
                  {QStringLiteral("source"), QJsonObject{{QStringLiteral("title_id"), titleId},
                                                         {QStringLiteral("title"), QStringLiteral("Game %1").arg(titleId)},
                                                         {QStringLiteral("version"), QStringLiteral("01.000.000")},
                                                         {QStringLiteral("path"), QStringLiteral("D:/Users/someone/Games/%1").arg(titleId)}}},
                  {QStringLiteral("options"), QJsonObject{{QStringLiteral("target_sdk"), sdk}}},
                  {QStringLiteral("engine"), QJsonObject{{QStringLiteral("missing_functions"), mf}}}};
    if (!zip.isEmpty())
        r.insert(QStringLiteral("zip"), QJsonObject{{QStringLiteral("path"), zip}});
    return r;
}

QByteArray json(const QJsonObject& o) { return QJsonDocument(o).toJson(); }

QJsonArray twoMissing()
{
    return QJsonArray{missing(QStringLiteral("AAA"), QStringLiteral("sceFooGet"), QStringLiteral("libSceFoo"), QStringLiteral("4.00"),
                              QStringLiteral("9.00"), {QStringLiteral("eboot.bin")}),
                      missing(QStringLiteral("BBB"), QStringLiteral("sceBarSet"), QStringLiteral("libSceBar"), QStringLiteral("4.00"),
                              QStringLiteral("6.50"), {QStringLiteral("sce_module/libother.prx")}),
                      missing(QStringLiteral("CCC"), QStringLiteral("sceGoneOn8"), QStringLiteral("libSceBar"), QStringLiteral("4.00"),
                              QStringLiteral("5.50"), {QStringLiteral("eboot.bin")})};
}

} // namespace

class TstBackportCrash : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }

    // The console's fatal-signal blocks: fields, the call stack (a zero
    // address dropped, other klog lines between the block's lines skipped),
    // the loaded modules with their code range (one without a range left out).
    void readsTheFatalBlocks()
    {
        const QList<FatalBlock> blocks = fatalBlocks(crashLog());
        QCOMPARE(blocks.size(), 2);
        const FatalBlock& b = blocks.first();
        QVERIFY(b.hasException);
        QCOMPARE(b.excCode, QStringLiteral("0xa0020101"));
        QCOMPARE(b.excName, QStringLiteral("PRX_NOT_RESOLVED_FUNCTION"));
        QVERIFY(b.hasSignal);
        QCOMPARE(b.signal, 11);
        QCOMPARE(b.signalName, QStringLiteral("SIGSEGV"));
        QCOMPARE(b.thread, QStringLiteral("GameMain"));
        QCOMPARE(b.threadId, QStringLiteral("101"));
        QCOMPARE(b.pid, QStringLiteral("77"));
        QCOMPARE(b.proc, QStringLiteral("eboot.bin"));
        QCOMPARE(b.backtrace, (QList<quint64>{0x800012345ull, 0x901000010ull}));
        QCOMPARE(b.modules.size(), 2);
        QCOMPARE(b.modules[1].path, QStringLiteral("/app0/sce_module/libfmod.prx"));
        QCOMPARE(b.modules[1].start, 0x901000000ull);
        QVERIFY(isGameBlock(b));
        QVERIFY(!isGameBlock(blocks[1]));

        const QList<Frame> frames = gameFrames(b);
        QCOMPARE(frames.size(), 2);
        QCOMPARE(frames[0].member, QStringLiteral("eboot.bin"));
        QCOMPARE(frames[0].offset, 0x12345ull);
        QCOMPARE(frames[1].member, QStringLiteral("sce_module/libfmod.prx"));
        QCOMPARE(frames[1].offset, 0x10ull);

        QCOMPARE(titles(crashLog() + QStringLiteral("launchApp(PPSA01234\ntitleId = CUSA00001\n")),
                 (QStringList{QStringLiteral("PPSA01234"), QStringLiteral("CUSA00001")}));
        QCOMPARE(titleSdks(crashLog()), QStringList{QStringLiteral("04000031")});
        QCOMPARE(sdkWordFirmware(QStringLiteral("04000031")), QStringLiteral("4.00"));
        QCOMPARE(sdkWordFirmware(QStringLiteral("0x12400000")), QStringLiteral("12.40")); // BCD
        QCOMPARE(sdkWordFirmware(QStringLiteral("0c400000")), QString());
        QCOMPARE(sdkWordFirmware(QStringLiteral("zz000000")), QString());
    }

    // Whether a function is missing on a firmware: in its range, outside it,
    // or not known (no firmware, or the engine's own "unknown from" range).
    void missingOnAFirmware()
    {
        QJsonObject f = missing(QStringLiteral("A"), {}, {}, QStringLiteral("4.00"), QStringLiteral("6.50"), {});
        QCOMPARE(missingOn(f, QStringLiteral("5.02")), std::optional<bool>(true));
        QCOMPARE(missingOn(f, QStringLiteral("7.61")), std::optional<bool>(false));
        QVERIFY(!missingOn(f, QString()));
        f.insert(QStringLiteral("unknown_from"), QStringLiteral("6.00"));
        f.insert(QStringLiteral("unknown_until"), QStringLiteral("7.00"));
        QVERIFY(!missingOn(f, QStringLiteral("6.02")));
        QCOMPARE(missingOn(f, QStringLiteral("7.61")), std::optional<bool>(false));
        f.insert(QStringLiteral("missing_to"), 6.5); // numbers as well as texts
        QCOMPARE(missingOn(f, QStringLiteral("5.00")), std::optional<bool>(true));
    }

    // The ranking: named by the call stack first, then missing on the
    // console's firmware, then imported by a module on the stack; a function
    // that firmware has is left out.
    void ranksTheMissingFunctions()
    {
        const QJsonArray named{QJsonObject{{QStringLiteral("nid"), QStringLiteral("BBB")}, {QStringLiteral("member"), QStringLiteral("eboot.bin")}}};
        QList<Candidate> c = candidates(twoMissing(), QStringLiteral("6.02"), {QStringLiteral("eboot.bin")}, named);
        QCOMPARE(c.size(), 2); // CCC exists on 6.02
        QCOMPARE(c[0].function.value(QStringLiteral("nid")).toString(), QStringLiteral("BBB"));
        QCOMPARE(c[0].score, 110);
        QVERIFY(c[0].why.contains(QStringLiteral("the game's call stack calls it")));
        QCOMPARE(c[1].function.value(QStringLiteral("nid")).toString(), QStringLiteral("AAA"));
        QCOMPARE(c[1].score, 15);
        QVERIFY(c[1].why.contains(QStringLiteral("imported by eboot.bin")));

        c = candidates(twoMissing(), QString(), {}, {});
        QCOMPARE(c.size(), 3); // no firmware: nothing can be left out
        QVERIFY(c[0].why.isEmpty());
    }

    // PRX_NOT_RESOLVED_FUNCTION with the build's record and the call stack
    // naming the import: the function is said, the console identified, the
    // normal noise named as normal, and no path of the user is in the text.
    void explainsAMissingFunction()
    {
        const auto b = buildFromResult(result(QStringLiteral("PPSA01234"), 4, twoMissing()), QStringLiteral("this session"));
        QVERIFY(b);
        const QJsonObject identity{{QStringLiteral("firmware"), QJsonObject{{QStringLiteral("value"), QStringLiteral("7.61")}}},
                                   {QStringLiteral("model"), QJsonObject{{QStringLiteral("value"), QStringLiteral("PRO")}}}};
        const QJsonArray named{QJsonObject{{QStringLiteral("nid"), QStringLiteral("AAA")},
                                           {QStringLiteral("name"), QStringLiteral("sceFooGet")},
                                           {QStringLiteral("member"), QStringLiteral("eboot.bin")}}};
        const Explanation ex = explain({{QStringLiteral("klog.txt"), crashLog()}}, {}, identity, named, b);
        QVERIFY(ex.hasCrash && ex.notResolved);
        QCOMPARE(ex.crashes, 1);
        QCOMPARE(ex.otherCrashes, 1);
        const QString text = reportText(ex).join(u'\n');
        QVERIFY2(text.contains(QStringLiteral("Game: PPSA01234 (the console ran a build for FW 4.00+)")), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("Console: FW 7.61 \u00b7 PS5 Pro")), qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("Crash: 0xa0020101 (PRX_NOT_RESOLVED_FUNCTION) in thread \"GameMain\" (eboot.bin)")));
        QVERIFY(text.contains(QStringLiteral("The game called a system function that this firmware does not have.")));
        QVERIFY2(text.contains(QStringLiteral("Function: sceFooGet (libSceFoo, NID AAA). The call stack reaches it directly "
                                              "(missing on FW 7.61; imported by eboot.bin).")),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("Also missing here without a replacement (0)")) == false, qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("Build record: Game PPSA01234 01.000.000, Target SDK 4")));
        QVERIFY(text.contains(QStringLiteral("Normal, not the cause: PFAuthClient errors")));
        QVERIFY(text.contains(QStringLiteral("Normal, not the cause: AutoMounter M.2 errors")));
        QVERIFY(!text.contains(QStringLiteral("someone")));
        QVERIFY(!text.contains(QStringLiteral("klog.txt")));
    }

    // Without the stack naming it: the most likely function by firmware and
    // module; without a build record: the text says what to choose.
    void explainsWithoutTheStackOrTheRecord()
    {
        const auto b = buildFromResult(result(QStringLiteral("PPSA01234"), 4, twoMissing()), QStringLiteral("r"));
        const QJsonObject identity{{QStringLiteral("firmware"), QJsonObject{{QStringLiteral("value"), QStringLiteral("6.02")}}}};
        QString text = reportText(explain({{QStringLiteral("k"), crashLog()}}, {}, identity, {}, b)).join(u'\n');
        QVERIFY2(text.contains(QStringLiteral("Most likely function: sceFooGet (libSceFoo, NID AAA) (missing on FW 6.02; imported by eboot.bin).")),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("  \u2022 sceBarSet (libSceBar, NID BBB): missing on FW 4.00\u20136.50; missing on FW 6.02")),
                 qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("Console: firmware not known")) == false);

        text = reportText(explain({{QStringLiteral("k"), crashLog()}}, {})).join(u'\n');
        QVERIFY(text.contains(QStringLiteral("Console: firmware not known")));
        QVERIFY(text.contains(QStringLiteral("No build record of this game was found")));

        // A build record of another title is not used.
        const auto other = buildFromResult(result(QStringLiteral("PPSA09999"), 4, twoMissing()), QStringLiteral("r"));
        text = reportText(explain({{QStringLiteral("k"), crashLog()}}, {*other})).join(u'\n');
        QVERIFY(text.contains(QStringLiteral("No build record of this game was found")));
    }

    // Other causes in plain words; a log with no crash of a game says so; the
    // hints for ShadowMountPlus with BackPork and for the AMPR library.
    void otherCausesAndHints()
    {
        QString text = reportText(explain({{QStringLiteral("k"), crashLog(QStringLiteral("0xa0020106 (PRX_TLS_ALLOC_ERROR)"))}}, {})).join(u'\n');
        QVERIFY(text.contains(QStringLiteral("thread-local storage")));
        QVERIFY(text.contains(QStringLiteral("\"Allow a Target SDK above a game's own SDK\" off")));
        QVERIFY(!text.contains(QStringLiteral("No build record"))); // only for 0xa0020101

        text = reportText(explain({{QStringLiteral("k"), crashLog(QStringLiteral("0xa0029999 (SOMETHING_NEW)"))}}, {})).join(u'\n');
        QVERIFY(text.contains(QStringLiteral("(segmentation fault)"))); // an unknown code: the signal says it

        text = reportText(explain({{QStringLiteral("k"), QStringLiteral("<118>[Syscore App] nothing\nShadowMount ready\nBackPork loaded\n"
                                                                      "apr_resolve_vnode error -2\n")}},
                                  {}))
                   .join(u'\n');
        QVERIFY(text.contains(QStringLiteral("No crash of a game is in this log.")));
        QVERIFY(text.contains(QStringLiteral("Also in the log: Both ShadowMountPlus and BackPork appear")));
        QVERIFY(text.contains(QStringLiteral("Also in the log: The AMPR library could not open a game file")));
        QVERIFY(text.contains(QStringLiteral("PS5 connect \u203a Kernel log")));
    }

    // The logs: a text file whole; from a ZIP only the members that look like
    // a console log, never the app's own logs or the Log Sender's tool log;
    // a damaged ZIP is refused with its name only.
    void readsLogFilesAndZips()
    {
        const QString txt = m_dir.filePath(QStringLiteral("klog_1.txt"));
        QVERIFY(fwtest::writeTextFile(txt, QByteArray("<118>line\r\nnext\0line", 20)));
        auto r = readLogs({txt});
        QVERIFY(r.ok());
        QCOMPARE(r.value().size(), 1);
        QCOMPARE(r.value().first().name, QStringLiteral("klog_1.txt"));
        QCOMPARE(r.value().first().text, QStringLiteral("<118>line\nnextline"));

        const QString zipPath = m_dir.filePath(QStringLiteral("PS5_logs_20261202.zip"));
        {
            zip::Writer w;
            QVERIFY(w.open(zipPath).ok());
            QVERIFY(w.addData(QStringLiteral("klog.txt"), crashLog().toUtf8()).ok());
            QVERIFY(w.addData(QStringLiteral("tool_log.txt"), QByteArray("<118> tool")).ok());
            QVERIFY(w.addData(QStringLiteral("logs/app_20261202.log"), QByteArray("[Syscore App] mine")).ok());
            QVERIFY(w.addData(QStringLiteral("notes.txt"), QByteArray("nothing of a console")).ok());
            QVERIFY(w.addData(QStringLiteral("crash_dumps/x/core.prosperodmp"), QByteArray("<118>")).ok());
            QVERIFY(w.finish().ok());
        }
        r = readLogs({zipPath});
        QVERIFY(r.ok());
        QCOMPARE(r.value().size(), 1);
        QCOMPARE(r.value().first().name, QStringLiteral("PS5_logs_20261202.zip:klog.txt"));

        const QString bad = m_dir.filePath(QStringLiteral("broken.zip"));
        QVERIFY(fwtest::writeTextFile(bad, "PK not really"));
        r = readLogs({bad});
        QVERIFY(!r.ok());
        QVERIFY(r.error().message.startsWith(QStringLiteral("broken.zip cannot be read as a ZIP")));
        QVERIFY(!r.error().message.contains(m_dir.path()));
    }

    // Build records: a result.json, a manifest, an Export logs ZIP, the
    // engine's runs folder (oldest first, one title); the pick prefers the
    // Target SDK of the build the console ran, else the newest.
    void findsTheBuildRecords()
    {
        QVERIFY(!buildFromResult(QJsonObject{{QStringLiteral("status"), QStringLiteral("DONE")}}, QStringLiteral("x")));
        const QString one = m_dir.filePath(QStringLiteral("result.json"));
        QVERIFY(fwtest::writeTextFile(one, "\xEF\xBB\xBF" + json(result(QStringLiteral("PPSA01234"), 4, twoMissing(), QStringLiteral("E:/a.zip")))));
        QList<Build> b = readBuilds({one, m_dir.filePath(QStringLiteral("missing.json"))});
        QCOMPARE(b.size(), 1);
        QCOMPARE(b[0].titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(b[0].targetSdk, 4);
        QCOMPARE(b[0].zip, QStringLiteral("E:/a.zip"));
        QCOMPARE(b[0].missing.size(), 3);

        const QString logsZip = m_dir.filePath(QStringLiteral("PS5BackportGUI_logs.zip"));
        {
            zip::Writer w;
            QVERIFY(w.open(logsZip).ok());
            QVERIFY(w.addData(QStringLiteral("logs/runs/b/result.json"), json(result(QStringLiteral("PPSA01234"), 9, {}))).ok());
            QVERIFY(w.addData(QStringLiteral("logs/runs/a/result.json"), json(result(QStringLiteral("PPSA01234"), 4, {}))).ok());
            QVERIFY(w.addData(QStringLiteral("logs/app.log"), QByteArray("x")).ok());
            QVERIFY(w.finish().ok());
        }
        b = readBuilds({logsZip});
        QCOMPARE(b.size(), 2);
        QCOMPARE(b[0].targetSdk, 4); // sorted by name: a, b
        QCOMPARE(pickBuild(b, QStringLiteral("ppsa01234"), QStringLiteral("4.00"))->targetSdk, 4);
        QCOMPARE(pickBuild(b, QStringLiteral("PPSA01234"))->targetSdk, 9);
        QCOMPARE(pickBuild(b, QStringLiteral("PPSA01234"), QStringLiteral("12.00"))->targetSdk, 9);
        QVERIFY(!pickBuild(b, QStringLiteral("PPSA00001")));

        const QString runs = m_dir.filePath(QStringLiteral("runs"));
        QVERIFY(fwtest::writeTextFile(runs + QStringLiteral("/r1/result.json"), json(result(QStringLiteral("PPSA01234"), 4, {}))));
        QVERIFY(fwtest::writeTextFile(runs + QStringLiteral("/r2/result.json"), json(result(QStringLiteral("PPSA05555"), 4, {}))));
        QVERIFY(fwtest::writeTextFile(runs + QStringLiteral("/r3/result.json"), "not json"));
        QCOMPARE(localBuilds(runs).size(), 2);
        QCOMPARE(localBuilds(runs, QStringLiteral("PPSA05555")).size(), 1);
        QVERIFY(localBuilds(m_dir.filePath(QStringLiteral("none"))).isEmpty());
    }

    // The worker job: the logs and the backport ZIP the console ran (or none).
    void theExplainJob()
    {
        const QJsonObject j = explainJob({QStringLiteral("C:/x/klog.txt")}, {});
        QCOMPARE(j.value(QStringLiteral("cmd")).toString(), QStringLiteral("explain"));
        QCOMPARE(j.value(QStringLiteral("logs")).toArray().size(), 1);
        QVERIFY(j.value(QStringLiteral("package")).isNull());
        QCOMPARE(explainJob({}, QStringLiteral("C:/x/a.zip")).value(QStringLiteral("package")).toString(),
                 QDir::toNativeSeparators(QStringLiteral("C:/x/a.zip")));
    }
};

QTEST_MAIN(TstBackportCrash)
#include "tst_backport_crash.moc"
