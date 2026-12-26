#pragma once

// ampr_emu.index in an FFPKG build (ufs2.amprIndex).
//
// A game with fakelib/libSceAmpr.sprx needs ampr_emu.index at its top: the
// index of its files. The build adds a missing one and replaces one that no
// longer matches, as the legacy app did before every build, but in the image
// only: the index is written to the job's temporary folder and becomes the
// content of the root's entry in the tree. The dump folder is never written.

#include "core/Result.h"
#include "engines/pfs/AmprIndex.h"
#include "engines/ufs2/Ufs2Tree.h"

#include <functional>

namespace fw::ufs2 {

// The index of the files `tree` holds, by the rules of the AMPR index tool
// (pfs::amprToolRows). Empty when there is nothing to list.
QByteArray amprIndexFor(const SourceTree& tree);

// The contents of a node that is no file on disk (a build from an archive
// reads the dump's own index out of the archive).
using NodeContents = std::function<Result<QByteArray>(const TreeNode&)>;

// What `mode` makes of the scanned game (pfs::decideAmprIndex). `contents`
// reads the dump's own index when it has no localPath.
pfs::AmprIndexDecision decideAmprIndex(const SourceTree& tree, pfs::AmprMode mode, const NodeContents& contents = {});

// Makes `indexFile` (a file on disk) the root's ampr_emu.index in `tree`: the
// content of the dump's own entry, or a new entry where an NTFS listing of
// the folder would have it.
void placeAmprIndex(SourceTree& tree, const QString& indexFile);

struct AmprPlacement {
    pfs::AmprIndexAction action = pfs::AmprIndexAction::Off;
    QString indexFile; // set when the tree got a new index: the file in `tempDir` that holds it
    QStringList leftOut; // the same: files it does not list (pfs::amprLeftOutLogLine)
    bool stale = false;  // the dump's own index is kept although it no longer lists the game's files
};
// Decides and, when the image gets a new index, writes it into `tempDir` and
// places it in `tree`. The root's index, new or the dump's own, is called
// exactly ampr_emu.index in the tree: the one name the runtime opens (for the
// dump's own, whatever `mode` is, when the game has fakelib/libSceAmpr.sprx).
Result<AmprPlacement> applyAmprIndex(SourceTree& tree, pfs::AmprMode mode, const QString& tempDir,
                                     const NodeContents& contents = {});

// For a verification against a folder: when `image` holds the index of the
// folder's files (`tree`) and the folder has none or another one, the image's
// index is what the tree expects (it is saved into `tempDir` and placed).
// Returns true when it did that. An image that cannot be read changes nothing:
// the verification itself reports it.
bool acceptBuiltAmprIndex(SourceTree& tree, const QString& image, const QString& tempDir);

} // namespace fw::ufs2
