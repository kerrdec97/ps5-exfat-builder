#pragma once

// The process-wide "backport engine busy" lock.
//
// Every worker job of the bundled PS5 Backport engine clears the engine's
// shared work folders first (BackportHost.h), so two workers of this app must
// never run at the same time: not the Backport tab's run and a queue job
// (backport.export, which One Shot runs), and not two queue jobs. Whoever
// starts a worker takes this lock first and gives it back when the worker
// (or, for the Backport tab, the whole run with its destination check) is over.
//
//  * The Backport tab takes it when it leaves Idle (destination check, run,
//    batch, restore) and for the engine's selftest; when a queue job holds it,
//    the tab refuses politely and names the job.
//  * A queue job waits for it (cancellable, its row says what it waits for):
//    the tab's run ends by itself, and a second One Shot simply runs after the
//    first. The standalone PS5 Backport GUI is not covered by this lock: the
//    job refuses while it runs (foreignEngineRunning()).
//
// The lock is not re-entrant: one owner string holds it at a time.

#include <QObject>
#include <QString>

namespace fw::bp {

// Takes the lock for `owner` (a stable id: "page", "page-selftest",
// "job:<id>") when it is free. `description` names the holder for the other
// side's message ("the Backport tab", a job's title). False when someone else
// holds it; `heldBy` then receives that holder's description.
bool tryLockEngine(const QString& owner, const QString& description, QString* heldBy = nullptr);
// Gives the lock back; does nothing unless `owner` holds it.
void unlockEngine(const QString& owner);
// The holder's description, "" while the lock is free.
QString engineLockHolder();
// The holder's owner id, "" while the lock is free.
QString engineLockOwner();
bool isEngineLocked();

// Tells the UI thread when the lock changes hands (emitted from whichever
// thread locked or unlocked; receivers on the UI thread get it queued).
class EngineLockNotifier : public QObject {
    Q_OBJECT
public:
    static EngineLockNotifier* instance();
signals:
    void changed();

private:
    EngineLockNotifier() = default;
};

// Holds the lock for one scope (a queue job). Not copyable.
class EngineLease {
public:
    EngineLease() = default;
    explicit EngineLease(QString owner) : m_owner(std::move(owner)) {}
    EngineLease(const EngineLease&) = delete;
    EngineLease& operator=(const EngineLease&) = delete;
    ~EngineLease() { release(); }
    void release()
    {
        if (!m_owner.isEmpty())
            unlockEngine(m_owner);
        m_owner.clear();
    }
    // Takes over a lock `owner` already holds (tryLockEngine() succeeded).
    void adopt(QString owner)
    {
        release();
        m_owner = std::move(owner);
    }
    bool held() const { return !m_owner.isEmpty(); }

private:
    QString m_owner;
};

} // namespace fw::bp
