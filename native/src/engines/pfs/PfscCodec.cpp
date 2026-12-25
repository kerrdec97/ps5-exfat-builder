// PFSC block codec. Compression parameters match Lazy_MkPFS
// lazy_mkpfs/compression.py (zlib.compress per 64 KiB block). GPL-3.0-or-later.

#include "engines/pfs/PfscCodec.h"

#include "core/WorkLoad.h"
#include "engines/pfs/PfsFormat.h"

#include <zlib.h>

#include <cstring>
#include <new>
#include <system_error>

namespace fw::pfs {

// Finished tasks, to be filled again: a buffer fresh from the system costs a
// page fault every 4 KiB. Shared with the tasks, which may outlive the pool.
struct CompressPool::Spares {
    std::mutex mutex;
    std::vector<std::unique_ptr<Task>> tasks;
};

CompressPool::CompressPool(int threads, int level)
    : m_threads(std::max(1, threads)), m_level(level), m_spares(std::make_shared<Spares>())
{
    if (m_threads <= 1) {
        m_inline = std::make_unique<BlockDeflater>(level);
        return;
    }
    m_workers.reserve(size_t(m_threads));
    try {
        for (int i = 0; i < m_threads; ++i)
            m_workers.emplace_back([this, load = currentWorkLoad()] {
                WorkLoadScope scope(load);
                workerMain();
            });
    } catch (const std::system_error&) {
        // The system would not start another thread: go on with the ones
        // that run (or compress on the calling thread when none does).
    }
    m_threads = int(m_workers.size());
    if (m_workers.empty()) {
        m_threads = 1;
        m_inline = std::make_unique<BlockDeflater>(level);
    }
}

CompressPool::~CompressPool()
{
    {
        // Queued work is dropped (cancel / error): workers only finish the task in hand.
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_queue.clear();
    }
    m_work.notify_all();
    for (auto& t : m_workers)
        t.join();
}

std::shared_ptr<CompressPool::Task> CompressPool::makeTask(int nblocks) const
{
    std::unique_ptr<Task> t;
    {
        std::lock_guard<std::mutex> lock(m_spares->mutex);
        if (!m_spares->tasks.empty()) {
            t = std::move(m_spares->tasks.back());
            m_spares->tasks.pop_back();
        }
    }
    if (!t)
        t = std::make_unique<Task>();
    // The caller fills `raw` and zero-pads its tail.
    if (t->nblocks != nblocks) {
        t->raw = QByteArray(qsizetype(nblocks) * kPfscBlock, Qt::Uninitialized);
        t->out = QByteArray(qsizetype(nblocks) * bound(), Qt::Uninitialized);
        t->nblocks = nblocks;
    }
    t->outLen.assign(size_t(nblocks), 0);
    t->rawBytes = 0;
    t->error.clear();
    t->done = false;
    return std::shared_ptr<Task>(t.release(), [spares = m_spares](Task* finished) {
        std::unique_ptr<Task> own(finished);
        std::lock_guard<std::mutex> lock(spares->mutex);
        if (spares->tasks.size() < 4)
            spares->tasks.push_back(std::move(own));
    });
}

void CompressPool::run(Task& task, BlockDeflater& d) const
{
    for (int i = 0; i < task.nblocks; ++i)
        task.outLen[size_t(i)] = d.compress(task.block(i), task.out.data() + qint64(i) * bound());
}

void CompressPool::workerMain()
{
    std::unique_ptr<BlockDeflater> d;
    try {
        d = std::make_unique<BlockDeflater>(m_level);
    } catch (const std::bad_alloc&) {
        // Its tasks fail below: an exception must not leave the thread.
    }
    for (;;) {
        std::shared_ptr<Task> task;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_work.wait(lock, [this] { return m_stop || !m_queue.empty(); });
            if (m_stop && m_queue.empty())
                return;
            task = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (d)
            run(*task, *d);
        else
            task->error = QStringLiteral("not enough memory for the compressor");
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            task->done = true;
        }
        m_doneCv.notify_all();
    }
}

void CompressPool::submit(const std::shared_ptr<Task>& task)
{
    if (m_inline) {
        run(*task, *m_inline);
        task->done = true;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_queue.push_back(task);
    }
    m_work.notify_one();
}

void CompressPool::wait(const std::shared_ptr<Task>& task)
{
    if (m_inline)
        return;
    std::unique_lock<std::mutex> lock(m_mutex);
    m_doneCv.wait(lock, [&] { return task->done; });
}

// ---- inflater -------------------------------------------------------------------------

struct Inflater::Impl {
    z_stream zs{};
    bool ok = false;
};

Inflater::Inflater() : d(std::make_unique<Impl>())
{
    std::memset(&d->zs, 0, sizeof(d->zs));
    d->ok = inflateInit(&d->zs) == Z_OK;
}

Inflater::~Inflater()
{
    if (d->ok)
        inflateEnd(&d->zs);
}

QString Inflater::inflateBlock(const char* in, qint64 len, char* out)
{
    if (!d->ok)
        return QStringLiteral("zlib could not be initialised");
    inflateReset(&d->zs);
    d->zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in));
    d->zs.avail_in = uInt(len);
    d->zs.next_out = reinterpret_cast<Bytef*>(out);
    d->zs.avail_out = uInt(kPfscBlock);
    const int rc = inflate(&d->zs, Z_FINISH);
    if (rc == Z_STREAM_END) {
        if (d->zs.total_out != uLong(kPfscBlock))
            return QStringLiteral("block decompressed to %1 bytes instead of 65536").arg(d->zs.total_out);
        return {};
    }
    if (rc == Z_DATA_ERROR)
        return QStringLiteral("compressed data is damaged (%1)")
            .arg(QString::fromLatin1(d->zs.msg ? d->zs.msg : "invalid data"));
    if (d->zs.avail_out == 0)
        return QStringLiteral("block decompresses to more than 65536 bytes");
    return QStringLiteral("compressed block is truncated");
}

QString zlibVersionString()
{
    return QString::fromLatin1(zlibVersion());
}

} // namespace fw::pfs
