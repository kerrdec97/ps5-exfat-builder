#include "engines/general/ReadBack.h"

#include "core/DriveKind.h"
#include "core/FileCache.h"
#include "engines/general/Module.h"

namespace fw::general {

bool readBackFromDrive(const QString& image, JobContext& ctx)
{
    const QString when = ctx.settings.string(keys::kReadFromDrive);
    if (when == u"never" || (when != u"always" && !isExternalDrive(image)) || !dropFromFileCache(image))
        return false;
    ctx.log.info(QStringLiteral("Verification reads the image from the drive itself, not from the computer's memory."));
    return true;
}

} // namespace fw::general
