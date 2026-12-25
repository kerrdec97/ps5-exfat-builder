#include "core/FileReadAhead.h"

#include "core/FileUtil.h"
#include "core/WorkLoad.h"

#include <QFile>

#include <algorithm>
#include <system_error>

namespace fw {

namespace {
constexpr size_t kWindow = 256;            // files ahead of the job
constexpr qint64 kSmall = 256 * 1024;      // read, not only opened
constexpr size_t kFewestFiles = 16;
constexpr int kMostThreads = 8;
} // namespace

FileReadAhead::FileReadAhead(std::vector<Item> items, int threads) : m_items(std::move(items)), m_load(currentWorkLoad())
{
    if (threads <= 1 || m_items.size() < kFewestFiles)
        return;
    const int n = std::min(threads, kMostThreads);
    m_threads.reserve(size_t(n));
    try {
        for (int i = 0; i < n; ++i)
            m_threads.emplace_back([this] {
                WorkLoadScope scope(m_load);
                work();
            });
    } catch (const std::system_error&) {
        // Fewer threads, or none: the job reads its files either way.
    }
}

FileReadAhead::~FileReadAhead()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    for (std::thread& t : m_threads)
        t.join();
}

void FileReadAhead::reached(size_t index)
{
    if (m_threads.empty())
        return;
    {
        std::lock_guard lock(m_mutex);
        if (index <= m_reached)
            return;
        m_reached = index;
        m_next = std::max(m_next, index + 1); // the job opens this one itself
    }
    m_wake.notify_one();
}

size_t FileReadAhead::handled() const
{
    std::lock_guard lock(m_mutex);
    return m_handled;
}

void FileReadAhead::work()
{
    std::vector<char> buffer(size_t(kSmall), '\0');
    for (;;) {
        size_t index = 0;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] { return m_stop || m_next >= m_items.size() || m_next < m_reached + kWindow; });
            if (m_stop || m_next >= m_items.size())
                return;
            index = m_next++;
            // One notice per step of the job wakes one thread; it wakes the next.
            if (m_next < m_items.size() && m_next < m_reached + kWindow)
                m_wake.notify_one();
        }
        const Item& item = m_items[index];
        if (!item.path.isEmpty() && item.size > 0) {
            QFile f(toLongPath(item.path));
            if (f.open(QIODevice::ReadOnly | QIODevice::Unbuffered) && item.size <= kSmall)
                (void)f.read(buffer.data(), item.size);
        }
        std::lock_guard lock(m_mutex);
        ++m_handled;
    }
}

} // namespace fw
