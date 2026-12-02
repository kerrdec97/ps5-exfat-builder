#include "app/backport/EngineLock.h"

#include <QCoreApplication>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>

namespace fw::bp {

namespace {

struct LockState {
    QMutex mutex;
    QString owner;
    QString description;
};

LockState& state()
{
    static LockState s;
    return s;
}

void notify()
{
    emit EngineLockNotifier::instance()->changed();
}

} // namespace

EngineLockNotifier* EngineLockNotifier::instance()
{
    static EngineLockNotifier* n = [] {
        auto* o = new EngineLockNotifier;
        // Its receivers are on the UI thread; it lives there too, whichever
        // thread asked first.
        if (QCoreApplication* app = QCoreApplication::instance(); app && o->thread() != app->thread())
            o->moveToThread(app->thread());
        return o;
    }();
    return n;
}

bool tryLockEngine(const QString& owner, const QString& description, QString* heldBy)
{
    {
        QMutexLocker lock(&state().mutex);
        if (!state().owner.isEmpty()) {
            if (heldBy)
                *heldBy = state().description;
            return false;
        }
        state().owner = owner;
        state().description = description;
    }
    notify();
    return true;
}

void unlockEngine(const QString& owner)
{
    {
        QMutexLocker lock(&state().mutex);
        if (owner.isEmpty() || state().owner != owner)
            return;
        state().owner.clear();
        state().description.clear();
    }
    notify();
}

QString engineLockHolder()
{
    QMutexLocker lock(&state().mutex);
    return state().description;
}

QString engineLockOwner()
{
    QMutexLocker lock(&state().mutex);
    return state().owner;
}

bool isEngineLocked()
{
    QMutexLocker lock(&state().mutex);
    return !state().owner.isEmpty();
}

} // namespace fw::bp
