#pragma once

// One Shot: backport a game for the user's firmware and build it in one queue
// job. The dump is never modified.
//
//   oneshot.run {game, targetSdk (4..13), format, output (folder), name?, proFix?, pssr2?, offline?,
//                bothFpkgGroups?, keepBackportZip? (true), keepLanguages? [codes]}
//
//     format   exfat | ffpkg | ffpfsc | ffpfs | zstdimage | zstdfolder | fpkg
//     output   the folder the result goes into (created when missing)
//     name     the output's name without extension (the Build page's naming;
//              default the game folder's name); images and packed folders
//              get " (backport N.xx)" after it and never replace anything
//              ("… (2)"); FPKG packages are named by fpkg.backport
//     bothFpkgGroups  FPKG only: also the other one of the 4.xx / 5.xx+
//              backport packages (a second engine run: SDK 4, or SDK 5 when
//              the chosen firmware is 4.xx)
//     keepBackportZip the engine's backport ZIP stays next to the output
//              (default; a later firmware change can reuse it). Removed again
//              when the job fails or is cancelled.
//     keepLanguages   beta, absent = nothing removed: the language files of
//              every other language leave the staged copy (the dump keeps them)
//
// Steps (the job's phases):
//   Backporting  backport.export as a child job (the bundled engine, Apply
//                off; app/backport/BackportJobs.h, registered by the app)
//   Preparing the game  (images, or FPKG with language removal) the staging
//                tree of hard links with the backport laid over it
//                (BackportStage.h); a full copy only when no link works
//   Removing languages  (beta, optional) on the staging tree only
//   Building     the chosen format from the staging tree (image.<fmt>.build,
//                image.build.zstd, ampr.pack) with verification on, source
//                deletion and overwriting off; FPKG: fpkg.backport with
//                buildBase (a clean base package from the game folder and one
//                small backport update package per firmware group)
//   Verifying    the child build's own verification ("Done" only after it)
// The staging tree is removed at the end, whatever happened.
//
// An engine that finds nothing to change (NO_CHANGE: the game already runs
// on that firmware) is no failure: the game is built as it is (FPKG: a plain
// fpkg.build), with a warning, and the name says nothing about a backport.

#include "jobs/Module.h"

#include <QString>
#include <QStringList>

namespace fw::integration {

inline const QString kOneShotJob = QStringLiteral("oneshot.run");
// The child it runs for the backport (registered by the app, not by an engine).
inline const QString kBackportExportJob = QStringLiteral("backport.export");

// The formats One Shot builds.
QStringList oneShotFormats();
// The output's file or folder name for a backport to firmware `targetSdk`:
// "<name> (backport 4.xx).exfat"; a packed folder has no extension. `name`
// empty = the game folder's name. FPKG: "" (the publisher names packages).
QString oneShotOutputName(const QString& name, const QString& game, const QString& format, int targetSdk);
// The firmware group of a backport for `targetSdk`: "4xx" or "5xxplus"; and
// the SDK the other group is built with.
QString oneShotFpkgGroup(int targetSdk);
int oneShotOtherGroupSdk(int targetSdk);

void registerOneShotJob(ModuleContext& ctx);

} // namespace fw::integration
