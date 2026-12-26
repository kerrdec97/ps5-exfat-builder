#include "core/SpaceShare.h"

#include <QHash>

#include <algorithm>
#include <mutex>
#include <set>

namespace fw {

struct SpaceShare::State {
    QString title;
    std::function<double()> fractionDone;
    struct Claim {
        qint64 bytes = 0;     // what the job was going to write when it asked
        qint64 available = 0; // free at that moment
        double fraction = 0;  // the job's progress at that moment
        // False once the drive's free room no longer tells what this job has
        // written: a job that had a claim there has ended (what it wrote stays
        // counted as the drive's loss).
        bool driveTells = true;
    };
    QHash<QString, Claim> claims; // volume root -> the job's last check there
    QString blockedBy;
    bool blocked = false;
};

namespace {

std::mutex& mutex()
{
    static std::mutex m;
    return m;
}
std::set<SpaceShare::State*>& shares()
{
    static std::set<SpaceShare::State*> s;
    return s;
}
thread_local SpaceShare::State* current = nullptr;

double progressOf(const SpaceShare::State& s) { return s.fractionDone ? std::clamp(s.fractionDone(), 0.0, 1.0) : 0.0; }

// What is left of `c` going by the job's progress since it was made.
qint64 leftByProgress(const SpaceShare::State& s, const SpaceShare::State::Claim& c)
{
    const double left = c.fraction < 1.0 ? (1.0 - progressOf(s)) / (1.0 - c.fraction) : 0.0;
    return qint64(double(c.bytes) * std::clamp(left, 0.0, 1.0));
}

// With the mutex held: what the jobs other than `self` still need of `root`.
qint64 neededLocked(const SpaceShare::State* self, const QString& root, qint64 available, QString* title)
{
    // Two estimates of what is left to write, of which the smaller counts: a
    // job must not wait for room that nobody needs any more. One goes by each
    // job's progress (which goes on after the writing, while the output is
    // verified), one by what the drive has lost since the first of them asked.
    // The drive's loss is that of all of them together: taken off each claim
    // by itself, it would be counted once per job and leave too little.
    qint64 byProgress = 0, claimed = 0, freeAtFirst = 0, most = -1;
    bool driveTells = !self->claims.contains(root); // what this job wrote there is a loss of the drive too
    bool any = false;
    for (const SpaceShare::State* s : shares()) {
        if (s == self)
            continue;
        const auto it = s->claims.constFind(root);
        if (it == s->claims.cend())
            continue;
        any = true;
        const qint64 left = leftByProgress(*s, *it);
        byProgress += left;
        claimed += it->bytes;
        freeAtFirst = std::max(freeAtFirst, it->available);
        driveTells = driveTells && it->driveTells;
        if (left > most) {
            most = left;
            if (title)
                *title = s->title;
        }
    }
    if (!any)
        return 0;
    if (!driveTells)
        return byProgress;
    const qint64 byDrive = std::max<qint64>(0, claimed - std::max<qint64>(0, freeAtFirst - available));
    return std::min(byProgress, byDrive);
}

} // namespace

SpaceShare::SpaceShare(QString title, std::function<double()> fractionDone) : m_state(new State)
{
    m_state->title = std::move(title);
    m_state->fractionDone = std::move(fractionDone);
    std::lock_guard lock(mutex());
    shares().insert(m_state);
}

SpaceShare::~SpaceShare()
{
    {
        std::lock_guard lock(mutex());
        shares().erase(m_state);
        // What this job wrote stays on the drive (or is gone again, when it
        // failed): the free room no longer measures what the others wrote.
        for (auto mine = m_state->claims.cbegin(); mine != m_state->claims.cend(); ++mine)
            for (State* s : shares())
                if (const auto it = s->claims.find(mine.key()); it != s->claims.end())
                    it->driveTells = false;
    }
    delete m_state;
}

bool SpaceShare::blockedByOthers() const
{
    std::lock_guard lock(mutex());
    return m_state->blocked;
}

QString SpaceShare::blockedByTitle() const
{
    std::lock_guard lock(mutex());
    return m_state->blockedBy;
}

qint64 SpaceShare::neededByOthers(const QString& root, qint64 available, QString* title)
{
    if (!current)
        return 0;
    std::lock_guard lock(mutex());
    return neededLocked(current, root, available, title);
}

namespace {

// With the mutex held. A job asks more than once (a One Shot for the whole
// job, then each of its steps for its own part): a later, smaller question
// does not give away what the earlier one still needs.
void claimLocked(SpaceShare::State* self, const QString& root, qint64 bytes, qint64 available)
{
    qint64 keep = 0;
    if (const auto old = self->claims.constFind(root); old != self->claims.cend())
        keep = leftByProgress(*self, *old);
    self->claims.insert(root, SpaceShare::State::Claim{std::max(bytes, keep), available, progressOf(*self), true});
}

} // namespace

void SpaceShare::claim(const QString& root, qint64 bytes, qint64 available)
{
    if (!current)
        return;
    std::lock_guard lock(mutex());
    claimLocked(current, root, bytes, available);
}

bool SpaceShare::claimIfRoom(const QString& root, qint64 need, qint64 bytes, qint64 available, qint64* others, QString* title)
{
    if (!current) {
        if (others)
            *others = 0;
        return available >= need;
    }
    std::lock_guard lock(mutex());
    const qint64 theirs = neededLocked(current, root, available, title);
    if (others)
        *others = theirs;
    if (available - theirs < need)
        return false;
    claimLocked(current, root, bytes, available);
    return true;
}

void SpaceShare::noteBlocked(const QString& byTitle)
{
    if (!current)
        return;
    std::lock_guard lock(mutex());
    current->blocked = true;
    current->blockedBy = byTitle;
}

SpaceShareScope::SpaceShareScope(SpaceShare* share) : m_previous(current) { current = share ? share->m_state : nullptr; }

SpaceShareScope::~SpaceShareScope() { current = m_previous; }

} // namespace fw
