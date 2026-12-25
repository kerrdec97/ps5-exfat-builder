#include "engines/general/PackedGames.h"

namespace fw::general {

namespace {

PackedGameReader& registered()
{
    static PackedGameReader reader;
    return reader;
}

} // namespace

void setPackedGameReader(PackedGameReader reader) { registered() = std::move(reader); }

Result<std::optional<PackedGameRead>> readPackedGame(const QString& image, bool everyFile, JobContext& ctx,
                                                     const PackedGameBegin& begin)
{
    if (!registered())
        return std::optional<PackedGameRead>();
    return registered()(image, everyFile, ctx, begin);
}

} // namespace fw::general
