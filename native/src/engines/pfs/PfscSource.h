#pragma once

// Random access to a PFSC-compressed file, decoded in windows of 1 MiB by
// several threads, with read-ahead while it is read in order.
//
// Reading a .ffpfsc used to decode one 64 KiB block at a time on the thread
// that asked for it, which made checking and unpacking a container a matter of
// one processor core. The pool belongs to the image the file lies in
// (PfsImage::setDecodeThreads); without one everything is decoded by the
// caller, as before.

#include "core/WorkLoad.h"
#include "engines/pfs/PfsReader.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fw::pfs {

struct PfscScratch;

// Threads that decode ahead of the readers of one image. They start when
// there is work, at most `threads` of them.
class PfscDecodePool {
public:
    // `readers`: how many files are read from start to end at the same time.
    // They share the read-ahead, which is what bounds the memory.
    PfscDecodePool(int threads, int readers);
    ~PfscDecodePool() { stop(); }
    PfscDecodePool(const PfscDecodePool&) = delete;
    PfscDecodePool& operator=(const PfscDecodePool&) = delete;

    using Task = std::function<void(PfscScratch&)>;
    void submit(Task task); // ignored once stopped
    // Drops the queued work and waits for what runs. The image must call it
    // before it goes away: the tasks read from it.
    void stop();
    int threads() const { return m_threads; }
    int readers() const { return m_readers; }
    // Tasks finished so far.
    qint64 finished() const { return m_finished.load(); }

private:
    void work();

    const int m_threads;
    const int m_readers;
    const int m_load; // the performance mode of the thread that made it
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<Task> m_queue;
    std::vector<std::thread> m_workers;
    int m_idle = 0;
    std::atomic<qint64> m_finished{0};
    bool m_stop = false;
};

// The logical bytes of one compressed file. Safe to use from several threads.
// A damaged block fails only the reads that touch it. With `inOrder` the file
// is known to be read from its start to its end by one reader.
class PfscByteSource final : public ByteSource {
public:
    PfscByteSource(std::unique_ptr<PfscReader> reader, QString name, std::shared_ptr<PfscDecodePool> pool, bool inOrder = false);
    ~PfscByteSource() override;
    qint64 size() const override;
    Status readAt(qint64 offset, char* dst, qint64 len) override;
    // The same bytes without a copy, in pieces of at most 1 MiB.
    Status readPieces(qint64 offset, qint64 len, const PfsImage::Sink& sink);
    QString describe() const override;

private:
    struct State;
    std::shared_ptr<State> d;
};

} // namespace fw::pfs
