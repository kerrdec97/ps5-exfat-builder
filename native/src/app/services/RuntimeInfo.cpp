#include "app/services/RuntimeInfo.h"

#include "core/FileUtil.h"
#include "core/Tr.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QtConcurrent/QtConcurrentRun>

#include <utility>

namespace fw::ui {

namespace {

// The child of `dir` called `name` without regard to case, "" when there is none.
QString childNamed(const QDir& dir, const QString& name, QDir::Filters kind)
{
    if (QFileInfo fi(dir.filePath(name)); fi.exists() && (kind == QDir::Dirs ? fi.isDir() : fi.isFile()))
        return fi.filePath();
    for (const QFileInfo& fi : dir.entryInfoList(kind | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
        if (fi.fileName().compare(name, Qt::CaseInsensitive) == 0)
            return fi.filePath();
    return {};
}

} // namespace

QString runtimeLabel(const ampr::RuntimeInfo& info)
{
    switch (info.kind) {
    case ampr::RuntimeKind::None: return {};
    case ampr::RuntimeKind::AmprEmuNg:
        return info.version.isEmpty() ? QStringLiteral("ampr-emu-ng") : QStringLiteral("ampr-emu-ng %1").arg(info.version);
    case ampr::RuntimeKind::AmprEmu:
        return info.version.isEmpty() ? QStringLiteral("ampr_emu") : QStringLiteral("ampr_emu %1").arg(info.version);
    case ampr::RuntimeKind::Unknown: break;
    }
    return FW_TR("Unknown runtime");
}

FolderRuntime readFolderRuntime(const QString& folder)
{
    FolderRuntime r;
    const QDir root(folder);
    r.packed = !childNamed(root, QStringLiteral("ampr_zstd.index"), QDir::Files).isEmpty()
               || !childNamed(root, QStringLiteral("ampr_assets.index"), QDir::Files).isEmpty()
               || !childNamed(root, QStringLiteral("ampr_assets.index.runtime"), QDir::Files).isEmpty();
    const QString fakelib = childNamed(root, QStringLiteral("fakelib"), QDir::Dirs);
    if (fakelib.isEmpty())
        return r;
    const QString file = childNamed(QDir(fakelib), QStringLiteral("libSceAmpr.sprx"), QDir::Files);
    if (file.isEmpty())
        return r;
    const QFileInfo fi(file);
    r.hasRuntime = true;
    r.size = fi.size();
    r.modified = fi.lastModified();
    QFile f(toLongPath(file));
    // A runtime is under 1 MiB; anything far larger is not one worth reading here.
    if (r.size > 64LL * 1024 * 1024 || !f.open(QIODevice::ReadOnly)) {
        r.label = FW_TR("Unknown runtime");
        return r;
    }
    const ampr::RuntimeInfo info = ampr::identifyRuntime(f.readAll());
    r.label = runtimeLabel(info);
    r.bundled = info.bundled;
    return r;
}

RuntimeProbe::RuntimeProbe(QObject* parent) : QObject(parent) {}

const FolderRuntime* RuntimeProbe::cached(const QString& folder) const
{
    const auto it = m_cache.constFind(folder);
    return it == m_cache.constEnd() ? nullptr : &it.value();
}

void RuntimeProbe::forget(const QStringList& folders)
{
    if (folders.isEmpty())
        m_cache.clear();
    for (const QString& f : folders)
        m_cache.remove(f);
}

void RuntimeProbe::probe(const QStringList& folders)
{
    for (const QString& f : folders)
        if (!m_cache.contains(f) && !m_pending.contains(f))
            m_pending << f;
    if (m_busy || m_pending.isEmpty())
        return;
    m_busy = true;
    const QStringList batch = std::exchange(m_pending, {});
    const quint64 gen = ++m_generation;
    QPointer<RuntimeProbe> self(this);
    (void)QtConcurrent::run([self, batch, gen] {
        QHash<QString, FolderRuntime> found;
        for (const QString& f : batch)
            found.insert(f, readFolderRuntime(f));
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, found, gen] {
            if (!self)
                return;
            self->m_busy = false;
            bool any = false;
            if (gen == self->m_generation)
                for (auto it = found.constBegin(); it != found.constEnd(); ++it) {
                    self->m_cache.insert(it.key(), it.value());
                    any |= it.value().hasRuntime;
                }
            if (any)
                emit self->changed();
            if (!self->m_pending.isEmpty())
                self->probe({});
        }, Qt::QueuedConnection);
    });
}

} // namespace fw::ui
