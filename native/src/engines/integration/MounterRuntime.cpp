#include "engines/integration/MounterRuntime.h"

#include "connect/ps5/KrakenMount.h"
#include "core/Tr.h"

namespace fw::integration {

bool SlotRuntime::installAdvised() const
{
    return verdict == Verdict::Missing || verdict == Verdict::Older || verdict == Verdict::NotAmprEmuNg;
}

QString SlotRuntime::describe() const
{
    const QString bundled = QString::fromLatin1(ampr::kBundledRuntimeVersion);
    switch (verdict) {
    case Verdict::Missing:
        return FW_TR("No libSceAmpr.sprx in Kraken Mount's runtime folder. Kraken Mount puts its own there when it starts; "
                     "until then packed games have no runtime.");
    case Verdict::Bundled:
        return FW_TR("ampr-emu-ng %1, the same as this app's: packed games read their packs.").arg(bundled);
    case Verdict::SameVersion:
        return FW_TR("ampr-emu-ng %1 (another build of this app's version): packed games read their packs.").arg(info.version);
    case Verdict::Newer:
        return FW_TR("ampr-emu-ng %1, newer than this app's %2: packed games read their packs.").arg(info.version, bundled);
    case Verdict::Older:
        return FW_TR("ampr-emu-ng %1, older than this app's %2: games packed by this app may not read their packs.")
            .arg(info.version, bundled);
    case Verdict::UnknownVersion:
        return FW_TR("ampr-emu-ng of a version it does not say. Install this app's %1 if packed games do not start.").arg(bundled);
    case Verdict::NotAmprEmuNg:
        return FW_TR("%1, not ampr-emu-ng: games in zstd packs cannot read them with it.").arg(info.describe());
    }
    return {};
}

SlotRuntime assessSlotRuntime(const std::optional<QByteArray>& sprx)
{
    SlotRuntime s;
    if (!sprx || sprx->isEmpty())
        return s;
    s.size = sprx->size();
    s.info = ampr::identifyRuntime(*sprx);
    using V = SlotRuntime::Verdict;
    if (s.info.bundled)
        s.verdict = V::Bundled;
    else if (s.info.kind != ampr::RuntimeKind::AmprEmuNg)
        s.verdict = V::NotAmprEmuNg;
    else if (s.info.version.isEmpty())
        s.verdict = V::UnknownVersion;
    else {
        const int c = ampr::compareVersions(s.info.version, QString::fromLatin1(ampr::kBundledRuntimeVersion));
        s.verdict = c < 0 ? V::Older : c > 0 ? V::Newer : V::SameVersion;
    }
    return s;
}

Result<SlotRuntime> checkKrakenRuntime(ps5::FtpClient& client, const CancellationToken& token)
{
    FW_TRY_ASSIGN(std::optional<QByteArray> bytes, ps5::kraken::readSlotRuntime(client, token));
    return assessSlotRuntime(bytes);
}

Result<SlotInstall> installKrakenRuntime(ps5::FtpClient& client, const QString& backupDir, const CancellationToken& token)
{
    FW_TRY_ASSIGN(QByteArray runtime, ampr::loadBundledRuntime());
    SlotInstall out;
    FW_TRY_ASSIGN(std::optional<QByteArray> before, ps5::kraken::readSlotRuntime(client, token));
    out.before = assessSlotRuntime(before);
    if (!token.checkpoint())
        return Error::cancelled();
    FW_TRY_ASSIGN(out.backupPath, ps5::kraken::writeSlotRuntime(client, runtime, backupDir, token));
    // writeSlotRuntime() compared the file read back; it is the bundled one now.
    out.after = assessSlotRuntime(runtime);
    return out;
}

} // namespace fw::integration
