#pragma once

// Who built a PS5 package, told from its install metadata (GitHub #100).
//
// A package ends with a stored (uncompressed) ZIP of install-time metadata,
// the "SI" archive: common/etc/naps_meta_18.dat, naps_meta_300/301/302/308.dat,
// pfsimage.xml, playgo-chunk.dat and so on (publicly documented in drakmor's
// LibProsperoPkg docs/ps5-pkg-format.md, section 5.4). Sony's Publishing Tools
// and the LibProsperoPkg engine (PSVIETHOA's built-in engine, fpkg-gui and
// tools built on it) write it differently; measured on real packages by
// PSVIETHOA FPKG Builder 2.2.4:
//
//   Publishing Tools: naps_meta_300.dat is 72 bytes, playgo-scenario.json present
//   LibProsperoPkg:   naps_meta_300.dat is 48 bytes, no playgo-scenario.json
//
// img_create --ref_pkg_path reads the base's naps_meta_18.dat with the
// Publishing Tools' own key; against a LibProsperoPkg base (or one without the
// metadata) it stops with "NAPS metadata missing", but only after compressing
// the whole update. Reading the ZIP's directory from the end of the file takes
// a few kilobytes, so the backport update refuses such a base at once.
//
// Only the directory is read (names and sizes): nothing is decrypted.

#include "core/Result.h"

#include <QHash>
#include <QString>
#include <QStringList>

namespace fw::fpkg {

enum class PackageProducer {
    Unknown,          // no metadata archive found at the end, or a layout not listed above
    PublishingTools,  // Sony's Publishing Tools (an update can be built against it)
    LibProsperoPkg,   // the LibProsperoPkg engine (no update can be built against it)
    NoNapsMetadata,   // a metadata archive without naps_meta files (repacked or stripped)
};

struct PackageSupplement {
    bool found = false;               // a ZIP directory was found at the end of the file
    QStringList members;              // in directory order
    QHash<QString, qint64> sizes;     // member -> uncompressed size
    PackageProducer producer = PackageProducer::Unknown;
};

// Reads the metadata archive's directory from the last 128 KiB of `path`.
// Fails only when the file cannot be read; a file without the archive gives
// found == false and producer Unknown.
Result<PackageSupplement> readPackageSupplement(const QString& path);

// The classification above, from a directory listing (tests use it directly).
PackageProducer classifySupplement(const QStringList& members, const QHash<QString, qint64>& sizes);

// The English refusal for a base an update cannot be built against, or "" when
// the producer allows it (Publishing Tools, Unknown).
QString updateBaseProblem(PackageProducer producer, const QString& basePackage);

} // namespace fw::fpkg
