#pragma once

// The user's Sony Publishing Tools: where prospero-pub-cmd.exe is, whether its
// folder looks complete, the optional prospero-dds2png.exe, the VC++ x64
// runtime it needs on Windows, and the dependency probes shown in
// Settings > Tools. Nothing is searched for beyond the configured path, the
// SCE_PROSPERO_PUBTOOLS environment variable and <app>\tools\fpkg-toolkit (a
// private build's own copy), and nothing is downloaded.

#include "core/Dependencies.h"
#include "engines/fpkg/WineHost.h"

#include <QString>
#include <QStringList>

#include <optional>

namespace fw::fpkg {

inline const QString kPubCmdExeName = QStringLiteral("prospero-pub-cmd.exe");
inline const QString kDds2pngExeName = QStringLiteral("prospero-dds2png.exe");
inline const QString kPubToolsEnvVar = QStringLiteral("SCE_PROSPERO_PUBTOOLS");

struct PubToolchain {
    QString exe;          // absolute path of prospero-pub-cmd.exe ("" = not found)
    QString binDir;       // folder holding the exe
    QString toolkitRoot;  // parent of toolchain\ or bin\, else binDir
    QString profile;      // patch-manifest.json "profile", if any
    QStringList problems; // the tool cannot be used (English: also the build jobs' error text)
    QStringList warnings; // it may not work (English)
    // The same texts in the interface language, for the Settings > Tools row.
    QStringList shownProblems;
    QStringList shownWarnings;
    bool runtimeMissing = false; // the VC++ x64 runtime is missing (one of `problems`)
    // Linux and macOS: the tool is run through Wine (locatePublisher()); a
    // Wine that cannot be used is one of `problems`.
    bool viaWine = false;
    WineHost wine;

    bool ok() const { return !exe.isEmpty() && problems.isEmpty(); }
    QString summary() const;
    // How a path is written for the tool: as it is, or in Wine's Z: form.
    QString toolPath(const QString& nativePath) const { return viaWine ? toWinePath(nativePath) : nativePath; }
    std::optional<WineHost> host() const { return viaWine ? std::optional<WineHost>(wine) : std::nullopt; }
};

// `configured` may be the exe, its folder, or a toolkit root holding
// toolchain\ or bin\ (off Windows also PSVIETHOA FPKG Builder's folder, its
// app/ folder or its .app: sony-sdk/ in or beside them). Falls back to
// `envValue` when `configured` is empty, then to a toolkit bundled with a
// private build (bundledToolkitDir()).
PubToolchain locatePubTools(const QString& configured, const QString& envValue);
PubToolchain locatePubTools(const QString& configured); // env from SCE_PROSPERO_PUBTOOLS
// locatePubTools(), then, where the tool is a Windows program on another
// system, the Wine that runs it (`wineExecutable`: the fpkg.wineExecutable
// setting). The same as locatePubTools() on Windows.
PubToolchain locatePublisher(const QString& configured, const QString& wineExecutable);

// <app folder>/tools/fpkg-toolkit ("" without a QCoreApplication).
QString bundledToolkitDir();

// prospero-dds2png.exe: the configured path, else next to the toolkit root or
// the exe. "" when not found.
QString locateDds2png(const PubToolchain& tools, const QString& configured);

// Windows: VC++ 2015-2022 x64 runtime DLLs (msvcp140, vcruntime140,
// vcruntime140_1) found neither in the system folder nor next to the tool.
// The app's own copies are deliberately not counted: the tool cannot see them.
// Empty elsewhere.
QStringList missingVcRuntimeDlls(const QString& toolDir);

// Friendly text for Windows NTSTATUS exit codes of the tool, or "".
QString exitCodeHint(int exitCode);
bool exitCodeMeansMissingRuntime(int exitCode);

// ---- SDK Fix toolchain (the ppr-pkg Companion's SdkFix.Check) -------------------
// Backport update packages need Sony's publisher from a verified SDK Fix
// release: prospero-pub-cmd.exe and libScePubTools.dll from the same release
// (SHA-256 pairs below), and the seven ext\ helpers. fix15 is the release the
// reference tool (PSVIETHOA FPKG Builder 3.1) ships: it keeps the SDK version
// of param.json in the package, which fix12 and fix13 replace by 0.
struct SdkFixStatus {
    enum class State { Ready, Missing, Wrong };
    State state = State::Missing;
    QString release;          // "sdk-fpkg279-fix15" / "sdk-fpkg279-fix13" / "sdk-fpkg279-fix12"
    bool recommended = false; // fix15
    QString text;             // the Companion's status line
    bool ready() const { return state == State::Ready; }
};
struct SdkFixRelease {
    QString label;
    QString pubCmdSha256;
    QString libSha256;
    bool recommended;
};
const QList<SdkFixRelease>& sdkFixReleases();
inline const QString kPprPkgOwnLibSha256 = QStringLiteral("1468B2BEEDB8C9642D7A8FC7C5ED7E6CEC1CC5A548E6912846DDE57F87CAF2C5");
const QStringList& sdkFixExtFiles(); // da.exe fa.exe ispc_texcomp.dll libatrac9.dll p2d.exe ric.exe sc2.exe

// Hashes are cached in memory per file stamp (path, size, modification time).
SdkFixStatus checkSdkFixToolchain(const PubToolchain& tools);

// TEMP/TMP for Sony's publisher: the folder's 8.3 short-name alias when that
// is shorter (the SDK fails on long temporary paths). `aliased` is set when
// the alias is used. kPublisherTempMaxChars is the Companion's limit.
inline constexpr int kPublisherTempMaxChars = 120;
QString publisherTempPath(const QString& dir, bool* aliased = nullptr);

DependencyInfo probePubCmd(const SettingsValues& settings);
DependencyInfo probeDds2png(const SettingsValues& settings);
// Linux and macOS (registered there only): Wine, Rosetta 2 and the app's prefix.
// On a Mac without Wine it offers tools.wine.download (fixJob); NotApplicable
// where winePolicy() is NotNeeded.
DependencyInfo probeWine(const SettingsValues& settings);

} // namespace fw::fpkg
