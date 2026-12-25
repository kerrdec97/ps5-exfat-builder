#pragma once

// The same work for many items (the files of a game) on several threads.

#include "core/Cancellation.h"
#include "core/Result.h"

#include <cstddef>
#include <functional>

namespace fw {

// Calls work(item, worker) once for every item 0..count-1, handing the items
// out in order to at most `threads` threads (`worker` is 0..threads-1, for
// buffers each worker keeps). The first failure stops the rest and is
// returned; Error::cancelled() when the token is cancelled between items. The
// threads take the performance mode of the calling thread (core/WorkLoad.h).
// With one thread, or one item, everything runs on the calling thread. An
// exception (no memory for a buffer) becomes this function's error.
Status forEachParallel(size_t count, int threads, const CancellationToken& token,
                       const std::function<Status(size_t item, int worker)>& work);

} // namespace fw
