#pragma once
// Opens the files of a long list shortly before the job reads them, several
// at a time, and reads the small ones into the system's file cache.
//
// Why: the first open of a file that another program wrote waits for the
// virus scanner (3 to 4 ms a file with Windows Defender, whatever its size),
// and a job that opens thousands of small files one after the other waits for
// each. The files are opened and closed again: the job opens and reads them
// itself afterwards, so nothing here can change what it reads, and a file
// that cannot be opened is reported by the job, not here.
//
// Meant for SSDs only: a hard disk would seek between the files
// (general::readersAtOnce() says 1 there, which turns this off).

#include <QString>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace fw {

class FileReadAhead {
public:
    struct Item {
        QString path; // empty: nothing to open (kept so that indexes match the job's list)
        qint64 size = 0;
    };

    // `items` in the order the job reads them. With `threads` <= 1, or few
    // files, nothing is started.
    FileReadAhead(std::vector<Item> items, int threads);
    ~FileReadAhead();
    FileReadAhead(const FileReadAhead&) = delete;
    FileReadAhead& operator=(const FileReadAhead&) = delete;

    // The job is about to read item `index` (ascending).
    void reached(size_t index);

    bool active() const { return !m_threads.empty(); }
    // Files handled so far, for tests.
    size_t handled() const;

private:
    void work();

    std::vector<Item> m_items;
    std::vector<std::thread> m_threads;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    size_t m_next = 0;    // the next item to open
    size_t m_reached = 0; // where the job is
    size_t m_handled = 0;
    bool m_stop = false;
    int m_load = 0;
};

} // namespace fw
