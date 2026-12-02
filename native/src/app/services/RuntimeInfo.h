#pragma once

// The AMPR runtime a game carries (fakelib/libSceAmpr.sprx), for the Library
// and Image tools: a short label ("ampr-emu-ng 0.3.3") and, for game folders,
// a probe that reads it on a worker thread and remembers it by the file's size
// and modification time. Images get theirs with the rest of their summary
// (ImageSummary::runtime, ImageInfo.h), which has its own cache.

#include "engines/ampr/Runtime.h"

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

namespace fw::ui {

// "ampr-emu-ng 0.3.3", "ampr_emu 0.4.2.1", "Unknown runtime"; "" for none.
QString runtimeLabel(const ampr::RuntimeInfo& info);

struct FolderRuntime {
    bool hasRuntime = false;
    QString label;          // runtimeLabel()
    bool bundled = false;   // byte for byte the bundled build
    bool packed = false;    // zstd or LZ4 packs at the top: it cannot run without it
    qint64 size = -1;       // the runtime file's (cache key)
    QDateTime modified;
};

// Synchronous (worker threads, tests): the runtime of the game in `folder`.
FolderRuntime readFolderRuntime(const QString& folder);

class RuntimeProbe : public QObject {
    Q_OBJECT
public:
    explicit RuntimeProbe(QObject* parent = nullptr);
    // What the last probe of `folder` found (nullptr: not probed yet).
    const FolderRuntime* cached(const QString& folder) const;
    // Reads the folders not probed yet on a worker; changed() follows when
    // anything new was found.
    void probe(const QStringList& folders);
    // The next probe reads these again (after a job changed them; all when empty).
    void forget(const QStringList& folders = {});
    bool isBusy() const { return m_busy; }
signals:
    void changed();

private:
    QHash<QString, FolderRuntime> m_cache;
    QStringList m_pending;
    bool m_busy = false;
    quint64 m_generation = 0;
};

} // namespace fw::ui
