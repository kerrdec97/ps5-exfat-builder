#include "engines/fpkg/WineDownload.h"

#include "connect/update/Module.h"
#include "core/ArchiveReader.h"
#include "core/FileUtil.h"
#include "core/Paths.h"
#include "core/ProcessRunner.h"
#include "core/Tr.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QScopeGuard>

#include <atomic>
#include <chrono>

namespace fw::fpkg {

namespace {

// The release "wine-macos-11.17" of this project (a pre-release, so the
// update check never takes it for the latest version of the app). The file is
// /root/fwprivate/tools-macos-x86_64/wine as the 5.2.0 Mac editions carried it
// (README-PSVIETHOA.txt inside), packed with 7-Zip: LZMA2, solid.
const QString kRepoDownloads = QStringLiteral("https://github.com/kerrdec97/ps5-exfat-builder/releases/download/");
WinePin pinnedWine()
{
    WinePin p;
    p.version = QStringLiteral("11.17");
    p.fileName = QStringLiteral("wine-11.17-macos-x86_64.7z");
    p.url = kRepoDownloads + QStringLiteral("wine-macos-11.17/") + p.fileName;
    p.size = 64272284;
    p.sha256 = QStringLiteral("76c543de42f30b8e8b9d8f26aa7079fb543ead1a6752f55f6355e07061abdd39");
    p.unpackedBytes = 414562588;
    return p;
}

QMutex& pinMutex()
{
    static QMutex m;
    return m;
}
std::optional<WinePin>& pinOverride()
{
    static std::optional<WinePin> p;
    return p;
}
std::atomic<int> g_policyOverride{-1};

#ifdef Q_OS_MACOS
constexpr bool kMacOS = true;
#else
constexpr bool kMacOS = false;
#endif

const QString kUnpackPrefix = QStringLiteral(".fw-unpack-");
const QString kOldPrefix = QStringLiteral(".fw-old-");

QString wineIn(const QString& dir) { return QDir(dir).filePath(QStringLiteral("wine/bin/wine")); }

bool isUsableProgram(const QString& path)
{
    const QFileInfo fi(path);
    if (!fi.isFile())
        return false;
#ifdef Q_OS_WIN
    return true; // no execute bit to check (the Windows tests run the job)
#else
    return fi.isExecutable();
#endif
}

// A file unpacked from a download carries no quarantine flag of its own, but
// the folder is cleared as the app clears a private edition's tools folder
// (main.cpp): Gatekeeper must never stop Wine half-way through a build.
void clearQuarantine(const QString& dir, const Log& log)
{
    if constexpr (kMacOS) {
        ProcessSpec spec;
        spec.program = QStringLiteral("/usr/bin/xattr");
        spec.arguments = {QStringLiteral("-dr"), QStringLiteral("com.apple.quarantine"), dir};
        spec.timeout = std::chrono::milliseconds(120000);
        CancellationSource never;
        auto r = runProcess(spec, never.token());
        if (!r.ok())
            log.warn(QStringLiteral("Could not clear the quarantine flag of %1: %2").arg(dir, r.error().message));
    } else {
        Q_UNUSED(dir);
        Q_UNUSED(log);
    }
}

class WineDownloadJob : public Job {
public:
    explicit WineDownloadJob(QJsonObject p) : m_p(std::move(p)), m_pin(wineDownloadPin()) {}
    QString kind() const override { return kWineDownloadJob; }
    QString title() const override { return QStringLiteral("Download Wine %1").arg(m_pin.version); }
    QStringList phases() const override
    {
        return {QStringLiteral("Downloading"), QStringLiteral("Verifying"), QStringLiteral("Unpacking")};
    }
    QList<double> phaseWeights() const override { return {20, 1, 6}; }
    QJsonObject parameters() const override { return m_p; }
    // Not across a restart: a download nobody asked for in that session would start by itself.
    bool persistent() const override { return false; }
    // The app's Wine folder: two downloads never write it at once.
    QStringList busyPaths() const override { return {QDir::cleanPath(downloadedWineRoot())}; }

    Status validate(const SettingsValues&) const override
    {
        if (winePolicy() != WinePolicy::Download)
            return Error(ErrorCode::Unsupported,
                         FW_TR_NOOP("The app downloads Wine only on a Mac. On Linux, install your distribution's wine package."));
        if (!wineDownloadOnlineAllowed())
            return offline();
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        ctx.progress->setPhases(phases(), phaseWeights());
        const QString root = downloadedWineRoot();
        const QString finalDir = downloadedWineDir(root);
        JobOutcome o;
        o.details = {{QStringLiteral("version"), m_pin.version},
                     {QStringLiteral("file"), m_pin.fileName},
                     {QStringLiteral("sha256"), m_pin.sha256.toLower()},
                     {QStringLiteral("folder"), finalDir}};
        // A good copy is never replaced.
        if (const QString wine = downloadedWineProgram(root); !wine.isEmpty()) {
            o.outputs << finalDir;
            o.verification = Verification::Skipped;
            o.verificationDetail = QStringLiteral("Checked when it was downloaded.");
            o.summary = QStringLiteral("Wine %1 is already downloaded.").arg(m_pin.version);
            o.details.insert(QStringLiteral("wine"), wine);
            ctx.log.info(o.summary);
            return o;
        }
        if (!QDir().mkpath(root))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(QDir::toNativeSeparators(root)));
        // What an interrupted run left: the folder is the app's own and only
        // one download runs at a time (busyPaths()).
        for (const QFileInfo& stale : QDir(root).entryInfoList({kUnpackPrefix + u'*', kOldPrefix + u'*'},
                                                               QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
            if (!removeTreeNoFollow(stale.absoluteFilePath()))
                ctx.log.warn(QStringLiteral("Could not remove %1, left by an interrupted Wine download.")
                                 .arg(QDir::toNativeSeparators(stale.absoluteFilePath())));
        }
        FW_TRY(ensureFreeSpace(root, m_pin.unpackedBytes));

        // 1-2. The file into the job's temporary folder, size and SHA-256 checked.
        const QString archive = QDir(ctx.tempDir).filePath(m_pin.fileName);
        ctx.log.info(QStringLiteral("Downloading Wine %1 (%2 bytes) from %3").arg(m_pin.version).arg(m_pin.size).arg(m_pin.url));
        FW_TRY(update::downloadPinnedAsset({m_pin.url, m_pin.size, m_pin.sha256}, archive, ctx.token, ctx.progress, 0, 1));
        ctx.log.info(QStringLiteral("The download matches its SHA-256 (%1).").arg(m_pin.sha256.toLower()));

        // 3. Unpacked next to its final place, marked complete last, then named in one step.
        const QString unpack = QDir(root).filePath(kUnpackPrefix + m_pin.version);
        bool placed = false;
        const auto cleanUp = qScopeGuard([&] {
            if (!placed)
                removeTreeNoFollow(unpack);
        });
        ctx.progress->beginPhase(2, m_pin.unpackedBytes);
        FW_TRY_ASSIGN(const archive::ExtractResult unpacked, archive::extractProgramArchive(archive, unpack, ctx.token, ctx.progress));
        QFile::remove(archive); // the space back before the rename; the temporary folder goes anyway
        if (!isUsableProgram(wineIn(unpack)))
            return Error(ErrorCode::CorruptData, QStringLiteral("The download does not hold the wine program (wine/bin/wine)."));
        const QJsonObject marker{{QStringLiteral("version"), m_pin.version},
                                 {QStringLiteral("file"), m_pin.fileName},
                                 {QStringLiteral("sha256"), m_pin.sha256.toLower()},
                                 {QStringLiteral("size"), double(m_pin.size)},
                                 {QStringLiteral("url"), m_pin.url},
                                 {QStringLiteral("files"), double(unpacked.files)},
                                 {QStringLiteral("unpacked"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}};
        clearQuarantine(unpack, ctx.log);
        FW_TRY(writeFileAtomic(QDir(unpack).filePath(kWineMarkerName), QJsonDocument(marker).toJson()));
        if (!ctx.token.checkpoint())
            return Error::cancelled();
        // An incomplete copy under the final name (its marker missing or for
        // another file) is the app's own: set aside, removed once the new one is in place.
        QString old;
        if (QFileInfo(finalDir).exists() || QFileInfo(finalDir).isSymLink()) {
            old = QDir(root).filePath(kOldPrefix + m_pin.version);
            QString why;
            if (!renameWithoutCopying(finalDir, old, &why))
                return Error(ErrorCode::IoError, QStringLiteral("Could not replace the incomplete Wine folder %1.").arg(QDir::toNativeSeparators(finalDir)), why);
            ctx.log.info(QStringLiteral("Replacing an incomplete Wine folder: %1").arg(QDir::toNativeSeparators(finalDir)));
        }
        QString why;
        if (!renameWithoutCopying(unpack, finalDir, &why)) {
            if (!old.isEmpty())
                (void)renameWithoutCopying(old, finalDir);
            return Error(ErrorCode::IoError, QStringLiteral("Could not move Wine into place at %1.").arg(QDir::toNativeSeparators(finalDir)), why);
        }
        placed = true;
        if (!old.isEmpty() && !removeTreeNoFollow(old))
            ctx.log.warn(QStringLiteral("Could not remove the old Wine folder %1.").arg(QDir::toNativeSeparators(old)));
        const QString wine = downloadedWineProgram(root);
        if (wine.isEmpty())
            return Error(ErrorCode::VerificationFailed, QStringLiteral("Wine was unpacked, but the app does not find it complete at %1.")
                                                            .arg(QDir::toNativeSeparators(finalDir)));
        o.outputs << finalDir;
        o.verification = Verification::Passed;
        o.verificationDetail = QStringLiteral("Size and SHA-256 match the pinned download; %1 files unpacked.").arg(unpacked.files);
        o.summary = QStringLiteral("Wine %1 downloaded and checked.").arg(m_pin.version);
        o.details.insert(QStringLiteral("wine"), wine);
        o.details.insert(QStringLiteral("files"), double(unpacked.files));
        o.details.insert(QStringLiteral("linksSkipped"), double(unpacked.linksSkipped));
        ctx.log.info(o.summary + QStringLiteral(" ") + QDir::toNativeSeparators(wine));
        return o;
    }

private:
    static Error offline()
    {
        return Error(ErrorCode::Unsupported, FW_TR_NOOP("The app is working offline (FW_OFFLINE is set), so Wine was not downloaded."));
    }
    QJsonObject m_p;
    WinePin m_pin;
};

} // namespace

WinePin wineDownloadPin()
{
    QMutexLocker lock(&pinMutex());
    return pinOverride().value_or(pinnedWine());
}

void setWinePinForTests(const std::optional<WinePin>& pin)
{
    QMutexLocker lock(&pinMutex());
    pinOverride() = pin;
}

WinePolicy winePolicy()
{
    if (const int o = g_policyOverride.load(); o >= 0)
        return WinePolicy(o);
#if defined(Q_OS_WIN)
    return WinePolicy::NotNeeded;
#elif defined(Q_OS_MACOS)
    return WinePolicy::Download;
#else
    return WinePolicy::System;
#endif
}

void setWinePolicyForTests(std::optional<WinePolicy> policy)
{
    g_policyOverride.store(policy ? int(*policy) : -1);
}

QString downloadedWineRoot()
{
    return QDir(Paths::localDir()).filePath(QStringLiteral("wine"));
}

QString downloadedWineDir(const QString& root)
{
    return QDir(root).filePath(wineDownloadPin().version);
}

QString downloadedWineProgram(const QString& root)
{
    const WinePin pin = wineDownloadPin();
    const QString dir = downloadedWineDir(root);
    QFile f(QDir(dir).filePath(kWineMarkerName));
    if (!f.open(QIODevice::ReadOnly) || f.size() > 64 * 1024)
        return {};
    const QJsonObject m = QJsonDocument::fromJson(f.readAll()).object();
    if (m.value(QStringLiteral("version")).toString() != pin.version
        || m.value(QStringLiteral("sha256")).toString().compare(pin.sha256, Qt::CaseInsensitive) != 0)
        return {};
    const QString wine = wineIn(dir);
    return isUsableProgram(wine) ? QFileInfo(wine).absoluteFilePath() : QString();
}

int wineDownloadMegabytes()
{
    return int((wineDownloadPin().size + 500000) / 1000000);
}

bool wineDownloadOnlineAllowed()
{
    return !qEnvironmentVariableIsSet("FW_OFFLINE") || qgetenv("FW_OFFLINE") == "0";
}

void registerWineDownloadJob(JobFactory& jobs)
{
    jobs.add(kWineDownloadJob, QStringLiteral("Download Wine"),
             [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new WineDownloadJob(p)); });
}

} // namespace fw::fpkg
