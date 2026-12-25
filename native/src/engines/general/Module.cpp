#include "engines/general/Module.h"

#include <QDir>
#include <QFileInfo>
#include <QThread>

#include "core/DriveKind.h"
#include "core/FileUtil.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Tr.h"

#include <algorithm>

namespace fw::general {

qint64 ioBufferBytes(const SettingsValues& settings)
{
    return std::clamp<qint64>(settings.integer(keys::kIoBufferMiB), 1, 64) * 1024 * 1024;
}

qint64 freeSpaceMarginBytes(const SettingsValues& settings)
{
    return std::max<qint64>(0, settings.integer(keys::kFreeSpaceMarginMiB)) * 1024 * 1024;
}

QString tempParentDir(const SettingsValues& settings)
{
    const QString custom = settings.string(keys::kTempFolder).trimmed();
    if (!custom.isEmpty() && QFileInfo(custom).isDir())
        return custom;
    return {};
}

bool deleteSourceAfterVerifiedBuild(const JobContext& ctx, const QString& sourceFolder, JobOutcome& outcome)
{
    if (!ctx.settings.boolean(keys::kDeleteSource))
        return false;
    const auto refuse = [&](const QString& why) {
        const QString msg = QStringLiteral("The source folder was kept: %1").arg(why);
        outcome.warnings << msg;
        ctx.log.warn(msg);
        return false;
    };
    if (outcome.verification != Verification::Passed)
        return refuse(QStringLiteral("the output was not verified."));
    if (ctx.settings.string(keys::kVerifyMode) != QStringLiteral("full"))
        return refuse(QStringLiteral("only a full (every byte) verification allows deleting the source."));
    if (!QFileInfo(sourceFolder).isDir())
        return refuse(QStringLiteral("it is not a folder."));
    for (const QString& out : outcome.outputs)
        if (isSameOrInside(out, sourceFolder))
            return refuse(QStringLiteral("an output is inside it."));
    const Status st = removeTreeSafely(sourceFolder);
    if (!st.ok())
        return refuse(st.error().message);
    ctx.log.info(QStringLiteral("Deleted the source folder after a verified build: %1").arg(QDir::toNativeSeparators(sourceFolder)));
    outcome.details.insert(QStringLiteral("sourceDeleted"), true);
    return true;
}

int performanceMode(const SettingsValues& settings)
{
    const QString m = settings.string(keys::kPerformanceMode);
    if (m == u"lowImpact")
        return 0;
    if (m == u"balanced")
        return 1;
    return 2;
}

int workerThreads(const SettingsValues& settings)
{
    const int cores = std::max(1, QThread::idealThreadCount());
    const qint64 v = settings.integer(keys::kWorkerThreads);
    if (v <= 0) {
        switch (performanceMode(settings)) {
        case 0: return std::max(1, cores / 2);
        case 1: return std::max(1, cores * 3 / 4);
        default: return cores;
        }
    }
    return int(std::clamp<qint64>(v, 1, cores));
}

int readersAtOnce(const SettingsValues& settings, const QStringList& places)
{
    for (const QString& p : places)
        if (!p.isEmpty() && driveKind(p) != DriveKind::SolidState)
            return 1;
    return std::clamp(workerThreads(settings), 1, 16);
}

int filesAtOnce(const SettingsValues& settings, const QString& image, const QString& destination)
{
    const QString mode = settings.string(keys::kExtractParallel);
    if (mode == u"false")
        return 1;
    if (mode == u"true")
        return int(std::clamp<qint64>(settings.integer(keys::kExtractThreads), 1, 128));
    return readersAtOnce(settings, {image, destination});
}

static QString dirMustExistIfSet(const QVariant& v)
{
    const QString s = v.toString().trimmed();
    if (s.isEmpty())
        return {};
    if (!QFileInfo(s).isDir())
        return QStringLiteral("the folder does not exist.");
    return {};
}

void registerModule(ModuleContext& ctx)
{
    auto& s = ctx.settings;
    int order = 0;

    // ---- General --------------------------------------------------------------
    // The languages are those that have a catalogue now (built into the app or
    // in the user's lang folder); a language name is shown as it is, never
    // translated. A stored code whose catalogue is gone falls back to English
    // when the settings are loaded.
    QStringList languageCodes;
    {
        SettingDef d;
        d.key = keys::kLanguage;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Interface");
        d.label = QStringLiteral("Language");
        d.description = QStringLiteral("The interface language. Log files and some technical messages stay in English. "
                                       "Translations are machine-made; you can correct them: see the lang folder.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("en");
        d.choices = {{QStringLiteral("en"), QStringLiteral("English"), {}}};
        for (const i18n::Language& l : i18n::available()) {
            const QString name = l.nativeName == l.englishName ? l.nativeName
                                                                : QStringLiteral("%1 (%2)").arg(l.nativeName, l.englishName);
            d.choices.append({l.code, name, {}});
            languageCodes << l.code;
        }
        d.restartRequired = true;
        d.order = -1; // first in the section: it must be found without reading the rest
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kConfirmOnClose;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Behaviour");
        d.label = QStringLiteral("Ask before closing while jobs run");
        d.description = QStringLiteral("Closing stops running jobs and their tools. Their partial output is removed and they can be retried after restart.");
        d.type = SettingType::Bool;
        d.defaultValue = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kNotifyOnFinish;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Behaviour");
        d.label = QStringLiteral("Notify when the queue finishes");
        d.description = QStringLiteral("Shows a Windows notification when the last job finishes while the window is not in front.");
        d.type = SettingType::Bool;
        d.defaultValue = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kRestoreQueue;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Behaviour");
        d.label = QStringLiteral("Restore the queue on start");
        d.description = QStringLiteral("Jobs that were waiting when the app closed come back, held until you start the queue. Jobs that were running come back as Interrupted.");
        d.type = SettingType::Bool;
        d.defaultValue = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kLastSourceDir;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Behaviour");
        d.label = QStringLiteral("Last source folder");
        d.description = QStringLiteral("Where folder pickers open. Updated automatically.");
        d.type = SettingType::DirPath;
        d.defaultValue = QString();
        d.advanced = true;
        d.order = order++;
        s.add(d);
    }

    {
        SettingDef d;
        d.key = keys::kAfterQueueAction;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("When the queue finishes");
        d.label = QStringLiteral("Then");
        d.description = QStringLiteral("What the computer does after the last job finishes, whether the jobs succeeded or failed "
                                       "(\"Only if every job succeeded\" can limit that). Nothing happens when every job was cancelled. A countdown "
                                       "lets you cancel.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("none");
        d.choices = {{QStringLiteral("none"), QStringLiteral("Do nothing"), {}},
                     {QStringLiteral("sleep"), QStringLiteral("Sleep"), {}},
#ifndef Q_OS_MACOS // macOS cannot hibernate on request (power::isSupported)
                     {QStringLiteral("hibernate"), QStringLiteral("Hibernate"), {}},
#endif
                     {QStringLiteral("shutdown"), QStringLiteral("Shut down"), {}},
                     {QStringLiteral("restart"), QStringLiteral("Restart"), {}}};
        d.order = order++;
        s.add(d);
    }
    {
        // GitHub #96: a choice for the next run only, so a Sleep chosen for
        // one long run is not left armed for every later one.
        SettingDef d;
        d.key = keys::kAfterQueueThisRunOnly;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("When the queue finishes");
        d.label = QStringLiteral("Only after this run");
        d.description = QStringLiteral("On: the action runs after the next run only; then this switch turns off and the choice above "
                                       "goes back to Do nothing, also when the run ended without the action. Off: the action runs "
                                       "after every run.");
        d.type = SettingType::Bool;
        d.defaultValue = false;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kAfterQueueDelay;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("When the queue finishes");
        d.label = QStringLiteral("Countdown");
        d.description = QStringLiteral("Seconds to wait, with a Cancel button, before the action above.");
        d.type = SettingType::Int;
        d.defaultValue = 60;
        d.minimum = 10;
        d.maximum = 3600;
        d.unit = QStringLiteral("s");
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kAfterQueueOnlyIfOk;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("When the queue finishes");
        d.label = QStringLiteral("Only if every job succeeded");
        d.description = QStringLiteral("Leaves the computer on when a job failed, or was cancelled after it had started, so you can "
                                       "see why. A job cancelled while it was still waiting does not count. Off: the action also runs "
                                       "when jobs failed, even all of them.");
        d.type = SettingType::Bool;
        d.defaultValue = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kAutoRetryCount;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Behaviour");
        d.label = QStringLiteral("Retry failed jobs automatically");
        d.description = QStringLiteral("How many times a job is tried again after it failed because of a read/write error, a tool failure or a timeout. Never retries cancelled jobs, verification failures, missing tools or a full disk.");
        d.type = SettingType::Int;
        d.defaultValue = 0;
        d.minimum = 0;
        d.maximum = 5;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kAutoRetryDelay;
        d.section = QStringLiteral("General");
        d.group = QStringLiteral("Behaviour");
        d.label = QStringLiteral("Wait before retrying");
        d.description = QStringLiteral("Seconds between a failure and the automatic retry, for example to let a drive or a network share come back.");
        d.type = SettingType::Int;
        d.defaultValue = 30;
        d.minimum = 0;
        d.maximum = 3600;
        d.unit = QStringLiteral("s");
        d.order = order++;
        s.add(d);
    }

    // ---- Performance ------------------------------------------------------------
    order = 0;
    {
        SettingDef d;
        d.key = keys::kMaxConcurrentJobs;
        d.section = QStringLiteral("Performance");
        d.group = QStringLiteral("Queue");
        d.label = QStringLiteral("Jobs at the same time");
        d.description = QStringLiteral("How many queue jobs run in parallel. Image builds are limited by the disk, so 1 is usually fastest unless sources and outputs are on different drives.");
        d.type = SettingType::Int;
        d.defaultValue = 1;
        d.minimum = 1;
        d.maximum = 8;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kJobsPerDrive;
        d.section = QStringLiteral("Performance");
        d.group = QStringLiteral("Queue");
        d.label = QStringLiteral("Jobs on the same hard disk");
        d.description = QStringLiteral("With more than one job at the same time: two jobs on one hard disk take longer than one after the other, because the disk has to move between them. SSDs are not limited.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("one");
        d.choices = {{QStringLiteral("one"), QStringLiteral("One at a time"),
                      QStringLiteral("A job waits while another one uses the same hard disk. A USB drive that does not say what it is counts as a hard disk.")},
                     {QStringLiteral("any"), QStringLiteral("No limit"), QStringLiteral("Only \"Jobs at the same time\" counts.")}};
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kPerformanceMode;
        d.section = QStringLiteral("Performance");
        d.group = QStringLiteral("Processing");
        d.label = QStringLiteral("Performance mode");
        d.description = QStringLiteral(
            "How hard builds may use the computer: Low impact keeps it responsive, Maximum is full speed. It sets the "
            "cores used (when \"CPU threads per job\" is 0) and the CPU and disk priority of the build itself, of Sony's "
            "publisher and of the DLC engine. A lower mode gives way to other programs; on an idle computer it is hardly "
            "slower.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("maximum");
        // Short labels: three buttons side by side (Settings and the Build page).
        d.choices = {{QStringLiteral("lowImpact"), QStringLiteral("Low impact"),
                      QStringLiteral("Keeps the PC responsive: idle CPU priority, low disk and memory priority, half the cores.")},
                     {QStringLiteral("balanced"), QStringLiteral("Balanced"),
                      QStringLiteral("Below-normal CPU priority, low disk priority, three quarters of the cores.")},
                     {QStringLiteral("maximum"), QStringLiteral("Maximum"),
                      QStringLiteral("Full speed: normal priority and every core.")}};
        d.perJob = true; // also on the Build page, for one build
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kWorkerThreads;
        d.section = QStringLiteral("Performance");
        d.group = QStringLiteral("Processing");
        d.label = QStringLiteral("CPU threads per job");
        d.description = QStringLiteral("Threads used for compression, hashing and verification. 0 = automatic from the performance mode (Maximum uses every logical core). Lower it to keep the computer responsive while building.");
        d.type = SettingType::Int;
        d.defaultValue = 0;
        d.minimum = 0;
        d.maximum = 256;
        d.perJob = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kIoBufferMiB;
        d.section = QStringLiteral("Performance");
        d.group = QStringLiteral("Processing");
        d.label = QStringLiteral("I/O buffer size");
        d.description = QStringLiteral("Size of each read/write buffer. Larger buffers help on hard disks and network drives; 4 MiB suits most SSDs.");
        d.type = SettingType::Int;
        d.defaultValue = 4;
        d.minimum = 1;
        d.maximum = 64;
        d.unit = QStringLiteral("MiB");
        d.advanced = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kKeepAwake;
        d.section = QStringLiteral("Performance");
        d.group = QStringLiteral("Processing");
        d.label = QStringLiteral("Keep the computer awake while building");
        d.description = QStringLiteral("Prevents sleep (not the screen saver) while any job runs.");
        d.type = SettingType::Bool;
        d.defaultValue = true;
        d.order = order++;
        s.add(d);
    }

    // ---- Storage ----------------------------------------------------------------
    order = 0;
    {
        SettingDef d;
        d.key = keys::kDefaultOutputDir;
        d.section = QStringLiteral("Storage");
        d.group = QStringLiteral("Folders");
        d.label = QStringLiteral("Default output folder");
        d.description = QStringLiteral("Where new images and packages go when a job does not name a folder. Empty: next to the source folder.");
        d.type = SettingType::DirPath;
        d.emptyMeans = QStringLiteral("Next to the source folder");
        d.defaultValue = QString();
        d.validator = dirMustExistIfSet;
        d.perJob = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kTempFolder;
        d.section = QStringLiteral("Storage");
        d.group = QStringLiteral("Folders");
        d.label = QStringLiteral("Temporary folder");
        d.description = QStringLiteral("Where jobs keep intermediate files. Empty: the app's own folder in your local app data. Choose a fast drive with free space.");
        d.type = SettingType::DirPath;
        d.emptyMeans = QDir::toNativeSeparators(Paths::tempRoot());
        d.defaultValue = QString();
        d.validator = dirMustExistIfSet;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kFreeSpaceMarginMiB;
        d.section = QStringLiteral("Storage");
        d.group = QStringLiteral("Safety");
        d.label = QStringLiteral("Free-space reserve");
        d.description = QStringLiteral("Jobs refuse to start unless the output drive keeps at least this much free after the build.");
        d.type = SettingType::Int;
        d.defaultValue = 512;
        d.minimum = 0;
        d.maximum = 65536;
        d.unit = QStringLiteral("MiB");
        d.order = order++;
        s.add(d);
    }

    {
        SettingDef d;
        d.key = keys::kDeleteSource;
        d.section = QStringLiteral("Storage");
        d.group = QStringLiteral("Danger zone");
        d.label = QStringLiteral("Delete the source folder after a verified build");
        d.description = QStringLiteral("Frees space by deleting the dump folder once its image or package passed a full, every-byte verification. Never happens after a structure-only check, a skipped or failed verification, or when the output is inside the source.");
        d.type = SettingType::Bool;
        d.defaultValue = false;
        d.perJob = true;
        d.order = order++;
        s.add(d);
    }

    // ---- Verification -----------------------------------------------------------
    order = 0;
    {
        SettingDef d;
        d.key = keys::kVerifyAfterBuild;
        d.section = QStringLiteral("Verification");
        d.group = QStringLiteral("After building");
        d.label = QStringLiteral("Verify every output");
        d.description = QStringLiteral("Reads each finished image back and compares it with the source; FPKG packages are checked with img_verify instead (Verification › FPKG packages). A job is only reported as done after verification passes.");
        d.type = SettingType::Bool;
        d.defaultValue = true;
        d.perJob = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kVerifyMode;
        d.section = QStringLiteral("Verification");
        d.group = QStringLiteral("After building");
        d.label = QStringLiteral("Verification depth");
        d.description = QStringLiteral("Full compares every byte. Structure checks the file list, sizes and the image's own checksums, and is much faster on large games.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("full");
        d.choices = {{QStringLiteral("full"), QStringLiteral("Full (every byte)"), {}},
                     {QStringLiteral("structure"), QStringLiteral("Structure (names, sizes, checksums)"), {}}};
        d.enabledWhenKey = keys::kVerifyAfterBuild;
        d.perJob = true;
        d.order = order++;
        s.add(d);
    }
    {
        // Read by the image build and verify jobs (ReadBack.h). Not a per-job
        // option: it belongs to the drives, not to one build.
        SettingDef d;
        d.key = keys::kReadFromDrive;
        d.section = QStringLiteral("Verification");
        d.group = QStringLiteral("After building");
        d.label = QStringLiteral("Read back from the drive itself");
        d.description = QStringLiteral("A new image is still in the computer's memory, so reading it back says little about the drive. Read from the drive, a USB stick or an old disk that stored something wrong is noticed. This takes as long as reading the image once.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("external");
        d.choices = {{QStringLiteral("external"), QStringLiteral("On external drives"), QStringLiteral("USB drives and memory cards")},
                     {QStringLiteral("always"), QStringLiteral("Always"), {}},
                     {QStringLiteral("never"), QStringLiteral("Never"), {}}};
        d.order = order++;
        s.add(d);
    }
    {
        // Read by the image build and edit jobs (Fingerprint.h). Not a per-job
        // option: it is a habit of the user's, not a property of one build.
        SettingDef d;
        d.key = keys::kWriteFingerprint;
        d.section = QStringLiteral("Verification");
        d.group = QStringLiteral("After building");
        d.label = QStringLiteral("Write a fingerprint file beside each image");
        d.description = QStringLiteral("Saves the SHA-256 of a finished exFAT, FFPKG or PFS image beside it, as a small .sha256 file. Image tools › Verify compares an image with that file, which shows whether a copy, an upload or a drive changed it later. The image is read once more after the build, which takes extra time.");
        d.type = SettingType::Bool;
        d.defaultValue = false;
        d.order = order++;
        s.add(d);
    }

    // ---- Logging ------------------------------------------------------------------
    order = 0;
    {
        SettingDef d;
        d.key = keys::kLogLevel;
        d.section = QStringLiteral("Logging");
        d.group = QStringLiteral("Log files");
        d.label = QStringLiteral("Detail level");
        d.description = QStringLiteral("Debug adds tool command lines and timings; use it when reporting a problem.");
        d.type = SettingType::Enum;
        d.defaultValue = QStringLiteral("info");
        d.choices = {{QStringLiteral("debug"), QStringLiteral("Debug"), {}},
                     {QStringLiteral("info"), QStringLiteral("Info"), {}},
                     {QStringLiteral("warning"), QStringLiteral("Warnings and errors"), {}}};
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kLogKeepFiles;
        d.section = QStringLiteral("Logging");
        d.group = QStringLiteral("Log files");
        d.label = QStringLiteral("Old log files to keep");
        d.description = QStringLiteral("Logs rotate when they reach the size below.");
        d.type = SettingType::Int;
        d.defaultValue = 5;
        d.minimum = 1;
        d.maximum = 50;
        d.restartRequired = true;
        d.order = order++;
        s.add(d);
    }
    {
        SettingDef d;
        d.key = keys::kLogMaxMiB;
        d.section = QStringLiteral("Logging");
        d.group = QStringLiteral("Log files");
        d.label = QStringLiteral("Maximum log file size");
        d.description = QStringLiteral("When the log file reaches this size it is closed and a new one is started.");
        d.type = SettingType::Int;
        d.defaultValue = 8;
        d.minimum = 1;
        d.maximum = 512;
        d.unit = QStringLiteral("MiB");
        d.restartRequired = true;
        d.order = order++;
        s.add(d);
    }

    {
        SettingDef d;
        d.key = keys::kLogFolder;
        d.section = QStringLiteral("Logging");
        d.group = QStringLiteral("Log files");
        d.label = QStringLiteral("Log folder");
        d.description = QStringLiteral("Where log files are written. Empty: the app's own folder in your local app data.");
        d.type = SettingType::DirPath;
        d.emptyMeans = QDir::toNativeSeparators(Paths::logsDir());
        d.defaultValue = QString();
        d.validator = dirMustExistIfSet;
        d.restartRequired = true;
        d.order = order++;
        s.add(d);
    }

    // ---- Advanced -----------------------------------------------------------------
    order = 0;
    {
        SettingDef d;
        d.key = keys::kKeepJobTemp;
        d.section = QStringLiteral("Advanced");
        d.group = QStringLiteral("Troubleshooting");
        d.label = QStringLiteral("Keep job temporary folders");
        d.description = QStringLiteral("Leaves each job's temporary folder in place for inspection. Folders older than a day are removed at the next start.");
        d.type = SettingType::Bool;
        d.defaultValue = false;
        d.perJob = true;
        d.order = order++;
        s.add(d);
    }

    // Legacy (Python app, ~/.exfat_builder_settings.json) keys that map onto these.
    s.addLegacyKey(QStringLiteral("output_dir"), keys::kDefaultOutputDir);
    s.addLegacyKey(QStringLiteral("temp_dir"), keys::kTempFolder);
    s.addLegacyKey(QStringLiteral("logs_dir"), keys::kLogFolder);
    // adv_threads is not mapped: it was the robocopy copy-thread count (1 by
    // default), not the CPU threads of performance.workerThreads.
    // The old app's "after the queue" action is never taken over: an import
    // must not leave the computer set to sleep or shut down after every run
    // without the user choosing it here (GitHub #96). It is only logged.
    s.addLegacyKey(QStringLiteral("shutdown_action"), keys::kAfterQueueAction, [](const QVariant& v) -> std::optional<QVariant> {
        const QString action = v.toString().trimmed().toLower();
        if (!action.isEmpty() && action != u"none")
            Log(QStringLiteral("settings"))
                .info(QStringLiteral("The old settings chose \"%1\" after the queue; not taken over. Choose it in Settings › General or on "
                                     "the Queue page if you want it.")
                          .arg(action));
        return std::nullopt;
    });
    s.addLegacyKey(QStringLiteral("shutdown_delay"), keys::kAfterQueueDelay, [](const QVariant& v) -> std::optional<QVariant> {
        return QVariant(std::clamp<qint64>(v.toLongLong(), 10, 3600));
    });
    s.addLegacyKey(QStringLiteral("retry_count"), keys::kAutoRetryCount, [](const QVariant& v) -> std::optional<QVariant> {
        return QVariant(std::clamp<qint64>(v.toLongLong(), 0, 5));
    });
    s.addLegacyKey(QStringLiteral("adv_skip_verify"), keys::kVerifyAfterBuild, [](const QVariant& v) -> std::optional<QVariant> {
        return QVariant(!v.toBool());
    });
    // adv_delete_source is the exFAT module's (exfat.deleteSourceAfterVerify):
    // the old switch applied to exFAT builds only.
    // On meant "SHA-256 of every file" (full); off was the legacy size walk,
    // which is not downgraded: the default (full) stays.
    s.addLegacyKey(QStringLiteral("adv_checksum_verify"), keys::kVerifyMode, [](const QVariant& v) -> std::optional<QVariant> {
        if (v.toBool())
            return QVariant(QStringLiteral("full"));
        return std::nullopt;
    });
    // The old app had one Chinese and one Portuguese (Brazilian text); a code
    // that has no catalogue here ("en_us") becomes English.
    s.addLegacyKey(QStringLiteral("language"), keys::kLanguage, [languageCodes](const QVariant& v) -> std::optional<QVariant> {
        QString code = v.toString().trimmed().toLower();
        if (code == u"zh")
            code = QStringLiteral("zh-CN");
        else if (code == u"pt")
            code = QStringLiteral("pt-BR");
        for (const QString& known : languageCodes)
            if (known.compare(code, Qt::CaseInsensitive) == 0)
                return QVariant(known);
        return QVariant(QStringLiteral("en"));
    });
}

} // namespace fw::general
