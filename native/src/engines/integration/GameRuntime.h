#pragma once

// The console-side runtime of a game that is already built: fakelib/libSceAmpr.sprx
// (ampr-emu-ng or drakmor's ampr_emu) and its ampr_emu.index, inside a game
// folder, a packed folder, an .exfat (.zstd) or an .ffpkg image.
//
//   game.runtime {target, mode: "update" | "remove", sprx?, allowDowngrade?}
//
//   update  fakelib/libSceAmpr.sprx becomes the bundled pinned ampr-emu-ng, or
//           `sprx` (a file the user picked: refused unless it is a fake-SELF or
//           ELF that identifyRuntime() names ampr-emu-ng or ampr_emu). A game
//           without a runtime is refused (it does not use one). A runtime that
//           is a newer ampr-emu-ng than the chosen one is kept unless
//           allowDowngrade. ampr_emu.index follows:
//             * a game whose files are in zstd or LZ4 packs keeps its index;
//               only the runtime's own row gets the new size and time (the
//               packs' files are listed there and a folder scan would drop them);
//             * any other game gets the index the builds' "Auto" rule gives
//               (pfs::AmprMode::Auto): a missing one is added, one that does
//               not match the game's files is rebuilt, one that matches is kept.
//   remove  fakelib/libSceAmpr.sprx and ampr_emu.index go (an emptied fakelib
//           folder too); nothing else in fakelib is touched. Refused for a game
//           whose files are in zstd or LZ4 packs: it cannot run without the runtime.
//
// Folders are changed file by file through PartFile (each new file read back
// before it replaces the old one, and again after). Images are changed by the
// image's own edit job (image.exfat.edit, image.ffpkg.edit), which verifies the
// edited image and keeps the original until it has; then the runtime and the
// index are read back from the image. .ffpfs and .ffpfsc images cannot be
// edited in place: refused in validate() with the way round (Convert).

#include "core/Cancellation.h"
#include "core/Result.h"
#include "engines/ampr/GameFiles.h"
#include "engines/ampr/Runtime.h"
#include "jobs/Job.h"
#include "jobs/Module.h"

#include <QByteArray>
#include <QString>

namespace fw::integration {

inline const QString kRuntimeJob = QStringLiteral("game.runtime");

// What a game holds, found without changing anything.
struct GameRuntimeState {
    QString format;            // "folder", "exfat", "ffpkg", "ffpfs", "ffpfsc"
    QString runtimePath;       // as stored, '/'-separated ("fakelib/libSceAmpr.sprx"); "" = none
    qint64 runtimeBytes = 0;
    ampr::RuntimeInfo runtime; // kind None when there is none
    QString indexPath;         // the root's ampr_emu.index as stored; "" = none
    ampr::PackKind packs = ampr::PackKind::None; // ampr_zstd.index / ampr_assets.index at the root
    int fakelibEntries = 0;    // files and folders inside the runtime's folder, the runtime included

    bool hasRuntime() const { return !runtimePath.isEmpty(); }
    bool packed() const { return packs != ampr::PackKind::None; }
};

// Folders: a few look-ups by name, the runtime read whole. Images: the image's
// tree is read (integration::openFileTree), then the runtime. The game is at
// the top of the folder or image.
Result<GameRuntimeState> inspectGameRuntime(const QString& path, const CancellationToken& token = {});

// Why `path` cannot have its runtime changed in place ("" when it can): .ffpfs
// and .ffpfsc images, and anything that is not a folder or an image (English,
// as every engine error).
QString runtimeEditProblem(const QString& path);

// A runtime the user picked: refused unless it starts like a fake-SELF
// (4F 15 3D 1D) or an ELF and identifyRuntime() names ampr-emu-ng or ampr_emu.
Result<ampr::RuntimeInfo> checkRuntimeCandidate(const QByteArray& bytes, const QString& name);

// Sets the size and time of the row for `relPath` (relative to app0, compared
// without regard to ASCII case) in an AMPRIDX3 index. Every other byte stays.
// False when the index has no such row; CorruptData when it is not an index.
Result<bool> patchAmprIndexRow(QByteArray& index, const QByteArray& relPath, qint64 size, qint64 mtime);
// The size and time of that row (for checks and tests); NotFound without one.
Result<std::pair<qint64, qint64>> amprIndexRow(const QByteArray& index, const QByteArray& relPath);

void registerRuntimeJob(ModuleContext& ctx);

} // namespace fw::integration
