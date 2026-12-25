#include "app/services/QueueSchedule.h"

#include "core/Log.h"

#include <QTimeZone>

namespace fw {

QueueSchedule::QueueSchedule(JobQueue& queue, QObject* parent) : QObject(parent), m_queue(queue)
{
    m_tick.setInterval(1000);
    connect(&m_tick, &QTimer::timeout, this, &QueueSchedule::checkNow);
    // The computer must be awake at that time (Settings › Performance › Keep the computer awake).
    connect(this, &QueueSchedule::changed, this, [this] { m_queue.setStartExpected(isArmed()); });
    // "Start queue" (or Resume) before the time: the list runs, the timer has nothing left to do.
    connect(&m_queue, &JobQueue::heldChanged, this, [this](bool held) {
        if (!held && !m_releasing && isArmed())
            cancel();
    });
}

QDateTime QueueSchedule::nextOccurrence(const QTime& time, const QDateTime& now)
{
    if (!time.isValid() || !now.isValid())
        return {};
    // To the minute: "23:30" set at 23:30:10 means tomorrow, not ten seconds ago.
    QDateTime when(now.date(), QTime(time.hour(), time.minute()), now.timeZone());
    if (when <= now)
        when = when.addDays(1);
    return when;
}

QDateTime QueueSchedule::now() const
{
    return m_now ? m_now() : QDateTime::currentDateTime();
}

void QueueSchedule::setClockForTests(std::function<QDateTime()> now)
{
    m_now = std::move(now);
}

bool QueueSchedule::startAt(const QDateTime& when)
{
    if (!when.isValid() || when <= now())
        return false;
    m_when = when;
    m_queue.holdQueue(true);
    m_tick.start();
    Log(QStringLiteral("queue")).info(QStringLiteral("The queue is set to start at %1.").arg(when.toString(Qt::ISODate)));
    emit changed();
    return true;
}

void QueueSchedule::cancel()
{
    if (!isArmed())
        return;
    m_when = {};
    m_tick.stop();
    emit changed();
}

void QueueSchedule::checkNow()
{
    if (!isArmed() || now() < m_when)
        return;
    const QDateTime planned = m_when;
    m_when = {};
    m_tick.stop();
    Log(QStringLiteral("queue")).info(QStringLiteral("Starting the queue: it was set to start at %1.").arg(planned.toString(Qt::ISODate)));
    m_releasing = true;
    m_queue.holdQueue(false);
    m_releasing = false;
    emit changed();
    emit started(planned);
}

} // namespace fw
