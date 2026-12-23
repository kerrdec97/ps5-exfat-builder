// Explain a console crash (PS5 Backport GUI 0.3.6-test9): the part this app
// runs natively (app/backport/BackportCrash.h) on synthetic console logs and
// build records made here. The engine's own part (firmware and model, the
// imports the call stack reaches) is given as its worker would answer. The
// texts are the ones that program's crashinfo.py gives for the same logs. MOCK:
// no console log of a real crash is involved.

#include "app/backport/BackportCrash.h"
#include "core/Cancellation.h"
#include "core/Zip.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QElapsedTimer>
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

// A small crash block of a game, as the console writes it.
QString block(const QString& exception, const QString& extra = {}, const QString& modules = {})
{
    return QStringLiteral("# A user thread receives a fatal signal\n")
        + (exception.isEmpty() ? QString() : QStringLiteral("# exception: %1\n").arg(exception)) + extra
        + QStringLiteral("# thread name: Main\n# proc name: eboot.bin\n# registers:\n# rip: 0000000900000010  eflags: 00000246\n"
                         "# backtrace:\n# 0000000000412345\n# dynamic libraries:\n# /app0/eboot.bin\n"
                         "#  xotext: 0000000000400000:0000000002034000 nsegs: 4\n")
        + modules;
}

QJsonObject identityOf(const QString& fw, const QString& model = QStringLiteral("BASE"))
{
    return {{QStringLiteral("firmware"), QJsonObject{{QStringLiteral("value"), fw}}},
            {QStringLiteral("model"), QJsonObject{{QStringLiteral("value"), model}}}};
}

Explanation explainText(const QString& text, const QJsonObject& identity = {}) { return explain({{QStringLiteral("klog.txt"), text}}, {}, identity); }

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

        text = reportText(explain({{QStringLiteral("k"), QStringLiteral("<118>[Syscore App] nothing\nShadowMountPlus ready\nBackPork loaded\n"
                                                                      "apr_resolve_vnode error -2\n")}},
                                  {}))
                   .join(u'\n');
        QVERIFY(text.contains(QStringLiteral("No crash of a game is in this log.")));
        QVERIFY(text.contains(QStringLiteral("Also in the log: Both ShadowMountPlus and BackPork appear")));
        QVERIFY(text.contains(QStringLiteral("Also in the log: The AMPR library could not open a game file")));
        QVERIFY(text.contains(QStringLiteral("PS5 connect \u203a Kernel log")));
        QVERIFY(text.contains(QStringLiteral("No crash, refused start or known error line of a game was found in this log.")));

        // ShadowMountPlus naming BackPork in its own line is not the BackPork payload running.
        QVERIFY(explainText(QStringLiteral("shadowmount: backpork integration: off\nShadowMountPlus ready\n")).hints.isEmpty());

        // Signals without a known exception.
        QCOMPARE(explainText(block({}, QStringLiteral("# signal: 6 (SIGABRT)\n"))).verdict,
                 QStringLiteral("The game ended itself (abort): a check in the game or in its C library failed."));
        QVERIFY(explainText(block({}, QStringLiteral("# signal: 4 (SIGILL)\n"))).advice.contains(QStringLiteral("build from an unmodified dump")));
    }

    // Every explanation says how sure its cause is and what is missing; a
    // function is "most likely" only when something points to it.
    void saysHowSureItIs()
    {
        const auto one = buildFromResult(result(QStringLiteral("PPSA01234"), 4,
                                                {missing(QStringLiteral("BBB"), QStringLiteral("sceBarSet"), QStringLiteral("libSceBar"),
                                                         QStringLiteral("4.00"), QStringLiteral("6.50"), {QStringLiteral("sce_module/libother.prx")})}),
                                         QStringLiteral("r"));
        const QList<LogText> log{{QStringLiteral("k"), crashLog()}};
        Explanation ex = explain(log, {}, {}, {}, one); // no firmware, not on the stack: nothing points to it
        QString text = reportText(ex).join(u'\n');
        QCOMPARE(ex.first.kind, QStringLiteral("import"));
        QCOMPARE(ex.first.confidence, QStringLiteral("none"));
        QVERIFY(!text.contains(QStringLiteral("ost likely function")));
        QVERIFY2(text.contains(QStringLiteral("The build's record lists one function without a replacement, and nothing in this log points to it")), qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("How sure of the cause: the cause is not known from this log. Not in this log: the console's firmware; "
                                             "the calls on the game's stack (they are named only with the backport ZIP the console ran).")));

        ex = explain(log, {}, identityOf(QStringLiteral("6.02")), {}, one); // missing there: a possibility
        text = reportText(ex).join(u'\n');
        QCOMPARE(ex.first.confidence, QStringLiteral("low"));
        QVERIFY2(text.contains(QStringLiteral("A possible function (not a finding): sceBarSet (libSceBar, NID BBB) (missing on FW 6.02).")), qPrintable(text));

        const auto two = buildFromResult(result(QStringLiteral("PPSA01234"), 4, twoMissing()), QStringLiteral("r"));
        ex = explain(log, {}, identityOf(QStringLiteral("6.02")), {}, two); // and imported by the module on the stack
        QCOMPARE(ex.first.confidence, QStringLiteral("medium"));
        QCOMPARE(ex.first.cause, QStringLiteral("Likely sceFooGet (libSceFoo, NID AAA) (missing on FW 6.02; imported by eboot.bin)."));
        QCOMPARE(explainedLine(ex), QStringLiteral("Console crash explained: The game called a system function that this firmware does not have. "
                                                   "How sure of the cause: medium."));
        QCOMPARE(explainedLine(explainText(QStringLiteral("x"))),
                 QStringLiteral("Console log read (no crash of a game in it): No crash of a game is in this log."));
    }

    // The build record belongs to the game that crashed, not to the last one
    // the console started; another title's record is not used.
    void theRecordOfTheGameThatCrashed()
    {
        const auto a = buildFromResult(result(QStringLiteral("PPSA01234"), 4, twoMissing()), QStringLiteral("a"));
        const auto b = buildFromResult(result(QStringLiteral("PPSA05555"), 4, twoMissing()), QStringLiteral("b"));
        const QString log = crashLog() + QStringLiteral("<118>[Syscore App] createApp PPSA05555\n");
        const QList<FatalBlock> blocks = fatalBlocks(log);
        QCOMPARE(blocks[0].titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(crashTitle(mainBlock(blocks), titles(log)).titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(crashTitle(mainBlock(blocks), titles(log)).from, QStringLiteral("before"));
        QCOMPARE(explain({{QStringLiteral("k"), log}}, {*a, *b}).build->titleId, QStringLiteral("PPSA01234"));

        Explanation ex = explain({{QStringLiteral("k"), log}}, {}, {}, {}, b);
        QVERIFY(!ex.build && ex.buildMismatch);
        QVERIFY(reportText(ex).contains(QStringLiteral("The build record given is of PPSA05555, but the game that crashed is PPSA01234: it was not used.")));

        // The log names no game: the record is not tied to the crash, and one step less sure.
        ex = explain({{QStringLiteral("k"), block(QStringLiteral("0xa0020101 (PRX_NOT_RESOLVED_FUNCTION)"))}}, {}, identityOf(QStringLiteral("6.02")), {}, a);
        QVERIFY(ex.build && !ex.buildBound);
        QCOMPARE(ex.first.confidence, QStringLiteral("low"));
        QVERIFY(ex.first.cause.startsWith(QStringLiteral("Possibly sceFooGet")));

        // A call named from another crash's stack is left out.
        const QJsonArray named{QJsonObject{{QStringLiteral("nid"), QStringLiteral("AAA")}, {QStringLiteral("member"), QStringLiteral("eboot.bin")}, {QStringLiteral("offset"), QStringLiteral("0x12345")}},
                               QJsonObject{{QStringLiteral("nid"), QStringLiteral("BBB")}, {QStringLiteral("member"), QStringLiteral("eboot.bin")}, {QStringLiteral("offset"), QStringLiteral("0x99")}}};
        ex = explain({{QStringLiteral("k"), crashLog()}}, {}, {}, named, a);
        QCOMPARE(ex.named.size(), 1);
        QCOMPARE(ex.namedOtherCrashes, 1);
        QCOMPARE(ex.first.confidence, QStringLiteral("high"));
    }

    // A record without an import check cannot say that nothing is missing.
    void aBuildThatWasNotImportChecked()
    {
        QJsonObject r = result(QStringLiteral("PPSA01234"), 4, {});
        QVERIFY(buildFromResult(r, {})->importChecked);
        r.insert(QStringLiteral("engine"), QJsonObject{{QStringLiteral("missing_functions"), QJsonValue(QJsonValue::Null)}});
        const auto b = buildFromResult(r, {});
        QVERIFY(b && !b->importChecked);
        const QString text = reportText(explain({{QStringLiteral("k"), crashLog()}}, {}, {}, {}, b)).join(u'\n');
        QVERIFY2(text.contains(QStringLiteral("This build was not import-checked, so its record does not list the functions the firmware lacks")), qPrintable(text));
        r.insert(QStringLiteral("engine"), QJsonObject{{QStringLiteral("missing_functions"), QJsonArray()}, {QStringLiteral("title_recipe"), true}});
        QVERIFY(!buildFromResult(r, {})->importChecked);
        r.insert(QStringLiteral("engine"), QJsonObject{{QStringLiteral("import_check"), QStringLiteral("NOT_CHECKED")}});
        QVERIFY(!buildFromResult(r, {})->importChecked);

        // Gaps in the record's range: only the firmware it lists is certain.
        QJsonObject f = missing(QStringLiteral("A"), {}, {}, QStringLiteral("4.00"), QStringLiteral("9.00"), {});
        f.insert(QStringLiteral("range_has_gaps"), true);
        f.insert(QStringLiteral("missing_fw"), QJsonArray{QStringLiteral("6.02")});
        QCOMPARE(missingOn(f, QStringLiteral("6.02")), std::optional<bool>(true));
        QCOMPARE(missingOn(f, QStringLiteral("9.00")), std::optional<bool>(true));
        QVERIFY(!missingOn(f, QStringLiteral("7.61")));
        QCOMPARE(missingOn(f, QStringLiteral("9.60")), std::optional<bool>(false));
    }

    // The kernel refused the game's eboot.bin (GitHub #43): no crash block;
    // the reason is the kernel's line before it, another process's lines
    // come between, and a later start that worked makes it history.
    void aRefusedStart()
    {
        const QString size = QStringLiteral("<118>the specified GPU page table size %1 is smaller than the default size\n");
        const QString refused = QStringLiteral("<77> EXEC /app0/eboot.bin x\n<88> EXEC /other\n<77> EXECFAIL error=22\n");
        Explanation ex = explainText(size.arg(QStringLiteral("0x2000000")) + refused);
        QCOMPARE(ex.launchFailures.size(), 1);
        QCOMPARE(ex.launchFailures[0].error, 22);
        QCOMPARE(ex.verdict, QStringLiteral("The console refused to start the game (EXECFAIL error=22): the game asks for a GPU page table of "
                                            "0x2000000 bytes, and this firmware accepts nothing below its default size."));
        QVERIFY(ex.advice.contains(QStringLiteral("a Target SDK 4 build leaves that size out")));
        QVERIFY(ex.advice.contains(QStringLiteral("remove it there and add it again")));
        QCOMPARE(ex.first.kind, QStringLiteral("launch"));
        QCOMPARE(ex.first.confidence, QStringLiteral("medium"));
        QVERIFY(!ex.hasCrash);
        // A size this program does not take out.
        QVERIFY(explainText(size.arg(QStringLiteral("0x4000000")) + refused).advice.startsWith(QStringLiteral("That size is not below 64 MiB")));
        // No reason in the log; the complaint of an earlier start is not this one's.
        ex = explainText(size.arg(QStringLiteral("0x2000000")) + refused + refused);
        QCOMPARE(ex.launchFailures.size(), 2);
        QCOMPARE(ex.launchFailures[0].pageTable, QStringLiteral("GPU"));
        QVERIFY(ex.launchFailures[1].pageTable.isEmpty());
        QVERIFY(ex.verdict.contains(QStringLiteral("The game's own code never ran")));
        // Started after it: not the verdict any more.
        ex = explainText(refused + QStringLiteral("<99> EXEC /app0/eboot.bin x\n"));
        QVERIFY(ex.launchFailures[0].startedLater);
        QCOMPARE(ex.verdict, QStringLiteral("No crash of a game is in this log."));
        // Another process's refusal is not the game's; more than 60 lines later is not its either.
        QVERIFY(launchFailures(QStringLiteral("<77> EXEC /app0/eboot.bin x\n<88> EXECFAIL error=2\n")).isEmpty());
        QCOMPARE(launchFailures(QStringLiteral("<7> EXEC /app0/eboot.bin x\n") + QString(60, u'\n') + QStringLiteral("<7> EXECFAIL error=2")).size(), 1);
        QVERIFY(launchFailures(QStringLiteral("<7> EXEC /app0/eboot.bin x\n") + QString(61, u'\n') + QStringLiteral("<7> EXECFAIL error=2")).isEmpty());
    }

    // The console's kernel stopped itself while a game was closed (GitHub #37).
    void aKernelStop()
    {
        const Explanation ex = explainText(QStringLiteral("[ppr-resume] hooked\nSuspend App : 0x12ab PPSA01234\n"
                                                          "[A53MM] assertion failed(W:\\k\\a53mm_page_table.c:657) : count == 0\n"
                                                          "  State : A53MM_STATE_PROC_SUSPEND\n"));
        QCOMPARE(ex.kernelStops.size(), 1);
        QCOMPARE(ex.verdict, QStringLiteral("The console's kernel stopped itself while PPSA01234 was being suspended (closing a game suspends it "
                                            "first): memory-manager assertion count == 0 (a53mm_page_table.c:657). The console restarts after "
                                            "this. It is not a crash of the game's code."));
        QVERIFY(ex.advice.contains(QStringLiteral("a test with the regular kstuff release is worth making")));
        QCOMPARE(ex.first.kind, QStringLiteral("kernel"));
    }

    // GPU_FAULT_BAD_COMMAND_ASYNC and other codes of the GPU's family.
    void graphicsFaults()
    {
        const QString code = QStringLiteral("0xa0d0c006 (GPU_FAULT_BAD_COMMAND_ASYNC)");
        const QString sdk4 = QStringLiteral("<118>SDK vesion: PS4:00000000 PPR:04000031\n");
        Explanation ex = explainText(sdk4 + block(code), identityOf(QStringLiteral("9.60")));
        QCOMPARE(ex.verdict, QStringLiteral("The graphics processor refused a command from the game (GPU_FAULT_BAD_COMMAND_ASYNC)."));
        QVERIFY(ex.advice.contains(QStringLiteral("build the game again with a higher Target SDK, up to the console's own SDK")));
        QCOMPARE(ex.first.confidence, QStringLiteral("medium"));
        QVERIFY(ex.first.evidence.contains(QStringLiteral("the console ran a build for FW 4.00+ on firmware 9.60")));
        QCOMPARE(explainText(sdk4 + block(code), identityOf(QStringLiteral("4.03"))).first.confidence, QStringLiteral("low"));

        ex = explainText(block(QStringLiteral("0xa0d0c0ff (GPU_NEW)")));
        QVERIFY(ex.verdict.startsWith(QStringLiteral("Possibly a graphics fault: the console's code 0xa0d0c0ff (GPU_NEW) is in the same family")));
        // No known code, but the crash address is in the build's own graphics library.
        ex = explainText(block({}, QStringLiteral("# signal: 11 (SIGSEGV)\n"),
                               QStringLiteral("# /app0/fakelib/libSceAgc.sprx\n#  xotext: 0000000900000000:0000000900040000\n")));
        QCOMPARE(ex.first.kind, QStringLiteral("graphics"));
        QCOMPARE(ex.first.cause, QStringLiteral("Possible: a graphics problem; the game stopped inside the build's own libSceAgc.sprx (fakelib)."));
    }

    // The game ended itself: the last message of one of Sony's libraries is
    // where to look; a save-data error there is the likely cause.
    void theLastLibraryMessage()
    {
        const QString ended = QStringLiteral("0xa0020318 (SYSTEM_ABNORMAL_TERMINATION_REQUEST)");
        Explanation ex = explainText(QStringLiteral("[libSceNpManager] first\n<3>[libSceSaveData] mount failed 0x809F0101 user_id: 1a2b\n") + block(ended)
                                     + QStringLiteral("[libSceVideoOut] later\n"));
        QVERIFY(reportText(ex).contains(QStringLiteral("Last library message before it: [libSceSaveData] mount failed 0x809F0101 user_id: \u2026")));
        QCOMPARE(ex.first.kind, QStringLiteral("save"));
        QCOMPARE(ex.first.confidence, QStringLiteral("medium"));
        ex = explainText(QStringLiteral("[libSceNpManager] first\n") + block(ended));
        QCOMPARE(ex.first.confidence, QStringLiteral("none"));
    }

    // Lines that name a failure without a crash: evidence is quoted, and what
    // is normal by itself (no save data yet) explains nothing.
    void linesThatNameAFailure()
    {
        Explanation ex = explainText(QStringLiteral("<3>cannot open /app0/sce_module/libx.prx: no\n"));
        QCOMPARE(ex.verdict, QStringLiteral("No crash of a game is in this log. A library of the game could not be opened: /app0/sce_module/libx.prx."));
        QCOMPARE(ex.first.evidence, QStringList{QStringLiteral("cannot open /app0/sce_module/libx.prx: no")});
        QVERIFY(ex.hints.isEmpty());
        ex = explainText(QStringLiteral("sceAudioOut2Set3DLatency ret=0x80268001\nrtld: error: 46\n"), identityOf(QStringLiteral("10.01")));
        QCOMPARE(ex.explanations.size(), 2);
        QCOMPARE(ex.first.what, QStringLiteral("The console's loader refused a library (rtld error 46)."));
        QCOMPARE(ex.hints.size(), 1);
        QVERIFY(ex.hints[0].contains(QStringLiteral("This console is on FW 10.01, outside that band.")));
        QVERIFY(ex.hints[0].endsWith(QStringLiteral("(how sure: low (a possibility, not a finding))")));
        ex = explainText(QStringLiteral("[libSceSaveData] 0x809F0008\n"));
        QCOMPARE(ex.first.kind, QStringLiteral("unknown"));
        QCOMPARE(ex.explanations.size(), 2); // kept, but not said
        QVERIFY(ex.hints.isEmpty());
    }

    // What a log holds about the person and their network is not in a report;
    // console paths, times, hex dumps and C++ names stay.
    void privateDataIsLeftOut()
    {
        QCOMPARE(scrub(QStringLiteral("user name: Jane Smith at 192.168.1.20 (00:1A:2b:3C:4d:5e, fe80::1ff:fe23) a.b@c-d.org")),
                 QStringLiteral("user name: \u2026 at \u2026 (\u2026, \u2026) \u2026@\u2026"));
        QCOMPARE(scrub(QStringLiteral("C:\\Users\\Jane Smith\\My Games\\a.cpp")), QStringLiteral("\u2026/a.cpp"));
        QCOMPARE(scrub(QStringLiteral("/home/jane/x /user/home/1a2b3c/y")), QStringLiteral("/home/\u2026/x /user/home/\u2026/y"));
        const QString stays = QStringLiteral("12:34:56 ace::add /app0/Media/Modules/x.prx 00 v1.2.3 aa:bb:cc");
        QCOMPARE(scrub(stays), stays);
        QCOMPARE(noFolders(QStringLiteral("D:\\Out dir\\a.zip at 10.0.0.1")), QStringLiteral("\u2026/a.zip at 10.0.0.1"));
        const QString text = reportText(explainText(block({}, QStringLiteral("# signal: 11 (SIGSEGV)\n# reason: assert in E:\\Jane\\x.cpp from 10.0.0.7\n")))).join(u'\n');
        QVERIFY2(text.contains(QStringLiteral("The console's reason: assert in \u2026/x.cpp from \u2026")), qPrintable(text));
    }

    // A 700 KB log with bare carriage returns is explained at once.
    void aLongLogIsReadAtOnce()
    {
        QString log;
        while (log.size() < 700000)
            log += QStringLiteral("ShadowMountPlus x\rPlayGo ") + QString(300, u'y') + QStringLiteral("\r<77> EXEC /app0/eboot.bin a\r[libSceFoo] hello\r");
        log += block(QStringLiteral("0xa0020318 (SYSTEM_ABNORMAL_TERMINATION_REQUEST)")).replace(u'\n', u'\r');
        const QString path = m_dir.filePath(QStringLiteral("long.txt"));
        QVERIFY(fwtest::writeTextFile(path, log.toUtf8()));
        QElapsedTimer t;
        t.start();
        const auto r = readLogs({path});
        QVERIFY(r.ok());
        QVERIFY(!r.value().first().text.contains(u'\r'));
        const Explanation ex = explain(r.value(), {});
        QVERIFY(ex.hasCrash);
        QCOMPARE(ex.before, QStringLiteral("[libSceFoo] hello"));
        QVERIFY2(t.elapsed() < 5000, qPrintable(QString::number(t.elapsed())));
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
