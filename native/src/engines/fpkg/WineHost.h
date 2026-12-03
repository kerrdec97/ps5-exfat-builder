#pragma once

// Running Sony's Windows publisher (prospero-pub-cmd.exe, prospero-dds2png.exe)
// through Wine on Linux and macOS.
//
// A tool is run through Wine when it is a Windows program (its file starts
// with "MZ") and the app does not run on Windows; anything else is started
// directly, as before. Wine is looked for in this order: the
// fpkg.wineExecutable setting, the FW_WINE environment variable, a Wine
// bundled beside the toolkit (PSVIETHOA FPKG Builder's .app keeps one in
// Contents/Resources/wine) or beside this app, on a Mac the copy the app
// downloaded (WineDownload.h; only once it is complete), the usual install
// locations, then wine / wine64 on PATH. Nothing is downloaded here: a Mac
// without Wine is offered the download (WineHost::downloadOffered).
//
// Every run uses the app's own prefix (<local data>/wine-prefix, never
// ~/.wine), created once with "wine wineboot.exe --init" (one at a time; it
// is ready when system.reg exists), with WINEDEBUG=-all and
// WINEDLLOVERRIDES="mscoree,mshtml=;winemenubuilder.exe=d" (no Mono or Gecko
// installer, no menu entries). Every absolute path handed to the tool (its
// arguments, TEMP/TMP, the GP5 project's src_path values) is in Wine's Z:
// drive form. A cancelled run ends the prefix's wineserver ("wineserver -k")
// when no other run of this app uses the prefix. On Apple Silicon Wine needs
// Rosetta 2.
//
// The code is the same on every system (the tests run it on Windows too);
// only defaultSystemWineCandidates(), rosettaMissing() and whether a tool
// needs Wine (needsWine()) depend on the platform.

#include "core/Cancellation.h"
#include "core/Log.h"
#include "core/ProcessRunner.h"
#include "core/Result.h"

#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

#include <optional>

namespace fw::fpkg {

inline const QString kWineEnvVar = QStringLiteral("FW_WINE");
inline const QString kWineDllOverrides = QStringLiteral("mscoree,mshtml=;winemenubuilder.exe=d");
inline const QString kRosettaRuntime = QStringLiteral("/Library/Apple/usr/libexec/oah/libRosettaRuntime");

// "/home/a b/x" -> "Z:\home\a b\x". The path is cleaned ("..", "//") but
// symbolic links are kept as they are: Wine follows them itself. A path that
// is not an absolute POSIX path is returned unchanged.
QString toWinePath(const QString& posixPath);
// "Z:\home\a b\x" -> "/home/a b/x"; other paths unchanged.
QString fromWinePath(const QString& winePath);

// The file starts with the DOS header of a Windows program ("MZ").
bool isWindowsProgram(const QString& path);
// Whether `program` is run through Wine here: never on Windows; elsewhere
// when it is a Windows program.
bool needsWine(const QString& program);

struct WineSearch {
    QString configured; // fpkg.wineExecutable: the program, its bin folder, a Wine folder or a Wine .app
    QString envValue;   // FW_WINE
    QStringList bundled; // bundledWineCandidates()
    QStringList downloaded; // the app's own download (macOS: downloadedWineProgram(), once complete)
    QStringList system;  // defaultSystemWineCandidates()
    QStringList pathNames{QStringLiteral("wine"), QStringLiteral("wine64")};
    QStringList pathDirs; // where pathNames are looked for; empty = PATH
    // When none is found: offer the download (macOS) rather than an install.
    bool downloadOffered = false;
};

// wine/bin/wine in the toolkit folder and up to four folders above it (a
// PSVIETHOA .app: Contents/Resources/sony-sdk/toolchain -> Contents/Resources/wine),
// then beside this app (<resources>/wine/bin/wine).
QStringList bundledWineCandidates(const QString& toolBinDir);
// The usual install locations of this system (empty on Windows).
QStringList defaultSystemWineCandidates();
// Tests: another list (empty: as if no Wine were installed). nullopt: the system's.
void setSystemWineCandidatesForTests(const std::optional<QStringList>& candidates);
// The files tried for a configured path, in order.
QStringList wineCandidatesFor(const QString& configured);

struct WineHost {
    QString wine;       // absolute path of the wine program ("" = not found)
    QString wineserver; // next to wine, else on PATH ("" = not found)
    QString prefix;     // WINEPREFIX
    QString foundBy;    // "setting" | "FW_WINE" | "bundled" | "downloaded" | "system" | "PATH"
    QStringList problems;      // English (a job's error text)
    QStringList shownProblems; // the interface language (Settings > Tools)
    bool rosettaMissing = false;
    // None was found and this system downloads one (tools.wine.download).
    bool downloadOffered = false;
    bool ok() const { return !wine.isEmpty() && problems.isEmpty(); }
};

// <Paths local data>/wine-prefix.
QString defaultWinePrefix();
WineHost locateWine(const WineSearch& search, const QString& prefix = defaultWinePrefix());
// The search for a tool in `toolBinDir` with the setting's value and FW_WINE
// (and, where winePolicy() is Download, the downloaded copy and the offer).
WineHost locateWineFor(const QString& toolBinDir, const QString& configured);

// Apple Silicon without Rosetta 2 (macOS only; false elsewhere).
bool rosettaMissing();

bool winePrefixReady(const QString& prefix); // <prefix>/system.reg exists

// `base` with WINEPREFIX, WINEDEBUG=-all and WINEDLLOVERRIDES set.
QProcessEnvironment wineEnvironment(const QProcessEnvironment& base, const QString& prefix);

// Turns a run of `program args` into `wine program args`: every argument
// that is an absolute POSIX path, and TEMP / TMP, become Z: paths; the
// program itself is handed to wine as its POSIX path.
void wrapForWine(ProcessSpec& spec, const WineHost& host);

// Creates the prefix when it is not ready (wine wineboot.exe --init, then
// wineserver -w), one at a time in this process; the other callers wait.
// `timeoutMs` bounds the whole step.
Status ensureWinePrefix(const WineHost& host, const CancellationToken& token, const Log& log, int timeoutMs = 300000);

// How many runs of this app use `prefix` now (WineRunScope).
int activeWineRuns(const QString& prefix);
class WineRunScope {
public:
    explicit WineRunScope(QString prefix);
    ~WineRunScope();
    WineRunScope(const WineRunScope&) = delete;
    WineRunScope& operator=(const WineRunScope&) = delete;

private:
    QString m_prefix;
};

// "wineserver -k" with the host's prefix, unless another run of this app
// still uses it. Returns true when it was run.
bool stopWineServerIfIdle(const WineHost& host, const Log& log);

// "wine: ..." lines of Wine itself that mean the program did not run (not the
// notices about a prefix being created or updated).
bool isWineFailureLine(const QString& line);

} // namespace fw::fpkg
