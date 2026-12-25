#include "core/ZipAhead.h"

#include "core/WorkLoad.h"

#include <zlib.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>

namespace fw::zip {

namespace {

constexpr qint64 kPiece = 1 << 20;
// Measured: four keep ahead of the writing of an image and of the compression
// of an .ffpfsc; more only take processors from the compressor.
constexpr int kMostThreads = 4;

struct Piece {
    std::unique_ptr<char[]> bytes;
    qint64 size = 0;
};

// One entry between the thread that unpacks it and the reader.
struct Slot {
    std::deque<Piece> pieces;
    qint64 waiting = 0;  // bytes in `pieces`
    bool whole = false;  // no more pieces: `failure`, or read to its end
    bool dropped = false; // the reader has gone past it
    Status failure;
    quint32 adler = 1;
};

} // namespace

struct EntriesAhead::Impl {
    QString path;
    std::vector<Entry> order;
    qint64 memory = 0;
    qint64 perEntry = 0;

    std::mutex mutex;
    std::condition_variable room;  // for the threads
    std::condition_variable ready; // for the reader
    std::deque<std::shared_ptr<Slot>> window; // order[first] to order[started - 1]
    size_t first = 0;   // the entry being read
    size_t started = 0; // the next entry nobody has begun
    qint64 waiting = 0; // bytes in all window
    bool stop = false;
    std::vector<std::thread> threads;

    // The reader's own.
    qint64 used = 0; // bytes of the first piece already handed out
    quint32 lastAdler = 1;
    std::unique_ptr<EntryReader> inlineReader;
    size_t inlineIndex = 0;

    void work()
    {
        for (;;) {
            std::shared_ptr<Slot> slot;
            size_t index = 0;
            {
                std::unique_lock<std::mutex> lock(mutex);
                // The entries begin in order, so the one being read always has
                // a thread; the others may fill the memory and then wait.
                room.wait(lock, [this] { return stop || started >= order.size() || waiting < memory; });
                if (stop || started >= order.size())
                    return;
                index = started++;
                slot = std::make_shared<Slot>();
                window.push_back(slot);
            }
            Status s = unpack(order[index], *slot);
            {
                std::lock_guard<std::mutex> lock(mutex);
                slot->failure = std::move(s);
                slot->whole = true;
            }
            ready.notify_all();
        }
    }

    Status unpack(const Entry& entry, Slot& slot)
    {
        try {
            EntryReader reader;
            FW_TRY(reader.open(path, entry));
            quint32 adler = 1;
            quint64 left = entry.uncompressedSize;
            while (left > 0) {
                Piece p;
                const qint64 cap = qint64(std::min<quint64>(left, quint64(kPiece)));
                p.bytes.reset(new char[size_t(cap)]);
                while (p.size < cap) {
                    FW_TRY_ASSIGN(const qint64 n, reader.read(p.bytes.get() + p.size, cap - p.size));
                    if (n == 0)
                        break;
                    p.size += n;
                }
                if (p.size == 0)
                    break;
                left -= quint64(p.size);
                adler = quint32(::adler32(adler, reinterpret_cast<const Bytef*>(p.bytes.get()), uInt(p.size)));
                std::unique_lock<std::mutex> lock(mutex);
                room.wait(lock, [&] { return stop || slot.dropped || slot.waiting < perEntry; });
                if (stop || slot.dropped)
                    return success();
                slot.waiting += p.size;
                waiting += p.size;
                slot.pieces.push_back(std::move(p));
                lock.unlock();
                ready.notify_all();
            }
            // An entry without a byte still has a checksum and an end to check.
            char extra = 0;
            FW_TRY_ASSIGN(const qint64 more, reader.read(&extra, 1));
            if (more != 0)
                return Error(ErrorCode::CorruptData, QStringLiteral("%1 is larger than the archive says.").arg(entry.name));
            std::lock_guard<std::mutex> lock(mutex);
            slot.adler = adler;
            return success();
        } catch (const std::bad_alloc&) {
            return Error(ErrorCode::Internal, QStringLiteral("Not enough memory to unpack %1.").arg(entry.name));
        }
    }

    void passOver(size_t index)
    {
        // Entries nobody has begun are passed over as well.
        while (first < index) {
            if (!window.empty()) {
                window.front()->dropped = true;
                waiting -= window.front()->waiting;
                window.pop_front();
            } else {
                started = std::max(started, first + 1);
            }
            ++first;
        }
        used = 0;
    }

    Result<qint64> readInline(size_t index, char* dst, qint64 max)
    {
        if (!inlineReader || inlineIndex != index) {
            inlineReader = std::make_unique<EntryReader>();
            inlineIndex = index;
            lastAdler = 1;
            FW_TRY(inlineReader->open(path, order[index]));
        }
        FW_TRY_ASSIGN(const qint64 n, inlineReader->read(dst, max));
        if (n > 0)
            lastAdler = quint32(::adler32(lastAdler, reinterpret_cast<const Bytef*>(dst), uInt(n)));
        return n;
    }
};

EntriesAhead::EntriesAhead(QString zipPath, std::vector<Entry> order, int threads, qint64 memoryBytes) : d(std::make_unique<Impl>())
{
    d->path = std::move(zipPath);
    d->order = std::move(order);
    const int n = int(std::min<size_t>(size_t(std::clamp(threads, 1, kMostThreads)), d->order.size()));
    d->memory = std::max<qint64>(memoryBytes, kPiece);
    d->perEntry = std::max<qint64>(d->memory / std::max(1, n), kPiece);
    try {
        for (int i = 0; i < n; ++i)
            d->threads.emplace_back([impl = d.get(), load = currentWorkLoad()] {
                WorkLoadScope scope(load);
                impl->work();
            });
    } catch (const std::system_error&) {
        // Go on with the threads that run, or without any.
    }
}

EntriesAhead::~EntriesAhead()
{
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->stop = true;
    }
    d->room.notify_all();
    for (std::thread& t : d->threads)
        t.join();
}

Result<qint64> EntriesAhead::read(size_t index, char* dst, qint64 max)
{
    Impl& m = *d;
    if (index >= m.order.size() || index < m.first)
        return Error(ErrorCode::Internal, QStringLiteral("The entries of the archive are read out of order."));
    if (m.threads.empty())
        return m.readInline(index, dst, max);
    if (max <= 0)
        return qint64(0);
    std::unique_lock<std::mutex> lock(m.mutex);
    if (index > m.first) {
        m.passOver(index);
        m.room.notify_all();
    }
    m.ready.wait(lock, [&] { return !m.window.empty() && (!m.window.front()->pieces.empty() || m.window.front()->whole); });
    const std::shared_ptr<Slot> slot = m.window.front();
    if (slot->pieces.empty()) {
        if (!slot->failure.ok())
            return slot->failure.error();
        m.lastAdler = slot->adler;
        return qint64(0);
    }
    // Only this thread takes pieces away, and they do not move in a deque.
    const Piece& p = slot->pieces.front();
    const qint64 n = std::min(max, p.size - m.used);
    lock.unlock();
    std::memcpy(dst, p.bytes.get() + m.used, size_t(n));
    m.used += n;
    if (m.used == p.size) {
        Piece done;
        lock.lock();
        done = std::move(slot->pieces.front());
        slot->pieces.pop_front();
        slot->waiting -= done.size;
        m.waiting -= done.size;
        m.used = 0;
        lock.unlock();
        m.room.notify_all();
    }
    return n;
}

quint32 EntriesAhead::adler32() const
{
    return d->lastAdler;
}

} // namespace fw::zip
