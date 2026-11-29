#pragma once

// The dump repair of GitHub #26 as the app runs it (the plan and the tidy
// step are engines/tools/DumpRepair.h):
//
//   Library › Check dump › Repair…   DumpRepairSheet: one confirmation that
//                                    lists what will happen; nothing in the
//                                    dump changes before it
//   1. junk     LibraryPage          tools.dump.tidy: the junk the check
//                                    found to the Recycle Bin / Trash
//   2. restore  BackportPage         the engine's "restore" job, from the
//      backport                      app's backup; then its "backport" job
//                                    for the chosen firmware, applied to the
//                                    game folder (navigation argument "repair")
//   3. check    LibraryPage          tools.dump.check again with the repair's
//                                    account; its result opens by itself, with
//                                    Build image… one click away
//
// A step that fails or is cancelled ends the repair there: the dump stays as
// the last finished step left it. After a cancel nothing else runs; after a
// failure the dump is checked again so the result says what is left.
//
// The account travels from step to step as JSON:
//   {plan: DumpRepairPlan JSON, options: {proFix, proBuild, offline},
//    checkFolder: the folder as the Library checked it (the check again uses it),
//    steps: [{step: junk|restore|backport|start, status: done|partial|failed|cancelled,
//             text (English), tr (the English source text), args: []}]}

#include "core/Result.h"
#include "engines/tools/DumpRepair.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace fw {
class AppContext;
}

namespace fw::repair {

// `checkFolder`: the folder as the Library checked it ("" = the plan's).
QJsonObject newState(const tools::DumpRepairPlan& plan, const QJsonObject& options, const QString& checkFolder = {});
tools::DumpRepairPlan planOf(const QJsonObject& state);
QString checkFolderOf(const QJsonObject& state);

// Appends a step and logs it (source "repair"). `tr` is an English source
// text marked with FW_TR_NOOP, with %1… for `args`: the log keeps it in
// English, the result sheet shows it translated.
void addStep(QJsonObject& state, const QString& step, const QString& status, const QString& tr, const QStringList& args = {});
// One step's sentence, translated or in English.
QString stepText(const QJsonObject& step, bool translated);
// True when every step of the account is done.
bool allDone(const QJsonObject& state);

// The check that follows the repair, submitted and started now.
Result<QString> checkAgain(AppContext& ctx, const QJsonObject& state);

// What the app knows of `gameFolder` for the plan: its PS5 Backport ledger
// record and the backup a restore takes. An automated run that did not give
// the PS5 Backport files a folder of its own (FW_OFFLINE without
// D97BETA_CONFIG_DIR) never reads the user's ledger.
tools::RepairContext contextFor(const QString& gameFolder, int firmware, bool backport);

// "Recycle Bin" on Windows, "Trash" elsewhere (translated).
QString trashName();

} // namespace fw::repair
