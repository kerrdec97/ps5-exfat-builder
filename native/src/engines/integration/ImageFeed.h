#pragma once

// The files of an image as the list an image build takes its files from
// (archive::GameListing with a feed): converting an image then reads each file
// once and writes it where it goes in the new image, instead of unpacking the
// whole game to a temporary folder and building from that.

#include "core/ArchiveSource.h"
#include "engines/integration/ImageFiles.h"

namespace fw::integration {

// "" when the tree's files can be handed over as they are, else why the
// conversion has to unpack them first (which refuses what it cannot keep, or
// undoes an interrupted edit): damage, two names in a folder that differ only
// in case, a name Windows cannot store, files whose stored size is padded
// (TreeItem::padBlock).
QString imageFeedProblem(const FileTree& tree);

// The image's files and folders. `threads`: how many may decode the blocks of
// a compressed image. Fails when imageFeedProblem() says something.
Result<archive::GameListing> listImageFiles(const QString& image, const CancellationToken& token, int threads);

// Makes listImageFiles() archive::listImageGame().
void registerImageLister();

} // namespace fw::integration
