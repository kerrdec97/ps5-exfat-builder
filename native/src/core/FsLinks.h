#pragma once

// Directory junctions (Windows) / symlinks (elsewhere).
//
// Used to give external tools an ASCII-only path to a folder whose real path
// contains characters the tool cannot handle (Sony Publishing Tools). A
// JunctionGuard removes the link — never the target's contents — when it goes
// out of scope.

#include "core/Result.h"

#include <QString>

namespace fw {

// Creates `link` (must not exist) pointing at the existing directory `target`.
// Windows: an NTFS junction (no administrator rights needed); elsewhere a
// directory symlink.
Status createDirectoryJunction(const QString& link, const QString& target);

// Removes the link itself without touching the target's files. Refuses to
// remove a real directory.
Status removeDirectoryJunction(const QString& link);

// True for junctions, symlinks and other reparse points.
bool isLinkOrReparsePoint(const QString& path);

// True for a symbolic link the system itself owns, outside Windows: one owned
// by the administrator (root), such as /var, /tmp and /etc on macOS (they
// lead to /private/...) or /bin on Linux. Above the user's folders such a link
// is part of every path, not something the user made. Always false on Windows.
bool isSystemLink(const QString& path);

// Creates `link` (must not exist) as a hard link to the existing file
// `target`: no copy, no administrator rights; both must be on the same NTFS
// volume. Fails otherwise (callers then copy).
Status createHardLink(const QString& link, const QString& target);

// How many names the file `path` has (1 for a file without hard links); 0
// when it cannot be read.
int hardLinkCount(const QString& path);

// Removes the name `path` of a file that has other names (a hard link)
// without changing anything the names share: on Windows a read-only file is
// removed as it is (its attribute is not cleared first, which would clear it
// for the other names too; needs Windows 10 1809 and NTFS). False when the
// name could not be removed; nothing was changed then either.
bool removeHardLinkName(const QString& path);

class JunctionGuard {
public:
    JunctionGuard() = default;
    explicit JunctionGuard(QString link) : m_link(std::move(link)) {}
    JunctionGuard(JunctionGuard&& o) noexcept : m_link(std::move(o.m_link)) { o.m_link.clear(); }
    JunctionGuard& operator=(JunctionGuard&& o) noexcept
    {
        if (this != &o) {
            release();
            m_link = std::move(o.m_link);
            o.m_link.clear();
        }
        return *this;
    }
    JunctionGuard(const JunctionGuard&) = delete;
    JunctionGuard& operator=(const JunctionGuard&) = delete;
    ~JunctionGuard() { release(); }

    const QString& path() const { return m_link; }
    void release()
    {
        if (!m_link.isEmpty())
            (void)removeDirectoryJunction(m_link);
        m_link.clear();
    }

private:
    QString m_link;
};

} // namespace fw
