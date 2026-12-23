#pragma once

// Your console's firmware (PS5 Backport GUI 0.3.6-test9, consolefw.py): one
// optional setting that the Backport page checks its own advice against. With
// the firmware set, the line under Target SDK says which builds load on that
// console, Start asks before it makes one that does not, and an import report
// (BackportImportCheck.h) is also read for that firmware.
//
// Pure functions: no files, no engine. Nothing here changes a build. Reports
// are the worker's JSON; an empty object is "no report". A damaged report (a
// value of the wrong type) never fails: what cannot be read is left out, and
// an entry that cannot be read still counts as one of the game's.

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>
#include <utility>

namespace fw::bp::consolefw {

inline constexpr int kLowestSdk = 4, kHighestSdk = 13; // the Target SDK choices

// The states of at(): the firmware has its own table; it has none and the
// tables on either side agree (an assumption); not known; the build does not
// load on that firmware.
inline constexpr char kExact[] = "exact";
inline constexpr char kBetween[] = "between";
inline constexpr char kUnknown[] = "unknown";
inline constexpr char kBelow[] = "below";

// (major, minor) of a firmware as people write it: "9.00", "9", "09.00", "9.6"
// (= 9.60), "FW 13.60"; none for anything that is not a PS5 firmware (1 to 30).
std::optional<std::pair<int, int>> parse(const QString& text);
// "9.00" for any accepted spelling, "" for an empty or unreadable one.
QString norm(const QString& text);

// A typed firmware. One digit after the point ("4.3") can be FW 4.03 or FW
// 4.30: that is `ambiguous`, with both `choices`, a `note` that asks for two
// digits and no `fw`, so the caller asks instead of guessing.
struct ReadFw {
    QString fw;
    bool ambiguous = false;
    QStringList choices;
    QString note;
};
ReadFw readFw(const QString& text);

// Whether there is a firmware table for a firmware. `tables`: a report's
// "fw_all". `text` says which tables are nearest when there is none ("" when
// the firmware has its own, none is set, or there are no tables).
struct TableState {
    QString fw;
    bool tabled = false;
    QString lower, higher;
    QString text;
};
TableState tableState(const QJsonArray& tables, const QString& fw);

// The note for "PS5 Pro console" with a console firmware below 9.00.
QString proNote(const QString& fw, bool proOption);

// The highest Target SDK whose build loads on this firmware; none below 4.00.
std::optional<int> highestSdk(const QString& fw);
// Does a build for this Target SDK load there? None when no firmware is set.
std::optional<bool> loads(int target, const QString& fw);

// The line under the Target SDK choice ("" when no firmware is set).
struct TargetLine {
    bool loads = true;
    QString text;
};
TargetLine targetLine(int target, const QString& fw);
// The second line, when the build loads and a higher Target SDK would too.
QString retryLine(int target, const QString& fw);
// What Start asks before it builds for a Target SDK the console cannot load.
// `extraSdks`: the Extra builds' SDKs.
QString startWarning(int target, const QString& fw, const QList<int>& extraSdks = {});

// An import report read for one firmware: {"fw", "state", "tables", "game",
// "runtime", "assumed", "floor", "tabled", "text"}; empty when no firmware is
// set or the report has no table. "game" / "runtime": the report's missing
// entries that are missing on that firmware. "floor": the build loads on that
// firmware before the first table it was checked against. The text is English
// (it is part of the report).
QJsonObject at(const QJsonObject& report, const QString& fw);
// Do the report's missing functions of the game's own code touch the console's
// firmware? None when not known. `here`: at()'s answer.
std::optional<bool> affected(const QJsonObject& here);
// One sentence about the report's Target SDK hint for this console (English).
QString hintLine(const QJsonObject& report, const QString& fw);

// Reading the worker's JSON by the rules of the program that wrote it (shared
// with BackportImportCheck.cpp).
namespace json {
bool truthy(const QJsonValue& v);  // null, false, 0, "", [] and {} are not
QString text(const QJsonValue& v); // a value as the report's texts show it
QJsonArray list(const QJsonValue& v); // anything but an array: empty
qsizetype length(const QJsonValue& v);
int integer(const QJsonValue& v, int fallback);
bool holds(const QJsonValue& container, const QJsonValue& item);
QString textOr(const QJsonValue& v, const QString& otherwise);
QString nameOf(const QJsonObject& entry); // its name, else its NID, else "?"
bool isGame(const QJsonObject& entry); // imported by the game's own code (its "tier")
// "a, b, c, d and 3 more"
QString firstFew(const QStringList& names, qsizetype limit);
} // namespace json

} // namespace fw::bp::consolefw
