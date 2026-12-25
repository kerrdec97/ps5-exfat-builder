#include "app/pages/SpaceNote.h"

#include "app/pages/Page.h"
#include "core/FileUtil.h"
#include "core/Tr.h"

#include <QEventLoop>
#include <QTimer>

namespace fw::pages {

using ui::Tone;

SpaceNote::SpaceNote(QWidget* parent) : ui::MessageRow(parent) { setObjectName(QStringLiteral("space-note")); }

void SpaceNote::forget()
{
    ++m_gen; // an answer still on its way is for nobody
    m_last = {};
    m_problem.clear();
    set({}, Tone::Info);
    if (onChanged)
        onChanged();
}

void SpaceNote::check(const QString& folder, qint64 needed, qint64 reserve, bool atMost)
{
    if (folder.isEmpty()) {
        forget();
        return;
    }
    m_last = {folder, needed, reserve, atMost};
    const quint64 gen = ++m_gen;
    probeFreeSpace(this, folder, [this, gen, needed, reserve, atMost](bool ready, qint64 available, const QString& drive) {
        if (gen == m_gen)
            show(ready, available, drive, needed, reserve, atMost);
    });
}

QString SpaceNote::problemNow(int waitMs)
{
    if (m_problem.isEmpty() || m_last.folder.isEmpty())
        return m_problem;
    // The page takes no input while it waits, as Build image does.
    QEventLoop loop;
    QPointer<SpaceNote> self(this);
    const auto before = std::exchange(onChanged, [&loop] { loop.quit(); });
    const Question q = m_last;
    check(q.folder, q.needed, q.reserve, q.atMost);
    QTimer::singleShot(waitMs, &loop, &QEventLoop::quit);
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    if (!self)
        return {};
    onChanged = before;
    if (onChanged)
        onChanged();
    return m_problem;
}

void SpaceNote::showExample(qint64 available, const QString& drive, qint64 needed, bool atMost)
{
    ++m_gen;
    m_last = {};
    show(true, available, drive, needed, 0, atMost);
}

void SpaceNote::show(bool ready, qint64 available, const QString& drive, qint64 needed, qint64 reserve, bool atMost)
{
    m_problem.clear();
    if (!ready || available < 0) {
        set(FW_TR("The output drive is not available."), Tone::Warn);
    } else if (needed > 0 && available < needed + reserve) {
        const QString text = FW_TR("Not enough space on %1.").arg(drive) + u' '
                             + (atMost ? FW_TR("Up to %1 is needed; %2 is free.") : FW_TR("About %1 is needed; %2 is free."))
                                   .arg(formatBytes(needed), formatBytes(available));
        if (!atMost)
            m_problem = text;
        set(text, atMost ? Tone::Warn : Tone::Err);
    } else {
        QString text = FW_TR("%1 free on %2.").arg(formatBytes(available), drive);
        if (needed > 0)
            text += u' ' + (atMost ? FW_TR("Up to %1 is needed.") : FW_TR("About %1 is needed.")).arg(formatBytes(needed));
        set(text, needed > 0 ? Tone::Ok : Tone::Neutral);
    }
    if (onChanged)
        onChanged();
}

} // namespace fw::pages
