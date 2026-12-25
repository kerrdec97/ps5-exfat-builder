#include "core/EditJournal.h"

#include "core/FileUtil.h"

#include <QFile>
#include <QFileInfo>

namespace fw {

QString editJournalPath(const QString& image) { return image + QStringLiteral(".edit-journal"); }

QStringList partEditJournals(const QString& journal)
{
    return {PartFile::partPathFor(journal), journal + QStringLiteral(".part")};
}

QString editJournalDoneMarker(const QString& journal) { return journal + QStringLiteral(".done"); }

bool editJournalIsRetired(const QString& journal)
{
    QFile j(toLongPath(journal));
    if (!j.open(QIODevice::ReadOnly))
        return false;
    if (j.size() == 0)
        return true;
    QFile marker(toLongPath(editJournalDoneMarker(journal)));
    if (!marker.open(QIODevice::ReadOnly))
        return false;
    const QByteArray identity = marker.read(kEditJournalHead + kEditJournalTail + 1);
    if (identity.size() != kEditJournalHead + kEditJournalTail || j.size() < identity.size())
        return false;
    QByteArray own = j.read(kEditJournalHead);
    if (!j.seek(j.size() - kEditJournalTail))
        return false;
    own += j.read(kEditJournalTail);
    return own == identity;
}

Status requireNoInterruptedEdit(const QString& image)
{
    const QString journal = editJournalPath(image);
    bool waiting = QFileInfo::exists(journal) && !editJournalIsRetired(journal);
    for (const QString& part : partEditJournals(journal))
        waiting = waiting || QFileInfo::exists(part);
    if (!waiting)
        return success();
    return Error(ErrorCode::CorruptData,
                 QStringLiteral("An edit of %1 was interrupted. Verify the image first: that undoes the unfinished edit.")
                     .arg(QFileInfo(image).fileName()),
                 journal);
}

} // namespace fw
