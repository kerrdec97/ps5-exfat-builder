#pragma once

// The room on a drive that running jobs still need.
//
// Each job asks once, before it writes, whether its output fits
// (ensureFreeSpace()). With two jobs at a time the second one sees the room
// the first has not used yet, both pass, and the drive fills up hours later.
// So a job that passed the check leaves what it needs here, and the next check
// takes off what the other jobs are still going to write.
//
// The queue makes one SpaceShare per running job and opens a SpaceShareScope
// on the job's thread. A check made without one (a page, a test, an engine's
// own thread) sees the drive as it is.

#include <QString>

#include <functional>

namespace fw {

class SpaceShare {
public:
    // `fractionDone` (0..1) may be called from any thread while this lives.
    SpaceShare(QString title, std::function<double()> fractionDone);
    ~SpaceShare(); // the job has ended: what it needed is written, or not needed
    SpaceShare(const SpaceShare&) = delete;
    SpaceShare& operator=(const SpaceShare&) = delete;

    // True when a check of this job failed only because of what other jobs
    // still need: it fits once they are done.
    bool blockedByOthers() const;
    // The other job that needs the most of that room.
    QString blockedByTitle() const;

    // For ensureFreeSpace(): what the jobs other than the calling thread's
    // still need of the volume `root`, of which `available` bytes are free now.
    // `title` (optional) is the one that needs the most. 0 without a scope.
    static qint64 neededByOthers(const QString& root, qint64 available, QString* title = nullptr);
    // The calling thread's job is going to write `bytes` there, or cannot
    // because of the others. Nothing without a scope.
    static void claim(const QString& root, qint64 bytes, qint64 available);
    // Both in one step, so that two jobs that ask at the same moment cannot
    // each be told that the same room is theirs: true, with the claim made,
    // when `need` (the bytes and the reserve) fits beside what the others
    // still need (`others`, and `title` of the one that needs the most).
    static bool claimIfRoom(const QString& root, qint64 need, qint64 bytes, qint64 available, qint64* others = nullptr,
                            QString* title = nullptr);
    static void noteBlocked(const QString& byTitle);

    struct State;

private:
    friend class SpaceShareScope;
    State* m_state;
};

// Makes `share` the one of the calling thread until the scope ends.
class SpaceShareScope {
public:
    explicit SpaceShareScope(SpaceShare* share);
    ~SpaceShareScope();
    SpaceShareScope(const SpaceShareScope&) = delete;
    SpaceShareScope& operator=(const SpaceShareScope&) = delete;

private:
    SpaceShare::State* m_previous;
};

} // namespace fw
