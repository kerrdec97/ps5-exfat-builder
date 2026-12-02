#pragma once

// Queue jobs that run the bundled PS5 Backport engine (BackportHost.h).
//
//   backport.export {game, targetSdk (4..13), output (folder), proFix?, pssr2?, offline?}
//
// One engine `backport` job with Apply off and a ZIP: the game folder is only
// read (the engine is never asked to apply, so the dump is never modified).
// The engine writes into a work folder of its own inside `output`
// (".fw-stage-backport-<random>", tracked like the FPKG work folders, so a
// crash leaves nothing behind for long); its backport ZIP then takes its own
// name in `output` (never replacing a file: "… (2).zip"), and the work folder
// with the engine's run details and its originals ZIP (the dump still has
// those files) is removed.
//
// Before the engine runs: the game is read as the Backport tab reads it
// (already-backported folders are refused, the worker's Target SDK ceiling is
// said before the run), the standalone PS5 Backport GUI must not be running,
// and the tab's destination check (writable, not inside the game, room for
// the engine's output) runs on the work folder. Then the job takes the engine
// lock (EngineLock.h), waiting while the Backport tab or another job holds it.
//
// The worker needs an event loop: the job runs a QEventLoop on its own queue
// thread, polls ctx.token every 100 ms and cancels the worker when asked.
//
// Outcome: outputs = [the ZIP]; details = {zip ("" when the engine found
// nothing to change), status (the engine's DONE / PARTIAL / NO_CHANGE),
// headline, targetSdk, titleId, title, version, gameSdk}. FAILED is an
// ExternalToolFailed error with the engine's headline; CANCELLED is a cancel.
//
// These kinds live in the app (the engine host is part of it): AppContext
// registers them right after registerAllModules(), so they are in the job
// factory before the queue restores anything. Engine-only programs (the
// engine tests) do not have them; One Shot (integration/OneShot.h) checks for
// the kind in validate().

#include "jobs/Job.h"

namespace fw::bp {

inline const QString kExportJob = QStringLiteral("backport.export");

void registerBackportJobs(JobFactory& factory);

// Tests only: how long the job waits between two looks at the engine lock
// (default 250 ms).
void setLockPollMsForTests(int ms);

} // namespace fw::bp
