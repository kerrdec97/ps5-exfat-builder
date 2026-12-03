#pragma once

// Explain a console crash (PS5 Backport GUI 0.3.5-test8, More tools and a
// game's menu): the part that runs in that program's window and therefore
// runs natively here. The engine's worker job `explain` adds what only the
// engine can read: the console's firmware and model from the log (its klog
// reader), and, with the backport ZIP the console ran, the imports the game's
// call stack reaches (its ELF reader). Everything else is read here:
//
//  * the console log: a kernel log text file, or a ZIP that holds one (the
//    Log Sender's PS5_logs_*.zip, this app's crash-dump capture ZIP);
//  * the console's fatal-signal blocks ("# A user thread receives a fatal
//    signal" and the "#"-lines after it: exception, signal, thread, call
//    stack, loaded modules);
//  * the engine's record of the build (a run's result.json, a
//    BACKPORT_MANIFEST.json or an Export logs ZIP): its list of system
//    functions without a replacement on some firmware;
//  * the explanation: the exception in plain words, the console's firmware and
//    model, and for PRX_NOT_RESOLVED_FUNCTION (0xa0020101) the function the
//    call stack names, or the build's missing functions ranked by firmware
//    and calling module.
//
// Offline and read-only: nothing is sent anywhere and no file is changed. The
// report text is English (it is meant to be pasted into a GitHub report) and
// never holds a path, a console address or a user name.

#include "core/Result.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>

namespace fw::bp::crash {

// A console log that was read: the file's name (a ZIP member as
// "<zip>:<member>"; never a folder) and its text (NULs dropped, CRLF as LF).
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
};
// A backport result (the worker's result, a result.json, a manifest) as a
// build record; none when it has no engine.missing_functions list.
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
};
QList<FatalBlock> fatalBlocks(const QString& text);
// A crash of a game: a module under /app0/ is loaded, or the process is eboot.bin.
bool isGameBlock(const FatalBlock& b);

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

// ---- the explanation ----

// Whether a missing function (engine.missing_functions entry) is missing on
// that firmware: true, false, or unknown (none).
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
    bool moduleInfoFailed = false, callerOutsideModules = false;
    bool notResolved = false; // 0xa0020101
    std::optional<Build> build;
    QList<Candidate> candidates;
    QJsonArray named;
    QList<Frame> frames;
    QStringList hints, harmless;
    QString verdict, advice;
};
// `identity` and `named` are the worker's result keys (`identity`: firmware
// and model; `named`: the imports the call stack reaches); `build`, when
// given, is used instead of picking one from `builds`.
Explanation explain(const QList<LogText>& logs, const QList<Build>& builds, const QJsonObject& identity = {},
                    const QJsonArray& named = {}, const std::optional<Build>& build = std::nullopt);
// The plain lines for the sheet and for a report (no paths, no addresses).
QStringList reportText(const Explanation& ex, int limit = 8);

// The worker job: {"cmd": "explain", "logs": [...], "package": <ZIP or null>}.
QJsonObject explainJob(const QStringList& logs, const QString& package);

} // namespace fw::bp::crash
