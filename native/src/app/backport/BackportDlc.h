#pragma once

// Add DLC (PS5 Backport GUI 0.3.5-test5, dlc.py): the part that runs in that
// program's window, ported one to one. It finds a game's DLC; the bundled
// worker's "dlc" job (BackportPage::dlcJob) then adds the dlc_emu 0.3
// libraries and a dlc_emu.ini of the ticked entries to the backport ZIP.
//
// The list comes from
//  * the game itself (offline): an existing dlc_emu.ini, dumped DLC folders
//    (addcont0, dlc1, ...) holding their own sce_sys/param.json, and complete
//    content IDs of this game written in eboot.bin (first GiB);
//  * the PlayStation Store (online): the game's product page lists its add-ons
//    with their type;
//  * ProsperoPatches (online): the add-on packages Sony serves for the title.
// Editions, bundles, season passes and currency are listed but unticked.
// Online lookups are skipped while FW_OFFLINE is set (tests, CI).
//
// Blocking: call findDlc() on a worker thread. The network goes through a
// replaceable Fetch (tests use canned pages).

#include "core/Result.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <vector>

namespace fw::bp::dlc {

inline constexpr const char* kIni = "dlc_emu.ini";
inline constexpr int kMountLimit = 15;             // dlc_emu's mount_point length
inline constexpr qint64 kScanLimit = 1LL << 30;    // eboot.bin bytes searched

bool isContentId(const QString& s); // XX0000-XXXX00000_00-<16 of A-Z0-9>
bool isTitleId(const QString& s);   // PPSA12345

struct Entry {
    QString contentId;
    QString name;
    QString kind;        // the store's type ("Map", "Vehicle", ...)
    QString size;        // package size when a source names it
    QString mountPoint;  // /app0/addcontN for DLC data in the package
    QStringList sources;
    bool ticked = true;
    QString reason;      // why it is left unticked
    QString label() const { return contentId.right(16); }
    // {"content_id", "name", "mount_point"}: what the worker's job reads.
    QJsonObject toJob() const;
};

struct Identity {
    QString titleId, contentId, title, version; // any may be empty
};
// From sce_sys/param.json of a game folder or a backport ZIP (any letter case,
// either slash); empty when there is none or it cannot be read.
Identity identity(const QString& src);
Identity paramIdentity(const QByteArray& paramJson);

// (title ID, content ID) from what the user typed: PPSA12345, a content ID,
// or a store / ProsperoPatches link with one in it.
QPair<QString, QString> parseQuery(const QString& text);

// dlc_emu.ini: the entries with a content ID (each [SECTION] with its keys,
// lower-case; "name" is the comment line before it unless a key sets it).
struct IniEntry {
    QString section, contentId, name, mountPoint;
};
std::vector<IniEntry> parseIni(const QString& text);

// The content IDs of `titleId` in a byte stream, first seen first. `read`
// returns up to n bytes, empty at the end.
QStringList scanContentIds(const std::function<QByteArray(qint64 n)>& read, const QString& titleId, qint64 limit = kScanLimit);

// One line for a list or an ini comment: NFKC, control characters and
// line / paragraph separators as spaces, runs of spaces as one, 120 at most.
QString cleanName(const QString& s);

struct Offline {
    std::vector<Entry> entries;
    QStringList notes;
};
// Entries from a game folder or a backport ZIP. Cancelled only through the
// result's flag (`cancelled` set when `cancel` was seen).
Offline offlineFind(const QString& src, const QString& titleId, const std::atomic_bool* cancel = nullptr, bool* cancelled = nullptr);

// The network: (HTTP status, body); status -1 with the reason as body when the
// site could not be reached. `post` null for GET.
using Fetch = std::function<QPair<int, QByteArray>(const QString& url, const QByteArray* post,
                                                   const QList<QPair<QByteArray, QByteArray>>& headers)>;
// HTTPS only, a browser's User-Agent, 15 s, at most 20 MiB (dlc.http_fetch).
Fetch httpFetch();

struct Lookup {
    QString found; // ProsperoPatches: the game's content ID; the Store: the game's name
    std::vector<Entry> entries;
    QStringList warnings;
};
Lookup prosperoLookup(const QString& titleId, const Fetch& fetch);
Lookup storeLookup(const QString& contentId, const Fetch& fetch);

// One entry per DLC label; the game itself and other regions' copies are
// dropped; ticks as dlc.merge decides; ticked first, then by name.
std::vector<Entry> merge(const std::vector<std::vector<Entry>>& groups, const QString& baseCid, bool onlineOk);

struct Found {
    QString titleId, contentId, title;
    std::vector<Entry> entries;
    QStringList warnings;
    QStringList sourcesOk; // "ProsperoPatches", "PlayStation Store"
};
// Everything in one call (dlc.find_dlc). `online` false: the game's own files
// only. Errors: InvalidArgument with the user's sentence, Cancelled.
Result<Found> findDlc(const QString& query, const QStringList& paths, bool online, const Fetch& fetch,
                      const std::atomic_bool* cancel = nullptr);
// False while FW_OFFLINE is set: nothing may reach a web site then.
bool onlineAllowed();

} // namespace fw::bp::dlc
