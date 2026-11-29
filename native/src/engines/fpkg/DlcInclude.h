#pragma once

// DLC folders packed with an App build (GitHub #95).
//
// Each folder is one DLC's extracted content: a folder with its own
// sce_sys/param.json naming its Content ID, as Image tools' extraction of a
// DLC .pkg (or a dumper) produces. The build packs each folder as the root
// folder addcont<N> of the game package, numbered after every addcont<N> the
// game already has (a folder or a file at the game's top, or a mount point
// in its dlc_emu.ini), and the packaged dlc_emu.ini gets one [PSAC] entry per
// DLC (content_id, download_status INSTALLED, mount_point /app0/addcont<N>),
// written after the game's own entries in the format of the DLC emulator
// editor (Library › DLC emulator). The game folder and the DLC folders are
// never written: the scanner reads each DLC folder in place as if it were
// that root folder (ScanOptions::mounts), and the new dlc_emu.ini is a
// generated input in the project's assets folder.
//
// The game must have the DLC emulator's module (fakelib/libSceAppContent.sprx
// or .prx, fakelib2 also counts) and "Keep the DLC emulator" must be on;
// otherwise the build is refused before it starts.

#include "core/Result.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <vector>

namespace fw::fpkg {

// dlc_emu's limits (its README): mount_point at most 15 characters
// ("/app0/addcont99"), the INI at most 32 KiB.
inline constexpr int kMaxDlcMountNumber = 99;
inline constexpr qint64 kDlcEmuIniLimitBytes = 32 * 1024;

struct DlcFolder {
    QString folder;     // absolute path
    QString contentId;  // from its sce_sys/param.json
    QString title;      // its titleName, or ""
};

struct DlcMount {
    QString folder;
    QString contentId;
    QString title;
    QString mountFolder;                // "addcont1"
    QString mountPoint() const { return QStringLiteral("/app0/") + mountFolder; }
};

struct DlcPlan {
    std::vector<DlcMount> mounts;
    QByteArray dlcEmuIni;               // the packaged dlc_emu.ini (the game's own bytes + the new entries)
    bool gameHasDlcEmuIni = false;
    QStringList warnings;
};

// Reads the DLC folders (cheap: one small file each; also used on the UI
// thread). Errors (InvalidArgument / NotFound / CorruptData / AlreadyExists),
// each naming the folder: not a folder, no sce_sys/param.json, a param.json
// that cannot be read or names no valid Content ID, one folder listed twice
// or inside another, two folders with one Content ID.
Result<std::vector<DlcFolder>> readDlcFolders(const QStringList& folders);

// True when `gameRoot` has the DLC emulator module libSceAppContent (.sprx or
// .prx) in fakelib or fakelib2 (any letter case).
bool hasDlcEmulatorModules(const QString& gameRoot);

// The plan against the game's top folder (the source folder, or the staged
// tree of an image). Errors: "Keep the DLC emulator" off, no emulator module,
// a DLC folder inside the game folder (or the game inside it), a DLC that is
// the game itself, a Content ID the game's dlc_emu.ini already lists, more
// mount folders than dlc_emu allows, a dlc_emu.ini over 32 KiB. A DLC whose
// title ID is not the game's is a warning (it may not be seen by the game).
Result<DlcPlan> planDlcMounts(const QString& gameRoot, const QString& gameContentId,
                              const std::vector<DlcFolder>& dlc, bool keepDlcEmulator);

// `existing` (the game's dlc_emu.ini, may be empty) with one entry per mount
// after it, in the DLC emulator editor's format: "[PSAC]", content_id,
// download_status=INSTALLED, mount_point, entries separated by a blank line.
// The game's own bytes are kept as they are; the new lines use its line
// ending (CRLF when it has none, as the editor writes).
QByteArray dlcEmuIniWith(const QByteArray& existing, const std::vector<DlcMount>& mounts);

} // namespace fw::fpkg
