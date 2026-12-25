#pragma once

// Where pages hand work to the queue.
//
// Every function checks that the job kind is registered (AppContext::
// jobFactory().contains(kind)); when it is not, it returns an Error with
// code Unsupported and the UI shows the designed "not available in this
// build" state instead of enqueuing. Parameters are plain JSON, so the queue
// can persist, restore and retry them.
//
// Kinds and parameter names used by the UI (to reconcile with the engines):
//
//   Image builds   image.exfat.build / image.ffpkg.build / image.pfs.build
//                  {source, output (full file path), format ("ffpfsc" or "ffpfs" for PFS)}
//                  image.build.zstd {source, output, format}: the same build with the
//                  game's files in zstd packs first (ampr.zstdPack is on). The ZSTD
//                  image (format "zstdimage" here) is this job with format "exfat"
//                  and the output named <name>.zstd (GitHub #98)
//   Packed folder  ampr.pack {source (folder | .zip), output (the new folder)}
//                  the Build page's zstd output: the game's files in zstd packs, no image
//                  (ampr.unpack is registered too; the UI unpacks through game.extract)
//   Image verify   image.<fmt>.verify   {image}  (no source: standalone integrity check)
//   Image extract  image.<fmt>.extract  {image, output, deep (PFS)}
//                  <fmt> from the extension: .exfat → exfat, .ffpkg → ffpkg,
//                  .ffpfs/.ffpfsc → pfs.
//   Game extract   game.extract {source (folder | image), output, unpackPacks}
//   FPKG build     fpkg.build   {source (folder | .gp5 | image), output?, contentId?, contentVersion?,
//                               title?, titleAllLanguages?, basePackage?, baseFolder?, exactSource?, updateOutput?,
//                               dlcFolders? [folders], App builds only (#95)}
//   FPKG add-on    fpkg.addon   {payloadFolder, output?, contentId?, entitlementKey, volumeType?}
//   FPKG verify    fpkg.verify  {package, integrity: bool}
//   FPKG extract   fpkg.extract {package, destination}
//   FPKG backport  fpkg.backport {..} as engines/fpkg/BackportUpdate.h reads them (the page builds the object)
//   DLC            dlc.convert  {..} as engines/dlc/DlcConvert.h reads them (the page builds the object)
//   Library        library.scan     {folders: [..]} → details.games = [LibraryGame::toJson()]
//   PS5            ps5.ftp.upload   {sources: [..], remoteDir?, host?, port?, allowProtectedPaths?,
//                                    parallel?, resume?, retries?}
//                  ps5.ftp.download {sources: [remote..], localDir, overwrite?, host?, port?,
//                                    parallel?, resume?, retries?}
//                  ps5.payload.send {file, target? ("payload"|"shadowmount"|...), host?, port?}
//                  ps5.dpi.install  {package, host?, port?}
//                  ps5.y2jb.autoBlock {region ("USA"|"EU"|"JP"), confirmed: true, backupDir?, host?, port?}
//                  ps5.shadowmount.stop  {host?, port?}
//                  ps5.shadowmount.eject {host?, apiPort?, path?}
//                  ps5.crashdumps.capture {host?, port?, minutes, outputDir?}
//                  ps5.ftp.diagnose {host?, port?, folder?, speedTest} → details = ps5::FtpDiagnosis::toJson()
//   AMPR index     ampr.index.local {folder, force?, allowAssetPacks?}  (pfs: writes <folder>/ampr_emu.index)
//                  ampr.index.ftp   {remoteFolder, host?, port?, allowAssetPacks?}
//                                   (integration: build on the console folder, upload with .bak)
//   AMPR runtime   game.runtime {target (folder | .exfat | .zstd | .ffpkg), mode ("update"|"remove"), sprx?, allowDowngrade?}
//                  (integration/GameRuntime.h: fakelib/libSceAmpr.sprx and ampr_emu.index; .ffpfs(c) refused)
//   Image edit     image.exfat.edit {image, operations: [{op: add|replace|delete|mkdir, imagePath, localPath}]}
//                  image.ffpkg.edit {image, operations: [{op: add|replace|delete|rename|mkdir, path, source, newName}]}
//   Convert        image.convert    {image, format ("exfat"|"ffpkg"|"ffpfs"|"ffpfsc"), output (file path),
//                                     method? ("direct"|"repack"), replaceExisting?}
//   Make smaller   image.smaller    {source (.pkg | image | game folder), output (image file; a .pkg: its folder),
//                                     keep: [language codes], level? (FFPFSC 1-9, FPKG 0-9; 9), keepBackup? (true),
//                                     replaceExisting?, format? (game folder only; "ffpfsc")}
//                  extract → Language Stripper → the same format again (engines/integration/Smaller.h);
//                  details = {source, format, keep, removedItems, removedBytes, sourceBytes, outputBytes, backupZip?}
//   Backport       backport.export  {game, targetSdk (4..13), output (folder), proFix?, pssr2?, offline?}
//                  (app/backport/BackportJobs.h, registered by AppContext: one engine run, Apply off;
//                  details = {zip, status, headline, targetSdk, titleId, title, version, gameSdk})
//   One Shot       oneshot.run      {game, targetSdk (4..13), format (exfat|ffpkg|ffpfsc|ffpfs|zstdimage|zstdfolder|fpkg),
//                                     output (folder), name?, proFix?, pssr2?, offline?, bothFpkgGroups?,
//                                     keepBackportZip? (true), keepLanguages? [codes] (beta; absent = none removed)}
//                  backport.export → hard-link staging tree with the backport laid over it → the format's
//                  build (verified); FPKG: fpkg.backport with buildBase (engines/integration/OneShot.h);
//                  details = {game, targetSdk, format, output, backports: [{targetSdk, group, zip, status,
//                  headline}], titleId, staging? ("linked"|"copied"), languages?}
//   Compare        image.compare    {a (image), b (image or folder), depth ("full" (default) | "structure")}
//                  Images: .exfat / .ffpkg / .ffpfs / .ffpfsc (either side may also be a folder).
//                  The job succeeds whatever it finds and leaves outcome.verification NotRun;
//                  summary = one line; details = {
//                    a, b: {path, kind, files, dirs, bytes}, depth, identical: bool,
//                    counts: {missing, extra, missingDirs, extraDirs, sizeDifferent, contentDifferent,
//                             unreadable, differences, filesInBoth, contentCompared, bytesCompared, padded},
//                    missing, extra, missingDirs, extraDirs: [path]   ("missing" = only in A, "extra" = only in B),
//                    sizeDifferent: [{path, a, b}], contentDifferent: [{path, offset (first differing byte)}],
//                    unreadable: [{path, message}], listLimit (500), truncated: bool, warnings: [..] }
//                  Lists hold at most listLimit entries; counts are exact.
//   Hex preview    no job: services/HexPreview reads slices of a file inside an image on a
//                  worker thread (read-only, the image is not kept open between slices).
//   Dump rename    library.rename   {mode: preview|apply|undo, source, preset?, destination?, items: [{source, name, selected}], undoLog}
//   Updates        update.check     {apiUrl?}            → details = ReleaseInfo (+ newer, upToDate, canDownload, note)
//                  update.download  {release: <details>} → outputs[0] = the verified program file, left in the
//                                   cache folder (details + file, sha256); nothing starts or replaces it
//   Wine (macOS)   tools.wine.download     {} → outputs[0] = <local data>/wine/<version> (engines/fpkg/
//                                          WineDownload.h: the pinned file, size and SHA-256 checked, unpacked,
//                                          marked complete; refused off macOS and while FW_OFFLINE is set)
//   Tools          tools.languages.scan    {folder, batch}
//                  tools.languages.strip   {gameRoot, remove: [..], backupFolder?}
//                  tools.languages.restore {backupZip, gameRoot}
//                  tools.dump.check        {folder, title?, repair?} → details = {folder, findings, counts, facts,
//                                          repair, afterRepair?} (engines/tools/DumpCheck.h; reads the dump,
//                                          changes nothing; `repair`: the account of the repair it follows)
//                  tools.dump.tidy         {folder, paths: [..], title?} → the junk of a dump to the system's
//                                          trash (engines/tools/DumpRepair.h; never deletes)
//                  tools.report            {destinationFolder, logsFolder, extraFiles: [..], diagnostics: {}}

#include "core/Result.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

class QWidget;

namespace fw {
class AppContext;
struct JobRecord;
}

namespace fw::jobs {

// Format identifiers as the UI names them.
inline const QString kFormatExfat = QStringLiteral("exfat");
inline const QString kFormatFfpkg = QStringLiteral("ffpkg");
inline const QString kFormatFfpfsc = QStringLiteral("ffpfsc");
inline const QString kFormatFfpfs = QStringLiteral("ffpfs"); // uncompressed PFS (Build and Convert; image.pfs.build format=ffpfs)

// The ZSTD image (GitHub #98, experimental): one "<game>.zstd" file, an exFAT
// image with the game's files in zstd packs, what Kraken Mount MOD mounts
// (engines/integration/ZstdImage.h). Its own format on the Build page and in
// the Library's bulk build; submitImageBuild queues image.build.zstd with
// format "exfat", zstd packs on and the output named .zstd.
inline const QString kFormatZstdImage = QStringLiteral("zstdimage");
inline const QString kZstdImageExtension = QStringLiteral(".zstd");

QString imageBuildKind(const QString& format);     // "image.exfat.build", ..., "image.build.zstd" (zstdimage)
// op = "verify" | "extract"; "" if unknown. A .zstd is an exFAT image (its
// content is checked when the job is submitted).
QString imageKindForFile(const QString& path, const QString& op);
QString outputExtension(const QString& format);    // ".exfat", ".ffpkg", ".ffpfs", ".ffpfsc", ".zstd" (zstdimage)

bool isAvailable(const AppContext& ctx, const QString& kind);
QStringList missingKinds(const AppContext& ctx, const QStringList& kinds);
Error unavailable(const QString& kind);

Result<QString> submitImageBuild(AppContext& ctx, const QString& format, const QString& source, const QString& outputDir,
                                 const QString& label, const QVariantMap& overrides, const QJsonObject& extra = {});
// ampr.pack: the game (a folder or an archived dump) as a new folder whose files
// are in zstd packs next to the bundled runtime; no image. `output` is the new
// folder itself (it must not exist, or be empty).
Result<QString> submitPackFolder(AppContext& ctx, const QString& source, const QString& output, const QVariantMap& overrides,
                                 const QJsonObject& extra = {});
Result<QString> submitVerify(AppContext& ctx, const QString& imageOrPackage, const QVariantMap& overrides);
// game.extract: a game (folder or image, an image inside a PFS container
// included) into a new folder, zstd/LZ4 packs unpacked unless `unpackPacks` is false.
Result<QString> submitGameExtract(AppContext& ctx, const QString& source, const QString& destination, bool unpackPacks,
                                  const QVariantMap& overrides = {});
Result<QString> submitExtract(AppContext& ctx, const QString& imageOrPackage, const QString& destination,
                              const QVariantMap& overrides);
Result<QString> submitFpkgBuild(AppContext& ctx, const QString& sourceType, const QString& source, const QString& output,
                                const QJsonObject& details, const QVariantMap& overrides);
// fpkg.backport (engines/fpkg/BackportUpdate.h): backport files as separate
// update packages against a base .pkg, or with buildBase the game's package
// first and the updates against it.
Result<QString> submitFpkgBackport(AppContext& ctx, const QJsonObject& params, const QVariantMap& overrides = {});
// dlc.convert (engines/dlc/DlcConvert.h).
Result<QString> submitDlcConvert(AppContext& ctx, const QJsonObject& params, const QVariantMap& overrides = {});
Result<QString> scanLibrary(AppContext& ctx, const QStringList& folders);
Result<QString> submitPayload(AppContext& ctx, const QString& host, int port, const QString& file);
// `apiUrl`: empty = GitHub (the job refuses any other address outside tests).
Result<QString> submitUpdateCheck(AppContext& ctx, const QString& apiUrl = {});
Result<QString> submitUpdateDownload(AppContext& ctx, const QJsonObject& release);
// tools.wine.download (macOS: engines/fpkg/WineDownload.h), the fixJob of the
// Wine and Publishing Tools rows. One at a time: a download already in the
// queue is returned instead of a second one. When it succeeds the tools are
// checked again, so those rows (and the Build page) turn ready without a restart.
Result<QString> submitWineDownload(AppContext& ctx);
Result<QString> submitLanguageScan(AppContext& ctx, const QString& folder, bool batch);
Result<QString> submitLanguageStrip(AppContext& ctx, const QString& gameRoot, const QStringList& remove,
                                    const QString& backupFolder);
Result<QString> submitLanguageRestore(AppContext& ctx, const QString& backupZip, const QString& gameRoot);
// tools.dump.check: a read-only check of the game dump in `folder` (structure,
// executables, backport state, file names). `title`: the game's name for the
// job's row ("Check Astro Bot"); empty = the folder's name.
// `repair`: after a repair (app/services/DumpRepair.h), its account: the
// check logs its steps and gives it back as details.afterRepair.
Result<QString> submitDumpCheck(AppContext& ctx, const QString& folder, const QString& title = {}, const QJsonObject& repair = {});
// tools.dump.tidy: moves `paths` (relative to `folder`, the junk a check
// found) to the system's trash; never deletes.
Result<QString> submitDumpTidy(AppContext& ctx, const QString& folder, const QStringList& paths, const QString& title = {});
// The ZIP holds the logs with the newest crash reports beside them (text),
// the settings, history and queue files, `diagnostics` and `extraFiles`. Of
// the extra files a memory dump (.dmp) is never passed on (it cannot be
// cleaned of secrets), nor a crash report the job finds by itself.
Result<QString> submitProblemReport(AppContext& ctx, const QString& destinationFolder, const QJsonObject& diagnostics,
                                    const QStringList& extraFiles = {});
// Of the crash files on disk (newest first, crash::previousCrashFiles()), the
// ones of the newest crash: its report and its dump.
QStringList newestCrashFiles(const QStringList& crashFiles);

Result<QString> submitFtpDownload(AppContext& ctx, const QString& host, int port, const QStringList& remotePaths,
                                  const QString& localDir, bool overwrite);
Result<QString> submitFtpUploadMany(AppContext& ctx, const QString& host, int port, const QStringList& localPaths,
                                    const QString& remoteDir, bool allowProtectedPaths);
Result<QString> submitDpiInstall(AppContext& ctx, const QString& host, int port, const QString& package);
Result<QString> submitY2jbAutoBlock(AppContext& ctx, const QString& host, int port, const QString& region,
                                    const QString& backupDir);
Result<QString> submitShadowMountStop(AppContext& ctx, const QString& host, int port);
// Unmounts one USB drive through the ShadowMount+ 1.7 API (`path` is its mount point).
Result<QString> submitShadowMountEject(AppContext& ctx, const QString& host, int apiPort, const QString& path);
// Watches the console's crash folder for `minutes` (0 = until stopped); `outputDir` empty = the job's default.
Result<QString> submitCrashDumpCapture(AppContext& ctx, const QString& host, int port, int minutes, const QString& outputDir);
// `folder` empty = the games folder from Settings.
// `allowProtectedPaths`: the user confirmed a system folder (the checks write a small file there).
Result<QString> submitFtpDiagnose(AppContext& ctx, const QString& host, int port, const QString& folder, bool speedTest,
                                  bool allowProtectedPaths = false);
// `operations` already in the engine's JSON shape (see the header comment).
Result<QString> submitImageEdit(AppContext& ctx, const QString& image, const QJsonArray& operations,
                                const QVariantMap& overrides);
// `method` "direct" | "repack" | "" (the engine default: direct for .exfat/.ffpkg -> .ffpfsc).
Result<QString> submitConvert(AppContext& ctx, const QString& image, const QString& format, const QString& output,
                              const QVariantMap& overrides, const QString& method = {}, bool replaceExisting = false);
// image.smaller (engines/integration/Smaller.h): `params` = {source, output, keep: [codes],
// level?, keepBackup?, replaceExisting?, format? (a game folder only)}.
Result<QString> submitMakeSmaller(AppContext& ctx, const QJsonObject& params, const QVariantMap& overrides = {});
// oneshot.run (engines/integration/OneShot.h): `params` as listed above.
Result<QString> submitOneShot(AppContext& ctx, const QJsonObject& params, const QVariantMap& overrides = {});
// `depth` = "full" | "structure".
Result<QString> submitCompare(AppContext& ctx, const QString& a, const QString& b, const QString& depth);
Result<QString> submitLibraryRename(AppContext& ctx, const QString& mode, const QString& source, const QString& preset,
                                    const QString& destination, const QJsonArray& items, const QString& undoLog);
Result<QString> submitAmprIndexLocal(AppContext& ctx, const QString& folder, bool force, bool allowAssetPacks = false);
Result<QString> submitAmprIndexFtp(AppContext& ctx, const QString& host, int port, const QString& remoteFolder);
QString imageEditKind(const QString& image); // "image.exfat.edit" (.exfat, .zstd) / "image.ffpkg.edit" / ""
// game.runtime: `remove` false = update to `sprx` ("" = the bundled runtime);
// `allowDowngrade` also replaces a newer ampr-emu-ng.
Result<QString> submitRuntimeChange(AppContext& ctx, const QString& target, bool remove, const QString& sprx = {},
                                    bool allowDowngrade = false);

// Kinds the Queue page hides (system jobs: update checks).
bool isSystemKind(const QString& kind);

// What "Cancel the running job?" says about this job: how far it is, and what
// a cancel leaves behind.
QString cancelText(const fw::JobRecord& rec);

// Asks "Cancel the running job?" (with "Also remove it from the queue") in a
// sheet over `host`'s window, then cancels. Returns true when it was cancelled.
// Queued jobs are removed without asking; finished jobs are left alone.
bool cancelWithConfirm(AppContext& ctx, QWidget* host, const QString& id);

} // namespace fw::jobs
