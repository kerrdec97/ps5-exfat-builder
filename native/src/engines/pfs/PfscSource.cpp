#include "engines/pfs/PfscSource.h"

#include "engines/pfs/PfscCodec.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <map>
#include <system_error>

namespace fw::pfs {

// ---- pool ------------------------------------------------------------------------------

PfscDecodePool::PfscDecodePool(int threads, int readers)
    : m_threads(std::max(1, threads)), m_readers(std::max(1, readers)), m_load(currentWorkLoad())
{
}

void PfscDecodePool::submit(Task task)
{
    {
        std::lock_guard lock(m_mutex);
        if (m_stop)
            return;
        m_queue.push_back(std::move(task));
        // (A thread that was woken counts as idle until it runs.)
        if (int(m_queue.size()) > m_idle && int(m_workers.size()) < m_threads) {
            try {
                m_workers.emplace_back([this] { work(); });
            } catch (const std::system_error&) {
                // No thread to be had: whoever needs a window that is still
                // queued decodes it itself.
            }
        }
    }
    m_wake.notify_one();
}

void PfscDecodePool::stop()
{
    std::deque<Task> dropped; // destroyed after the lock is gone
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        dropped.swap(m_queue);
    }
    m_wake.notify_all();
    for (std::thread& t : m_workers)
        t.join();
    m_workers.clear();
}

void PfscDecodePool::work()
{
    WorkLoadScope scope(m_load);
    PfscScratch scratch;
    std::unique_lock lock(m_mutex);
    for (;;) {
        ++m_idle;
        m_wake.wait(lock, [this] { return m_stop || !m_queue.empty(); });
        --m_idle;
        if (m_stop)
            return;
        Task task = std::move(m_queue.front());
        m_queue.pop_front();
        lock.unlock();
        task(scratch);
        task = nullptr;
        ++m_finished;
        lock.lock();
    }
}

// ---- source ----------------------------------------------------------------------------

struct PfscByteSource::State {
    struct Window {
        enum class Stage { Queued, Decoding, Ready };
        qint64 index = 0;
        Stage stage = Stage::Queued;
        bool unread = false; // read ahead, and nobody has asked for it yet
        quint64 tick = 0;    // when it was made or last asked for
        QByteArray data;
        std::vector<std::pair<int, Error>> bad; // blocks of the window that cannot be decoded
    };
    using WindowPtr = std::shared_ptr<Window>;

    std::unique_ptr<PfscReader> reader;
    QString name;
    std::shared_ptr<PfscDecodePool> pool;
    bool inOrder = false;
    int blocks = 1; // per window
    int keep = 1;   // windows kept after they were read
    int limit = 0;  // windows read ahead of the readers at most
    int ahead = 0;  // how many there are now

    std::mutex mutex;
    std::condition_variable ready;
    std::map<qint64, WindowPtr> windows;
    std::vector<std::unique_ptr<PfscScratch>> scratch; // for readers that decode themselves
    std::vector<QByteArray> spare;                     // buffers to use again
    quint64 tick = 0;
    qint64 lastAsked = -1;
    bool closed = false;

    qint64 windowCount() const { return (reader->blockCount() + blocks - 1) / blocks; }

    // A buffer of a window that is gone: memory fresh from the system costs a
    // page fault every 4 KiB, more than reading the block that goes there.
    QByteArray takeBuffer()
    {
        std::lock_guard lock(mutex);
        if (spare.empty())
            return {};
        QByteArray b = std::move(spare.back());
        spare.pop_back();
        return b;
    }
    // Forgets a window (mutex held).
    std::map<qint64, WindowPtr>::iterator drop(std::map<qint64, WindowPtr>::iterator it)
    {
        if (it->second.use_count() == 1 && int(spare.size()) < 4 + limit / 2) {
            // The last reader let go of the window without the mutex: its reads
            // come before what is written to the buffer next.
            std::atomic_thread_fence(std::memory_order_acquire);
            spare.push_back(std::move(it->second->data));
        }
        return windows.erase(it);
    }

    void decode(Window& w, PfscScratch& s)
    {
        const qint64 first = w.index * blocks;
        const int n = int(std::min<qint64>(blocks, reader->blockCount() - first));
        // No exception may leave a pool thread.
        try {
            w.data = takeBuffer();
            if (w.data.size() < qsizetype(n) * kPfscBlock)
                w.data = QByteArray(qsizetype(blocks) * kPfscBlock, Qt::Uninitialized);
            w.bad = reader->decodeBlocks(first, n, w.data.data(), s);
        } catch (const std::exception& e) {
            w.bad.clear();
            for (int i = 0; i < n; ++i)
                w.bad.emplace_back(i, Error(ErrorCode::Internal,
                                            QStringLiteral("Not enough memory to read the image. Close other programs, or lower "
                                                           "the number of worker threads in Settings, then try again."),
                                            QString::fromLocal8Bit(e.what())));
        }
    }

    // Drops what is not needed any more (mutex held).
    void trim(const WindowPtr& inUse)
    {
        const quint64 stale = quint64(4 * limit);
        int used = 0;
        for (auto it = windows.begin(); it != windows.end();) {
            Window& w = *it->second;
            // Read ahead, but the reader went elsewhere.
            if (w.unread && w.stage == Window::Stage::Ready && w.tick + stale < tick) {
                --ahead;
                it = drop(it);
                continue;
            }
            used += !w.unread;
            ++it;
        }
        for (; used > keep; --used) {
            auto oldest = windows.end();
            for (auto it = windows.begin(); it != windows.end(); ++it)
                if (!it->second->unread && it->second != inUse && it->second->stage == Window::Stage::Ready
                    && (oldest == windows.end() || it->second->tick < oldest->second->tick))
                    oldest = it;
            if (oldest == windows.end())
                return;
            drop(oldest);
        }
    }

    // Queues the windows after `index` (mutex held).
    static void readAhead(const std::shared_ptr<State>& self, qint64 index)
    {
        State& s = *self;
        const qint64 end = std::min(s.windowCount(), index + 1 + s.limit);
        for (qint64 i = index + 1; i < end && s.ahead < s.limit; ++i) {
            if (s.windows.count(i))
                continue;
            auto w = std::make_shared<Window>();
            w->index = i;
            w->unread = true;
            w->tick = s.tick;
            s.windows.emplace(i, w);
            ++s.ahead;
            s.pool->submit([self, w](PfscScratch& scratch) {
                {
                    std::lock_guard lock(self->mutex);
                    if (self->closed || w->stage != Window::Stage::Queued)
                        return; // a reader was faster
                    w->stage = Window::Stage::Decoding;
                }
                self->decode(*w, scratch);
                {
                    std::lock_guard lock(self->mutex);
                    w->stage = Window::Stage::Ready;
                }
                self->ready.notify_all();
            });
        }
    }

    static WindowPtr window(const std::shared_ptr<State>& self, qint64 index)
    {
        State& s = *self;
        std::unique_lock lock(s.mutex);
        WindowPtr w;
        bool mine = false;
        if (const auto it = s.windows.find(index); it != s.windows.end()) {
            w = it->second;
            mine = w->stage == Window::Stage::Queued;
        } else {
            w = std::make_shared<Window>();
            w->index = index;
            s.windows.emplace(index, w);
            mine = true;
        }
        if (mine)
            w->stage = Window::Stage::Decoding;
        // Out of memory before decode(), which catches that itself: no other
        // thread may wait for this window for ever.
        struct GivenUp {
            State& s;
            std::unique_lock<std::mutex>& lock;
            Window* w;
            ~GivenUp()
            {
                if (!w)
                    return;
                if (!lock.owns_lock())
                    lock.lock();
                w->bad.clear();
                for (int i = 0; i < s.blocks; ++i)
                    w->bad.emplace_back(i, Error(ErrorCode::Internal, QStringLiteral("Not enough memory to read the image.")));
                w->stage = Window::Stage::Ready;
                s.ready.notify_all();
            }
        } givenUp{s, lock, mine ? w.get() : nullptr};
        if (w->unread) {
            w->unread = false;
            --s.ahead;
        }
        if (index != s.lastAsked) {
            w->tick = ++s.tick;
            s.lastAsked = index;
            if (s.pool) {
                const auto before = s.windows.find(index - 1);
                if (s.inOrder || (before != s.windows.end() && !before->second->unread))
                    readAhead(self, index);
            }
            s.trim(w);
        }
        if (!mine) {
            s.ready.wait(lock, [&] { return w->stage == Window::Stage::Ready; });
            return w;
        }
        std::unique_ptr<PfscScratch> scratch;
        if (!s.scratch.empty()) {
            scratch = std::move(s.scratch.back());
            s.scratch.pop_back();
        }
        lock.unlock();
        if (!scratch)
            scratch = std::make_unique<PfscScratch>();
        s.decode(*w, *scratch);
        lock.lock();
        w->stage = Window::Stage::Ready;
        givenUp.w = nullptr;
        s.scratch.push_back(std::move(scratch));
        lock.unlock();
        s.ready.notify_all();
        return w;
    }
};

PfscByteSource::PfscByteSource(std::unique_ptr<PfscReader> reader, QString name, std::shared_ptr<PfscDecodePool> pool,
                               bool inOrder)
    : d(std::make_shared<State>())
{
    d->reader = std::move(reader);
    d->name = std::move(name);
    d->inOrder = inOrder;
    if (pool && pool->threads() > 1) {
        d->pool = std::move(pool);
        d->blocks = 16;
        // Several files next to each other are read at the same time.
        d->keep = inOrder ? 1 : 2 * d->pool->threads();
        d->limit = std::max(1, 2 * d->pool->threads() / (inOrder ? d->pool->readers() : 1));
    }
}

PfscByteSource::~PfscByteSource()
{
    // A task that still runs keeps the state (and reads from the image, whose
    // destructor waits for the pool); a queued one does nothing any more.
    std::lock_guard lock(d->mutex);
    d->closed = true;
}

qint64 PfscByteSource::size() const { return d->reader->logicalSize(); }

QString PfscByteSource::describe() const { return d->name; }

Status PfscByteSource::readAt(qint64 offset, char* dst, qint64 len)
{
    return readPieces(offset, len, [&dst](const char* data, qint64 n) {
        std::memcpy(dst, data, size_t(n));
        dst += n;
        return success();
    });
}

Status PfscByteSource::readPieces(qint64 offset, qint64 len, const PfsImage::Sink& sink)
{
    if (offset < 0 || len < 0 || offset + len > size())
        return Error(ErrorCode::CorruptData, QStringLiteral("Read past the end of %1.").arg(d->name));
    const qint64 windowBytes = d->blocks * kPfscBlock;
    while (len > 0) {
        const qint64 index = offset / windowBytes;
        const qint64 within = offset - index * windowBytes;
        const qint64 take = std::min(len, windowBytes - within);
        const auto w = State::window(d, index);
        for (const auto& [block, error] : w->bad)
            if (block >= within / kPfscBlock && block <= (within + take - 1) / kPfscBlock)
                return error;
        FW_TRY(sink(w->data.constData() + within, take));
        offset += take;
        len -= take;
    }
    return success();
}

} // namespace fw::pfs
