#pragma once

// PFSC block codec: zlib-compresses 64 KiB logical blocks on a bounded pool of
// worker threads and inflates stored blocks.
//
// Every block is compressed on its own (zlib format, window 15, memLevel 8,
// default strategy, Z_FINISH in one call) exactly like Python's
// zlib.compress(block, level) in Lazy_MkPFS compression.py, so the output does
// not depend on the number of threads or on which thread handled a block.
// BlockDeflater writes the same bytes as zlib in less time.
// GPL-3.0-or-later (port of Lazy_MkPFS).

#include "engines/pfs/BlockDeflate.h"

#include <QByteArray>
#include <QString>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fw::pfs {

// Blocks per pool task (1 MiB of input).
inline constexpr int kBlocksPerTask = 16;

class CompressPool {
public:
    struct Task {
        QByteArray raw;      // nblocks * 64 KiB; the caller fills it and zero-fills the tail of the last block
        qint64 rawBytes = 0; // real input bytes in `raw`
        int nblocks = 0;
        QByteArray out;      // compressed blocks, block i at i * bound()
        std::vector<int> outLen;
        QString error;       // non-empty if a block could not be compressed
        bool done = false;   // guarded by the pool mutex

        const char* block(int i) const { return raw.constData() + qint64(i) * 0x10000; }
    };

    // threads <= 1 compresses inline in submit().
    CompressPool(int threads, int level);
    ~CompressPool();
    CompressPool(const CompressPool&) = delete;
    CompressPool& operator=(const CompressPool&) = delete;

    int threads() const { return m_threads; }
    int level() const { return m_level; }
    static constexpr int bound() { return BlockDeflater::kOutputRoom; }
    const char* compressed(const Task& t, int i) const { return t.out.constData() + qint64(i) * bound(); }

    // Allocates a task able to hold `nblocks` blocks.
    std::shared_ptr<Task> makeTask(int nblocks) const;
    void submit(const std::shared_ptr<Task>& task);
    void wait(const std::shared_ptr<Task>& task);

private:
    struct Spares;
    void workerMain();
    void run(Task& task, BlockDeflater& d) const;

    int m_threads = 1;
    int m_level = 6;
    std::shared_ptr<Spares> m_spares;
    std::vector<std::thread> m_workers;
    std::unique_ptr<BlockDeflater> m_inline;
    std::mutex m_mutex;
    std::condition_variable m_work;
    std::condition_variable m_doneCv;
    std::deque<std::shared_ptr<Task>> m_queue;
    bool m_stop = false;
};

// Reusable inflater for stored PFSC blocks.
class Inflater {
public:
    Inflater();
    ~Inflater();
    Inflater(const Inflater&) = delete;
    Inflater& operator=(const Inflater&) = delete;
    // Decodes one stored block into exactly 64 KiB at `out`. Returns an empty
    // string on success, otherwise what is wrong.
    QString inflateBlock(const char* in, qint64 len, char* out);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

struct PfscScratch {
    QByteArray stored;
    Inflater inflater;
};

// Version of the zlib library the engine is linked against.
QString zlibVersionString();

} // namespace fw::pfs
