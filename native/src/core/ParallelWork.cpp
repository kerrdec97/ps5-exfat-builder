#include "core/ParallelWork.h"

#include "core/WorkLoad.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

namespace fw {

Status forEachParallel(size_t count, int threads, const CancellationToken& token,
                       const std::function<Status(size_t item, int worker)>& work)
{
    std::atomic<size_t> next{0};
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::optional<Error> failure;
    const auto fail = [&](Error e) {
        std::lock_guard lock(mutex);
        if (!failure)
            failure = std::move(e);
        stop = true;
    };
    const auto run = [&](int worker) {
        // An exception that leaves a thread ends the whole app.
        try {
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t i = next.fetch_add(1);
                if (i >= count)
                    return;
                if (!token.checkpoint())
                    return fail(Error::cancelled());
                if (Status st = work(i, worker); !st.ok())
                    return fail(st.takeError());
            }
        } catch (const std::exception& e) {
            fail(Error(ErrorCode::Internal,
                       QStringLiteral("Not enough memory for this job. Lower the I/O buffer size or the number of worker "
                                      "threads in Settings, then try again."),
                       QString::fromLocal8Bit(e.what())));
        }
    };
    const int n = int(std::min<size_t>(size_t(std::max(1, threads)), count));
    if (n <= 1) {
        run(0);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(size_t(n));
        try {
            for (int t = 0; t < n; ++t)
                pool.emplace_back([&, t, load = currentWorkLoad()] {
                    WorkLoadScope scope(load);
                    run(t);
                });
        } catch (const std::system_error&) {
            // The system would not start another thread: go on with those that
            // run, or on this one when none does.
        }
        if (pool.empty())
            run(0);
        for (std::thread& t : pool)
            t.join();
    }
    if (failure)
        return std::move(*failure);
    return success();
}

} // namespace fw
