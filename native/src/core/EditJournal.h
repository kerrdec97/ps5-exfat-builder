#pragma once

// The undo journal beside an .exfat image that is edited in place
// (engines/exfat/ExfatEdit.cpp writes it and undoes an interrupted edit with
// it). Its names and whether one is waiting are here, for the jobs that take
// such an image as their source.

#include "core/Result.h"

#include <QString>
#include <QStringList>

namespace fw {

QString editJournalPath(const QString& image);
// Where a journal may be while it is written: its PartFile working name, and
// "<journal>.part", where versions up to 5.0.2 wrote it.
QStringList partEditJournals(const QString& journal);
// A journal whose edit was verified but which could not be deleted or emptied
// then is disowned by this file next to it.
QString editJournalDoneMarker(const QString& journal);
// True for a journal that was emptied or disowned: its edit was completed.
bool editJournalIsRetired(const QString& journal);

// The size of a journal's head, and of the checksum at its end. Together they
// tell one journal from any other.
inline constexpr int kEditJournalHead = 24;
inline constexpr int kEditJournalTail = 8;

// Fails (CorruptData) when an edit of `image` was interrupted and is not
// undone yet: the image is then half edited. Verify, Extract and Edit undo it.
Status requireNoInterruptedEdit(const QString& image);

} // namespace fw
