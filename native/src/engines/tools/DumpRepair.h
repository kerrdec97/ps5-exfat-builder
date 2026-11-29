#pragma once

// Dump repair (GitHub #26): what "Repair…" in a dump check's result does,
// planned from the check's details (DumpCheckResult::toJson()), and the one
// step of it that runs in this module: the junk and leftovers the check
// found are moved to the system's trash (job tools.dump.tidy).
//
// The other steps run in the Backport tab with the bundled PS5 Backport
// engine, as a user would run them there: restore the originals from the
// app's own backup (the engine's "restore" job, when the PS5 Backport ledger
// has a backup of this game folder), then backport for the console's
// firmware (its "backport" job, applied to the game folder). This file only
// decides whether they are wanted and with which Target SDK.
//
// Nothing is deleted. Junk goes to the Recycle Bin / Trash through
// QFile::moveToTrash, which never deletes outright (on Windows Qt stops the
// shell operation when an item would be deleted rather than recycled); what
// cannot be moved stays where it is and is listed. A dump whose own files are
// missing or damaged (eboot.bin, param.json, encrypted or cut-short
// executables) is not backported: those files have to come again from the
// original dump, and the plan names them.

#include "core/Cancellation.h"
#include "core/Log.h"
#include "core/Progress.h"
#include "core/Result.h"

#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

#include <functional>
#include <vector>

namespace fw::tools {

// The Target SDKs the Backport tab offers: an SDK N build loads on firmware N.00 and later.
inline constexpr int kRepairMinSdk = 4;
inline constexpr int kRepairMaxSdk = 13;

// What the app knows of the game folder besides the check.
struct RepairContext {
    // The folder that holds the APPLY_JOURNAL.json of the game folder's
    // active PS5 Backport ledger record (the backup run a restore takes);
    // "" when the app holds no backup of this folder's originals.
    QString backupRun;
    QString ledgerState;  // that record's state (APPLIED, IN_PROGRESS, ROLLBACK_INCOMPLETE, RESTORING) or ""
    int firmware = kRepairMinSdk; // the console's firmware, its major number (4 = 4.xx)
    bool backport = true; // the user wants the backport step
};

// Something the repair does not do.
struct RepairIssue {
    QString code;      // the check's finding code, or "backport-no-backup"
    QString path;      // relative to the checked folder; "" = the dump as a whole
    QString message;   // English, as the check wrote it
    qint64 count = 1;  // how many the check counted with this code (it may list fewer)
    bool blocking = false; // the dump is not backported while this is so
    QJsonObject toJson() const;
    static RepairIssue fromJson(const QJsonObject& o);
};

struct DumpRepairPlan {
    QString folder;     // the checked folder (absolute, '/' separators)
    QString gameFolder; // the game in it (absolute); the folder itself unless the check found the game below it
    QString title;      // the game's title, else its title ID, else the folder's name
    bool ps5 = false;
    bool severalGames = false; // the folder holds several games: nothing is planned

    // 1. Junk and leftovers to the trash (relative to `folder`).
    QStringList junk;
    qint64 junkCount = 0;      // as the check counted them
    bool junkComplete = true;  // false: the check kept fewer paths than it counted; the rest stays

    // 2. Backport state.
    bool restore = false;      // restore the originals from `backupRun` first
    QString backupRun;
    bool backport = false;     // then backport, applied to the game folder
    int firmware = kRepairMinSdk;
    int targetSdk = kRepairMinSdk;
    QString gameSdk, requiredFirmware; // from param.json, "" when not known
    QString backportNote;      // English: why there is no backport step ("" when there is one)

    // 3. What cannot be repaired here.
    std::vector<RepairIssue> needsCopy; // files to take again from the original dump
    std::vector<RepairIssue> byHand;    // names and folders to put right by hand

    bool blocked() const;      // a blocking issue: no backport
    bool hasWork() const { return !junk.isEmpty() || restore || backport; }
    QJsonObject toJson() const;
    static DumpRepairPlan fromJson(const QJsonObject& o);
};

// Plans the repair of the dump `checkDetails` describes (tools.dump.check
// details). Reads no file.
DumpRepairPlan planDumpRepair(const QJsonObject& checkDetails, const RepairContext& context);

// The Target SDK for a console on `firmware`.xx and a game built with SDK
// `gameSdk` ("9.00", "" when not known): the highest one that loads on that
// firmware and that the game allows (a build is never made for an SDK above
// the game's own), never below 4.
int repairTargetSdk(int firmware, const QString& gameSdk);
// True when a game that needs firmware `required` ("7.20") runs as it is on
// a console on `firmware`.xx (which may be `firmware`.00). False when
// `required` is not known.
bool runsOnFirmware(const QString& required, int firmware);

// ---- the tidy step (tools.dump.tidy) -------------------------------------------------

// Moves one file or folder to the trash. Returns false, with the reason in
// `error`, when it stays where it is.
using TrashFunction = std::function<bool(const QString& absolutePath, QString* error)>;
// Tests only: replaces QFile::moveToTrash (an empty function restores it).
void setTrashFunctionForTests(TrashFunction fn);

struct TidyResult {
    QStringList moved;                       // relative paths now in the trash
    QList<QPair<QString, QString>> left;     // could not be moved: (path, why)
    QList<QPair<QString, QString>> skipped;  // not touched: (path, why): gone, no longer junk, not inside the folder
    QJsonObject toJson() const;              // {moved: [], left: [{path, why}], skipped: [{path, why}]}
};

// Moves each of `paths` (relative to `folder`) to the trash, one at a time.
// An entry is touched only when it is still there, lies inside `folder`
// without passing through a link or junction, is not one itself, and its
// name is still a junk name (isJunkFileName / isJunkFolderName): anything
// else is skipped. Every move, refusal and skip goes to `log`. Cancelling
// stops before the next entry (what was moved stays in the trash).
Result<TidyResult> moveJunkToTrash(const QString& folder, const QStringList& paths, const CancellationToken& token,
                                   ProgressReporter* progress, const Log& log);

} // namespace fw::tools
