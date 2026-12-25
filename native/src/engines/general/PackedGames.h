#pragma once

// A game whose files are in asset packs (zstd or LZ4, engines/ampr), read
// through them while its image is verified on its own.
//
// The image formats know nothing about packs: to them a pack is a file that
// reads back. Its compressed pieces have checksums, which only unpacking them
// checks. The integration module, which has both the image readers and the
// pack engine, registers the reader here, and the verify jobs call it.

#include "core/Result.h"
#include "jobs/Job.h"

#include <QString>

#include <functional>
#include <optional>

namespace fw::general {

struct PackedGameRead {
    QString packs;     // "zstd" or "LZ4"
    qint64 files = 0;  // files read (those in the packs, and with `everyFile` the others too)
    qint64 bytes = 0;
    QString damage;    // what does not unpack; empty when everything did
};

// Told what will be read, before the first byte: the caller enters its phase or step.
using PackedGameBegin = std::function<void(qint64 bytes, qint64 files)>;
using PackedGameReader =
    std::function<Result<std::optional<PackedGameRead>>(const QString& image, bool everyFile, JobContext&, const PackedGameBegin&)>;

void setPackedGameReader(PackedGameReader reader);

// Nothing when the image holds no packed game, or packs this app cannot read
// (a warning in the job's log): the caller goes on as for any image. An error
// is a read error or a cancel; damage is a result.
Result<std::optional<PackedGameRead>> readPackedGame(const QString& image, bool everyFile, JobContext& ctx,
                                                     const PackedGameBegin& begin);

} // namespace fw::general
