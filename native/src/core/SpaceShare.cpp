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
    qint64 total = 0, most = 0;
    for (const State* s : shares()) {
        if (s == current)
            continue;
        const auto it = s->claims.constFind(root);
        if (it == s->claims.cend())
            continue;
        // Two estimates of what is left to write, of which the smaller counts:
        // a job must not wait for room that nobody needs any more. One goes by
        // the job's progress (which goes on after the writing, while the
        // output is verified), one by what the drive has lost since.
        const double left = it->fraction < 1.0 ? (1.0 - progressOf(*s)) / (1.0 - it->fraction) : 0.0;
        const qint64 byProgress = qint64(double(it->bytes) * std::clamp(left, 0.0, 1.0));
        const qint64 byDrive = std::max<qint64>(0, it->bytes - std::max<qint64>(0, it->available - available));
        const qint64 needed = std::min(byProgress, byDrive);
        total += needed;
        if (needed > most) {
            most = needed;
            if (title)
                *title = s->title;
        }
    }
    return total;
}

void SpaceShare::claim(const QString& root, qint64 bytes, qint64 available)
{
    if (!current)
        return;
    std::lock_guard lock(mutex());
    current->claims.insert(root, State::Claim{bytes, available, progressOf(*current)});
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
