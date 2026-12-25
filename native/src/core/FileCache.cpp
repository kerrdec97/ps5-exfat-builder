#include "core/FileCache.h"

#include "core/FileUtil.h"

#include <QDir>
#include <QFile>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fw {

bool dropFromFileCache(const QString& path)
{
#ifdef Q_OS_WIN
    // A handle that reads past the cache may not see older data than the
    // cache holds: opening one writes the cached pages out and discards them
    // (NTFS, exFAT and FAT all do). Right after an exFAT image was written the
    // first one left the pages in place and the second took them away
    // (measured on NTFS), so it is done more than once: the others cost nothing.
    const std::wstring native = QDir::toNativeSeparators(toLongPath(path)).toStdWString();
    for (int i = 0; i < 3; ++i) {
        const HANDLE h = CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                     OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return i > 0;
        CloseHandle(h);
    }
    return true;
#else
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool done = false;
#ifdef Q_OS_LINUX
    // Pages that are not written yet would stay.
    (void)::fdatasync(fd);
    done = ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0;
#else
    struct stat st = {};
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        (void)::fsync(fd);
        void* const map = ::mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            done = ::msync(map, size_t(st.st_size), MS_INVALIDATE) == 0;
            ::munmap(map, size_t(st.st_size));
        }
    }
#endif
    ::close(fd);
    return done;
#endif
}

} // namespace fw
