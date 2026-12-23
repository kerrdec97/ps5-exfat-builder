#pragma once

// Explain a console crash (PS5 Backport GUI 0.3.6-test9, More tools and a
// game's menu): the part that runs in that program's window and therefore
// runs natively here. The engine's worker job `explain` adds what only the
// engine can read: the console's firmware and model from the log (its klog
// reader), and, with the backport ZIP the console ran, the imports the game's
// call stack reaches (its ELF reader; from 0.3.6-test9 only the stack of the
// one crash that is explained, mainBlock()). Everything else is read here:
//
//  * the console log: a kernel log text file, or a ZIP that holds one (the
//    Log Sender's PS5_logs_*.zip, this app's crash-dump capture ZIP);
//  * the console's fatal-signal blocks ("# A user thread receives a fatal
//    signal" and the "#"-lines after it: exception, signal, thread, call
//    stack, loaded modules);
//  * the engine's record of the build (a run's result.json, a
//    BACKPORT_MANIFEST.json or an Export logs ZIP): its list of system
//    functions without a replacement on some firmware;
//  * what stops a game without such a block: a start the kernel refused
//    ("EXECFAIL", GitHub #43), the kernel's own memory-manager assertion
//    (A53MM, GitHub #37), and lines that name a failure (a library that could
//    not be opened, a save-data error, the audio error 0x80268001);
//  * the explanation: the exception in plain words, the console's firmware and
//    model, and for PRX_NOT_RESOLVED_FUNCTION (0xa0020101) the function the
//    call stack names, or the build's missing functions ranked by firmware
//    and calling module.
//
// Every explanation says what it rests on: what happened, the evidence in the
// log, the cause as far as it is known, how sure that cause is, what is
// missing to say more, and the next step. A cause is never named without
// evidence.
//
// Offline and read-only: nothing is sent anywhere and no file is changed. The
// report text is English (it is meant to be pasted into a GitHub report) and
// never holds a folder, a network address, an account or a console user id:
// everything taken from a log goes through scrub().

#include "core/Result.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

#include <optional>

namespace fw::bp::crash {

// A console log that was read: the file's name (a ZIP member as
// "<zip>:<member>"; never a folder) and its text (NULs dropped, CRLF and a
// bare carriage return as LF).
struct LogText {
    QString name;
    QString text;
};

// Every console log in these files: a text file (.txt, .log, .klog, or any
// other name chosen by hand), or each text member of a ZIP that looks like a
// console log. The app's own logs in an Export logs ZIP (logs/…) and the Log
// Sender's tool_log.txt are skipped. A file over 64 MiB is not a console log.
Result<QList<LogText>> readLogs(const QStringList& paths);

// The engine's record of one build.
struct Build {
    QString source; // where it was read ("this session", a file name)
    QString titleId, title, version;
    int targetSdk = 0;   // 0: not recorded (read as 4)
    QJsonArray missing;  // engine.missing_functions
    QString zip;         // the backport ZIP it wrote ("" when unknown)
    QString created;
    // False when the record says no import check was made (missing_functions
    // null, import_check "NOT_CHECKED", or a title recipe's build without an
    // import report): it cannot say that nothing is missing.
    bool importChecked = true;
};
// A backport result (the worker's result, a result.json, a manifest) as a
// build record; none when the file is not one.
std::optional<Build> buildFromResult(const QJsonObject& result, const QString& source);
// Build records in these files: result.json / BACKPORT_MANIFEST.json, or a
// ZIP holding them (an Export logs ZIP). Files that cannot be read are skipped.
QList<Build> readBuilds(const QStringList& paths);
// The engine's own run records (<runsDir>/*/result.json), oldest first (the
// last 400 by time), for one title when `titleId` is given.
QList<Build> localBuilds(const QString& runsDir, const QString& titleId = {});
// The newest build of that title, preferring one whose Target SDK matches the
// build the console ran ("4.00" → 4); any title when `titleId` is empty.
std::optional<Build> pickBuild(const QList<Build>& builds, const QString& titleId, const QString& sdkFw = {});

// ---- the console log ----

struct Module {
    QString path; // "/app0/eboot.bin"
    quint64 start = 0, end = 0;
};
struct FatalBlock {
    bool hasException = false;
    QString excCode; // "0xa0020101" (lower case)
    QString excName; // "PRX_NOT_RESOLVED_FUNCTION"
    bool hasSignal = false;
    int signal = 0;
    QString signalName; // "SIGSEGV"
    QString reason, thread, threadId, pid, proc;
    QList<quint64> backtrace;
    QList<Module> modules; // with their code range
    bool moduleInfoFailed = false;
    QString before;  // the last message of one of Sony's libraries before the block
    QString titleId; // the last game the console started before the block
    quint64 rip = 0; // the crash address (0: not in the log)
};
QList<FatalBlock> fatalBlocks(const QString& text);
// A crash of a game: a module under /app0/ is loaded, or the process is eboot.bin.
bool isGameBlock(const FatalBlock& b);
// The one crash an explanation is about: the first game crash with an
// exception this program knows, else the first game crash.
std::optional<FatalBlock> mainBlock(const QList<FatalBlock>& blocks);
// The game that crashed: `from` is "only" when the log names one game,
// "before" for the last game started before the crash; both empty when the log
// does not say (or `block` is none and the log names several games).
struct CrashTitle {
    QString titleId;
    QString from;
};
CrashTitle crashTitle(const std::optional<FatalBlock>& block, const QStringList& titles);

// A frame of the call stack inside the game's own modules.
struct Frame {
    quint64 addr = 0;
    QString module; // "/app0/eboot.bin"
    QString member; // "eboot.bin": its name in the backport ZIP
    quint64 offset = 0;
};
QList<Frame> gameFrames(const FatalBlock& b, int limit = 24);
// The titles the console started (PPSA / CUSA IDs, in order, each once).
QStringList titles(const QString& text);
// The PPR SDK words of the titles the console started ("04000031"), sorted.
QStringList titleSdks(const QString& text);
// "04000031" → "4.00", "0c400000" → "12.40"; "" when it is not such a word.
QString sdkWordFirmware(const QString& word);

// A text taken from a console log, for a report: without console user ids,
// e-mail and network addresses, account names and folders of a computer. What
// it says about the game stays, a console path ("/app0/...") too.
QString scrub(const QString& text);
// A text of this program (a headline, a warning) without folders of this computer.
QString noFolders(const QString& text);

// A start of a game that the kernel refused ("EXECFAIL").
struct LaunchFailure {
    qint64 error = 0;
    QString pageTable;     // "GPU" or "CPU": the kernel said the game's page table size is too small ("" when not)
    QString pageTableSize; // "0x2000000"
    bool startedLater = false; // a game was started after it and not refused
};
QList<LaunchFailure> launchFailures(const QString& text);
// An assertion of the kernel's memory manager: the console restarts.
struct KernelStop {
    QString where;      // "a53mm_page_table.c:657"
    QString check;
    QString state;      // "A53MM_STATE_PROC_SUSPEND" or ""
    QString suspending; // the game being suspended just before, or ""
    bool resumeHooks = false; // kstuff's [ppr-resume] / [fpkg-resume] lines came before it
};
QList<KernelStop> kernelStops(const QString& text);
// (verdict, advice)
QPair<QString, QString> launchText(const LaunchFailure& f);
QPair<QString, QString> kernelText(const KernelStop& k);

// ---- the explanation ----

// One finding. kind: import, launch, freeze, save, audio, graphics,
// missing-file, kernel, unknown. side: console, unknown. confidence (in the
// cause, not in what happened): high, medium, low, none.
struct Finding {
    QString kind, side, what;
    QStringList evidence;
    QString cause, confidence;
    QStringList missing;
    QString next;
};
// The confidence in words ("low (a possibility, not a finding)"); "" for another value.
QString sureText(const QString& confidence);
// Failures the console's own lines name without a fatal-signal block, most
// telling first: a library or file of the game that could not be opened, a
// save-data error, the audio error 0x80268001.
QList<Finding> logFindings(const QString& text, const QString& firmware = {}, const std::optional<FatalBlock>& block = std::nullopt);

// Whether a missing function (engine.missing_functions entry) is missing on
// that firmware: true, false, or unknown (none; also inside a range whose
// record says that some firmware between its ends has it).
std::optional<bool> missingOn(const QJsonObject& function, const QString& firmware);

struct Candidate {
    QJsonObject function; // the engine's entry
    int score = 0;
    QStringList why;
};
// The build's missing functions ranked for one crash: named by the call stack
// (100), missing on the console's firmware (10), imported by a module on the
// call stack (5). Functions that firmware has are left out.
QList<Candidate> candidates(const QJsonArray& missing, const QString& firmware, const QStringList& crashModules,
                            const QJsonArray& named);

struct Explanation {
    QStringList titles;
    QStringList titleSdks; // as firmware ("4.00")
    QString firmware, model;
    int crashes = 0, otherCrashes = 0;
    bool hasCrash = false;
    QString exception, signal, reason, thread, proc;
    QString before; // the last message of a Sony library before the crash
    bool moduleInfoFailed = false, callerOutsideModules = false;
    bool notResolved = false; // 0xa0020101
    std::optional<Build> build;
    QList<Candidate> candidates;
    QJsonArray named;
    QList<Frame> frames;
    QStringList hints, harmless;
    QString verdict, advice;
    QString crashTitle, crashTitleFrom; // crashTitle(), only with a crash
    // A build record was given, but it is of another game than the one that
    // crashed: it was not used (`build` is none).
    bool buildMismatch = false;
    QString mismatchBuild, mismatchCrash;
    bool buildBound = true;    // the log ties the build record to the game that crashed
    int namedOtherCrashes = 0; // calls of `named` left out: from another crash's stack
    QList<LaunchFailure> launchFailures;
    QList<KernelStop> kernelStops;
    Finding first;               // what the verdict is about
    QList<Finding> explanations; // `first`, then every other finding of the log
};
// `identity` and `named` are the worker's result keys (`identity`: firmware
// and model; `named`: the imports the call stack reaches); `build`, when
// given, is used instead of picking one from `builds` (a record of another
// title than the one that crashed is not used at all).
Explanation explain(const QList<LogText>& logs, const QList<Build>& builds, const QJsonObject& identity = {},
                    const QJsonArray& named = {}, const std::optional<Build>& build = std::nullopt);
// The plain lines for the sheet and for a report (no folders, no addresses).
QStringList reportText(const Explanation& ex, int limit = 8);
// The run log's one line: a log without a crash is not said to be a crash that
// was explained.
QString explainedLine(const Explanation& ex);

// The worker job: {"cmd": "explain", "logs": [...], "package": <ZIP or null>}.
QJsonObject explainJob(const QStringList& logs, const QString& package);

} // namespace fw::bp::crash
