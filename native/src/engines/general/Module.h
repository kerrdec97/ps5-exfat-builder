#pragma once

#include "jobs/Module.h"

namespace fw::general {

// App-wide settings (General, Performance, Storage, Verification, Logging,
// Advanced) and the legacy keys that map onto them.
void registerModule(ModuleContext& ctx);

// Keys declared here (consumers: JobQueue, main.cpp, FileUtil callers).
namespace keys {
// The interface language: "en" or the code of a catalogue (core/Tr.h). Its
// choices are the catalogues fw::i18n::available() finds when the module is
// registered, so fw::i18n::configure() comes first (main.cpp).
inline const QString kLanguage = QStringLiteral("general.language");
inline const QString kConfirmOnClose = QStringLiteral("general.confirmCloseWhileBusy");
inline const QString kNotifyOnFinish = QStringLiteral("general.notifyOnFinish");
inline const QString kRestoreQueue = QStringLiteral("general.restoreQueueOnStart");
inline const QString kLastSourceDir = QStringLiteral("general.lastSourceFolder");
inline const QString kDefaultOutputDir = QStringLiteral("storage.defaultOutputFolder");
inline const QString kMaxConcurrentJobs = QStringLiteral("performance.maxConcurrentJobs");
inline const QString kJobsPerDrive = QStringLiteral("performance.jobsPerDrive");
inline const QString kWorkerThreads = QStringLiteral("performance.workerThreads");
inline const QString kPerformanceMode = QStringLiteral("performance.mode");
inline const QString kIoBufferMiB = QStringLiteral("performance.ioBufferMiB");
inline const QString kKeepAwake = QStringLiteral("performance.keepComputerAwake");
inline const QString kFreeSpaceMarginMiB = QStringLiteral("storage.freeSpaceMarginMiB");
inline const QString kTempFolder = QStringLiteral("storage.tempFolder");
inline const QString kLogLevel = QStringLiteral("logging.level");
inline const QString kLogKeepFiles = QStringLiteral("logging.keepFiles");
inline const QString kLogMaxMiB = QStringLiteral("logging.maxFileMiB");
inline const QString kKeepJobTemp = QStringLiteral("advanced.keepJobTempFolders");
inline const QString kVerifyAfterBuild = QStringLiteral("verification.verifyAfterBuild");
inline const QString kVerifyMode = QStringLiteral("verification.mode");
// "external", "always" or "never": when a verification drops the image from
// the system's memory first (engines/general/ReadBack.h).
inline const QString kReadFromDrive = QStringLiteral("verification.readFromDrive");
// Build jobs write `<image>.sha256` beside a finished image (engines/general/Fingerprint.h).
inline const QString kWriteFingerprint = QStringLiteral("verification.writeFingerprint");
inline const QString kAfterQueueAction = QStringLiteral("general.afterQueueAction");
inline const QString kAfterQueueThisRunOnly = QStringLiteral("general.afterQueueThisRunOnly");
inline const QString kAfterQueueDelay = QStringLiteral("general.afterQueueDelaySeconds");
inline const QString kAfterQueueOnlyIfOk = QStringLiteral("general.afterQueueOnlyIfAllSucceeded");
inline const QString kAutoRetryCount = QStringLiteral("general.autoRetryCount");
inline const QString kAutoRetryDelay = QStringLiteral("general.autoRetryDelaySeconds");
inline const QString kLogFolder = QStringLiteral("logging.folder");
inline const QString kDeleteSource = QStringLiteral("storage.deleteSourceAfterVerifiedBuild");
// "auto", "true" or "false", and how many files with "true". Every format's
// extraction reads them (they were the exFAT engine's own once, as an on/off
// switch: a stored true still means what it did).
inline const QString kExtractParallel = QStringLiteral("exfat.extractParallel");
inline const QString kExtractThreads = QStringLiteral("exfat.extractThreads");
} // namespace keys

// Effective worker-thread count for engines. performance.workerThreads 0 =
// automatic from the performance mode: low impact half the logical cores,
// balanced three quarters, maximum all of them.
int workerThreads(const SettingsValues& settings);
// performance.mode as the int applyProcessPriority() takes (0 low impact,
// 1 balanced, 2 maximum).
int performanceMode(const SettingsValues& settings);
// How many files to read at the same time from the drives that hold `places`
// (empty ones are skipped):
// the worker threads (at most 16) when each of them reports it is an SSD, 1
// when one does not (a hard disk, a network folder, a USB drive that does not
// say what it is): there, going back and forth between files costs more than
// it wins.
int readersAtOnce(const SettingsValues& settings, const QStringList& places);
// How many files an extraction of `image` into `destination` writes at the
// same time (exfat.extractParallel, exfat.extractThreads). Automatic is
// readersAtOnce() of the two.
int filesAtOnce(const SettingsValues& settings, const QString& image, const QString& destination);
// Read/write buffer size for streaming engines (performance.ioBufferMiB).
qint64 ioBufferBytes(const SettingsValues& settings);
// Free-space reserve every writer must keep (storage.freeSpaceMarginMiB);
// pass it as the margin to fw::ensureFreeSpace().
qint64 freeSpaceMarginBytes(const SettingsValues& settings);
// The user's temporary folder (storage.tempFolder) or empty for the default.
QString tempParentDir(const SettingsValues& settings);

// For build jobs, after the outcome is final: deletes the source folder when
// the user enabled storage.deleteSourceAfterVerifiedBuild AND the outcome is
// content-verified (verification Passed in "full" mode) AND no output lies
// inside the source (audit C1/C2). Returns true if the source was deleted;
// a refusal is added to outcome.warnings and logged, never an error.
bool deleteSourceAfterVerifiedBuild(const JobContext& ctx, const QString& sourceFolder, JobOutcome& outcome);

} // namespace fw::general
