#pragma once

// A backported copy of a game without copying the game (One Shot).
//
// The staging tree is the game folder rebuilt from hard links to its files,
// with the files of one or more backport ZIPs written over it as new files:
// a file the ZIP replaces is never linked in the first place, so nothing is
// ever written through a link and the dump stays exactly as it was. Builders
// read the staging folder like any game folder.
//
// Where it goes (the first that works):
//   1. a folder in the job's temporary folder, when a hard link from the game
//      can be made there (same drive, a file system with hard links);
//   2. a work folder ".fw-stage-oneshot-<random>" in the output folder, when a
//      hard link can be made there (tracked like the FPKG work folders: a
//      crash leaves it for the next start's sweep);
//   3. otherwise a full copy in the job's temporary folder, after the
//      free-space check (the log says so).
// On Windows a read-only file is copied rather than linked: removing a link
// to it would need its read-only attribute cleared, which is the original's.
// A game with a symbolic link or junction inside is refused.
//
// The tree is removed with removeStagedGame() (or its guard): it holds only
// links, copies and the backport's own files, never the game's only copy.

#include "core/Cancellation.h"
#include "core/Progress.h"
#include "core/Result.h"

#include <QString>
#include <QStringList>

namespace fw::integration {

enum class StageMode { Linked, Copied };

struct StageRequest {
    QString game;           // the game folder (eboot.bin, sce_sys ...); only read
    QStringList overlays;   // backport ZIPs, laid over in this order (a later one wins)
    QString tempDir;        // the job's temporary folder
    QString outputDir;      // the chosen output folder (second place to try)
    qint64 marginBytes = 0; // storage.freeSpaceMarginMiB
    int phase = 0;          // the reporter's phase this stage reports in
};

struct StagedGame {
    QString root;       // the staged game folder (named as the game folder)
    QString container;  // the folder removeStagedGame() removes
    bool tracked = false; // a tracked work folder in the output folder
    StageMode mode = StageMode::Linked;
    qint64 files = 0;     // game files in the tree
    qint64 linked = 0;    // of them, hard links
    qint64 copied = 0;    // of them, copies (read-only files, or the copy fallback)
    qint64 copiedBytes = 0;
    qint64 replaced = 0;  // backport files that replace a game file
    qint64 added = 0;     // backport files the game did not have
    QString note;         // one line for the log: where and how
};

// Where the stage would go and how, without writing anything but a probe
// link (made and removed at once). For the page's space note (on a worker
// thread) and for the job itself.
struct StagePlan {
    StageMode mode = StageMode::Copied;
    QString parent;      // tempDir or outputDir
    bool inOutput = false;
};
StagePlan planStage(const QString& game, const QString& tempDir, const QString& outputDir);

Result<StagedGame> stageBackportedGame(const StageRequest& request, const CancellationToken& token, ProgressReporter* progress);

// Removes the staging tree (links, copies and backport files only).
void removeStagedGame(StagedGame& staged);

struct StageGuard {
    StagedGame* staged = nullptr;
    StageGuard() = default;
    explicit StageGuard(StagedGame* s) : staged(s) {}
    StageGuard(const StageGuard&) = delete;
    StageGuard& operator=(const StageGuard&) = delete;
    ~StageGuard()
    {
        if (staged)
            removeStagedGame(*staged);
    }
};

// The relative paths a backport ZIP writes into the game (one wrapper folder
// around the files is skipped, as for backport folders), '/' separators.
Result<QStringList> backportZipFiles(const QString& zip);

// Tests only: pretend no hard link can be made (the copy path).
void setHardLinksDisabledForTests(bool disabled);
// Tests only: pretend no hard link can be made in `folder` or below it, as
// when it is on another drive than the game (empty: no such folder). Set
// before any job runs, not while one does.
void setHardLinksDisabledInForTests(const QString& folder);

} // namespace fw::integration
