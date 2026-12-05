#pragma once

// "Start later" on the Queue page: the waiting jobs start at a time of day
// instead of at a press on "Start queue" (a list set up in the evening that
// runs overnight).
//
// The timer uses the queue's own hold, the one "Pause queue" and "Add to
// queue" use: setting a time holds the queue, and at that time the hold is
// let go. Nothing else is changed, so every view already says the right
// thing ("2 waiting"), and the user's own "Start queue" before the time
// simply starts the list and ends the timer. The clock is read once a second
// rather than one long timer set, so a computer that slept through the time
// starts the list when it wakes.
//
// The time is kept in memory only: it is gone when the app closes, and a
// restored queue waits for the user as it always does.

#include "jobs/JobQueue.h"

#include <QDateTime>
#include <QObject>
#include <QTimer>

#include <functional>

namespace fw {

class QueueSchedule : public QObject {
    Q_OBJECT
public:
    explicit QueueSchedule(JobQueue& queue, QObject* parent = nullptr);

    // The next moment the clock shows `time`: today, or tomorrow when that
    // moment has passed or is this very minute.
    static QDateTime nextOccurrence(const QTime& time, const QDateTime& now);

    // Holds the queue and lets it go at `when`. False, and nothing changes,
    // when `when` is not in the future.
    bool startAt(const QDateTime& when);
    // Ends the timer. The queue stays as it is: held, it waits for "Start queue".
    void cancel();
    bool isArmed() const { return m_when.isValid(); }
    QDateTime time() const { return m_when; }

    // The clock the timer goes by (the system's; tests set their own).
    QDateTime now() const;
    void setClockForTests(std::function<QDateTime()> now);
    void checkNow(); // what the one-second tick does

signals:
    void changed();                           // armed, cancelled or started
    void started(const QDateTime& plannedFor); // the timer let the queue go

private:
    JobQueue& m_queue;
    QTimer m_tick;
    QDateTime m_when;
    bool m_releasing = false; // our own holdQueue(false)
    std::function<QDateTime()> m_now;
};

} // namespace fw
