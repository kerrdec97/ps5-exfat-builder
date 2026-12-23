#pragma once

// Import check (PS5 Backport GUI 0.3.6-test9, importcheck.py): the reading side.
// The engine's worker makes the report (which functions the game imports, what
// each firmware lacks, and which fakelib or fix covers it); this turns a report
// into the badge of a game's row, the question's line and the report's text.
//
// Pure functions. A report is the worker's JSON; an empty object is "no report"
// and never reads as a pass. The report's lines are English (they are meant to
// be pasted into a GitHub report); the row's few words and the question's line
// follow the interface language.

#include "app/backport/BackportConsoleFw.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <optional>

namespace fw::bp::importcheck {

// A report's "verdict"; kNotChecked is badge()'s own, for no report at all.
inline constexpr char kComplete[] = "COMPLETE";
inline constexpr char kRuntimeGaps[] = "RUNTIME_GAPS";
inline constexpr char kAtRisk[] = "AT_RISK";
inline constexpr char kUnknown[] = "UNKNOWN";
inline constexpr char kIncomplete[] = "INCOMPLETE";
inline constexpr char kNotChecked[] = "NOT_CHECKED";

// What a window or a log makes of a report.
struct Badge {
    QString level; // "ok", "warn", "bad" (a library the game folder lacks) or "unknown"; only "ok" is a pass
    QString text;  // a few words for the game's row ("" for "ok")
    QString verdict;
    bool ask = false; // put the question before a build is made from this
};
Badge badge(const QJsonObject& report, const QString& consoleFw = {});
// A few words about an AT_RISK report ("2 imports missing on FW 4.03–6.00");
// "" for every other one.
QString shortStatus(const QJsonObject& report);
// The report as text lines (no paths). `consoleFw`: the user's console
// firmware; the report then also says what holds for it.
QStringList reportLines(const QJsonObject& report, const QString& title, const QString& consoleFw = {});

// The import question's line about a Target SDK that has every function (""
// when there is none). `hint`: a report's "sdk_hint".
QString questionSdkHint(const QJsonObject& hint);
// The badge of a finished build's result; none when it has none to speak of:
// not built, no engine record, or a title package.
std::optional<Badge> seenInResult(const QJsonObject& result, const QString& consoleFw = {});

// ---- the parts of the report's text ----

// One sentence for the list, the log and the top of the report (the worker
// puts its own in "summary"; this is for a report without one).
QString summary(const QJsonObject& report);
// "FW 4.03–5.50 and 9.00" for a list of firmware tables; `all`: every table.
QString fwText(const QJsonArray& firmwares, const QJsonArray& all);
// fwText for one missing entry; an entry that only knows how many firmware
// lack the function says so instead of showing a range.
QString entryFwText(const QJsonObject& entry, const QJsonArray& all);
// How many functions the firmware lacks are covered, and by what.
struct Covered {
    qint64 count = 0;
    QString by;
};
Covered coveredText(const QJsonObject& report);
// "2 executables were not import-checked (a.prx, b.prx)", or "".
QString skippedText(const QJsonObject& report);
// Neighbouring firmware with the same counts as one entry each: {"from", "to",
// "missing", "runtime", "fix", "handled", "fakelib"[, "maybe"][, "module"]}.
QJsonArray bands(const QJsonObject& report);

} // namespace fw::bp::importcheck
