// The Backport page's two readers (PS5 Backport GUI 0.3.6-test9): your
// console's firmware (app/backport/BackportConsoleFw.h) and the import report
// the engine's worker makes (app/backport/BackportImportCheck.h). The expected
// texts are what that program's own consolefw.py and importcheck.py produced
// for the same synthetic reports. MOCK: no game and no console is involved.

#include "app/backport/BackportConsoleFw.h"
#include "app/backport/BackportImportCheck.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTest>

#include <algorithm>
#include <optional>

using namespace fw::bp;

namespace {

constexpr char kRiskReport[] = R"json({"target_sdk": 4,
 "fw": ["4.03", "4.50", "5.02", "6.00", "9.00", "12.20", "12.70", "13.60"],
 "fw_all": ["4.03", "4.50", "5.02", "6.00", "9.00", "12.20", "12.70", "13.60"],
 "from_matrix": true,
 "total_imports": 900,
 "missing": [
  {"nid": "EEEEEEEEEE5", "library": "libSceNewThing", "used_by": ["eboot.bin"], "fw": ["4.03", "4.50"], "tier": "game", "library_absent": ["4.03", "4.50"]},
  {"nid": "La9uyZv4Kvw", "library": "libkernel", "name": "sceKernelLowEnergy", "used_by": ["eboot.bin"], "fw": ["4.03", "4.50", "5.02", "6.00", "9.00", "12.20"], "tier": "game"}],
 "fixed": [
  {"nid": "AAAAAAAAAA1", "library": "libkernel", "name": "sceKernelWake", "used_by": ["eboot.bin"], "fw": ["4.03", "4.50"], "by": "SYNC_WAKE_ADAPTER"}],
 "handled": [
  {"nid": "DDDDDDDDDD4", "library": "libc", "name": "wait", "used_by": ["sce_module/libc.prx"], "fw": ["4.03", "4.50", "5.02"], "why": "resolved by the WORKING libc reuse"}],
 "fakelib": [
  {"member": "fakelib/libSceAgc.sprx", "library": "libSceAgc", "count": 1, "fw": ["4.03", "4.50", "5.02", "6.00"]}],
 "per_fw": [
  {"fw": "4.03", "fakelib": 1, "fix": 1, "handled": 1, "missing": 2, "runtime": 0},
  {"fw": "4.50", "fakelib": 1, "fix": 1, "handled": 1, "missing": 2, "runtime": 0},
  {"fw": "5.02", "fakelib": 1, "fix": 0, "handled": 1, "missing": 1, "runtime": 0},
  {"fw": "6.00", "fakelib": 1, "fix": 0, "handled": 0, "missing": 1, "runtime": 0},
  {"fw": "9.00", "fakelib": 0, "fix": 0, "handled": 0, "missing": 1, "runtime": 0},
  {"fw": "12.20", "fakelib": 0, "fix": 0, "handled": 0, "missing": 1, "runtime": 0},
  {"fw": "12.70", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0},
  {"fw": "13.60", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0}],
 "rows_read": true,
 "missing_fw": ["4.03", "4.50", "5.02", "6.00", "9.00", "12.20"],
 "clean_from": "12.70",
 "sdk_hint": {"sdk": 13, "possible": false, "own": 9},
 "verdict": "AT_RISK"})json";

const QStringList kRiskLines{
    QStringLiteral("Import check: Game"),
    QStringLiteral("Target SDK 4: the build loads on FW 4.00 and later. Checked against 8 firmware table(s), FW 4.03 to "
                   "13.60; 900 imported functions."),
    QStringLiteral("Import check: 2 functions the game imports are missing on FW 4.03–12.20 with no replacement. The "
                   "game stops with PRX_NOT_RESOLVED_FUNCTION on that firmware if it calls one of them. From FW 12.70 "
                   "up the game's own imports are all there."),
    QStringLiteral("On your console's firmware (FW 9.60) 1 function the game imports is missing: sceKernelLowEnergy. "
                   "(FW 9.60 has no table of its own: this is assumed from the FW 9.00 and FW 12.20 tables, which say "
                   "the same. An assumption, not a reading.)"),
    QStringLiteral("A Target SDK 13 build would have every function the game imports, but this game's own SDK is 9, and "
                   "a build cannot be made above it."),
    QString(),
    QStringLiteral("MISSING, no replacement, imported by the game (2):"),
    QStringLiteral("  FW 4.03–4.50  libSceNewThing: EEEEEEEEEE5  · used by eboot.bin  · FW 4.03–4.50 has no "
                   "libSceNewThing at all"),
    QStringLiteral("  FW 4.03–12.20  libkernel: sceKernelLowEnergy (La9uyZv4Kvw)  · used by eboot.bin"),
    QString(),
    QStringLiteral("COVERED by a fix of this program (1):"),
    QStringLiteral("  FW 4.03–4.50  SYNC_WAKE_ADAPTER: sceKernelWake"),
    QString(),
    QStringLiteral("COVERED by a fakelib in the package:"),
    QStringLiteral("  FW 4.03–6.00  fakelib/libSceAgc.sprx: 1 function(s) of libSceAgc"),
    QString(),
    QStringLiteral("HANDLED another way (1):"),
    QStringLiteral("  FW 4.03–5.02  1 function(s): resolved by the WORKING libc reuse"),
    QString(),
    QStringLiteral("PER FIRMWARE (functions the firmware itself does not have):"),
    QStringLiteral("  FW 4.03–4.50: 2 missing (game), 1 covered by fixes, 1 from fakelibs, 1 handled another way"),
    QStringLiteral("  FW 5.02: 1 missing (game), 1 from fakelibs, 1 handled another way"),
    QStringLiteral("  FW 6.00: 1 missing (game), 1 from fakelibs"),
    QStringLiteral("  FW 9.00–12.20: 1 missing (game)"),
    QStringLiteral("  FW 12.70–13.60: nothing: every import is native"),
    QString(),
    QStringLiteral("A missing function only matters when the game calls it; many games never do. If the game stops at "
                   "launch with PRX_NOT_RESOLVED_FUNCTION (0xa0020101) on a firmware listed above, this is the likely "
                   "cause: use Explain a console crash with the console log to see which one."),
};

constexpr char kFolderReport[] = R"json({"target_sdk": 4,
 "fw": ["4.03", "9.00", "13.60"],
 "fw_all": ["4.03", "9.00", "13.60"],
 "from_matrix": true,
 "total_imports": 20,
 "missing": [
  {"nid": "WEBAPI00001", "library": "libSceNpCppWebApi", "used_by": ["eboot.bin"], "fw": ["4.03", "9.00", "13.60"], "tier": "game", "library_absent": ["4.03", "9.00", "13.60"], "library_in_no_firmware": true},
  {"nid": "PADPADPAD04", "library": "libScePad", "name": "scePadNew", "used_by": ["eboot.bin"], "fw": ["4.03"], "tier": "game"},
  {"nid": "RUNTIMEONLY", "library": "libSceRt", "used_by": ["sce_module/libc.prx"], "fw": ["4.03", "9.00"], "tier": "runtime"}],
 "per_fw": [
  {"fw": "4.03", "fakelib": 0, "fix": 0, "handled": 0, "missing": 1, "runtime": 1, "module": 1},
  {"fw": "9.00", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 1, "module": 1},
  {"fw": "13.60", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0, "module": 1}],
 "rows_read": true,
 "libraries_not_in_folder": [
  {"library": "libSceNpCppWebApi", "count": 1, "used_by": ["eboot.bin"]}],
 "missing_fw": ["4.03"],
 "clean_from": "9.00",
 "verdict": "AT_RISK"})json";

const QStringList kFolderLines{
    QStringLiteral("Import check: Game"),
    QStringLiteral("Target SDK 4: the build loads on FW 4.00 and later. Checked against 3 firmware table(s), FW 4.03 to "
                   "13.60; 20 imported functions."),
    QStringLiteral("Import check: the game needs libSceNpCppWebApi (1 function) and no firmware has that library. Games "
                   "ship such a library as a file of their own (usually sce_module/libSceNpCppWebApi.prx), and this "
                   "game folder does not have it. Without it the game is likely to stop at launch on every firmware: "
                   "copy the file from a complete dump of the game. Besides that, 1 function the game imports is "
                   "missing on FW 4.03 with no replacement. The game stops with PRX_NOT_RESOLVED_FUNCTION on that "
                   "firmware if it calls one of them. (1 more are imported only by Sony's runtime libraries, which "
                   "rarely matters.)"),
    QStringLiteral("Your console's firmware (FW 4.50) is not known for this: it has no table here and the tables on "
                   "either side differ."),
    QString(),
    QStringLiteral("NOT IN THE GAME FOLDER: libSceNpCppWebApi (1 function, imported by eboot.bin)"),
    QStringLiteral("  No firmware has this library: games ship it as a file of their own (usually "
                   "sce_module/libSceNpCppWebApi.prx). Copy it from a complete dump of the game into the game folder "
                   "and check again."),
    QString(),
    QStringLiteral("MISSING, no replacement, imported by the game (1):"),
    QStringLiteral("  FW 4.03  libScePad: scePadNew (PADPADPAD04)  · used by eboot.bin"),
    QString(),
    QStringLiteral("MISSING, imported only by Sony's runtime libraries in sce_module (rarely matters) (1):"),
    QStringLiteral("  FW 4.03–9.00  libSceRt: RUNTIMEONLY  · used by sce_module/libc.prx"),
    QString(),
    QStringLiteral("PER FIRMWARE (functions the firmware itself does not have):"),
    QStringLiteral("  FW 4.03: 1 missing (game), 1 of a library that is not in the game folder, 1 missing (runtime "
                   "libraries)"),
    QStringLiteral("  FW 9.00: 1 of a library that is not in the game folder, 1 missing (runtime libraries)"),
    QStringLiteral("  FW 13.60: 1 of a library that is not in the game folder"),
    QString(),
    QStringLiteral("A missing function only matters when the game calls it; many games never do. If the game stops at "
                   "launch with PRX_NOT_RESOLVED_FUNCTION (0xa0020101) on a firmware listed above, this is the likely "
                   "cause: use Explain a console crash with the console log to see which one."),
};

constexpr char kFloorReport[] = R"json({"target_sdk": 5,
 "fw": ["5.02", "9.00"],
 "fw_all": ["4.50", "5.02", "9.00"],
 "from_matrix": true,
 "total_imports": 7,
 "missing": [],
 "per_fw": [
  {"fw": "5.02", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0},
  {"fw": "9.00", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0}],
 "unknown_from": "5.00",
 "unknown_until": "5.02",
 "floor_unknown": [
  {"nid": "LOWLOWLOW01", "library": "libkernel", "name": "sceLow", "used_by": ["eboot.bin"], "tier": "game", "below": "4.50"}],
 "rows_read": true,
 "verdict": "COMPLETE"})json";

const QStringList kFloorLines{
    QStringLiteral("Import check: Game"),
    QStringLiteral("Target SDK 5: the build loads on FW 5.00 and later. Checked against 2 firmware table(s), FW 5.02 to "
                   "9.00; 7 imported functions."),
    QStringLiteral("Import check: every imported function is there on FW 5.02–9.00. FW 5.00 up to 5.02 is not known: no "
                   "firmware table covers that range."),
    QStringLiteral("Your console's firmware (FW 5.00) is not known for this: no firmware table covers FW 5.00 up to "
                   "5.02, and the build is checked from FW 5.02 on. 1 function the game imports is missing on FW 4.50 "
                   "and there on FW 5.02 (sceLow); which of the two holds on FW 5.00 is not known."),
    QString(),
    QStringLiteral("NOT KNOWN for FW 5.00 up to 5.02 (1): missing on FW 4.50, the last table before it, and there on FW "
                   "5.02:"),
    QStringLiteral("  libkernel: sceLow (LOWLOWLOW01)  · used by eboot.bin"),
    QString(),
    QStringLiteral("PER FIRMWARE (functions the firmware itself does not have):"),
    QStringLiteral("  FW 5.02–9.00: nothing: every import is native"),
};

constexpr char kPartsReport[] = R"json({"target_sdk": 4,
 "fw": ["4.03", "4.50", "9.00"],
 "fw_all": ["4.03", "4.50", "9.00"],
 "from_matrix": true,
 "total_imports": 70,
 "missing": [
  {"nid": "TRAPTRAP001", "library": "libc", "name": "sceTrap", "used_by": ["eboot.bin"], "fw": ["4.03"], "tier": "game", "why": "a trap stub"},
  {"nid": "SEEDSEED002", "library": "libkernel", "name": "scePart", "used_by": ["c.prx"], "fw": ["4.03"], "partly_covered": {"by": "SEED", "others": ["eboot.bin"]}, "tier": "game", "why": "GOT seed refused for c.prx: no slot"}],
 "own_modules": [
  {"member": "d.prx", "library": "libOwn", "count": 1}],
 "seeded": [
  {"nid": "SEEDSEED001", "library": "libkernel", "name": "sceSeed", "used_by": ["eboot.bin"], "fw": ["4.03"]}],
 "per_fw": [
  {"fw": "4.03", "fakelib": 0, "fix": 1, "handled": 0, "missing": 2, "runtime": 0},
  {"fw": "4.50", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0},
  {"fw": "9.00", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0}],
 "members_skipped": [
  {"member": "a.prx", "reason": "packed"},
  {"member": "b.prx", "reason": ""}],
 "tables_dropped": ["8.20"],
 "rows_read": true,
 "missing_fw": ["4.03"],
 "clean_from": "4.50",
 "sdk_hint": {"sdk": 5, "possible": true, "own": null},
 "verdict": "AT_RISK"})json";

const QStringList kPartsLines{
    QStringLiteral("Import check: Game"),
    QStringLiteral("Target SDK 4: the build loads on FW 4.00 and later. Checked against 3 firmware table(s), FW 4.03 to "
                   "9.00; 70 imported functions."),
    QStringLiteral("Import check: 2 functions the game imports are missing on FW 4.03 with no replacement. The game "
                   "stops with PRX_NOT_RESOLVED_FUNCTION on that firmware if it calls one of them. From FW 4.50 up the "
                   "game's own imports are all there. Also, 2 executables were not import-checked (a.prx, b.prx), so "
                   "more may be missing."),
    QStringLiteral("No table for FW 8.20: the engine's table for it is empty, so nothing here was read for that "
                   "firmware."),
    QStringLiteral("On your console's firmware (FW 4.03) 2 functions the game imports are missing: sceTrap, scePart. "
                   "This is about the executables that were checked: 2 were not import-checked, and nothing is known of "
                   "their imports."),
    QStringLiteral("A Target SDK 5 build would have every function the game imports in the executables that were "
                   "checked (it loads on FW 5.00 and later only)."),
    QStringLiteral("Your console (FW 4.03) cannot load a Target SDK 5 build, so that is no way round it there."),
    QString(),
    QStringLiteral("NOT IMPORT-CHECKED (2): the imports of these executables are not in this report, so it says nothing "
                   "about them."),
    QStringLiteral("  a.prx  · packed"),
    QStringLiteral("  b.prx"),
    QString(),
    QStringLiteral("MISSING, no replacement, imported by the game (2):"),
    QStringLiteral("  FW 4.03  libc: sceTrap (TRAPTRAP001)  · used by eboot.bin  · another backport tool replaced it "
                   "with a trap (expect SIGILL, not the usual error)"),
    QStringLiteral("  FW 4.03  libkernel: scePart (SEEDSEED002)  · used by c.prx  · SEED covers it for eboot.bin, not "
                   "for the files named here  · GOT seed refused for c.prx: no slot"),
    QString(),
    QStringLiteral("COVERED by a stand-in that was already in the game's files (1): FW 4.03"),
    QStringLiteral("  FW 4.03  libkernel: sceSeed (SEEDSEED001)"),
    QString(),
    QStringLiteral("The game's own modules provide 1 function(s) to each other (1 module(s)); no firmware is needed for "
                   "those."),
    QString(),
    QStringLiteral("PER FIRMWARE (functions the firmware itself does not have):"),
    QStringLiteral("  FW 4.03: 2 missing (game), 1 covered by fixes"),
    QStringLiteral("  FW 4.50–9.00: nothing: every import is native"),
    QString(),
    QStringLiteral("A missing function only matters when the game calls it; many games never do. If the game stops at "
                   "launch with PRX_NOT_RESOLVED_FUNCTION (0xa0020101) on a firmware listed above, this is the likely "
                   "cause: use Explain a console crash with the console log to see which one."),
};

constexpr char kGapsReport[] = R"json({"target_sdk": 4,
 "fw": ["4.03", "4.50", "5.02", "6.00", "9.00", "12.20", "12.70", "13.60"],
 "fw_all": ["4.03", "4.50", "5.02", "6.00", "9.00", "12.20", "12.70", "13.60"],
 "missing": [
  {"nid": "GAPGAPGAP01", "library": "libkernel", "name": "sceGap", "used_by": ["eboot.bin"], "fw": ["4.03", "9.00"], "fw_maybe": ["4.50", "5.02", "6.00"], "range_has_gaps": true, "fw_count": 3, "fw_span": ["4.03", "9.00"], "tier": "game"}],
 "per_fw": [
  {"fw": "4.03", "fakelib": 0, "fix": 0, "handled": 0, "missing": 1, "runtime": 0},
  {"fw": "4.50", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0, "maybe": 1},
  {"fw": "5.02", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0, "maybe": 1},
  {"fw": "6.00", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0, "maybe": 1},
  {"fw": "9.00", "fakelib": 0, "fix": 0, "handled": 0, "missing": 1, "runtime": 0},
  {"fw": "12.20", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0},
  {"fw": "12.70", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0},
  {"fw": "13.60", "fakelib": 0, "fix": 0, "handled": 0, "missing": 0, "runtime": 0}],
 "rows_read": true,
 "missing_fw": ["4.03", "9.00"],
 "missing_fw_maybe": ["4.50", "5.02", "6.00"],
 "clean_from": "12.20",
 "sdk_hint": {"sdk": 13, "possible": true, "own": null},
 "verdict": "AT_RISK"})json";

const QStringList kGapsLines{
    QStringLiteral("Import check: Game"),
    QStringLiteral("Target SDK 4: the build loads on FW 4.00 and later. Checked against 8 firmware table(s), FW 4.03 to "
                   "13.60."),
    QStringLiteral("Import check: 1 function the game imports is missing on FW 4.03 and 9.00 and some firmware in "
                   "between (which ones is not stated) with no replacement. The game stops with "
                   "PRX_NOT_RESOLVED_FUNCTION on that firmware if it calls one of them. From FW 12.20 up the game's own "
                   "imports are all there."),
    QStringLiteral("Your console's firmware (FW 4.50) is not known for this: the engine's text says how many firmware a "
                   "function is missing on, not which ones."),
    QStringLiteral("(This engine does not write the full table: the report is built from its findings only, so "
                   "functions covered by a fakelib are not listed.)"),
    QStringLiteral("A Target SDK 13 build would have every function the game imports (it loads on FW 13.00 and later "
                   "only)."),
    QStringLiteral("Your console (FW 4.50) cannot load a Target SDK 13 build, so that is no way round it there."),
    QString(),
    QStringLiteral("MISSING, no replacement, imported by the game (1):"),
    QStringLiteral("  3 of the firmware from FW 4.03 to 9.00 (which ones is not stated)  libkernel: sceGap "
                   "(GAPGAPGAP01)  · used by eboot.bin"),
    QString(),
    QStringLiteral("PER FIRMWARE (functions the firmware itself does not have):"),
    QStringLiteral("  FW 4.03: 1 missing (game)"),
    QStringLiteral("  FW 4.50–6.00: 1 possibly missing (the engine's text does not say on which firmware)"),
    QStringLiteral("  FW 9.00: 1 missing (game)"),
    QStringLiteral("  FW 12.20–13.60: nothing: every import is native"),
    QString(),
    QStringLiteral("A missing function only matters when the game calls it; many games never do. If the game stops at "
                   "launch with PRX_NOT_RESOLVED_FUNCTION (0xa0020101) on a firmware listed above, this is the likely "
                   "cause: use Explain a console crash with the console log to see which one."),
};

QJsonObject report(const char* json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

QString hereText(const char* json, const char* fw)
{
    return consolefw::at(report(json), QLatin1String(fw)).value(QStringLiteral("text")).toString();
}

QString hereState(const char* json, const char* fw)
{
    return consolefw::at(report(json), QLatin1String(fw)).value(QStringLiteral("state")).toString();
}

// "level|text|verdict|ask"
QString shown(const importcheck::Badge& b)
{
    return QStringList{b.level, b.text, b.verdict, b.ask ? QStringLiteral("ask") : QStringLiteral("-")}.join(QLatin1Char('|'));
}

} // namespace

class TstBackportImports : public QObject {
    Q_OBJECT

private slots:
    void aFirmwareAsPeopleWriteIt_data()
    {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("fw");
        const char* const rows[][2] = {{"9.00", "9.00"},         {"9", "9.00"},      {"09.00", "9.00"}, {"9.6", "9.60"}, {"4,03", "4.03"},
                                       {"FW 13.60", "13.60"},    {"fw9", "9.00"},    {" 10.00 ", "10.00"}, {"firmware 5.0", "5.00"},
                                       {"30.99", "30.99"},       {"", ""},           {"abc", ""},       {"4.", ""},      {"4.033", ""},
                                       {"0.50", ""},             {"31.00", ""},      {"-9", ""},        {"9.00.1", ""}};
        for (const auto& r : rows)
            QTest::newRow(r[0]) << QString::fromLatin1(r[0]) << QString::fromLatin1(r[1]);
    }
    void aFirmwareAsPeopleWriteIt()
    {
        QFETCH(QString, typed);
        QFETCH(QString, fw);
        QCOMPARE(consolefw::norm(typed), fw);
    }

    // One digit after the point has two readings: asked, never guessed.
    void oneDigitAfterThePointIsAmbiguous()
    {
        const auto r = consolefw::readFw(QStringLiteral(" 4.3 "));
        QVERIFY(r.ambiguous);
        QVERIFY(r.fw.isEmpty());
        QCOMPARE(r.choices, (QStringList{QStringLiteral("4.03"), QStringLiteral("4.30")}));
        QCOMPARE(r.note, QStringLiteral("\"4.3\" can mean FW 4.03 or FW 4.30. Write the firmware with two digits after the point, as "
                                        "the console shows it."));
        for (const char* clear : {"4.0", "4", "4.00"}) {
            const auto c = consolefw::readFw(QLatin1String(clear));
            QVERIFY(!c.ambiguous);
            QCOMPARE(c.fw, QStringLiteral("4.00"));
        }
        const auto none = consolefw::readFw(QStringLiteral("abc"));
        QVERIFY(!none.ambiguous && none.fw.isEmpty() && none.choices.isEmpty() && none.note.isEmpty());
    }

    void whichBuildsLoad()
    {
        QCOMPARE(consolefw::highestSdk(QStringLiteral("9.60")), std::optional<int>(9));
        QCOMPARE(consolefw::highestSdk(QStringLiteral("14.00")), std::optional<int>(13));
        QCOMPARE(consolefw::highestSdk(QStringLiteral("3.20")), std::nullopt);
        QCOMPARE(consolefw::loads(10, QStringLiteral("9.60")), std::optional<bool>(false));
        QCOMPARE(consolefw::loads(9, QStringLiteral("9.00")), std::optional<bool>(true));
        QCOMPARE(consolefw::loads(4, QStringLiteral("3.20")), std::optional<bool>(false));
        QCOMPARE(consolefw::loads(4, {}), std::nullopt);
    }

    void theLinesUnderTargetSdk_data()
    {
        QTest::addColumn<int>("target");
        QTest::addColumn<QString>("fw");
        QTest::addColumn<bool>("loads");
        QTest::addColumn<QString>("line");
        QTest::addColumn<QString>("retry");
        QTest::newRow("not set") << 9 << QString() << true << QString() << QString();
        QTest::newRow("only SDK 4") << 4 << QStringLiteral("4.50") << true << QStringLiteral("Your console (FW 4.50): SDK 4 builds load on it.")
                                    << QString();
        QTest::newRow("a higher one too") << 4 << QStringLiteral("9.00") << true
                                          << QStringLiteral("Your console (FW 9.00): SDK 4 to 9 builds load on it.")
                                          << QStringLiteral("If a game fails on it, try a higher SDK (up to 9).");
        QTest::newRow("too high") << 10 << QStringLiteral("9.00") << false
                                  << QStringLiteral("Your console (FW 9.00) loads SDK 9 or lower only.") << QString();
        QTest::newRow("too high for 4.03") << 5 << QStringLiteral("4.03") << false
                                           << QStringLiteral("Your console (FW 4.03) loads SDK 4 only.") << QString();
        QTest::newRow("below 4.00") << 4 << QStringLiteral("3.00") << false
                                    << QStringLiteral("Your console (FW 3.00): no build loads below firmware 4.00.") << QString();
        QTest::newRow("newest") << 13 << QStringLiteral("14.00") << true
                                << QStringLiteral("Your console (FW 14.00): SDK 4 to 13 builds load on it.") << QString();
    }
    void theLinesUnderTargetSdk()
    {
        QFETCH(int, target);
        QFETCH(QString, fw);
        const auto l = consolefw::targetLine(target, fw);
        QTEST(l.loads, "loads");
        QTEST(l.text, "line");
        QTEST(consolefw::retryLine(target, fw), "retry");
    }

    void whatStartAsks()
    {
        QCOMPARE(consolefw::startWarning(10, {}), QString());
        QCOMPARE(consolefw::startWarning(9, QStringLiteral("9.60"), {4, 5}), QString());
        QCOMPARE(consolefw::startWarning(10, QStringLiteral("9.60")),
                 QStringLiteral("A Target SDK 10 build loads on firmware 10.00 and later only. Your console is on FW 9.60 (Backport settings), so it "
                                "does not load there. The highest Target SDK for your console is 9."));
        QCOMPARE(consolefw::startWarning(9, QStringLiteral("4.50"), {5, 10, 4, 10}),
                 QStringLiteral("SDK 5, SDK 9 and SDK 10 builds each need their own firmware or later (an SDK N build loads on FW N.00 and "
                                "later). Your console is on FW 4.50 (Backport settings), so they do not load there. The highest Target SDK for your "
                                "console is 4."));
        QCOMPARE(consolefw::startWarning(4, QStringLiteral("3.20")),
                 QStringLiteral("A Target SDK 4 build loads on firmware 4.00 and later only. Your console is on FW 3.20 (Backport settings), so it does "
                                "not load there. No build of this program loads below firmware 4.00."));
    }

    void theProOptionAndTheFirmware()
    {
        QCOMPARE(consolefw::proNote(QStringLiteral("8.60"), false), QString());
        QCOMPARE(consolefw::proNote(QStringLiteral("9.00"), true), QString());
        QCOMPARE(consolefw::proNote({}, true), QString());
        QCOMPARE(consolefw::proNote(QStringLiteral("8.6"), true),
                 QStringLiteral("\"PS5 Pro console\" is ticked, and your console's firmware is set to FW 8.60 (Backport settings). That option is made "
                                "for a PS5 Pro on FW 9.00 or later: check which of the two settings is wrong before you build."));
    }

    void aFirmwareWithoutATable()
    {
        const QJsonArray tables{QStringLiteral("9.00"), QStringLiteral("10.01"), QStringLiteral("4.03"), QStringLiteral("devkit")};
        const auto mid = consolefw::tableState(tables, QStringLiteral("9.6"));
        QCOMPARE(mid.lower, QStringLiteral("9.00"));
        QCOMPARE(mid.higher, QStringLiteral("10.01"));
        QCOMPARE(mid.text, QStringLiteral("This program has no firmware table for FW 9.60. The nearest are FW 9.00 and FW 10.01: what it says "
                                          "about FW 9.60 is taken from those, not read for that firmware."));
        QVERIFY(consolefw::tableState(tables, QStringLiteral("13.60")).text.contains(QStringLiteral("The newest one is FW 10.01:")));
        QVERIFY(consolefw::tableState({QStringLiteral("9.00")}, QStringLiteral("4.03")).text.contains(QStringLiteral("The oldest one is FW 9.00:")));
        QVERIFY(consolefw::tableState(tables, QStringLiteral("9.00")).tabled);
        QCOMPARE(consolefw::tableState(tables, QStringLiteral("9.00")).text, QString());
        QCOMPARE(consolefw::tableState({}, QStringLiteral("9.00")).text, QString());
    }

    // The report read for one firmware: its own table, an assumption between two
    // tables that agree, not known, or a build that does not load there.
    void theReportForOneFirmware()
    {
        QVERIFY(consolefw::at({}, QStringLiteral("9.00")).isEmpty());
        QVERIFY(consolefw::at(report(kRiskReport), {}).isEmpty());
        QCOMPARE(hereState(kRiskReport, "9.00"), QLatin1String(consolefw::kExact));
        QCOMPARE(hereText(kRiskReport, "9.00"),
                 QStringLiteral("On your console's firmware (FW 9.00) 1 function the game imports is missing: sceKernelLowEnergy."));
        QCOMPARE(hereText(kRiskReport, "4.50"),
                 QStringLiteral("On your console's firmware (FW 4.50) 2 functions the game imports are missing: EEEEEEEEEE5, sceKernelLowEnergy."));
        QCOMPARE(hereState(kRiskReport, "9.60"), QLatin1String(consolefw::kBetween));
        QVERIFY(consolefw::at(report(kRiskReport), QStringLiteral("9.60")).value(QStringLiteral("assumed")).toBool());
        QCOMPARE(hereState(kRiskReport, "5.00"), QLatin1String(consolefw::kUnknown));
        QCOMPARE(hereText(kRiskReport, "5.00"),
                 QStringLiteral("Your console's firmware (FW 5.00) is not known for this: it has no table here and the tables on either side "
                                "differ."));
        QCOMPARE(hereText(kFolderReport, "9.00"),
                 QStringLiteral("The library the game folder lacks (libSceNpCppWebApi) is missing on every firmware, yours included. On your "
                                "console's firmware (FW 9.00) every other function the game's own code imports is there. (1 that only Sony's "
                                "runtime libraries import is missing there, which rarely matters.)"));
        QCOMPARE(hereState(kFloorReport, "4.50"), QLatin1String(consolefw::kBelow));
        QCOMPARE(hereText(kFloorReport, "4.50"),
                 QStringLiteral("A Target SDK 5 build does not load on your console (FW 4.50): it needs firmware 5.00 or later."));
        QCOMPARE(hereText(kFloorReport, "10.01"),
                 QStringLiteral("Your console's firmware (FW 10.01) is not known for this: it is newer than every firmware table."));
        // the engine's text alone does not say which firmware lack the function
        QCOMPARE(hereText(kGapsReport, "4.50"),
                 QStringLiteral("Your console's firmware (FW 4.50) is not known for this: the engine's text says how many firmware a function is "
                                "missing on, not which ones."));
        QCOMPARE(hereState(kGapsReport, "9.00"), QLatin1String(consolefw::kExact));
    }

    void isTheConsoleAffected()
    {
        const auto affected = [](const char* json, const char* fw) { return consolefw::affected(consolefw::at(report(json), QLatin1String(fw))); };
        QCOMPARE(affected(kRiskReport, "9.60"), std::optional<bool>(true));
        QCOMPARE(affected(kRiskReport, "13.60"), std::optional<bool>(false));
        QCOMPARE(affected(kRiskReport, "5.00"), std::nullopt);
        QCOMPARE(affected(kRiskReport, ""), std::nullopt);
    }

    // The Target SDK that has every function: the question's line and what the
    // console makes of it.
    void theSdkHint()
    {
        const QJsonObject can{{QStringLiteral("sdk"), 9}, {QStringLiteral("possible"), true}, {QStringLiteral("own"), QJsonValue()}};
        const QJsonObject cannot{{QStringLiteral("sdk"), 13}, {QStringLiteral("possible"), false}, {QStringLiteral("own"), 9}};
        QCOMPARE(importcheck::questionSdkHint({}), QString());
        QCOMPARE(importcheck::questionSdkHint(can),
                 QStringLiteral("Firmware 9.00 and later has every function: a build with Target SDK 9 would not have this gap, but it loads on "
                                "FW 9.00 and later only."));
        QCOMPARE(importcheck::questionSdkHint(cannot),
                 QStringLiteral("Firmware 13.00 and later has every function, but this game's own SDK is 9, so no build for that firmware can be "
                                "made."));
        const QJsonObject rep{{QStringLiteral("sdk_hint"), can}};
        QCOMPARE(consolefw::hintLine(rep, QStringLiteral("9.00")), QStringLiteral("Your console (FW 9.00) can load a Target SDK 9 build."));
        QCOMPARE(consolefw::hintLine(rep, QStringLiteral("8.00")),
                 QStringLiteral("Your console (FW 8.00) cannot load a Target SDK 9 build, so that is no way round it there."));
        QCOMPARE(consolefw::hintLine(rep, {}), QString());
        QCOMPARE(consolefw::hintLine({{QStringLiteral("sdk_hint"), cannot}}, QStringLiteral("9.00")), QString());
    }

    void theBadge_data()
    {
        QTest::addColumn<QByteArray>("json");
        QTest::addColumn<QString>("fw");
        QTest::addColumn<QString>("want");
        const QString risk = QStringLiteral("warn|2 imports missing on FW 4.03–12.20|AT_RISK|");
        QTest::newRow("no report") << QByteArray("{}") << QString() << QStringLiteral("unknown|imports not checked|NOT_CHECKED|ask");
        QTest::newRow("at risk") << QByteArray(kRiskReport) << QString() << risk + QStringLiteral("ask");
        QTest::newRow("at risk, affected") << QByteArray(kRiskReport) << QStringLiteral("9.60") << risk + QStringLiteral("ask");
        QTest::newRow("at risk, not known") << QByteArray(kRiskReport) << QStringLiteral("5.00") << risk + QStringLiteral("ask");
        QTest::newRow("at risk, not this console") << QByteArray(kRiskReport) << QStringLiteral("13.60") << risk + QStringLiteral("-");
        QTest::newRow("library not in the folder")
            << QByteArray(kFolderReport) << QStringLiteral("9.00")
            << QStringLiteral("bad|libSceNpCppWebApi not in the game folder; 1 import missing on FW 4.03|AT_RISK|ask");
        // files that were not read: asked although nothing is missing on this console
        QTest::newRow("at risk, some not checked")
            << QByteArray(kPartsReport) << QStringLiteral("9.00")
            << QStringLiteral("warn|2 imports missing on FW 4.03; 2 executables not import-checked|AT_RISK|ask");
        QTest::newRow("gaps") << QByteArray(kGapsReport) << QString()
                              << QStringLiteral("warn|1 import missing on FW 4.03 and 9.00 and some firmware in between (which ones is not "
                                                "stated)|AT_RISK|ask");
        QTest::newRow("complete") << QByteArray(kFloorReport) << QStringLiteral("9.00") << QStringLiteral("ok||COMPLETE|-");
        QTest::newRow("complete, before its first table")
            << QByteArray(kFloorReport) << QStringLiteral("5.00") << QStringLiteral("warn|1 import not known on FW 5.00|COMPLETE|ask");
        QTest::newRow("incomplete") << QByteArray(R"({"verdict": "INCOMPLETE", "members_skipped": [{"member": "a.prx"}]})") << QString()
                                    << QStringLiteral("warn|1 executable not import-checked|INCOMPLETE|ask");
        QTest::newRow("unknown") << QByteArray(R"({"verdict": "UNKNOWN"})") << QString()
                                 << QStringLiteral("unknown|imports could not be checked|UNKNOWN|ask");
        QTest::newRow("a new verdict") << QByteArray(R"({"verdict": "SOMETHING"})") << QString()
                                       << QStringLiteral("unknown|imports could not be checked|UNKNOWN|ask");
    }
    void theBadge()
    {
        QFETCH(QByteArray, json);
        QFETCH(QString, fw);
        QFETCH(QString, want);
        QCOMPARE(shown(importcheck::badge(report(json.constData()), fw)), want);
    }

    void theRowsFewWords()
    {
        QCOMPARE(importcheck::shortStatus({}), QString());
        QCOMPARE(importcheck::shortStatus(report(kFloorReport)), QString());
        QCOMPARE(importcheck::shortStatus(report(kRiskReport)), QStringLiteral("2 imports missing on FW 4.03–12.20"));
    }

    void aFinishedBuildsResult()
    {
        const auto result = [](const char* status, const QJsonValue& engine) {
            return QJsonObject{{QStringLiteral("status"), QLatin1String(status)}, {QStringLiteral("engine"), engine}};
        };
        const QJsonObject engine{{QStringLiteral("import_check"), report(kRiskReport)}};
        QVERIFY(!importcheck::seenInResult({}));
        QVERIFY(!importcheck::seenInResult(result("FAILED", engine)));
        QVERIFY(!importcheck::seenInResult(result("DONE", QJsonValue())));
        QVERIFY(!importcheck::seenInResult(result("DONE", QJsonObject{{QStringLiteral("title_recipe"), QStringLiteral("x")}})));
        const auto partial = importcheck::seenInResult(result("PARTIAL", engine), QStringLiteral("13.60"));
        QVERIFY(partial);
        QCOMPARE(shown(*partial), QStringLiteral("warn|2 imports missing on FW 4.03–12.20|AT_RISK|-"));
        // a build whose record has no import report is never a pass
        const auto none = importcheck::seenInResult(result("DONE", QJsonObject{}));
        QVERIFY(none);
        QCOMPARE(none->verdict, QLatin1String(importcheck::kNotChecked));
        QCOMPARE(none->level, QStringLiteral("unknown"));
    }

    void theReportsText_data()
    {
        QTest::addColumn<QByteArray>("json");
        QTest::addColumn<QString>("fw");
        QTest::addColumn<QStringList>("want");
        QTest::newRow("at risk") << QByteArray(kRiskReport) << QStringLiteral("9.60") << kRiskLines;
        QTest::newRow("library not in the folder") << QByteArray(kFolderReport) << QStringLiteral("4.50") << kFolderLines;
        QTest::newRow("before the first table") << QByteArray(kFloorReport) << QStringLiteral("5.00") << kFloorLines;
        QTest::newRow("partly covered, not checked") << QByteArray(kPartsReport) << QStringLiteral("4.03") << kPartsLines;
        QTest::newRow("from the plan alone") << QByteArray(kGapsReport) << QStringLiteral("4.50") << kGapsLines;
    }
    void theReportsText()
    {
        QFETCH(QByteArray, json);
        QFETCH(QString, fw);
        QFETCH(QStringList, want);
        const QStringList got = importcheck::reportLines(report(json.constData()), QStringLiteral("Game"), fw);
        for (qsizetype i = 0; i < std::min(got.size(), want.size()); ++i)
            QCOMPARE(got.at(i), want.at(i));
        QCOMPARE(got.size(), want.size());
    }

    // The worker's own sentence is shown as it is; no report still says so.
    void theSummaryLine()
    {
        QJsonObject rep = report(kRiskReport);
        rep.insert(QStringLiteral("summary"), QStringLiteral("The worker's words with 100%1."));
        QCOMPARE(importcheck::reportLines(rep, {}).value(2), QStringLiteral("The worker's words with 100%1."));
        QCOMPARE(importcheck::reportLines({}, {}),
                 (QStringList{QStringLiteral("Import check"), QStringLiteral("The imports could not be checked.")}));
    }

    void aLongListIsCut()
    {
        QJsonArray missing;
        for (int i = 0; i < 45; ++i)
            missing << QJsonObject{{QStringLiteral("nid"), QStringLiteral("N%1").arg(i)}, {QStringLiteral("library"), QStringLiteral("libA")},
                                   {QStringLiteral("name"), QString()}, {QStringLiteral("fw"), QJsonArray{QStringLiteral("4.03")}},
                                   {QStringLiteral("tier"), QStringLiteral("game")}};
        QJsonObject rep = report(kRiskReport);
        rep.insert(QStringLiteral("missing"), missing);
        const QStringList lines = importcheck::reportLines(rep, {});
        QVERIFY(lines.contains(QStringLiteral("MISSING, no replacement, imported by the game (45):")));
        QVERIFY(lines.contains(QStringLiteral("  FW 4.03  libA: N39")));
        QVERIFY(!lines.contains(QStringLiteral("  FW 4.03  libA: N40")));
        QVERIFY(lines.contains(QStringLiteral("  … and 5 more")));
    }

    void firmwareRanges()
    {
        const QJsonArray all{QStringLiteral("4.03"), QStringLiteral("4.50"), QStringLiteral("5.02"), QStringLiteral("9.00"), QStringLiteral("13.60")};
        QCOMPARE(importcheck::fwText({}, all), QStringLiteral("no firmware"));
        QCOMPARE(importcheck::fwText({QStringLiteral("13.60")}, all), QStringLiteral("FW 13.60"));
        QCOMPARE(importcheck::fwText({QStringLiteral("9.00"), QStringLiteral("4.50"), QStringLiteral("4.03"), QStringLiteral("8.00")}, all),
                 QStringLiteral("FW 4.03–4.50 and 9.00"));
    }

    // Every value of a report replaced by one of the wrong type: no crash, and a
    // report whose lists cannot be read is never a pass.
    void aDamagedReport()
    {
        const QJsonValue wrong[] = {QJsonValue(), 5, true, QStringLiteral("x"), QJsonArray{1, QJsonValue()}, QJsonObject{{QStringLiteral("a"), 1}}};
        for (const char* json : {kRiskReport, kFolderReport, kFloorReport, kPartsReport, kGapsReport}) {
            const QJsonObject good = report(json);
            for (const QString& key : good.keys()) {
                for (const QJsonValue& v : wrong) {
                    QJsonObject rep = good;
                    rep.insert(key, v);
                    QVERIFY(!importcheck::reportLines(rep, QStringLiteral("Game"), QStringLiteral("5.00")).isEmpty());
                    importcheck::badge(rep, QStringLiteral("5.00"));
                    importcheck::coveredText(rep);
                }
            }
        }
        for (const char* key : {"fw", "fw_all", "missing", "floor_unknown"}) {
            QJsonObject rep = report(kFloorReport);
            QCOMPARE(importcheck::badge(rep).level, QStringLiteral("ok"));
            rep.insert(QLatin1String(key), 5);
            QCOMPARE(importcheck::badge(rep).level, QStringLiteral("unknown"));
            QVERIFY(importcheck::badge(rep).ask);
        }
    }
};

QTEST_GUILESS_MAIN(TstBackportImports)
#include "tst_backport_imports.moc"
