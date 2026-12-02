#pragma once

// The ampr runtime on the console when Kraken Mount is the mounter.
//
// Kraken Mount lays the files of its runtime slot (/data/krakenmount/ampr/,
// connect/ps5/KrakenMount.h) over every game's fakelib, so the
// libSceAmpr.sprx there is the one zstd-packed games run with, whatever the
// game folder or image carries. The app's packs need ampr-emu-ng at least
// as new as the bundled runtime (engines/ampr/Runtime.h).
//
//   checkKrakenRuntime()   reads the slot's libSceAmpr.sprx over FTP and
//                          compares it with the bundled one;
//   installKrakenRuntime() puts the bundled one there (the old file is copied
//                          to this PC first; the new one is read back).
//
// ShadowMount+ has no such slot: a packed game keeps the runtime in its own
// fakelib/libSceAmpr.sprx (with ShadowMount+'s emulator updates off).

#include "connect/ps5/FtpClient.h"
#include "core/Cancellation.h"
#include "core/Result.h"
#include "engines/ampr/Runtime.h"

#include <QByteArray>
#include <QString>

#include <optional>

namespace fw::integration {

struct SlotRuntime {
    enum class Verdict {
        Missing,        // no libSceAmpr.sprx in the slot
        Bundled,        // byte for byte the app's runtime
        SameVersion,    // ampr-emu-ng of the bundled version (another build)
        Newer,          // ampr-emu-ng newer than the bundled one
        Older,          // ampr-emu-ng older than the bundled one: packs may not read
        UnknownVersion, // ampr-emu-ng whose version it does not say
        NotAmprEmuNg,   // ampr_emu or another library: zstd packs do not read
    };
    Verdict verdict = Verdict::Missing;
    ampr::RuntimeInfo info;
    qint64 size = 0;
    // Whether Install would help (Missing, Older, NotAmprEmuNg).
    bool installAdvised() const;
    // One sentence for the page, in the interface's language.
    QString describe() const;
};

// The verdict for the slot's file (nullopt = no file).
SlotRuntime assessSlotRuntime(const std::optional<QByteArray>& sprx);

Result<SlotRuntime> checkKrakenRuntime(ps5::FtpClient& client, const CancellationToken& token = {});

struct SlotInstall {
    SlotRuntime before;
    SlotRuntime after;  // the file read back
    QString backupPath; // the old file on this PC ("" when the slot was empty)
};
// Fails before touching the console when the bundled runtime is missing or
// damaged.
Result<SlotInstall> installKrakenRuntime(ps5::FtpClient& client, const QString& backupDir, const CancellationToken& token = {});

} // namespace fw::integration
