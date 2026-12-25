#include "engines/general/ReadBack.h"

#include "core/ArchiveSource.h"
#include "core/DriveKind.h"
#include "core/FileCache.h"
#include "engines/general/Module.h"

namespace fw::general {

namespace {
bool wanted(const QString& image, const JobContext& ctx)
{
    const QString when = ctx.settings.string(keys::kReadFromDrive);
    return when == u"always" || (when != u"never" && isExternalDrive(image));
}
} // namespace

bool readBackFromDrive(const QString& image, JobContext& ctx)
{
    if (!wanted(image, ctx) || !dropFromFileCache(image))
        return false;
    ctx.log.info(QStringLiteral("Verification reads the image from the drive itself, not from the computer's memory."));
    return true;
}

bool readSourceFromDrive(const QString& image, const archive::GameFeed* feed, JobContext& ctx)
{
    if (!wanted(image, ctx) || (feed && !feed->letGo()) || !dropFromFileCache(image))
        return false;
    ctx.log.info(QStringLiteral("The source image is read a second time from the drive itself, not from the computer's memory."));
    return true;
}

} // namespace fw::general
