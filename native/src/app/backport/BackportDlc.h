#pragma once

// Add DLC (PS5 Backport GUI 0.3.6-test9, dlc.py): the part that runs in that
// program's window, ported one to one. It finds a game's DLC; the bundled
// worker's "dlc" job (BackportPage::dlcJob) then adds the dlc_emu 0.3
// libraries and a dlc_emu.ini of the ticked entries to the backport ZIP.
//
// The list comes from
//  * the game itself (offline): an existing dlc_emu.ini (each entry with its
//    section type and own settings: entitlement_key, download_status, ...; its
//    entries without a content ID go into Found::kept), dumped DLC folders
//    (addcont0, dlc1, ...) holding their own sce_sys/param.json, and complete
//    content IDs of this game written in eboot.bin (first GiB);
//  * the PlayStation Store (online): the game's product page lists its add-ons
//    with their type;
//  * ProsperoPatches (online): the add-on packages Sony serves for the title;
//  * a dlc_emu.ini the user picks (readIniFile).
// Editions, bundles, season passes and currency are listed but unticked.
// Online lookups are skipped while FW_OFFLINE is set (tests, CI).
//
// Blocking: call findDlc() on a worker thread. The network goes through a
// replaceable Fetch (tests use canned pages).

#include "core/Result.h"

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <optional>
#include <vector>

namespace fw::bp::dlc {

inline constexpr const char* kIni = "dlc_emu.ini";
inline constexpr const char* kOwnIni = "the package's dlc_emu.ini"; // an entry's source
inline constexpr const char* kChosenIni = "the dlc_emu.ini you chose";
inline constexpr qint64 kIniLimit = 32 * 1024;     // dlc_emu reads at most 32 KiB of its ini
inline constexpr int kMountLimit = 15;             // dlc_emu's mount_point length
inline constexpr qint64 kScanLimit = 1LL << 30;    // eboot.bin bytes searched

bool isContentId(const QString& s); // XX0000-XXXX00000_00-<16 of A-Z0-9>
bool isTitleId(const QString& s);   // PPSA12345

// dlc_emu settings (key in lower case, value), in the file's order.
using Settings = QList<QPair<QString, QString>>;

struct Entry {
    QString contentId;
    QString name;
    QString kind;        // the store's type ("Map", "Vehicle", ...)
    QString size;        // package size when a source names it
    QString mountPoint;  // /app0/addcontN for DLC data in the package
    QStringList sources;
    bool ticked = true;
    QString reason;      // why it is left unticked
    QString section = QStringLiteral("PSAC"); // or PSAL, as an existing dlc_emu.ini has it
    Settings settings;   // its other dlc_emu settings there; may hold a real entitlement key: never shown
    QString label() const { return contentId.right(16); }
    bool hasKey() const; // an entitlement_key is set
    bool hasOwnSettings() const { return !settings.isEmpty() || section != u"PSAC"; }
    // {"content_id", "name", "mount_point"}: what the worker's job reads; with
    // "section" and "settings" only for an entry a dlc_emu.ini described.
    QJsonObject toJob() const;
};

// An entry of an existing dlc_emu.ini without a content ID (a service
// entitlement or a consumable, named by a label): not DLC to tick, carried
// into the new file as it is.
struct KeptEntry {
    QString section, name;
    Settings settings; // a mount_point too
    // {"section", "name", "settings"}: one item of the job's "kept" list.
    QJsonObject toJob() const;
};
QJsonArray keptJob(const std::vector<KeptEntry>& kept);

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

// The same file with everything the new one must keep. Nothing a hand-made
// file sets is dropped silently: what dlc_emu 0.3 would not read (an unknown
// key or section, a damaged content ID) is named in the notes.
struct IniRead {
    std::vector<Entry> entries;
    std::vector<KeptEntry> kept;
    QStringList notes;
};
IniRead iniEntries(const QString& text, const QString& source = QString::fromLatin1(kOwnIni));

// The content IDs of `titleId` in a byte stream, first seen first. `read`
// returns up to n bytes, empty at the end.
QStringList scanContentIds(const std::function<QByteArray(qint64 n)>& read, const QString& titleId, qint64 limit = kScanLimit);

// One line for a list or an ini comment: NFKC, control characters and
// line / paragraph separators as spaces, runs of spaces as one, 120 at most.
QString cleanName(const QString& s);

struct Offline {
    std::vector<Entry> entries;
    QStringList notes;
    std::vector<KeptEntry> kept; // the ini's entries without a content ID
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
    std::vector<KeptEntry> kept; // entries of a dlc_emu.ini that have no content ID
};
// Everything in one call (dlc.find_dlc). `online` false: the game's own files
// only. Errors: InvalidArgument with the user's sentence, Cancelled.
Result<Found> findDlc(const QString& query, const QStringList& paths, bool online, const Fetch& fetch,
                      const std::atomic_bool* cancel = nullptr);

// ---- "Read a dlc_emu.ini…" and what the Add DLC window shows ----

struct IniAdded {
    int updated = 0, added = 0;
    QStringList notes;
};
// Puts a dlc_emu.ini's text into a found list: an entry already listed takes
// the file's section type and settings and is ticked, any other entry of this
// game is added ticked, the entries without a content ID are kept, another
// game's are left out and counted. InvalidArgument when the file has nothing
// for this game (`found` is not changed then).
Result<IniAdded> addIni(Found& found, const QString& text);
// The whole button: reads `path` (at most kIniLimit) into a copy of `current`,
// or, when no search has worked yet, into a new list of the game that `query`
// (what is typed), `package` (the source's identity) or the file itself names.
// The new list's warnings say what was read. Errors hold the full sentence.
Result<Found> readIniFile(const QString& path, const std::optional<Found>& current, const QString& query, const Identity& package);
// The ticks made so far (by Entry::label()), before the list is built again.
void setTicks(Found& found, const QHash<QString, bool>& ticked);

// DLC data is mounted through libSceAppContent.sprx: it cannot be left out.
bool needsAppContent(const Found& found);
// The status text over the list: how many were found and where, what is kept
// from a dlc_emu.ini, the first four warnings.
QString statusText(const Found& found);
// An entry's line and tooltip. An entitlement key is only said to be set.
QString entryText(const Entry& e);
QString entryTip(const Entry& e);

// False while FW_OFFLINE is set: nothing may reach a web site then.
bool onlineAllowed();

} // namespace fw::bp::dlc
