#include "app/backport/BackportConsoleFw.h"

#include "core/Tr.h"

#include <QJsonDocument>
#include <QLocale>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>

namespace fw::bp::consolefw {

namespace json {

bool truthy(const QJsonValue& v)
{
    switch (v.type()) {
    case QJsonValue::Bool:
        return v.toBool();
    case QJsonValue::Double:
        return v.toDouble() != 0;
    case QJsonValue::String:
        return !v.toString().isEmpty();
    case QJsonValue::Array:
        return !v.toArray().isEmpty();
    case QJsonValue::Object:
        return !v.toObject().isEmpty();
    default:
        return false;
    }
}

QString text(const QJsonValue& v)
{
    switch (v.type()) {
    case QJsonValue::Bool:
        return v.toBool() ? QStringLiteral("True") : QStringLiteral("False");
    case QJsonValue::Double: {
        const double d = v.toDouble();
        if (d == std::floor(d) && std::abs(d) < 1e15)
            return QString::number(qint64(d));
        return QString::number(d, 'g', QLocale::FloatingPointShortest);
    }
    case QJsonValue::String:
        return v.toString();
    case QJsonValue::Array:
        return QString::fromUtf8(QJsonDocument(v.toArray()).toJson(QJsonDocument::Compact));
    case QJsonValue::Object:
        return QString::fromUtf8(QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact));
    default:
        return QStringLiteral("None");
    }
}

QJsonArray list(const QJsonValue& v)
{
    return v.toArray();
}

qsizetype length(const QJsonValue& v)
{
    if (v.isArray())
        return v.toArray().size();
    if (v.isObject())
        return v.toObject().size();
    if (v.isString())
        return v.toString().size();
    return truthy(v) ? 1 : 0; // something is there that cannot be read
}

int integer(const QJsonValue& v, int fallback)
{
    if (v.isBool())
        return v.toBool() ? 1 : 0;
    if (v.isDouble())
        return int(std::clamp(v.toDouble(), -1e9, 1e9));
    bool ok = false;
    const int n = v.toString().trimmed().toInt(&ok);
    return ok ? n : fallback;
}

bool holds(const QJsonValue& container, const QJsonValue& item)
{
    if (container.isString())
        return item.isString() && container.toString().contains(item.toString());
    return container.toArray().contains(item);
}

QString textOr(const QJsonValue& v, const QString& otherwise)
{
    return truthy(v) ? text(v) : otherwise;
}

QString nameOf(const QJsonObject& entry)
{
    return textOr(entry.value(QLatin1String("name")), textOr(entry.value(QLatin1String("nid")), QStringLiteral("?")));
}

bool isGame(const QJsonObject& entry)
{
    const QJsonValue tier = entry.value(QLatin1String("tier"));
    return tier.isUndefined() || tier.toString() == QLatin1String("game");
}

QString firstFew(const QStringList& names, qsizetype limit)
{
    QString s = names.mid(0, limit).join(QStringLiteral(", "));
    if (names.size() > limit)
        s += QStringLiteral(" and %1 more").arg(names.size() - limit);
    return s;
}

} // namespace json

namespace {

constexpr std::pair<int, int> kProFrom{9, 0}; // "PS5 Pro console" is made for a Pro on FW 9.00 or later

struct Spelling {
    int major = 0;
    std::optional<int> minor;
    QString minorText; // as typed
};

// The digits of any script, as the reference program reads them.
int number(const QString& digits)
{
    int n = 0;
    for (const char32_t c : digits.toUcs4())
        n = n * 10 + std::max(0, QChar::digitValue(c));
    return n;
}

std::optional<Spelling> spelling(const QString& text)
{
    static const QRegularExpression re(
        QRegularExpression::anchoredPattern(
            QStringLiteral("[\\s\\x{1c}-\\x{1f}]*(?:fw|firmware)?[\\s\\x{1c}-\\x{1f}]*(\\d{1,2})(?:[.,](\\d{1,2}))?[\\s\\x{1c}-\\x{1f}]*")),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    const auto m = re.match(text);
    if (!m.hasMatch())
        return std::nullopt;
    Spelling s;
    s.major = number(m.captured(1));
    if (s.major < 1 || s.major > 30)
        return std::nullopt;
    if (m.hasCaptured(2)) {
        s.minorText = m.captured(2);
        s.minor = number(s.minorText);
    }
    return s;
}

QString label(const std::pair<int, int>& fw)
{
    return QStringLiteral("%1.%2").arg(fw.first).arg(fw.second, 2, 10, QLatin1Char('0'));
}

// A firmware table's label ("12.70") as a sortable key; none for anything else.
std::optional<std::pair<int, int>> key(const QString& s)
{
    static const QRegularExpression re(QRegularExpression::anchoredPattern(QStringLiteral("([0-9]+)\\.([0-9]+)")));
    const auto m = re.match(s);
    if (!m.hasMatch())
        return std::nullopt;
    bool a = false, b = false;
    const std::pair<int, int> k{m.captured(1).toInt(&a), m.captured(2).toInt(&b)};
    if (!a || !b)
        return std::nullopt;
    return k;
}

struct Column {
    QJsonValue value; // as the report holds it: its entries are compared with this
    std::pair<int, int> key;
};

QList<Column> columns(const QJsonArray& tables)
{
    QList<Column> out;
    for (const QJsonValue& v : tables)
        if (const auto k = key(json::text(v)))
            out.append({v, *k});
    return out;
}

QStringList names(const QList<QJsonObject>& entries)
{
    QStringList out;
    for (const QJsonObject& e : entries)
        out << json::nameOf(e);
    return out;
}

// The sentence for a firmware a build loads on before the first table it is
// checked against.
QString floorText(const QJsonObject& rep, const QString& fw, const QString& below, const QString& first)
{
    const QString text =
        QStringLiteral("Your console's firmware (FW %1) is not known for this: no firmware table covers FW %2 up to %3, and the "
                       "build is checked from FW %3 on.")
            .arg(fw, json::textOr(rep.value(QLatin1String("unknown_from")), fw), first);
    const QJsonValue floor = rep.value(QLatin1String("floor_unknown"));
    if (!floor.isArray())
        return text;
    QList<QJsonObject> game;
    for (const QJsonValue& v : floor.toArray())
        if (json::isGame(v.toObject()))
            game << v.toObject();
    if (!game.isEmpty()) {
        const bool one = game.size() == 1;
        return text
            + QStringLiteral(" %1 function%2 the game imports %3 missing on FW %4 and there on FW %5 (%6); which of the two holds "
                             "on FW %7 is not known.")
                  .arg(QString::number(game.size()), one ? QString() : QStringLiteral("s"),
                       one ? QStringLiteral("is") : QStringLiteral("are"), below, first, json::firstFew(names(game), 4), fw);
    }
    return text
        + QStringLiteral(" The tables on either side (FW %1 and FW %2) say the same about what the game's own code imports, so the "
                         "same is likely on FW %3; that is an assumption, not a reading.")
              .arg(below, first, fw);
}

QString hereText(const QString& fw, const QString& state, const QStringList& tables, const QList<QJsonObject>& gameHits,
                 qsizetype runtime, bool hasLower, bool hasHigher)
{
    if (state == QLatin1String(kUnknown)) {
        const QString why = !hasLower ? QStringLiteral("it is older than every firmware table")
            : !hasHigher              ? QStringLiteral("it is newer than every firmware table")
                                      : QStringLiteral("it has no table here and the tables on either side differ");
        return QStringLiteral("Your console's firmware (FW %1) is not known for this: %2.").arg(fw, why);
    }
    // imports of a library no firmware has are not about this firmware: said apart
    QStringList libs;
    QList<QJsonObject> game;
    for (const QJsonObject& e : gameHits) {
        if (json::truthy(e.value(QLatin1String("library_in_no_firmware"))))
            libs << json::textOr(e.value(QLatin1String("library")), QStringLiteral("?"));
        else
            game << e;
    }
    libs.sort();
    libs.removeDuplicates();
    QString text;
    if (!libs.isEmpty())
        text = (libs.size() == 1
                    ? QStringLiteral("The library the game folder lacks (%1) is missing on every firmware, yours included. ")
                    : QStringLiteral("The libraries the game folder lacks (%1) are missing on every firmware, yours included. "))
                   .arg(libs.join(QStringLiteral(", ")));
    if (!game.isEmpty()) {
        const bool one = game.size() == 1;
        text += QStringLiteral("On your console's firmware (FW %1) %2 function%3 the game imports %4 missing: %5.")
                    .arg(fw, QString::number(game.size()), one ? QString() : QStringLiteral("s"),
                         one ? QStringLiteral("is") : QStringLiteral("are"), json::firstFew(names(game), 4));
    } else {
        text += QStringLiteral("On your console's firmware (FW %1) every %2function the game's own code imports is there.")
                    .arg(fw, libs.isEmpty() ? QString() : QStringLiteral("other "));
        if (runtime)
            text += QStringLiteral(" (%1 that only Sony's runtime libraries import %2 missing there, which rarely matters.)")
                        .arg(QString::number(runtime), runtime != 1 ? QStringLiteral("are") : QStringLiteral("is"));
    }
    if (state == QLatin1String(kBetween))
        text += QStringLiteral(" (FW %1 has no table of its own: this is assumed from the FW %2 and FW %3 tables, which say the "
                               "same. An assumption, not a reading.)")
                    .arg(fw, tables.value(0), tables.value(1));
    return text;
}

} // namespace

std::optional<std::pair<int, int>> parse(const QString& text)
{
    const auto s = spelling(text);
    if (!s)
        return std::nullopt;
    const int minor = s->minor.value_or(0);
    return std::pair<int, int>{s->major, s->minorText.toUcs4().size() == 1 ? minor * 10 : minor};
}

QString norm(const QString& text)
{
    const auto fw = parse(text);
    return fw ? label(*fw) : QString();
}

ReadFw readFw(const QString& text)
{
    ReadFw r;
    const auto s = spelling(text);
    if (!s)
        return r;
    if (s->minorText.toUcs4().size() == 1 && s->minorText != QLatin1String("0")) {
        const QString a = QStringLiteral("%1.0%2").arg(QString::number(s->major), s->minorText);
        const QString b = QStringLiteral("%1.%2").arg(QString::number(s->major), s->minorText + QLatin1Char('0'));
        r.ambiguous = true;
        r.choices = {a, b};
        r.note = FW_TR("\"%1\" can mean FW %2 or FW %3. Write the firmware with two digits after the point, as the console "
                       "shows it.")
                     .arg(text.trimmed(), a, b);
        return r;
    }
    r.fw = norm(text);
    return r;
}

TableState tableState(const QJsonArray& tables, const QString& fwText)
{
    TableState out;
    out.fw = norm(fwText);
    const auto here = parse(out.fw);
    std::optional<std::pair<int, int>> lower, higher;
    bool any = false;
    for (const QJsonValue& v : tables) {
        const QString s = json::text(v);
        const auto k = key(s);
        if (!k)
            continue;
        any = true;
        if (!here)
            continue;
        out.tabled = out.tabled || s == out.fw;
        if (*k < *here && (!lower || *k > *lower)) {
            lower = k;
            out.lower = s;
        } else if (*k > *here && (!higher || *k < *higher)) {
            higher = k;
            out.higher = s;
        }
    }
    if (!here || !any || out.tabled) {
        out.lower.clear();
        out.higher.clear();
        return out;
    }
    const QString near = lower && higher ? QStringLiteral("The nearest are FW %1 and FW %2").arg(out.lower, out.higher)
        : higher                         ? QStringLiteral("The oldest one is FW %1").arg(out.higher)
                                         : QStringLiteral("The newest one is FW %1").arg(out.lower);
    out.text = QStringLiteral("This program has no firmware table for FW %1. %2: what it says about FW %1 is taken from those, not "
                              "read for that firmware.")
                   .arg(out.fw, near);
    return out;
}

QString proNote(const QString& fw, bool proOption)
{
    const auto v = parse(fw);
    if (!proOption || !v || *v >= kProFrom)
        return {};
    return FW_TR("\"PS5 Pro console\" is ticked, and your console's firmware is set to FW %1 (Backport settings). That option is made for "
                 "a PS5 Pro on FW %2 or later: check which of the two settings is wrong before you build.")
        .arg(norm(fw), label(kProFrom));
}

std::optional<int> highestSdk(const QString& fw)
{
    const auto v = parse(fw);
    if (!v || v->first < kLowestSdk)
        return std::nullopt;
    return std::min(v->first, kHighestSdk);
}

std::optional<bool> loads(int target, const QString& fw)
{
    if (!parse(fw))
        return std::nullopt;
    const auto top = highestSdk(fw);
    return top && std::max(target, kLowestSdk) <= *top;
}

TargetLine targetLine(int target, const QString& fwText)
{
    const QString fw = norm(fwText);
    if (fw.isEmpty())
        return {};
    const auto top = highestSdk(fw);
    if (!top)
        return {false, FW_TR("Your console (FW %1): no build loads below firmware 4.00.").arg(fw)};
    const QString n = QString::number(*top);
    if (loads(target, fw).value_or(false))
        return {true, *top == kLowestSdk ? FW_TR("Your console (FW %1): SDK 4 builds load on it.").arg(fw)
                                         : FW_TR("Your console (FW %1): SDK 4 to %2 builds load on it.").arg(fw, n)};
    return {false, *top > kLowestSdk ? FW_TR("Your console (FW %1) loads SDK %2 or lower only.").arg(fw, n)
                                     : FW_TR("Your console (FW %1) loads SDK %2 only.").arg(fw, n)};
}

QString retryLine(int target, const QString& fw)
{
    const auto top = highestSdk(fw);
    if (!top || !loads(target, fw).value_or(false) || std::max(target, kLowestSdk) >= *top)
        return {};
    return FW_TR("If a game fails on it, try a higher SDK (up to %1).").arg(QString::number(*top));
}

QString startWarning(int target, const QString& fwText, const QList<int>& extraSdks)
{
    const QString fw = norm(fwText);
    if (fw.isEmpty())
        return {};
    QList<int> bad = extraSdks;
    bad << target;
    std::sort(bad.begin(), bad.end());
    bad.erase(std::unique(bad.begin(), bad.end()), bad.end());
    bad.removeIf([&fw](int n) { return loads(n, fw).value_or(false); });
    if (bad.isEmpty())
        return {};
    QString text;
    if (bad.size() == 1) {
        text = FW_TR("A Target SDK %1 build loads on firmware %1.00 and later only. Your console is on FW %2 (Backport settings), so it does "
                     "not load there.")
                   .arg(QString::number(bad.first()), fw);
    } else {
        QStringList sdks;
        for (int n : bad)
            sdks << QStringLiteral("SDK %1").arg(n);
        const QString last = sdks.takeLast();
        text = FW_TR("%1 and %2 builds each need their own firmware or later (an SDK N build loads on FW N.00 and later). Your "
                     "console is on FW %3 (Backport settings), so they do not load there.")
                   .arg(sdks.join(QStringLiteral(", ")), last, fw);
    }
    const auto top = highestSdk(fw);
    return text + QLatin1Char(' ')
        + (top ? FW_TR("The highest Target SDK for your console is %1.").arg(QString::number(*top))
               : FW_TR("No build of this program loads below firmware 4.00."));
}

QJsonObject at(const QJsonObject& rep, const QString& fwText)
{
    const auto here = parse(fwText);
    const QList<Column> cols = columns(json::list(rep.value(QLatin1String("fw_all"))));
    if (!here || cols.isEmpty() || !rep.value(QLatin1String("missing")).isArray())
        return {};
    const QString fw = label(*here);
    QList<QJsonObject> missing;
    for (const QJsonValue& v : rep.value(QLatin1String("missing")).toArray())
        missing << v.toObject();

    QString state = QLatin1String(kUnknown), text;
    QJsonArray tables;
    QList<QJsonObject> game, runtime;
    bool assumed = false, floor = false;
    const auto result = [&] {
        QJsonArray g, r;
        for (const QJsonObject& e : game)
            g << e;
        for (const QJsonObject& e : runtime)
            r << e;
        return QJsonObject{{QStringLiteral("fw"), fw},
                           {QStringLiteral("state"), state},
                           {QStringLiteral("tables"), tables},
                           {QStringLiteral("game"), g},
                           {QStringLiteral("runtime"), r},
                           {QStringLiteral("assumed"), assumed},
                           {QStringLiteral("floor"), floor},
                           {QStringLiteral("tabled"), std::any_of(cols.begin(), cols.end(), [&fw](const Column& c) { return c.value.toString() == fw; })},
                           {QStringLiteral("text"), text}};
    };

    const QJsonValue sdk = rep.value(QLatin1String("target_sdk"));
    const int target = json::truthy(sdk) ? json::integer(sdk, kLowestSdk) : kLowestSdk;
    if (!loads(target, fw).value_or(false)) {
        state = QLatin1String(kBelow);
        text = QStringLiteral("A Target SDK %1 build does not load on your console (FW %2): it needs firmware %3.00 or later.")
                   .arg(QString::number(target), fw, QString::number(std::max(target, kLowestSdk)));
        return result();
    }

    std::optional<Column> same, lower, higher, first; // lower / higher: the neighbours in the report's own order
    for (const Column& c : cols) {
        if (c.key == *here && !same)
            same = c;
        else if (c.key < *here)
            lower = c;
        else if (c.key > *here && !higher)
            higher = c;
    }
    const QJsonValue own = rep.value(QLatin1String("fw")); // the tables the entries hold
    for (const Column& c : json::truthy(own) ? columns(json::list(own)) : cols)
        if (!first || c.key < first->key)
            first = c;
    if (!same && first && lower && *here < first->key) {
        // before the first table the build is checked against: the entries do not hold the table below, so nothing here
        // was compared. Never "the two tables agree".
        floor = true;
        text = floorText(rep, fw, json::text(lower->value), json::text(first->value));
        return result();
    }

    const auto on = [](const QJsonObject& e, const char* list, const Column& c) {
        return json::holds(e.value(QLatin1String(list)), c.value);
    };
    // an entry rebuilt from the engine's text: missing on some firmware of a span, which is not stated
    const auto maybeOn = [&](const Column& c) {
        return std::any_of(missing.begin(), missing.end(), [&](const QJsonObject& e) { return on(e, "fw_maybe", c); });
    };
    bool maybe = false;
    std::optional<Column> table; // the one the entries are read for
    if (same) {
        maybe = maybeOn(*same);
        if (!maybe) {
            state = QLatin1String(kExact);
            tables = {same->value};
            table = same;
        }
    } else if (lower && higher) {
        maybe = maybeOn(*lower) || maybeOn(*higher);
        if (!maybe && std::all_of(missing.begin(), missing.end(), [&](const QJsonObject& e) {
                return on(e, "fw", *lower) == on(e, "fw", *higher);
            })) {
            state = QLatin1String(kBetween);
            tables = {lower->value, higher->value};
            assumed = true;
            table = lower;
        }
    }
    if (maybe) {
        text = QStringLiteral("Your console's firmware (FW %1) is not known for this: the engine's text says how many firmware a "
                              "function is missing on, not which ones.")
                   .arg(fw);
        return result();
    }
    if (table)
        for (const QJsonObject& e : missing)
            if (on(e, "fw", *table))
                (json::isGame(e) ? game : runtime) << e;
    QStringList tableNames;
    for (const QJsonValue& v : std::as_const(tables))
        tableNames << json::text(v);
    text = hereText(fw, state, tableNames, game, runtime.size(), lower.has_value(), higher.has_value());
    // the sentence above is about the executables that were read, and must say so
    if (const qsizetype skipped = json::list(rep.value(QLatin1String("members_skipped"))).size())
        text += (skipped == 1 ? QStringLiteral(" This is about the executables that were checked: %1 was not import-checked, and "
                                               "nothing is known of its imports.")
                              : QStringLiteral(" This is about the executables that were checked: %1 were not import-checked, and "
                                               "nothing is known of their imports."))
                    .arg(skipped);
    return result();
}

std::optional<bool> affected(const QJsonObject& here)
{
    const QString state = here.value(QLatin1String("state")).toString();
    if (state != QLatin1String(kExact) && state != QLatin1String(kBetween))
        return std::nullopt;
    return !here.value(QLatin1String("game")).toArray().isEmpty();
}

QString hintLine(const QJsonObject& rep, const QString& fwText)
{
    const QJsonObject hint = rep.value(QLatin1String("sdk_hint")).toObject();
    const QString fw = norm(fwText);
    const int n = json::integer(hint.value(QLatin1String("sdk")), 0);
    if (fw.isEmpty() || n == 0 || !json::truthy(hint.value(QLatin1String("possible"))))
        return {};
    return (loads(n, fw).value_or(false)
                ? QStringLiteral("Your console (FW %1) can load a Target SDK %2 build.")
                : QStringLiteral("Your console (FW %1) cannot load a Target SDK %2 build, so that is no way round it there."))
        .arg(fw, QString::number(n));
}

} // namespace fw::bp::consolefw
