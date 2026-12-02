#include "engines/fpkg/Module.h"

#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/Jobs.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/fpkg/WineDownload.h"

namespace fw::fpkg {

void registerModule(ModuleContext& ctx)
{
    registerFpkgSettings(ctx.settings);
    ctx.dependencies.add(QStringLiteral("sony.pubcmd"), QStringLiteral("Sony Publishing Tools (prospero-pub-cmd)"),
                         QStringLiteral("Builds, verifies and extracts PS5 FPKG packages. You supply your own copy."),
                         probePubCmd);
    ctx.dependencies.add(QStringLiteral("sony.dds2png"), QStringLiteral("prospero-dds2png"),
                         QStringLiteral("Optional: rebuilds sce_sys images from their .dds copies."), probeDds2png);
#ifndef Q_OS_WIN
    ctx.dependencies.add(QStringLiteral("sony.wine"), QStringLiteral("Wine"),
                         QStringLiteral("Runs Sony's Windows Publishing Tools on Linux and macOS."), probeWine);
#endif
    registerFpkgJobs(ctx.jobs);
    // Registered on every system (its name is translated with the rest);
    // it accepts work only where winePolicy() is Download (macOS).
    registerWineDownloadJob(ctx.jobs);
}

} // namespace fw::fpkg
