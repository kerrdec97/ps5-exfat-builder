#pragma once

// The kernel log that PS5 connect › Kernel log holds in memory, for other
// pages: Backport › "Explain a console crash" offers it as the log to read
// (PS5 Backport GUI 0.3.5-test8 offers its own Console Logs tab's log the same
// way). The PS5 connect page registers a reader while it exists; nothing keeps
// a second copy of the lines. UI thread only.

#include <QObject>
#include <QStringList>

#include <functional>

namespace fw::services {

// The lines as the console sent them, oldest first (without the viewer's time
// and tag columns): what the viewer shows, held back while paused, and not
// yet shown.
using KlogLinesFn = std::function<QStringList()>;

// `owner` registers its reader (one at a time; a later one replaces it).
void setLiveKlogSource(const QObject* owner, KlogLinesFn fn);
// Removes the reader, if it is still `owner`'s.
void clearLiveKlogSource(const QObject* owner);
// The current lines; empty when no page provides them.
QStringList liveKlogLines();

} // namespace fw::services
