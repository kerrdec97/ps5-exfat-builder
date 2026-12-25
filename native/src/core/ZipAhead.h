#pragma once

// The entries of a ZIP, unpacked ahead of the reader on several threads. So
// are the files of an image that is converted (archive::GameFeed): any list of
// files that can each be read from its start.
//
// A builder takes a game's files in the image's order, one after the other.
// Each entry of a ZIP is compressed on its own, so the next ones can be
// unpacked while the builder is busy with this one. The bytes, the checks and
// the errors are zip::EntryReader's: what fails in an entry is reported when
// that entry is read, after the bytes before the fault.

#include "core/Result.h"
#include "core/Zip.h"

#include <QString>

#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

namespace fw::zip {

// One file read from its start to its end.
class EntryStream {
public:
    virtual ~EntryStream() = default;
    // Up to `max` bytes; 0 at the end, once everything that can be checked was.
    virtual Result<qint64> read(char* dst, qint64 max) = 0;
};
// An entry of a ZIP as such a stream (its CRC-32 and size are checked at the end).
Result<std::unique_ptr<EntryStream>> openEntryStream(const QString& zipPath, const Entry& entry);

class EntriesAhead {
public:
    struct Item {
        QString name; // for messages
        quint64 size = 0;
    };
    // Opens order[index]; called from several threads at once.
    using Opener = std::function<Result<std::unique_ptr<EntryStream>>(size_t index)>;

    // `order`: the entries as they will be read. `threads` (at most four) unpack them,
    // in the performance mode of the calling thread; with one, the archive is
    // read front to back, as a hard disk needs. When no thread can be started
    // the entries are unpacked as they are read. About `memoryBytes` at most
    // wait to be read.
    EntriesAhead(const QString& zipPath, const std::vector<Entry>& order, int threads, qint64 memoryBytes = 64LL * 1024 * 1024);
    // The same for any files. `crc`: their CRC-32 is wanted too (crc32()).
    EntriesAhead(std::vector<Item> order, Opener open, int threads, bool crc, qint64 memoryBytes = 64LL * 1024 * 1024);
    ~EntriesAhead(); // gives up what was not read
    EntriesAhead(const EntriesAhead&) = delete;
    EntriesAhead& operator=(const EntriesAhead&) = delete;

    // Up to `max` bytes of order[index]; 0 once the whole entry was read and
    // its checksum checked. For one thread; `index` never goes back (entries
    // may be passed over, or left before their end).
    Result<qint64> read(size_t index, char* dst, qint64 max);
    // The Adler-32 of the entry read last, once read() returned 0 for it (its
    // CRC-32 is the entry's own).
    quint32 adler32() const;
    // Its CRC-32, when the constructor was asked for it.
    quint32 crc32() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace fw::zip
