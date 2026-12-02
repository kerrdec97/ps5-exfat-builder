#pragma once

// A child job's whole progress as one stage of a job that runs other jobs
// (image.convert, image.smaller), or the part `from`..`to` of one: the child
// reports on a reporter of its own, whose bar fills that part, and its stage
// and item show as the parent's current item, its counts (bytes, files,
// speed) as the stage's. On the parent's reporter a child's phases would
// replace the parent's, and the bar would run to the end once for every child.

#include "core/Progress.h"

#include <algorithm>
#include <mutex>

namespace fw::integration {

class ChildStage {
public:
    ChildStage(ProgressReporter* parent, int phase, double from = 0.0, double to = 1.0)
        : m_parent(parent), m_from(from), m_span(to - from), m_done(qint64(from * kUnits)),
          m_reporter([this](const ProgressSnapshot& s) { forward(s); }, 100)
    {
        if (from <= 0.0) // a later part goes on in the stage the earlier one began
            m_parent->beginMappedPhase(phase, kUnits);
    }
    ProgressReporter* reporter() { return &m_reporter; }

private:
    static constexpr qint64 kUnits = 1000;

    void forward(const ProgressSnapshot& s)
    {
        std::lock_guard lock(m_mutex);
        // The child's reports can arrive out of order from its worker
        // threads: only the newest state counts.
        if (s.sequence != 0 && s.sequence <= m_sequence)
            return;
        m_sequence = s.sequence;
        // The units are the bar only: the views show the child's own counts.
        m_parent->showFiguresOf(s);
        const qint64 at = qint64((m_from + m_span * std::clamp(s.overallFraction, 0.0, 1.0)) * double(kUnits));
        if (at > m_done) {
            m_done = at;
            m_parent->setDone(at);
        }
        QString item = s.phase;
        if (!s.currentItem.isEmpty())
            item += QStringLiteral(" · ") + s.currentItem;
        m_parent->setCurrentItem(item);
    }

    ProgressReporter* m_parent;
    double m_from, m_span;
    std::mutex m_mutex;
    qint64 m_done;
    quint64 m_sequence = 0;
    ProgressReporter m_reporter;
};

} // namespace fw::integration
