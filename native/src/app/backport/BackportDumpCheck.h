#pragma once

// The dump check (PS5 Backport GUI 0.3.6-test9, dumpcheck.py): what a game
// folder's own files say, before a build is tried. Many reports were not
// program faults but dumps no build can be made from, found minutes into a
// build or only on the console: files still encrypted, a dump another tool
// had already backported, files missing or cut short by an interrupted copy.
// The engine refuses or notes each of these during a build; this finds the
// same things first, in seconds, and says what to do.
//
// It reads the first 64 KiB of each executable, its program headers, a few
// bytes of its parameter block and (for an eboot.bin up to 64 MiB) the eboot
// itself. No engine, nothing written, nothing changed. It blocks while it
// reads: never call check() on the UI thread.
//
// Levels. "STOP": the build would be refused, or its result cannot start on a
// console. "WARN": the build is made, but the dump is not as the console had
// it. "INFO": something the build deals with by itself. What could not be
// judged (Finding::judged false) is said, never passed over: the verdict is
// then "INCOMPLETE" instead of "a build can be made".
//
// What it cannot see: a file that is complete and readable but has wrong
// content, and code another tool changed inside an executable.
//
// The texts are the original's and stay English (they are meant to be pasted
// into a GitHub report); file names are inside the game folder only.

#include <QString>
#include <QStringList>

#include <atomic>
#include <optional>
#include <vector>

namespace fw::bp::dumpcheck {

struct Finding {
    QString level; // "STOP", "WARN", "INFO"
    QString code;  // "CUT_OFF", "NO_EBOOT", ...
    QString text;
    QStringList files;  // relative to the game folder, sorted
    bool judged = true; // false: this check could not tell, the build's own checks decide
};

struct Report {
    QString verdict; // "STOP", "INCOMPLETE", "WARN", "OK"; empty when the check was cancelled
    QString summary; // one sentence for the list, the log and the top of the report
    std::vector<Finding> findings;
    int executables = 0;    // executable files read
    QString ebootSdk;       // the SDK eboot.bin declares ("9.00"), empty when not read
    QStringList unreadable; // files and folders ("name/") that could not be opened
    bool cancelled = false; // nothing is judged: findings, verdict and summary are empty
};

// A proven title package's own original game files. A file that is shorter
// than its header says is no damaged copy when it is byte for byte one of
// them: the package everybody has holds it that way, and copying it again
// cannot give another file.
struct KnownFile {
    QString rel; // in the game folder, '/' separators; compared without letter case
    qint64 size = 0;
    QString sha256; // lower-case hex
};
struct KnownPackage {
    QString name; // "Call of Duty 01.113.000"
    std::vector<KnownFile> files;
};
// The packages the engine has a recipe for (title_recipes/ in the engine).
const std::vector<KnownPackage>& knownPackages();

// The report for one game folder. `paramSdk` is the SDK param.json declares
// (Game::sdk), compared with eboot.bin's; `ownBackport` says that the scan
// found this program's backport libraries in fakelib/ (Game::alreadyBackported).
Report check(const QString& folder, const QString& paramSdk, bool ownBackport, const std::atomic_bool* cancel = nullptr);
// The same with another list of known packages (tests).
Report check(const QString& folder, const QString& paramSdk, bool ownBackport, const std::atomic_bool* cancel,
             const std::vector<KnownPackage>& known);

// True when no build can be made from the folder (verdict STOP).
bool stops(const Report& report);
// A few words for a game's row when a build cannot be made ("Incomplete
// dump"), else empty. English and marked for translation, like every row
// status: fw::i18n::translate() it where it is shown.
QString pill(const Report& report);
// Every reason a build cannot be made, as one text; empty when there is none.
QString stopText(const Report& report);
// The report as text lines (the window, the copy button, the log).
QStringList reportLines(const Report& report, const QString& title);

// ---- one file (used by check(), open to the tests) --------------------------------------

struct FileState {
    qint64 size = 0;
    // "elf" / "self" (a PS5 executable, plain or in a signed container),
    // "empty" (0 bytes), "zero" (starts with zero bytes only), "other",
    // "unreadable" (error: why).
    QString kind = QStringLiteral("unreadable");
    // The container marks a data block so. A mark only: the engine converts a
    // file whose blocks are marked but plain, so the content decides.
    bool encrypted = false, compressed = false;
    // The size the file's own header needs when the file is shorter (a copy
    // that was cut off), in decimal digits, and the part that is missing.
    // Text, because a damaged header can add up to more than 64 bits.
    QString need, what;
    // The PS5 parameter block: "ok", "bad" (other bytes are there: still
    // encrypted, or damaged), "none" (game data in an executable format),
    // "unknown" (it could not be located).
    QString param = QStringLiteral("unknown");
    QString sdk; // the SDK the parameter block declares, empty when not read
    // The engine's test for "a PS5 module" on the first 64 KiB: nullopt when
    // the program headers cannot be read.
    std::optional<bool> moduleInfo;
    QString error; // "PermissionError", ... (the original's names)
};
FileState inspectFile(const QString& path);

} // namespace fw::bp::dumpcheck
