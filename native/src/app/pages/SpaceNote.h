#pragma once

// The line under an output folder that says whether the result fits:
// "412 GB free on D:. This image needs about 31.8 GB." The drive is asked on a
// worker thread; an answer that comes after a newer question is dropped.

#include "app/ui/Widgets.h"

#include <QPointer>
#include <QString>

#include <functional>

namespace fw::pages {

class SpaceNote : public ui::MessageRow {
    Q_OBJECT
public:
    explicit SpaceNote(QWidget* parent = nullptr);

    // `needed` bytes will be written below `folder`, `reserve` stay free
    // (Settings > Storage). 0 = not known: only the free space is said.
    // `atMost`: the result can be smaller (compressed, languages removed).
    void check(const QString& folder, qint64 needed, qint64 reserve, bool atMost = false);
    // Made-up figures for a screenshot.
    void showExample(qint64 available, const QString& drive, qint64 needed, bool atMost = false);
    void forget(); // no folder chosen: the line goes

    // What the last answer refuses ("Not enough space on D:. ..."), or "".
    // A result that may be smaller than `needed` is warned about, not refused.
    QString problem() const { return m_problem; }
    // The same just before a job starts. A refusal is asked again first (room
    // may have been made since), waiting at most `waitMs` for the drive.
    QString problemNow(int waitMs = 1500);
    std::function<void()> onChanged;

private:
    void show(bool ready, qint64 available, const QString& drive, qint64 needed, qint64 reserve, bool atMost);
    struct Question {
        QString folder;
        qint64 needed = 0, reserve = 0;
        bool atMost = false;
    } m_last;
    quint64 m_gen = 0;
    QString m_problem;
};

} // namespace fw::pages
