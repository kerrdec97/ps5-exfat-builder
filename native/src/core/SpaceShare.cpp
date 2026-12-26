#include "core/SpaceShare.h"

#include <QHash>

#include <algorithm>
#include <mutex>
#include <set>
#include <vector>

namespace fw {

struct SpaceShare::State {
    QString title;
    std::function<double()> fractionDone;
    struct Claim {
        qint64 bytes = 0;     // what the job was still going to write when it last asked
        qint64 before = 0;    // what it had written there by then, going by its progress
        qint64 available = 0; // free when it first asked
        double fraction = 0;  // the job's progress when it last asked
        quint64 order = 0;    // when it first asked (see nextOrder())
    };
    QHash<QString, Claim> claims; // volume root -> what the job needs there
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
// What jobs that have ended were going to write on a volume, for as long as a
// job is still running that asked before they ended: their files are part of
// what the drive has lost since that job asked.
struct Ended {
    qint64 bytes = 0;
    quint64 order = 0; // when the job ended
};
QHash<QString, std::vector<Ended>>& ended()
{
    static QHash<QString, std::vector<Ended>> e;
    return e;
}
quint64 nextOrder()
{
    static quint64 n = 0;
    return ++n;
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
// `ask`: what `self` is asking for now (0: only looking).
qint64 neededLocked(const SpaceShare::State* self, const QString& root, qint64 available, qint64 ask, QString* title)
{
    // Two estimates of what is left to write, of which the smaller counts: a
    // job must not wait for room that nobody needs any more.
    //
    // By progress: each job's claim, less the share of its progress since.
    // Progress goes on after the writing (while the output is verified), so
    // this one stays too high for a while.
    //
    // By the drive: everything that was going to be written there since the
    // first of the running jobs asked (their claims, this job's own, and the
    // claims of jobs that have ended since), less what the drive has lost
    // since that moment. The loss is that of all of them together: taken off
    // each claim by itself it would be counted once per job, and what this
    // job or a finished one wrote would be taken for the others' progress.
    qint64 byProgress = 0, planned = 0, most = -1;
    quint64 first = 0;
    qint64 freeAtFirst = 0;
    bool any = false;
    for (const SpaceShare::State* s : shares()) {
        const auto it = s->claims.constFind(root);
        if (it == s->claims.cend())
            continue;
        planned += it->before + it->bytes;
        if (first == 0 || it->order < first) {
            first = it->order;
            freeAtFirst = it->available;
        }
        if (s == self)
            continue;
        any = true;
        const qint64 left = leftByProgress(*s, *it);
        byProgress += left;
        if (left > most) {
            most = left;
            if (title)
                *title = s->title;
        }
    }
    if (!any)
        return 0;
    if (const auto e = ended().constFind(root); e != ended().cend())
        for (const Ended& gone : *e)
            if (gone.order > first) // it ended after the first of them asked
                planned += gone.bytes;
    qint64 byDrive = std::max<qint64>(0, planned - std::max<qint64>(0, freeAtFirst - available));
    // That sum holds what this job itself has not written yet. Of that, only
    // what it asks for now is known for sure (a One Shot asks for all of it,
    // then each step for its part): the rest stays counted, on the safe side.
    if (const auto mine = self->claims.constFind(root); mine != self->claims.cend() && ask > 0) {
        if (const qint64 keep = leftByProgress(*self, *mine); ask <= keep)
            byDrive = std::max<qint64>(0, byDrive - ask);
    }
    return std::min(byProgress, byDrive);
}

// With the mutex held: the list of ended jobs holds nothing that no running
// job's claim can still be measured against.
void forgetEndedLocked(const QString& root)
{
    const auto e = ended().find(root);
    if (e == ended().end())
        return;
    quint64 first = 0;
    for (const SpaceShare::State* s : shares())
        if (const auto it = s->claims.constFind(root); it != s->claims.cend())
            first = first == 0 ? it->order : std::min(first, it->order);
    if (first == 0) {
        ended().erase(e);
        return;
    }
    std::erase_if(*e, [first](const Ended& gone) { return gone.order < first; });
    if (e->empty())
        ended().erase(e);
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
        // What this job wrote stays on the drive: the jobs that asked before
        // now must not take it for their own progress. (If it failed and its
        // files are gone again, they count as still to be written, which the
        // estimate by progress then corrects.)
        for (auto mine = m_state->claims.cbegin(); mine != m_state->claims.cend(); ++mine) {
            ended()[mine.key()].push_back({mine->before + mine->bytes, nextOrder()});
            forgetEndedLocked(mine.key());
        }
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
    return neededLocked(current, root, available, 0, title);
}

namespace {

// With the mutex held. A job asks more than once (a One Shot for the whole
// job, then each of its steps for its own part): a later, smaller question
// does not give away what the earlier one still needs, and what it has
// written in between stays with the claim (the drive's loss holds it too).
void claimLocked(SpaceShare::State* self, const QString& root, qint64 bytes, qint64 available)
{
    const auto old = self->claims.constFind(root);
    if (old == self->claims.cend()) {
        self->claims.insert(root, SpaceShare::State::Claim{bytes, 0, available, progressOf(*self), nextOrder()});
        return;
    }
    const qint64 keep = leftByProgress(*self, *old);
    const SpaceShare::State::Claim again{std::max(bytes, keep), old->before + (old->bytes - keep), old->available, progressOf(*self),
                                         old->order};
    self->claims.insert(root, again);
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
    const qint64 theirs = neededLocked(current, root, available, bytes, title);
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
