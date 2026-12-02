#pragma once

// Kraken Mount (quer3q/kraken-mount, GPL-3.0-or-later): a game mounter for
// the PS5 like ShadowMount+, loaded as kraken-mount.elf through elfldr. The
// app only talks to it: its HTTP API (SmpApi.h: /api/v1 on port 8097, GET
// /api/state) and its files over FTP. Nothing of its code is used here; the
// facts come from its README, DESIGN.md and release notes 0.3.0-0.4.3:
//
//   /data/krakenmount/config.toml   settings: a flat TOML subset, key = value
//                                   with strings, true/false, integers and
//                                   arrays of strings; # comments. Written
//                                   with defaults at its first start; its web
//                                   page (port 8097) changes the same file.
//   /data/krakenmount/ampr/         the runtime slot: Kraken Mount installs
//                                   its ampr-emu-ng libSceAmpr.sprx there at
//                                   start and lays the folder's files over
//                                   every game's fakelib; another build put
//                                   there is used instead (a libkernel.sprx
//                                   there is never copied).
//   /data/krakenmount/kraken.log    its log.
//
// It mounts debug FPKG (.pkg), game folders (plain or in zstd / LZ4 packs)
// and, since 0.4.2, .exfat, .ffpkg, .ffpfs and .ffpfsc images. It waits for
// ShadowMount+ to stop: the two are not meant to run together.
//
// Blocking FTP work; run it on a Qt-started thread (ConsoleToolTab).

#include "connect/ps5/FtpClient.h"
#include "core/Cancellation.h"
#include "core/Result.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

namespace fw::ps5::kraken {

inline const QString kDataDir = QStringLiteral("/data/krakenmount");
inline const QString kConfigPath = QStringLiteral("/data/krakenmount/config.toml");
inline const QString kAmprSlot = QStringLiteral("/data/krakenmount/ampr");
inline const QString kSlotRuntimePath = QStringLiteral("/data/krakenmount/ampr/libSceAmpr.sprx");
inline const QString kLogPath = QStringLiteral("/data/krakenmount/kraken.log");
inline const QString kPayloadName = QStringLiteral("kraken-mount.elf");
inline const QString kShadowMountDir = QStringLiteral("/data/shadowmount");
inline constexpr qint64 kMaxConfigBytes = 1024 * 1024;
inline constexpr qint64 kMaxRuntimeBytes = 32LL * 1024 * 1024;

// ---- config.toml ----------------------------------------------------------------------

enum class ValueType { String, Bool, Integer, StringArray };

struct ConfigEntry {
    QString key;
    ValueType type = ValueType::String;
    QString text;      // String: the unquoted text; Bool: "true"/"false"; Integer: the digits
    QStringList items; // StringArray
    int line = 0;      // 1-based, where the key is
};

struct ConfigProblem {
    int line = 0;       // 1-based; 0 = the whole file
    QString message;    // in the interface's language
    bool error = true;  // false: a warning (an unknown key, an unexpected type)
};

struct ParsedConfig {
    std::vector<ConfigEntry> entries;
    std::vector<ConfigProblem> problems;
    bool hasErrors() const;
    int warningCount() const;
    const ConfigEntry* find(const QString& key) const;
};

// Reads the flat TOML subset. Errors: a line that is not `key = value`, a
// value that is not a string, true/false, an integer or an array of strings,
// an unclosed string or array, a [section], a key given twice. Warnings: a
// key Kraken Mount 0.4.3 does not document, a documented number or list key
// with another type.
ParsedConfig parseConfig(const QString& text);
// The keys of Kraken Mount 0.4.3's settings table.
const QStringList& knownConfigKeys();

struct ConfigFile {
    QString text;        // "" when missing
    bool exists = false;
};
// RETR of config.toml (decoded like the ShadowMount+ config: bytes that are
// not UTF-8 come back unchanged when saved).
Result<ConfigFile> loadConfig(FtpClient& client, const CancellationToken& token = {});
// Saves `text` as config.toml: with `expected`, refused (AlreadyExists) when
// the file changed on the console since it was loaded ("" = it did not
// exist); the current file is copied to `backupDir` on this PC first; the new
// one is uploaded under a temporary name and swapped in, then read back and
// compared. Refused (InvalidArgument) when parseConfig() finds an error.
// Returns the local backup ("" when there was no file).
Result<QString> saveConfig(FtpClient& client, const QString& text, const QString& backupDir,
                           const std::optional<QString>& expected = std::nullopt, const CancellationToken& token = {});

// ---- the ampr runtime slot ------------------------------------------------------------

// The slot's libSceAmpr.sprx, or nullopt when there is none.
Result<std::optional<QByteArray>> readSlotRuntime(FtpClient& client, const CancellationToken& token = {});
// Puts `sprx` into the slot (creating the folder): the current file is copied
// to `backupDir` on this PC first, the new one is uploaded under a temporary
// name, swapped in, then read back and compared. Returns the local backup
// ("" when the slot was empty).
Result<QString> writeSlotRuntime(FtpClient& client, const QByteArray& sprx, const QString& backupDir,
                                 const CancellationToken& token = {});

// ---- which mounter is on the console (files) -----------------------------------------

struct InstalledMounters {
    bool kraken = false;      // /data/krakenmount is there
    bool shadowMount = false; // /data/shadowmount is there
};
// From the data folders over FTP (both may be there when both were used).
InstalledMounters findInstalledMounters(FtpClient& client);

} // namespace fw::ps5::kraken
