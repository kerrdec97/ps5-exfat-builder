#pragma once

// Host side of the bundled PS5 Backport engine (the owner's PS5 Backport GUI,
// run as `<engine> --worker job.json`). Which release is bundled is chosen in
// cmake/BackportEngine.cmake: the 0.3.6-test9 testing build by default (it has
// Windows, Linux and macOS builds of the same engine), or 0.3.5-test8, test7
// or test5 (the same platforms); on Windows also 0.3.5-test4 or 0.3.4 with
// -DFW_BACKPORT_ENGINE_VERSION=<version>.
//
// The Backport page replaces that program's window; every build, rebuild,
// switch and restore runs in the owner's worker exactly as in the original
// program, so results are identical. This file is the protocol driver:
//
//  * job file in <DATA_DIR>\jobs, written UTF-8 without BOM, deleted after;
//  * cwd = DATA_DIR, every PYTHON* variable removed, CREATE_NO_WINDOW on
//    Windows; on Linux and macOS the worker leads a session (and process group)
//    of its own, as the standalone program starts its workers;
//  * stdout: one JSON object per line; `progress`, `result` and (0.3.6)
//    `question` are used, anything else (non-JSON, unknown events) is ignored;
//  * a `question` (sent only when the job asked for it, for example
//    ask_import_risk) waits for one line on stdin: "answer build", "answer
//    skip" or "answer cancel". Nobody to answer means "cancel": the worker
//    never waits forever;
//  * stdin stays open for the worker's whole life (EOF means cancel);
//    cancel = "cancel\n", then after 1.5 s the process TREE is killed (Windows:
//    taskkill /T /F; Linux and macOS: SIGTERM to the worker's process group,
//    SIGKILL 2 s later to what is left of it), but
//    only while the last progress phase is "engine" (export and apply finish
//    or roll back their current step themselves; a restore is never killed);
//  * stderr is drained continuously (last 200 lines kept);
//  * no result line: CANCELLED when cancel was asked during the engine stage,
//    FAILED "stopped during <phase>" when it was asked later (files may have
//    been written), otherwise FAILED "The backport worker stopped
//    unexpectedly"; the last two carry the stderr tail.
//
// Per-user folders are the original program's (so a backport applied by the
// standalone PS5 Backport GUI is recognised here and vice versa):
//   CONFIG_DIR (settings.json, applied_backports.json)
//     Windows %APPDATA%\Deckerr97BackportGuiBeta
//     Linux   $XDG_CONFIG_HOME/Deckerr97BackportGuiBeta (~/.config/...)
//     macOS   ~/Library/Application Support/Deckerr97BackportGuiBeta
//   DATA_DIR (logs, logs/runs, jobs)
//     Windows %LOCALAPPDATA%\Deckerr97BackportGuiBeta
//     Linux   $XDG_DATA_HOME/Deckerr97BackportGuiBeta (~/.local/share/...)
//     macOS   ~/Library/Application Support/Deckerr97BackportGuiBeta (one folder)
// (an XDG variable counts only when it is an absolute path, as in the engine).
// D97BETA_CONFIG_DIR / D97BETA_DATA_DIR override them, as in the original.

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <functional>

namespace fw::bp {

// One source for the engine version: cmake/BackportEngine.cmake
// (FW_BACKPORT_ENGINE_VERSION; the fallbacks are its default).
#ifndef FW_BACKPORT_ENGINE_VERSION_STR
#define FW_BACKPORT_ENGINE_VERSION_STR "0.3.6-test9"
#endif
#ifndef FW_BACKPORT_ENGINE_REVISION_STR
#define FW_BACKPORT_ENGINE_REVISION_STR "3e08eda5-29ef078fd3"
#endif
#ifndef FW_BACKPORT_ENGINE_TESTING
#define FW_BACKPORT_ENGINE_TESTING 1
#endif
inline constexpr const char* kEngineVersion = FW_BACKPORT_ENGINE_VERSION_STR;
// The engine revision the pinned exe reports in its selftest.
inline constexpr const char* kEngineRevision = FW_BACKPORT_ENGINE_REVISION_STR;
// True when the bundled engine is a testing build, not a regular release.
inline constexpr bool kEngineIsTestingBuild = FW_BACKPORT_ENGINE_TESTING != 0;
// The engine program as bundled (cmake/BackportEngine.cmake): the release's
// exe renamed on Windows; the program inside the unpacked PyInstaller folder
// on Linux and inside the unpacked .app on macOS.
#if defined(Q_OS_WIN)
inline constexpr const char* kEngineExeName = "PS5BackportGUI.exe";
inline constexpr const char* kEngineBundlePath = "PS5BackportGUI.exe";
#elif defined(Q_OS_MACOS)
inline constexpr const char* kEngineExeName = "Deckerr97BackportGuiBeta";
inline constexpr const char* kEngineBundlePath = "Deckerr97BackportGuiBeta.app/Contents/MacOS/Deckerr97BackportGuiBeta";
#else
inline constexpr const char* kEngineExeName = "Deckerr97BackportGuiBeta";
inline constexpr const char* kEngineBundlePath = "Deckerr97BackportGuiBeta/Deckerr97BackportGuiBeta";
#endif
// "engines/backport/<kEngineBundlePath>", below Paths::resourceDir().
QString engineRelativePath();
inline constexpr const char* kIssuesUrl = "https://github.com/kerrdec97/PS5-Backport-GUI/issues/new";

struct Folders {
    QString configDir;   // settings.json, applied_backports.json
    QString dataDir;     // worker cwd
    QString jobsDir;
    QString logDir;      // app_YYYYMMDD.log
    QString runsDir;     // worker run logs
    QString settingsPath;
    QString ledgerPath;
};
Folders folders();
bool ensureFolders(QString* error = nullptr);

// Where the engine keeps its unpacked copy (for the working-space check):
// %LOCALAPPDATA%\D97B, or %SystemDrive%\D97B while Windows long paths are off;
// $XDG_DATA_HOME/D97B (~/.local/share/D97B) on Linux; ~/Library/Application
// Support/D97B on macOS. D97BETA_ENGINE_HOME overrides it.
QString engineHome();

// The bundled engine executable. Order: FW_BACKPORT_ENGINE (env), then
// <Paths::resourceDir()>/<engineRelativePath()> (the program folder, or
// Contents/Resources inside a macOS bundle), then the same under its parent
// folders (developer builds). Empty when not found.
QString engineExecutable();

// Removes every PYTHON* variable (the engine must not see a local Python).
QProcessEnvironment workerEnvironment();

// True while a PS5 Backport GUI process runs that is not a worker of this app
// (the standalone program, which shares the settings and the ledger). The
// process list: Toolhelp on Windows, /proc on Linux, libproc on macOS.
bool foreignEngineRunning();
// Its two parts, for tests. A program name that is the engine's: Windows
// PS5BackportGUI*.exe; Linux and macOS Deckerr97BackportGuiBeta (also cut to
// the kernel's 15 or 16 characters) or PS5BackportGUI* (the AppImage).
bool isEngineProcessName(const QString& name);
// True when one of `engines` is not a descendant of `self` (at most 8
// generations up through `parentOf`).
bool anyForeignEngine(const QHash<quint32, quint32>& parentOf, const QList<quint32>& engines, quint32 self);

// Whether a process with this id exists (one of another account counts).
bool processAlive(qint64 pid);

// On Linux and macOS: how long after SIGTERM to the worker's process group
// what is left of it gets SIGKILL.
inline constexpr int kKillGraceMs = 2000;
// Tests only: replaces the process-list check (an empty function restores it).
void setForeignEngineCheckForTests(std::function<bool()> check);

// One worker process (one job). Not reusable: create one per job.
class Worker : public QObject {
    Q_OBJECT
public:
    explicit Worker(QObject* parent = nullptr);
    ~Worker() override;

    // Starts `job`. On failure emits nothing and returns false with `error`.
    bool start(const QJsonObject& job, QString* error);
    void cancel();               // idempotent; restores ignore the kill rule
    // Answers the open question: "build", "skip" or "cancel" (any other word
    // is "cancel"). Does nothing when no question is open.
    void answer(const QString& word);
    bool hasOpenQuestion() const { return m_question; }
    bool isRunning() const;
    QString phase() const { return m_phase; }
    QString command() const { return m_cmd; }
    qint64 elapsedMs() const { return m_clock.isValid() ? m_clock.elapsed() : 0; }

signals:
    void progress(const QJsonObject& event); // {stage, label, detail, pct, phase}
    // {kind, title, summary, ...}: the worker waits until answer() is called.
    void question(const QJsonObject& event);
    void finished(const QJsonObject& result); // always exactly once after a successful start()

private:
    void onStdout();
    void onStderr();
    void onFinished();
    void handleLine(const QByteArray& line);
    void killTree();
    bool killable() const;

    QProcess* m_proc = nullptr;
    QByteArray m_outBuf, m_errBuf;
    QStringList m_errTail;
    QJsonObject m_result;
    bool m_haveResult = false;
    bool m_cancelled = false;
    bool m_done = false;
    bool m_question = false; // the worker waits for answer()
    QString m_phase; // the last progress phase; empty until the worker reports one
    QString m_cmd;
    QString m_jobPath;
    QElapsedTimer m_clock;
};

// The engine's `selftest` job: revision, engine root, module checks.
struct EngineInfo {
    bool ok = false;
    QString revision;     // "3e08eda5-914d90065d"
    QString engineRoot;
    QString error;        // user-facing
};

} // namespace fw::bp
