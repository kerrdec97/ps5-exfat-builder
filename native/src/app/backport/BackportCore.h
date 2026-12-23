#pragma once

// The parts of the PS5 Backport GUI (0.3.6-test9) that run in its window
// process and therefore run natively here (the engine work runs in the bundled
// worker, see BackportHost.h): game discovery and metadata (game folders and
// game packages), the already-backported check, the applied-backports ledger
// reads, the per-user settings file, the pre-run destination / free-space
// checks, the AMPR / PlayGo variant list and user-library checks, and the
// support-logs ZIP. Rules and texts follow the original (scanner.py, fpkg.py,
// gui.py, ledger.py, settings.py, fakelib_variants.py, support.py).

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <optional>
#include <vector>

namespace fw::bp {

// ---- games ----------------------------------------------------------------------------

struct Game {
    QString path;
    QString key;          // normalised path (case-folded, resolved)
    QString titleId, title, version, sdk, fw;
    QString icon;         // sce_sys/icon0.png when present
    bool alreadyBackported = false;
    QJsonObject appliedRecord; // ledger row when this program applied a backport here
    QStringList notes;
    QString error;
    bool isPackage = false;       // `path` is a game package (.pkg), not a folder
    bool ebootSdkRead = false;    // liftSdkFromEboot() has run: `sdk` is final
    std::optional<bool> ebootPresent; // eboot.bin in the folder, as readGame() saw it
};

QString normKey(const QString& path);

// Folders with a FILE eboot.bin directly inside, up to `depth` levels below
// each root (root = 0); skips system folders, `$…`, and `excludes` subtrees.
// Sorted by lower-case path, duplicates (by normKey) removed. A game package
// (.pkg) in a searched folder, or given as a root itself, is a game of its own;
// add-on, update and PS4 packages found in a folder are left out.
QStringList discoverGames(const QStringList& roots, int depth, const QStringList& excludes,
                          const std::atomic_bool* cancel = nullptr);

// `folder`: a game folder, or a game package (isPackage is then set, and a
// package that cannot be a build source has the reason as its error).
Game readGame(const QString& folder);
// The same with the ledger already read (readLedger()): a scan reads it once,
// not once per game.
Game readGame(const QString& folder, const QJsonArray& ledger);

// "N.NN" with 1 <= N <= 30.
bool plausibleVersion(const QString& v);
// Title/version recovered from a folder name ("PPSA01234 Game Name 01.000.000").
std::pair<QString, QString> nameFromFolder(const QString& name);

// param.json can state a lower SDK than the game's executables are built for,
// and a Target SDK up to what eboot.bin declares is never a raise. Reads
// eboot.bin and, only when its SDK is plausible and its major is higher than
// game.sdk's, sets game.sdk to it, adds a note and returns true. Never lowers
// it. The whole eboot is read: for the moment a chosen Target SDK is above
// game.sdk (sdkCeiling()), on a worker thread, not for every game of a scan.
bool liftSdkFromEboot(Game& game);
// Whether liftSdkFromEboot() can still find a higher SDK: it has not run for
// this game yet, and the folder has an eboot.bin.
bool ebootCanRaise(const Game& game);

// ---- game packages (.pkg, fpkg.py) -------------------------------------------------------
// Only what the window needs: the header, param.json of a package that keeps
// it readable, and where the user's own fpkg-cli is. The engine's worker runs
// fpkg-cli and takes the files out; nothing here does.

struct PackageHeader {
    QString kind = QStringLiteral("unknown"); // fih | lih | ps4 | unknown | unreadable | small
    bool isSigned = false;  // a retail package
    bool plaintext = false; // the plaintext debug marker: param.json can be read
    qint64 size = 0;
    QByteArray digest;      // 32 bytes (fih)
    QString error;          // unreadable: the reason
};
PackageHeader readPackageHeader(const QString& path);
// An existing file with the .pkg suffix (packageProblem() says what it holds).
bool isPackagePath(const QString& path);
// Why the package cannot be a build source, "" when it can. `name` is what the
// sentence calls it (the file name when empty).
QString packageProblem(const QString& path, const QString& name = {});
// param.json of a plaintext package, {} when it cannot be read.
QJsonObject packageParamJson(const QString& path, const std::atomic_bool* cancel = nullptr);
// The user's fpkg-cli: `setting` (the program, its folder or the folder above
// it), then D97_FPKG_CLI and FW_FPKG_CLI, exactly as the worker looks for it.
// "" with the reason in `why`.
QString locateFpkgCli(const QString& setting, QString* why = nullptr);

// Size of what the engine reads: ELF/SELF executables + param.json.
qint64 executableBytes(const QString& folder, const std::atomic_bool* cancel = nullptr);

// ---- ledger (applied_backports.json, written by the worker) -----------------------------

// The states of a record or journal. PS5 Backport GUI 0.3.5 adds
// ROLLBACK_INCOMPLETE (an undo that could not finish) and RESTORING (a restore
// cut off half way); a folder in either still holds backport files.
bool isActiveLedgerState(const QString& state);     // APPLIED or unfinished
bool isUnfinishedLedgerState(const QString& state); // IN_PROGRESS, ROLLBACK_INCOMPLETE, RESTORING

// The "applied" rows that are objects. A missing or damaged file has none. A
// file that is there but cannot be read (tried again for a moment) has none
// either, but that is not "nothing was applied": `problem` then holds the
// sentence for the user (ledger.read_problem), and is empty otherwise.
QJsonArray readLedger(QString* problem = nullptr);
// The newest active record for this folder, {} when none. Its "state" is the
// readable journal's (the journal has the last word); a journal that cannot
// be read keeps the folder flagged by the record; an undo that left none of
// the backport's files (0.3.5: backport_files_left false) does not count. A
// journal that says PREPARING while the folder holds files of its apply reads
// as IN_PROGRESS (0.3.6).
// `checkFiles`: a finished apply counts only while one of its files is still
// in the folder with the bytes it wrote (a folder replaced by a fresh dump is
// not "applied" any more). That hashes files (each once per change), so only a
// worker thread asks for it; readGame() does.
QJsonObject activeLedgerRecord(const QString& gameDir);
QJsonObject activeLedgerRecord(const QString& gameDir, const QJsonArray& ledger, bool checkFiles = false);

// Ledger rows whose apply or restore never finished (an active record and a
// readable journal in an unfinished state, for a game folder that still
// exists) and whose journal has not been written for `quietSeconds`: a
// journal that is still being written belongs to an apply that is running,
// not interrupted. Each row's "state" is the journal's, and "written_by_035"
// says the journal carries keys only PS5 Backport GUI 0.3.5 writes.
inline constexpr int kApplyQuietSeconds = 5 * 60;
std::vector<QJsonObject> unfinishedApplies(int quietSeconds);
// The applies to offer a restore for: unfinishedApplies(kApplyQuietSeconds),
// and nothing at all while a PS5 Backport GUI that this app did not start is
// running (it shares the ledger and may be the one applying).
std::vector<QJsonObject> interruptedApplies();

// ---- settings.json (shared with the standalone program) ---------------------------------

// One saved console. model: "" (not set), "ps5", "slim" or "pro".
struct Console {
    QString name, firmware, model;
    bool operator==(const Console&) const = default;
};
inline constexpr int kMaxConsoles = 12;
inline constexpr int kMaxConsoleName = 40;
// The console as the file keeps it: the firmware as "9.00", the name on one
// line and at most kMaxConsoleName long, an unknown model as not set. None
// when it names no firmware.
std::optional<Console> cleanConsole(const Console& console);
// Each cleaned, none twice, at most kMaxConsoles.
QList<Console> cleanConsoles(const QList<Console>& consoles);
QString consoleModelText(const QString& model); // "PS5 Pro"; "Model not set"
QString consoleLabel(const Console& console);   // "Living room · FW 9.00 · PS5 Pro"

struct Settings {
    QStringList scanRoots;
    QString outputDir;
    QString backupDir;
    int scanDepth = 6;
    // The user's console ("" = not set) and the saved ones.
    QString consoleFw, consoleModel, consoleName;
    QList<Console> consoles;
    // Game packages (.pkg): the user's own fpkg-cli, and whether an
    // installable update package is made as well.
    QString fpkgCli;
    bool updatePkg = false;
};
// What loadSettings() found: no file (defaults), a readable file, a file that
// is there but cannot be read right now (in use, its drive does not answer;
// tried again for a moment), or a file that is not a JSON object (cut short,
// not JSON). An unreadable file is never replaced; a damaged one is kept as
// settings.json.damaged-<time> by the next save.
enum class SettingsFile { Missing, Ok, Unreadable, Damaged };
// Each key is checked on its own: a value of the wrong type is that key's
// default, a number out of range is brought into it.
Settings loadSettings(SettingsFile* state = nullptr, QString* error = nullptr);
// What to tell the user about `state` and loadSettings()'s `error`: "" for a
// file that is missing or was read.
QString settingsProblem(SettingsFile state, const QString& error);

enum SettingsKey {
    ScanRootsKey = 1,
    OutputDirKey = 2,
    BackupDirKey = 4,
    ScanDepthKey = 8,
    ConsoleKey = 16,  // console_fw, console_model, console_name, consoles
    PackagesKey = 32, // fpkg_cli, update_pkg
    AllSettingsKeys = 63
};
// Re-reads settings.json and changes only `keys` (SettingsKey flags) in it;
// every other key, known or not, keeps its value as the file spells it, and
// the file is written in the standalone program's own form. Folders are written
// with native separators, as that program writes them. When there is no file to
// change (missing, or damaged and set aside) every key is written from `s`. An
// Unreadable file is never replaced: false, with the reason in `error`.
bool saveSettings(const Settings& s, int keys, QString* error = nullptr);
bool saveSettings(const Settings& s); // every key
// Cleaned, with native separators (empty stays empty).
QString nativeFolder(const QString& path);

// ---- preflight (gui.App._preflight) -----------------------------------------------------

struct Preflight {
    QStringList errors;
    QStringList warnings;
};
// `gameDirs`: game folders and game packages (a package counts 1 GiB of
// executables; with one, `fpkgCli`, the setting, must lead to fpkg-cli).
Preflight preflight(const QString& outputDir, const QString& backupDir, const QStringList& gameDirs,
                    const std::atomic_bool* cancel = nullptr, const QString& fpkgCli = {});
// Tests only: the free bytes preflight() sees for a folder (an empty function restores the real probe).
void setFreeSpaceProbeForTests(std::function<qint64(const QString&)> probe);

// What preflight() asks of the output and the backup folder for games whose
// executables hold `executableBytes` (0.3.5 rules: output 2.2x + 50 MB,
// backup 1.6x + 20 MB). On one drive the two are checked together as well.
struct SpaceNeed {
    qint64 output = 0, backup = 0;
};
SpaceNeed spaceNeed(qint64 executableBytes);

// The highest Target SDK a game with its own SDK `gameSdk` ("7.00") can be
// built for, when `target` is above it; nullopt when the build is allowed or
// the game's SDK is not known (the worker's own refusal rule, said before the
// run). Target SDK 4 is always allowed. `allowRaise` (the Backport tab's
// "Allow a Target SDK above a game's own SDK", engine 0.3.5-test6 and later,
// the worker's `allow_sdk_raise`) lifts the rule: every target is allowed.
std::optional<int> sdkCeiling(const QString& gameSdk, int target, bool allowRaise = false);

// ---- AMPR / PlayGo ----------------------------------------------------------------------

struct Variant {
    QString id, kind, label, provenance, source, licence;
    qint64 size = 0;
    QString sha256;
};
const std::vector<Variant>& variants(); // manifest order
QString shortLabel(const QString& choiceLabel, bool userFile, const QString& sha8);

struct UserLibrary {
    bool ok = false;
    QString error;   // user-facing refusal
    QString label;   // "your file x.sprx (1234abcd)" or the bundled label
    QString sha8;
};
// kind: "ampr" | "playgo"
UserLibrary checkUserLibrary(const QString& path, const QString& kind);

// ---- support logs ZIP (support.make_zip) ------------------------------------------------

// What the ZIP is made from.
struct SupportRequest {
    QString note;
    QString engineRevision;
    QStringList hostLogFiles;     // this app's own logs (host/ in the ZIP)
    QString outputDir, backupDir; // their drives are described in SYSTEM.json
    QJsonObject extra;            // more facts for SYSTEM.json
    QString destDir;              // empty: the Desktop, else the home folder
};
// One file of the ZIP.
struct SupportItem {
    QString name;        // its path in the ZIP
    qint64 size = 0;     // as it is on disk (redacting changes it a little)
    bool raw = false;    // not text: added as it is, nothing in it is replaced
    QString description; // one plain line (English, as contents.txt)
};
// What makeSupportZip() would write now, contents.txt first. Writes nothing;
// for a worker thread (it looks at every log file).
std::vector<SupportItem> supportPreview(const SupportRequest& request);
// The question put before the ZIP is written: how much it will hold, what is
// replaced in it and which files go in as they are.
QString supportPreviewText(const std::vector<SupportItem>& items);
// Writes PS5BackportGUI_logs_YYYYmmdd_HHMMSS.zip (a free name: "… (2).zip").
// Returns the path or an error message (prefixed "!").
QString makeSupportZip(const SupportRequest& request);
QString makeSupportZip(const QString& note, const QString& engineRevision, const QStringList& hostLogFiles);
// Text (UTF-8) as it may be posted publicly: the home folder as ~, other
// accounts' folders, network shares, network addresses and MAC addresses as a
// word in angle brackets. `home`: empty for this user's.
QByteArray redactSupportText(const QByteArray& data, const QString& home = {});
// The same for the bytes of a file, UTF-16 text included.
QByteArray redactSupportFile(const QByteArray& data, const QString& home = {});

// ---- activity log file -------------------------------------------------------------------

void appendAppLog(const QString& level, const QString& message);

} // namespace fw::bp
