#include "app/backport/BackportImportCheck.h"

#include "core/Tr.h"

#include <QHash>

#include <algorithm>
#include <array>
#include <utility>

namespace fw::bp::importcheck {

namespace json = consolefw::json;
using json::truthy;

namespace {

constexpr qsizetype kMaxListed = 40; // functions named per section; the record always carries all of them
const QString kSeparator = QStringLiteral(", ");

QJsonValue get(const QJsonObject& o, const char* key)
{
    return o.value(QLatin1String(key));
}

QString str(const QJsonObject& o, const char* key)
{
    return json::text(get(o, key));
}

qint64 count(const QJsonObject& o, const char* key)
{
    return json::integer(get(o, key), 0);
}

QList<QJsonObject> entries(const QJsonObject& o, const char* key)
{
    QList<QJsonObject> out;
    for (const QJsonValue& v : json::list(get(o, key)))
        out << v.toObject();
    return out;
}

QStringList texts(const QJsonArray& a)
{
    QStringList out;
    for (const QJsonValue& v : a)
        out << json::text(v);
    return out;
}

// "s" for a number that needs it.
QString plural(qint64 n)
{
    return n == 1 ? QString() : QStringLiteral("s");
}

QString isAre(qint64 n)
{
    return n == 1 ? QStringLiteral("is") : QStringLiteral("are");
}

QString num(qint64 n)
{
    return QString::number(n);
}

// A library no firmware has: the game folder lacks it, whatever the firmware.
bool notInFolder(const QJsonObject& e)
{
    return truthy(get(e, "library_in_no_firmware"));
}

bool isRuntime(const QJsonObject& e)
{
    return get(e, "tier").toString() == QLatin1String("runtime");
}

// Runs of firmware that are neighbours in the table list, "4.03–5.50" each.
QStringList ranges(const QJsonArray& firmwares, const QJsonArray& all)
{
    QList<qsizetype> idx;
    for (const QJsonValue& f : firmwares)
        for (qsizetype i = 0; i < all.size(); ++i)
            if (all.at(i) == f) {
                idx << i;
                break;
            }
    std::sort(idx.begin(), idx.end());
    idx.erase(std::unique(idx.begin(), idx.end()), idx.end());
    QStringList out;
    for (qsizetype a = 0; a < idx.size();) {
        qsizetype b = a;
        while (b + 1 < idx.size() && idx.at(b + 1) == idx.at(b) + 1)
            ++b;
        const QString from = json::text(all.at(idx.at(a)));
        out << (a == b ? from : from + QStringLiteral("–") + json::text(all.at(idx.at(b))));
        a = b + 1;
    }
    return out;
}

QString missingFwText(const QJsonObject& rep)
{
    QString text = fwText(json::list(get(rep, "missing_fw")), json::list(get(rep, "fw_all")));
    if (truthy(get(rep, "missing_fw_maybe")))
        text += QStringLiteral(" and some firmware in between (which ones is not stated)");
    return text;
}

// missingFwText in the interface language, for a game's row.
QString missingFwShown(const QJsonObject& rep)
{
    QStringList parts = ranges(json::list(get(rep, "missing_fw")), json::list(get(rep, "fw_all")));
    QString text;
    if (parts.isEmpty()) {
        text = FW_TR("no firmware");
    } else if (parts.size() == 1) {
        text = QStringLiteral("FW ") + parts.first();
    } else {
        const QString last = parts.takeLast();
        text = FW_TR("FW %1 and %2").arg(parts.join(kSeparator), last);
    }
    if (truthy(get(rep, "missing_fw_maybe")))
        text = FW_TR("%1 and some firmware in between (which ones is not stated)").arg(text);
    return text;
}

// The sentence for libraries the game imports from and no firmware has: files
// games ship themselves, so not a firmware limit.
QString notInFolderText(const QList<QJsonObject>& mods)
{
    QStringList names;
    qint64 n = 0;
    for (const QJsonObject& m : mods) {
        names << str(m, "library");
        n += count(m, "count");
    }
    const bool one = names.size() == 1;
    const QString which = one ? names.first() : names.mid(0, names.size() - 1).join(kSeparator) + QStringLiteral(" and ") + names.last();
    QStringList files;
    for (const QString& x : names.mid(0, 3))
        files << QStringLiteral("sce_module/%1.prx").arg(x);
    const QString them = one ? QStringLiteral("it") : QStringLiteral("them");
    return QStringLiteral("the game needs %1 (%2 function%3) and no firmware has %4. Games ship such a library as a file of their "
                          "own (usually %5), and this game folder does not have %6. Without %6 the game is likely to stop at launch "
                          "on every firmware: copy the file%7 from a complete dump of the game.")
        .arg(which, num(n), plural(n), one ? QStringLiteral("that library") : QStringLiteral("those libraries"),
             files.join(kSeparator) + (names.size() > 3 ? QStringLiteral(" …") : QString()), them, one ? QString() : QStringLiteral("s"));
}

// "libkernel: sceKernelWake (AAAAAAAAAA1)"
QString functionText(const QJsonObject& e)
{
    const QString nid = str(e, "nid");
    if (!truthy(get(e, "name")))
        return str(e, "library") + QStringLiteral(": ") + nid;
    return QStringLiteral("%1: %2 (%3)").arg(str(e, "library"), str(e, "name"), nid);
}

QString usersText(const QJsonObject& e)
{
    const QStringList users = texts(json::list(get(e, "used_by")));
    return users.isEmpty() ? QString() : QStringLiteral("  · used by ") + json::firstFew(users, 3);
}

void addMore(QStringList& out, qsizetype total)
{
    if (total > kMaxListed)
        out << QStringLiteral("  … and %1 more").arg(total - kMaxListed);
}

// Entries with the same text under `key`, in the order they come.
QList<std::pair<QString, QList<QJsonObject>>> grouped(const QList<QJsonObject>& list, const char* key)
{
    QList<std::pair<QString, QList<QJsonObject>>> out;
    QHash<QString, qsizetype> at;
    for (const QJsonObject& e : list) {
        const QString k = str(e, key);
        const auto it = at.constFind(k);
        if (it == at.constEnd()) {
            at.insert(k, out.size());
            out.append({k, {e}});
        } else {
            out[*it].second << e;
        }
    }
    return out;
}

QJsonArray allFirmware(const QList<QJsonObject>& list)
{
    QJsonArray out;
    for (const QJsonObject& e : list)
        for (const QJsonValue& v : json::list(get(e, "fw")))
            if (!out.contains(v))
                out << v;
    return out;
}

QString missingLine(const QJsonObject& e, const QJsonArray& all)
{
    QString line = QStringLiteral("  ") + entryFwText(e, all) + QStringLiteral("  ") + functionText(e) + usersText(e);
    if (get(e, "kind").toString() == QLatin1String("LIBC_SYNC_GAP"))
        line += QStringLiteral("  · the game's own C library uses it");
    const QJsonObject covered = get(e, "partly_covered").toObject();
    if (!covered.isEmpty()) {
        const QStringList others = texts(json::list(get(covered, "others")));
        line += QStringLiteral("  · ") + str(covered, "by") + QStringLiteral(" covers it for ")
            + (others.isEmpty() ? QStringLiteral("some of the files that import it, not all")
                                : others.mid(0, 3).join(kSeparator) + QStringLiteral(", not for the files named here"));
    }
    if (truthy(get(e, "library_absent")))
        line += QStringLiteral("  · %1 has no %2 at all").arg(fwText(json::list(get(e, "library_absent")), all), str(e, "library"));
    const QJsonValue why = get(e, "why");
    if (truthy(why)) {
        const QString text = json::text(why);
        line += text.contains(QLatin1String("trap"))
            ? QStringLiteral("  · another backport tool replaced it with a trap (expect SIGILL, not the usual error)")
            : QStringLiteral("  · ") + text;
    }
    return line;
}

// Whether the lists a pass rests on have the expected form. A report the worker made always has; a damaged one must
// not read as a pass because its lists cannot be read.
bool readable(const QJsonObject& rep)
{
    for (const char* key : {"fw", "fw_all", "missing", "floor_unknown"}) {
        const QJsonValue v = get(rep, key);
        if (truthy(v) && !v.isArray())
            return false;
    }
    for (const char* key : {"missing", "floor_unknown"})
        for (const QJsonValue& e : json::list(get(rep, key)))
            if (!e.isObject())
                return false;
    return true;
}

QString bandText(const QJsonObject& b)
{
    const struct {
        const char* key;
        QString text;
    } kinds[] = {
        {"missing", QStringLiteral("%1 missing (game)")},
        {"module", QStringLiteral("%1 of a library that is not in the game folder")},
        {"runtime", QStringLiteral("%1 missing (runtime libraries)")},
        {"maybe", QStringLiteral("%1 possibly missing (the engine's text does not say on which firmware)")},
        {"fix", QStringLiteral("%1 covered by fixes")},
        {"fakelib", QStringLiteral("%1 from fakelibs")},
        {"handled", QStringLiteral("%1 handled another way")},
    };
    QStringList parts;
    for (const auto& k : kinds)
        if (truthy(get(b, k.key)))
            parts << k.text.arg(str(b, k.key));
    const QString from = str(b, "from"), to = str(b, "to");
    return QStringLiteral("  FW ") + (from == to ? from : from + QStringLiteral("–") + to) + QStringLiteral(": ")
        + (parts.isEmpty() ? QStringLiteral("nothing: every import is native") : parts.join(kSeparator));
}

} // namespace

QString fwText(const QJsonArray& firmwares, const QJsonArray& all)
{
    QStringList parts = ranges(firmwares, all);
    if (parts.isEmpty())
        return QStringLiteral("no firmware");
    const QString last = parts.takeLast();
    return QStringLiteral("FW ") + (parts.isEmpty() ? QString() : parts.join(kSeparator) + QStringLiteral(" and ")) + last;
}

QString entryFwText(const QJsonObject& e, const QJsonArray& all)
{
    if (!truthy(get(e, "range_has_gaps")))
        return fwText(json::list(get(e, "fw")), all);
    const QStringList span = texts(json::list(get(e, "fw_span")));
    const QString unknown = QStringLiteral("?");
    return QStringLiteral("%1 of the firmware from FW %2 to %3 (which ones is not stated)")
        .arg(e.contains(QLatin1String("fw_count")) ? str(e, "fw_count") : unknown, span.value(0, unknown), span.value(1, unknown));
}

Covered coveredText(const QJsonObject& rep)
{
    const QList<QJsonObject> handled = entries(rep, "handled");
    const qint64 proved = std::count_if(handled.begin(), handled.end(), [](const QJsonObject& e) { return truthy(get(e, "proof")); });
    const qint64 other = handled.size() - proved;
    const qint64 fixed = json::list(get(rep, "fixed")).size();
    const qint64 seeded = json::list(get(rep, "seeded")).size();
    qint64 fakelib = 0;
    for (const QJsonObject& f : entries(rep, "fakelib"))
        fakelib += count(f, "count");
    QStringList parts;
    if (fixed)
        parts << QStringLiteral("%1 by a fix of this program").arg(fixed);
    if (seeded)
        parts << (truthy(get(rep, "after_fixes")) ? QStringLiteral("%1 by a stand-in in the built files")
                                                  : QStringLiteral("%1 by a stand-in that was already in the game's files"))
                     .arg(seeded);
    if (fakelib)
        parts << QStringLiteral("%1 by a fakelib file in the package").arg(fakelib);
    if (proved)
        parts << QStringLiteral("%1 that the game's code does not reach there (read from the code, not tested)").arg(proved);
    if (other)
        parts << QStringLiteral("%1 handled another way").arg(other);
    return {fixed + seeded + fakelib + proved + other, parts.join(kSeparator)};
}

QString skippedText(const QJsonObject& rep)
{
    QStringList names;
    for (const QJsonObject& x : entries(rep, "members_skipped"))
        names << json::textOr(get(x, "member"), QStringLiteral("?"));
    if (names.isEmpty())
        return {};
    return QStringLiteral("%1 executable%2 not import-checked (%3)")
        .arg(num(names.size()), names.size() == 1 ? QStringLiteral(" was") : QStringLiteral("s were"), json::firstFew(names, 3));
}

QString summary(const QJsonObject& rep)
{
    const QStringList cols = texts(json::list(get(rep, "fw")));
    const QString verdict = get(rep, "verdict").toString();
    if (cols.isEmpty() || (verdict == QLatin1String(kUnknown) && !truthy(get(rep, "rows_read"))))
        return json::textOr(get(rep, "summary"), QStringLiteral("The imports could not be checked."));
    const QString span = cols.size() > 1 ? QStringLiteral("FW %1–%2").arg(cols.first(), cols.last()) : QStringLiteral("FW ") + cols.first();
    const QList<QJsonObject> missing = entries(rep, "missing");
    qint64 game = 0, functions = 0; // imported by the game itself; those that are a firmware gap
    for (const QJsonObject& e : missing) {
        if (get(e, "tier").toString() == QLatin1String("game")) {
            ++game;
            functions += notInFolder(e) ? 0 : 1;
        }
    }
    const qint64 runtime = missing.size() - game;
    QString text;
    if (missing.isEmpty()) {
        const Covered c = coveredText(rep);
        text = c.count ? QStringLiteral("nothing is left without cover on %1: %2 function%3 the firmware does not have %4 covered (%5).")
                             .arg(span, num(c.count), plural(c.count), isAre(c.count), c.by)
                       : QStringLiteral("every imported function is there on %1.").arg(span);
    } else if (!game) {
        text = QStringLiteral("nothing the game's own code imports is missing on %1. %2 function%3 that only Sony's runtime libraries in "
                              "the game's sce_module folder import %4 missing on %5; that is usual and rarely matters.")
                   .arg(span, num(runtime), plural(runtime), isAre(runtime), missingFwText(rep));
    } else {
        const QList<QJsonObject> mods = entries(rep, "libraries_not_in_folder");
        if (!mods.isEmpty())
            text = notInFolderText(mods);
        if (functions) {
            if (!mods.isEmpty())
                text += QStringLiteral(" Besides that, ");
            text += QStringLiteral("%1 function%2 the game imports %3 missing on %4 with no replacement. The game stops with "
                                   "PRX_NOT_RESOLVED_FUNCTION on that firmware if it calls one of them.")
                        .arg(num(functions), plural(functions), isAre(functions), missingFwText(rep));
        }
        if (truthy(get(rep, "clean_from")) && mods.isEmpty())
            text += QStringLiteral(" From FW %1 up the game's own imports are all there.").arg(str(rep, "clean_from"));
        if (runtime)
            text += QStringLiteral(" (%1 more are imported only by Sony's runtime libraries, which rarely matters.)").arg(runtime);
    }
    const QString skipped = skippedText(rep);
    if (verdict == QLatin1String(kUnknown)) {
        text = QStringLiteral("Import check: not known. The engine's plan could not be read (it has no list of open findings), so this "
                              "program cannot say what is covered and what is not. The table alone says: ")
            + text;
    } else if (verdict == QLatin1String(kIncomplete)) {
        text = QStringLiteral("Import check: incomplete. ") + skipped + QStringLiteral(". In the files that were checked: ") + text;
    } else {
        text = QStringLiteral("Import check: ") + text;
        if (!skipped.isEmpty())
            text += QStringLiteral(" Also, ") + skipped + QStringLiteral(", so more may be missing.");
        if (get(rep, "plan_read") == QJsonValue(false))
            text += QStringLiteral(" The engine's plan could not be read, so a fix that covers one of them would not be seen here.");
    }
    if (truthy(get(rep, "unknown_until")))
        text += QStringLiteral(" FW %1 up to %2 is not known: no firmware table covers that range.")
                    .arg(str(rep, "unknown_from"), str(rep, "unknown_until"));
    return text;
}

QJsonArray bands(const QJsonObject& rep)
{
    static constexpr std::array kCounts{"missing", "runtime", "fix", "handled", "fakelib", "maybe"};
    QJsonArray out;
    QJsonArray previous;
    for (const QJsonObject& c : entries(rep, "per_fw")) {
        QJsonArray key;
        for (const char* k : kCounts)
            key << (c.contains(QLatin1String(k)) ? get(c, k) : QJsonValue(0));
        if (!out.isEmpty() && key == previous) {
            QJsonObject last = out.last().toObject();
            last.insert(QStringLiteral("to"), get(c, "fw"));
            out.replace(out.size() - 1, last);
            continue;
        }
        QJsonObject b{{QStringLiteral("from"), get(c, "fw")}, {QStringLiteral("to"), get(c, "fw")}};
        for (qsizetype i = 0; i < key.size(); ++i)
            if (i != 5 || truthy(key.at(i))) // "maybe" only when there is one
                b.insert(QLatin1String(kCounts[size_t(i)]), key.at(i));
        if (truthy(get(c, "module"))) // the same on every firmware, so it never splits a band
            b.insert(QStringLiteral("module"), get(c, "module"));
        out << b;
        previous = key;
    }
    return out;
}

QStringList reportLines(const QJsonObject& rep, const QString& title, const QString& consoleFw)
{
    const QJsonArray all = json::list(get(rep, "fw_all"));
    const QStringList cols = texts(json::list(get(rep, "fw")));
    const bool afterFixes = truthy(get(rep, "after_fixes"));
    QStringList out;
    out << QStringLiteral("Import check") + (title.isEmpty() ? QString() : QStringLiteral(": ") + title);
    if (!cols.isEmpty()) {
        const QJsonValue sdk = rep.contains(QLatin1String("target_sdk")) ? get(rep, "target_sdk") : QJsonValue(4);
        out << QStringLiteral("Target SDK %1: the build loads on FW %2 and later. Checked against %3 firmware table(s), FW %4 to %5%6")
                   .arg(json::text(sdk), sdk.toDouble() <= 4 ? QStringLiteral("4.00") : json::text(sdk) + QStringLiteral(".00"),
                        num(cols.size()), cols.first(), cols.last(),
                        truthy(get(rep, "total_imports")) ? QStringLiteral("; %1 imported functions.").arg(str(rep, "total_imports"))
                                                          : QStringLiteral("."));
    }
    out << (truthy(get(rep, "summary")) ? str(rep, "summary") : summary(rep));
    const QStringList dropped = texts(json::list(get(rep, "tables_dropped")));
    if (!dropped.isEmpty())
        out << (dropped.size() == 1 ? QStringLiteral("No table for FW %1: the engine's table for it is empty, so nothing here was read for "
                                                     "that firmware.")
                                    : QStringLiteral("No table for FW %1: the engine's tables for them are empty, so nothing here was read "
                                                     "for that firmware."))
                   .arg(dropped.join(kSeparator));
    if (get(rep, "verdict").toString() != QLatin1String(kUnknown)) {
        const QJsonObject here = consolefw::at(rep, consoleFw);
        if (!here.isEmpty())
            out << str(here, "text");
    }
    if (!truthy(get(rep, "from_matrix")) && !cols.isEmpty())
        out << QStringLiteral("(This engine does not write the full table: the report is built from its findings only, so functions covered "
                              "by a fakelib are not listed.)");
    if (afterFixes)
        out << QStringLiteral("This is the finished backport: fixes are already applied.");

    const QList<QJsonObject> skipped = entries(rep, "members_skipped");
    const QJsonObject hint = get(rep, "sdk_hint").toObject();
    if (!hint.isEmpty()) {
        const QString sdk = str(hint, "sdk");
        out << (truthy(get(hint, "possible"))
                    ? QStringLiteral("A Target SDK %1 build would have every function the game imports%2 (it loads on FW %1.00 and later only).")
                          .arg(sdk, skipped.isEmpty() ? QString() : QStringLiteral(" in the executables that were checked"))
                    : QStringLiteral("A Target SDK %1 build would have every function the game imports, but this game's own SDK is %2, and a "
                                     "build cannot be made above it.")
                          .arg(sdk, str(hint, "own")));
        const QString mine = consolefw::hintLine(rep, consoleFw);
        if (!mine.isEmpty())
            out << mine;
    }
    if (!skipped.isEmpty()) {
        out << QString()
            << QStringLiteral("NOT IMPORT-CHECKED (%1): the imports of these executables are not in this report, so it says nothing about them.")
                   .arg(skipped.size());
        for (const QJsonObject& x : skipped.mid(0, kMaxListed))
            out << QStringLiteral("  ") + json::textOr(get(x, "member"), QStringLiteral("?"))
                    + (truthy(get(x, "reason")) ? QStringLiteral("  · ") + str(x, "reason") : QString());
        addMore(out, skipped.size());
    }
    for (const QJsonObject& m : entries(rep, "libraries_not_in_folder")) {
        const QString library = str(m, "library");
        const QStringList users = texts(json::list(get(m, "used_by"))).mid(0, 3);
        out << QString()
            << QStringLiteral("NOT IN THE GAME FOLDER: %1 (%2 function%3%4)")
                   .arg(library, str(m, "count"), plural(count(m, "count")),
                        users.isEmpty() ? QString() : QStringLiteral(", imported by ") + users.join(kSeparator))
            << QStringLiteral("  No firmware has this library: games ship it as a file of their own (usually sce_module/%1.prx). Copy it from "
                              "a complete dump of the game into the game folder and check again.")
                   .arg(library);
    }

    QList<QJsonObject> game, runtime;
    for (const QJsonObject& e : entries(rep, "missing")) {
        if (notInFolder(e))
            continue;
        if (json::isGame(e))
            game << e;
        else if (isRuntime(e))
            runtime << e;
    }
    const auto missingSection = [&](const QString& head, const QList<QJsonObject>& part) {
        if (part.isEmpty())
            return;
        out << QString() << QStringLiteral("%1 (%2):").arg(head, num(part.size()));
        for (const QJsonObject& e : part.mid(0, kMaxListed))
            out << missingLine(e, all);
        addMore(out, part.size());
    };
    missingSection(QStringLiteral("MISSING, no replacement, imported by the game"), game);
    missingSection(QStringLiteral("MISSING, imported only by Sony's runtime libraries in sce_module (rarely matters)"), runtime);

    const QList<QJsonObject> floor = entries(rep, "floor_unknown");
    if (!floor.isEmpty()) {
        out << QString()
            << QStringLiteral("NOT KNOWN for FW %1 up to %2 (%3): missing on FW %4, the last table before it, and there on FW %2:")
                   .arg(str(rep, "unknown_from"), str(rep, "unknown_until"), num(floor.size()), str(floor.first(), "below"));
        for (const QJsonObject& e : floor.mid(0, kMaxListed))
            out << QStringLiteral("  ") + functionText(e) + usersText(e);
        addMore(out, floor.size());
    }
    const QList<QJsonObject> fixed = entries(rep, "fixed");
    if (!fixed.isEmpty()) {
        out << QString() << QStringLiteral("COVERED by a fix of this program (%1):").arg(fixed.size());
        for (const auto& [family, es] : grouped(fixed, "by")) {
            QStringList names;
            for (const QJsonObject& e : es)
                names << json::nameOf(e);
            out << QStringLiteral("  ") + fwText(allFirmware(es), all) + QStringLiteral("  ") + family + QStringLiteral(": ")
                    + json::firstFew(names, 6);
        }
    }
    const QList<QJsonObject> seeded = entries(rep, "seeded");
    if (!seeded.isEmpty()) {
        out << QString()
            << (afterFixes ? QStringLiteral("COVERED by a stand-in in the built files (%1): %2")
                           : QStringLiteral("COVERED by a stand-in that was already in the game's files (%1): %2"))
                   .arg(num(seeded.size()), fwText(allFirmware(seeded), all));
        for (const QJsonObject& e : seeded.mid(0, kMaxListed))
            out << QStringLiteral("  ") + fwText(json::list(get(e, "fw")), all) + QStringLiteral("  ") + functionText(e);
    }
    const QList<QJsonObject> fakelibs = entries(rep, "fakelib");
    if (!fakelibs.isEmpty()) {
        out << QString() << QStringLiteral("COVERED by a fakelib in the package:");
        for (const QJsonObject& f : fakelibs)
            out << QStringLiteral("  %1  %2: %3 function(s) of %4")
                       .arg(fwText(json::list(get(f, "fw")), all), json::textOr(get(f, "member"), QStringLiteral("a package member")),
                            str(f, "count"), str(f, "library"));
    }
    const QList<QJsonObject> own = entries(rep, "own_modules");
    if (!own.isEmpty()) {
        qint64 n = 0;
        for (const QJsonObject& o : own)
            n += count(o, "count");
        out << QString()
            << QStringLiteral("The game's own modules provide %1 function(s) to each other (%2 module(s)); no firmware is needed for those.")
                   .arg(num(n), num(own.size()));
    }
    const QList<QJsonObject> handled = entries(rep, "handled");
    if (!handled.isEmpty()) {
        out << QString() << QStringLiteral("HANDLED another way (%1):").arg(handled.size());
        for (const auto& [why, es] : grouped(handled, "why")) {
            QString named = QStringLiteral("%1 function(s)").arg(es.size());
            if (std::any_of(es.begin(), es.end(), [](const QJsonObject& e) { return truthy(get(e, "proof")); })) {
                QStringList names;
                for (const QJsonObject& e : es.mid(0, 3))
                    names << functionText(e);
                named = names.join(kSeparator);
            }
            out << QStringLiteral("  ") + fwText(allFirmware(es), all) + QStringLiteral("  ") + named + QStringLiteral(": ") + why;
        }
    }
    const QJsonArray perFirmware = bands(rep);
    if (!perFirmware.isEmpty()) {
        out << QString() << QStringLiteral("PER FIRMWARE (functions the firmware itself does not have):");
        for (const QJsonValue& b : perFirmware)
            out << bandText(b.toObject());
    }
    if (!game.isEmpty())
        out << QString()
            << QStringLiteral("A missing function only matters when the game calls it; many games never do. If the game stops at launch with "
                              "PRX_NOT_RESOLVED_FUNCTION (0xa0020101) on a firmware listed above, this is the likely cause: use Explain a "
                              "console crash with the console log to see which one.");
    return out;
}

QString shortStatus(const QJsonObject& rep)
{
    if (get(rep, "verdict").toString() != QLatin1String(kAtRisk))
        return {};
    qint64 n = 0;
    for (const QJsonObject& e : entries(rep, "missing"))
        n += json::isGame(e) && !notInFolder(e) ? 1 : 0;
    const QList<QJsonObject> mods = entries(rep, "libraries_not_in_folder");
    QStringList bits;
    if (mods.size() == 1)
        bits << FW_TR("%1 not in the game folder").arg(str(mods.first(), "library"));
    else if (!mods.isEmpty())
        bits << FW_TR("%1 libraries not in the game folder").arg(num(mods.size()));
    if (n)
        bits << (n == 1 ? FW_TR("%1 import missing on %2") : FW_TR("%1 imports missing on %2")).arg(num(n), missingFwShown(rep));
    return bits.join(QStringLiteral("; "));
}

Badge badge(const QJsonObject& rep, const QString& consoleFw)
{
    const QJsonValue value = get(rep, "verdict");
    if (!truthy(value))
        return {QStringLiteral("unknown"), FW_TR("imports not checked"), QLatin1String(kNotChecked), true};
    const QString verdict = value.toString();
    const QJsonObject here = consolefw::at(rep, consoleFw);
    const qsizetype skipped = json::length(get(rep, "members_skipped"));
    const Badge unreadable{QStringLiteral("unknown"), FW_TR("imports could not be checked"), QLatin1String(kUnknown), true};
    const auto skippedShown = [skipped] {
        return (skipped == 1 ? FW_TR("%1 executable not import-checked") : FW_TR("%1 executables not import-checked")).arg(num(skipped));
    };
    if (verdict == QLatin1String(kComplete) || verdict == QLatin1String(kRuntimeGaps)) {
        if (!readable(rep))
            return unreadable;
        // the console is on a firmware the build loads on before its first table, and the table before it lacks a
        // function the game's own code imports: not known for that console, so not a pass for it
        const QList<QJsonObject> floor = entries(rep, "floor_unknown");
        const qint64 n = std::count_if(floor.begin(), floor.end(), json::isGame);
        if (get(here, "floor").toBool() && n)
            return {QStringLiteral("warn"),
                    (n == 1 ? FW_TR("%1 import not known on FW %2") : FW_TR("%1 imports not known on FW %2")).arg(num(n), str(here, "fw")),
                    verdict, true};
        return {QStringLiteral("ok"), {}, verdict, false};
    }
    if (verdict == QLatin1String(kAtRisk)) {
        // executables that were not import-checked: "nothing is missing on your console" is then only about the
        // files that were read, so the question is asked whatever the console's firmware
        QString text = shortStatus(rep);
        if (skipped)
            text += QStringLiteral("; ") + skippedShown();
        return {truthy(get(rep, "libraries_not_in_folder")) ? QStringLiteral("bad") : QStringLiteral("warn"), text, verdict,
                consolefw::affected(here).value_or(true) || skipped > 0};
    }
    if (verdict == QLatin1String(kIncomplete))
        return {QStringLiteral("warn"), skippedShown(), verdict, true};
    return unreadable;
}

QString questionSdkHint(const QJsonObject& hint)
{
    if (!truthy(get(hint, "sdk")))
        return {};
    const QString n = str(hint, "sdk");
    if (truthy(get(hint, "possible")))
        return FW_TR("Firmware %1.00 and later has every function: a build with Target SDK %1 would not have this gap, but it loads on "
                     "FW %1.00 and later only.")
            .arg(n);
    return FW_TR("Firmware %1.00 and later has every function, but this game's own SDK is %2, so no build for that firmware can be made.")
        .arg(n, str(hint, "own"));
}

std::optional<Badge> seenInResult(const QJsonObject& result, const QString& consoleFw)
{
    const QString status = get(result, "status").toString();
    const QJsonValue engine = get(result, "engine");
    if ((status != QLatin1String("DONE") && status != QLatin1String("PARTIAL")) || !engine.isObject()
        || truthy(get(engine.toObject(), "title_recipe")))
        return std::nullopt;
    // a build without a report reads as "imports not checked", never as a pass
    return badge(get(engine.toObject(), "import_check").toObject(), consoleFw);
}

} // namespace fw::bp::importcheck
