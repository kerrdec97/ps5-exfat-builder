#include "app/backport/BackportCrash.h"

#include "core/Tr.h"
#include "core/Zip.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <tuple>

namespace fw::bp::crash {

namespace {

constexpr qint64 kMaxLogBytes = 64LL * 1024 * 1024; // a kernel log is a few MB; a bigger text file is not one
constexpr qint64 kMaxRecordBytes = 32LL * 1024 * 1024;
constexpr int kMaxLocalBuilds = 400;
const QString kBlockStart = QStringLiteral("# A user thread receives a fatal signal");
const QString kNotResolved = QStringLiteral("0xa0020101");
const QString kGraphicsFamily = QStringLiteral("0xa0d0"); // the family of the GPU faults (0xa0d0c005, 0xa0d0c006)
const QString kAudioSet3d = QStringLiteral("0x80268001"); // sceAudioOut2Set3DLatency rejecting the mode
constexpr double kAudioBandFrom = 6.00, kAudioBandTo = 9.60; // measured
constexpr quint64 kDefaultPageTable = 0x4000000;          // bytes: what a game gets that asks for no size
constexpr int kMaxEvidence = 3;                          // lines quoted per finding
// Not "nothing failed": a freeze, or a log that ends before the crash, reads the same.
const QString kNothingFound = QStringLiteral("No crash, refused start or known error line of a game was found in this log.");

struct Meaning {
    QString what, todo;
};

// Exception codes seen in console logs of backports and in GitHub reports.
// An unknown code is still named with the console's own name for it.
const QHash<QString, Meaning>& exceptions()
{
    static const QString selfEnded = QStringLiteral("The game asked the console to end it (SYSTEM_ABNORMAL_TERMINATION_REQUEST).");
    static const QString selfEndedTodo =
        QStringLiteral("This is not a missing function: a check inside the game failed. Look at what the log shows just before "
                       "(save data, sign-in, downloads). Offline mode or starting without old save data can help.");
    static const QHash<QString, Meaning> m{
        {kNotResolved,
         {QStringLiteral("The game called a system function that this firmware does not have."),
          QStringLiteral("The details below say which function it is, or which it could be, and how sure that is. Report it with "
                         "the Export logs ZIP: a replacement for it has to be added to the engine.")}},
        {QStringLiteral("0xa0020104"),
         {QStringLiteral("A library the game loads at start-up failed to start."),
          QStringLiteral("Often a bad AMPR or PlayGo library in the game's fakelib folder (GitHub #17, #27). Try Switch AMPR / "
                         "PlayGo with a known-good library.")}},
        {QStringLiteral("0xa0020106"),
         {QStringLiteral("A library could not set up its thread-local storage (PRX_TLS_ALLOC_ERROR)."),
          QStringLiteral("Seen when a game is built with a Target SDK above its own SDK (GitHub #39). Build it again with "
                         "\"Allow a Target SDK above a game's own SDK\" off.")}},
        {QStringLiteral("0xa0020318"), {selfEnded, selfEndedTodo}},
        {QStringLiteral("0xa0020319"), {selfEnded, selfEndedTodo}},
        {QStringLiteral("0xa0d0c005"),
         {QStringLiteral("The graphics processor hit a memory fault (GPU page fault)."),
          QStringLiteral("Usually a graphics library or a PS5 Pro setting that does not match this console. Say which model "
                         "(original, Slim or Pro) when you report it.")}},
        {QStringLiteral("0xa002c501"),
         {QStringLiteral("The console's memory manager stopped the game (AMM fatal error)."),
          QStringLiteral("Often tied to the AMPR library. Try Switch AMPR / PlayGo, and report it with the logs.")}},
        {QStringLiteral("0xa0d0c006"),
         {QStringLiteral("The graphics processor refused a command from the game (GPU_FAULT_BAD_COMMAND_ASYNC)."),
          QStringLiteral("If the console ran a Target SDK 4 (FW 4xx) build and its firmware is 5.00 or later, build the game again "
                         "with a higher Target SDK, up to the console's own SDK (the first number of its firmware: FW 9.60 = SDK 9). "
                         "That fixed this crash in Phantom Blade Zero and Star Wars Galactic Racer. If a higher Target SDK does not "
                         "help, report it with the Export logs ZIP and this log, and say which model (original, Slim or Pro).")}},
    };
    return m;
}

const QHash<QString, Meaning>& signalMeanings()
{
    static const QString report = QStringLiteral("Report it with the Export logs ZIP and the console log; a crash dump helps most.");
    static const QHash<QString, Meaning> m{
        {QStringLiteral("SIGILL"),
         {QStringLiteral("The game ran an instruction the console refused (illegal instruction)."),
          QStringLiteral("If another backport tool replaced a missing function with a trap, the game called it. One report so far "
                         "looks like that (GitHub #30: a dump that was already backported; the bytes at the crash address were not "
                         "checked). This program cannot undo another tool's changes: build from an unmodified dump of the game. "
                         "Otherwise report it with the logs.")}},
        {QStringLiteral("SIGSEGV"), {QStringLiteral("The game read or wrote memory it does not own (segmentation fault)."), report}},
        {QStringLiteral("SIGBUS"), {QStringLiteral("The game hit a bad memory access (bus error)."), report}},
        {QStringLiteral("SIGABRT"),
         {QStringLiteral("The game ended itself (abort): a check in the game or in its C library failed."),
          QStringLiteral("This is not a missing function. The console's reason line and the lines just before the crash say what was "
                         "checked, when they say anything. Report it with the Export logs ZIP and this log.")}},
        {QStringLiteral("SIGFPE"), {QStringLiteral("The game hit an arithmetic error (for example a division by zero)."), report}},
        {QStringLiteral("SIGTRAP"),
         {QStringLiteral("The game ran into a trap instruction: code that stops the game on purpose."),
          QStringLiteral("A check in the game's own code ends this way, and so does a trap written in place of a missing function by "
                         "another backport tool (possible; the log does not show which). Build from an unmodified dump of the game, "
                         "and report it with the logs.")}},
    };
    return m;
}

// Exception code -> the cause as far as it is known and the confidence in it.
// 0xa0020101 is worked out from the build's record.
struct Cause {
    QString cause, confidence;
};
const QHash<QString, Cause>& causes()
{
    static const QString low = QStringLiteral("low"), none = QStringLiteral("none");
    static const QString check = QStringLiteral("Not known: a check inside the game failed, and the log does not say which.");
    static const QHash<QString, Cause> m{
        {QStringLiteral("0xa0020104"),
         {QStringLiteral("Possible: a bad AMPR or PlayGo library in the game's fakelib folder (seen in GitHub #17, #27). The log does "
                         "not name the library."),
          low}},
        {QStringLiteral("0xa0020106"),
         {QStringLiteral("Possible: the game was built with a Target SDK above its own SDK (seen in GitHub #39)."), low}},
        {QStringLiteral("0xa0020318"), {check, none}},
        {QStringLiteral("0xa0020319"), {check, none}},
        {QStringLiteral("0xa0d0c005"),
         {QStringLiteral("Possible: a graphics library or a PS5 Pro setting that does not match this console."), low}},
        {QStringLiteral("0xa002c501"), {QStringLiteral("Possible: the AMPR library."), low}},
        {QStringLiteral("0xa0d0c006"),
         {QStringLiteral("Possible: a Target SDK 4 build on firmware 5.00 or later (seen in Phantom Blade Zero and Star Wars Galactic "
                         "Racer; a higher Target SDK fixed both)."),
          low}},
    };
    return m;
}

// The game's own C library ends the game and says why on a "# reason:" line.
std::optional<Meaning> reasonMeaning(const QString& reason)
{
    static const QRegularExpression heap(QStringLiteral("create the heap|sceLibcHeapSize"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression memory(QStringLiteral("out of memory|cannot allocate"), QRegularExpression::CaseInsensitiveOption);
    if (heap.match(reason).hasMatch())
        return Meaning{QStringLiteral("The game's C library could not create its memory heap (sceLibcHeapSize)."),
                       QStringLiteral("A known problem on lower firmware for some games: report it with the Export logs ZIP and "
                                      "this log.")};
    if (memory.match(reason).hasMatch())
        return Meaning{QStringLiteral("The game ran out of memory."), QStringLiteral("Report it with the Export logs ZIP and this log.")};
    return std::nullopt;
}

QString textOf(const QByteArray& data)
{
    QByteArray b = data;
    b.replace('\0', QByteArray());
    QString s = QString::fromUtf8(b);
    s.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    s.replace(u'\r', u'\n'); // a log with bare carriage returns would be one endless line
    return s;
}

// The first n characters, as Python counts them (a surrogate pair is one).
QString clip(const QString& s, int n)
{
    if (s.size() <= n)
        return s;
    qsizetype i = 0;
    for (; n > 0 && i < s.size(); --n)
        i += s.at(i).isHighSurrogate() && i + 1 < s.size() ? 2 : 1;
    return s.left(i);
}

// text[from:to) without half a surrogate pair at either end (a pattern refuses such a text).
QStringView window(const QString& text, qsizetype from, qsizetype to)
{
    from = std::clamp<qsizetype>(from, 0, text.size());
    to = std::clamp<qsizetype>(to, from, text.size());
    if (from < to && text.at(from).isLowSurrogate())
        ++from;
    if (from < to && text.at(to - 1).isHighSurrogate())
        --to;
    return QStringView(text).sliced(from, to - from);
}

// fn(line, where it starts) for every line, without copying the text.
template <typename Fn>
void forEachLine(const QString& text, Fn&& fn)
{
    const QStringView all(text);
    for (qsizetype at = 0;;) {
        const qsizetype nl = text.indexOf(u'\n', at);
        fn(all.sliced(at, (nl < 0 ? all.size() : nl) - at), at);
        if (nl < 0)
            return;
        at = nl + 1;
    }
}

bool has(QStringView line, QLatin1String s) { return line.contains(s); }
bool hasAnyCase(QStringView line, QLatin1String s) { return line.contains(s, Qt::CaseInsensitive); }

const QRegularExpression& titleRe()
{
    static const QRegularExpression rx(QStringLiteral("(?:createApp|launchApp\\(|titleId = |titleId=)\\s*((?:PPSA|CUSA)[0-9]{5})"));
    return rx;
}

// What a console log can hold about the person and their network, and what a
// report shows in its place. A folder of a computer: the last name stays, the
// folders before it go (a folder's name may hold spaces). Never a path of the
// console: "/app0/Media/Modules/x.prx" is evidence and stays whole.
struct Redaction {
    QRegularExpression rx;
    QString shown;
};
const QList<Redaction>& folderRedactions()
{
    static const QList<Redaction> l{
        {QRegularExpression(QStringLiteral("(?<![A-Za-z])[A-Za-z]:[\\\\/](?:[^\\\\/\"'<>|:*?\\n]+[\\\\/])+")), QStringLiteral("\u2026/")},
        {QRegularExpression(QStringLiteral("(?<![\\w/.])(/(?:home|Users)/)[^/\\s]+"), QRegularExpression::UseUnicodePropertiesOption),
         QStringLiteral("\\1\u2026")},
    };
    return l;
}
const QList<Redaction>& privateRedactions()
{
    static const QList<Redaction> l = [] {
        const auto uni = QRegularExpression::UseUnicodePropertiesOption;
        const QString dots = QStringLiteral("\u2026");
        QList<Redaction> p{
            // the console user
            {QRegularExpression(QStringLiteral("/user/home/[0-9A-Za-z]+")), QStringLiteral("/user/home/\u2026")},
            // an e-mail address
            {QRegularExpression(QStringLiteral("[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(?:\\.[A-Za-z0-9-]+)+")), QStringLiteral("\u2026@\u2026")},
            // a network card
            {QRegularExpression(QStringLiteral("(?<![0-9A-Fa-f:.-])(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:-])")), dots},
            // an IPv4 address
            {QRegularExpression(QStringLiteral("(?<![\\w.])(?:\\d{1,3}\\.){3}\\d{1,3}(?!\\w|\\.\\d)"), uni), dots},
            // an account, by any of the names a log gives it; a name of two words goes whole
            {QRegularExpression(QStringLiteral("\\b((?i:(?:user|account|online|np|psn)[ _-]?(?:id|name)|username|e-?mail))(\\s*[:=]\\s*)"
                                               "\"?[^\\s\",;)\\]]+(?: [A-Z][\\w'-]+)?"),
                                uni),
             QStringLiteral("\\1\\2\u2026")},
            {QRegularExpression(QStringLiteral("\\b(user\\w*)(\\s*[:=]\\s*)\\S+"), uni | QRegularExpression::CaseInsensitiveOption),
             QStringLiteral("\\1\\2\u2026")},
        };
        p += folderRedactions();
        return p;
    }();
    return l;
}

// An IPv6 address is replaced; a time of day ("12:34:56"), the bytes of a hex
// dump and a C++ name ("ace::add") are not one.
QString withoutIp6(const QString& s)
{
    static const QRegularExpression rx(QStringLiteral("(?<![\\w:])(?:[0-9A-Fa-f]{0,4}:){2,7}[0-9A-Fa-f]{0,4}(?![\\w:])"),
                                       QRegularExpression::UseUnicodePropertiesOption);
    if (s.count(u':') < 2)
        return s;
    QString out;
    qsizetype at = 0;
    for (auto it = rx.globalMatch(s); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const QString a = m.captured();
        const bool gap = a.contains(QLatin1String("::"));
        const QStringList groups = a.split(u':');
        const bool dump = !gap && std::all_of(groups.cbegin(), groups.cend(), [](const QString& g) { return g.size() <= 2; });
        const bool digit = std::any_of(a.cbegin(), a.cend(), [](QChar c) { return c.isDigit(); });
        out += QStringView(s).sliced(at, m.capturedStart() - at);
        out += !dump && (gap || a.count(u':') >= 4) && digit ? QStringLiteral("\u2026") : a;
        at = m.capturedEnd();
    }
    return out + s.mid(at);
}

bool looksLikeConsoleLog(const QString& text)
{
    return text.contains(kBlockStart) || text.contains(QLatin1String("<118>")) || text.contains(QLatin1String("[Syscore App]"));
}

QString rightTrimmed(const QString& s)
{
    qsizetype n = s.size();
    while (n > 0 && s.at(n - 1).isSpace())
        --n;
    return s.left(n);
}

// A JSON value as the engine's texts show it ("4.03", "5", "").
QString textValue(const QJsonValue& v)
{
    if (v.isString())
        return v.toString();
    if (v.isDouble())
        return QString::number(v.toDouble());
    if (v.isBool())
        return v.toBool() ? QStringLiteral("True") : QStringLiteral("False");
    return {};
}

std::optional<double> firmwareNumber(const QJsonValue& v)
{
    if (v.isDouble())
        return v.toDouble();
    if (!v.isString())
        return std::nullopt;
    bool ok = false;
    const double d = v.toString().trimmed().toDouble(&ok);
    return ok ? std::optional<double>(d) : std::nullopt;
}

QString baseName(const QString& path)
{
    QString p = path;
    p.replace(u'\\', u'/');
    return p.section(u'/', -1).toLower();
}

bool truthy(const QJsonValue& v)
{
    if (v.isString())
        return !v.toString().isEmpty();
    if (v.isDouble())
        return v.toDouble() != 0;
    if (v.isBool())
        return v.toBool();
    if (v.isArray())
        return !v.toArray().isEmpty();
    if (v.isObject())
        return !v.toObject().isEmpty();
    return false;
}

QString functionName(const QJsonObject& f)
{
    const QString name = f.value(QStringLiteral("name")).toString();
    return name.isEmpty() ? textValue(f.value(QStringLiteral("nid"))) : name;
}

// A log line as evidence: scrubbed, no kernel prefix, not longer than a report line.
QString quote(QStringView line)
{
    static const QRegularExpression prefix(QStringLiteral("^\\s*<[0-9]+>\\s*"));
    return clip(scrub(line.toString().remove(prefix)).trimmed(), 200);
}

// Every finding is made here, so a text from the log cannot get past scrub().
Finding finding(const char* kind, const QString& what, const QString& cause, const QString& confidence, const QStringList& evidence,
                const QStringList& missing, const QString& next, const char* side = "console")
{
    Finding f;
    f.kind = QLatin1String(kind);
    f.side = QLatin1String(side);
    f.what = scrub(what);
    for (const QString& e : evidence)
        if (!e.isEmpty())
            f.evidence << scrub(e);
    f.cause = scrub(cause);
    f.confidence = confidence;
    for (const QString& m : missing)
        if (!m.isEmpty())
            f.missing << m;
    f.next = scrub(next);
    return f;
}

QString functionLine(const QJsonObject& f)
{
    return QStringLiteral("%1 (%2, NID %3)")
        .arg(functionName(f), textValue(f.value(QStringLiteral("library"))), textValue(f.value(QStringLiteral("nid"))));
}

void buildFilesIn(const QString& path, QList<Build>& out)
{
    const QFileInfo fi(path);
    auto add = [&out](const QByteArray& data, const QString& source) {
        QJsonParseError err;
        QByteArray d = data;
        if (d.startsWith("\xEF\xBB\xBF"))
            d.remove(0, 3);
        const QJsonDocument doc = QJsonDocument::fromJson(d, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject())
            return;
        if (auto b = buildFromResult(doc.object(), source))
            out << *b;
    };
    if (fi.suffix().compare(QLatin1String("zip"), Qt::CaseInsensitive) == 0) {
        zip::Reader z;
        if (!z.open(path).ok())
            return;
        QStringList names;
        for (const zip::Entry& e : z.entries())
            if (!e.isDirectory())
                names << e.name;
        names.sort();
        for (const QString& n : names) {
            const QString low = n.toLower();
            if (!low.endsWith(QLatin1String("result.json")) && !low.endsWith(QLatin1String("backport_manifest.json")))
                continue;
            const zip::Entry* e = z.find(n);
            if (!e)
                continue;
            auto data = z.readAll(*e, kMaxRecordBytes);
            if (data.ok())
                add(data.value(), fi.fileName() + u':' + n);
        }
        return;
    }
    QFile f(path);
    if (fi.size() > kMaxRecordBytes || !f.open(QIODevice::ReadOnly))
        return;
    add(f.readAll(), fi.fileName());
}

} // namespace

// ---- reading -------------------------------------------------------------------------------

Result<QList<LogText>> readLogs(const QStringList& paths)
{
    QList<LogText> out;
    for (const QString& path : paths) {
        const QFileInfo fi(path);
        const QString name = fi.fileName();
        if (fi.suffix().compare(QLatin1String("zip"), Qt::CaseInsensitive) == 0) {
            zip::Reader z;
            if (auto st = z.open(path); !st.ok())
                return Error(ErrorCode::CorruptData, FW_TR("%1 cannot be read as a ZIP: %2").arg(name, st.error().message));
            for (const zip::Entry& e : z.entries()) {
                const QString low = e.name.toLower();
                const QString suffix = QFileInfo(low).suffix();
                if (e.isDirectory() || e.encrypted || (suffix != u"txt" && suffix != u"log" && suffix != u"klog")
                    || e.uncompressedSize > quint64(kMaxLogBytes))
                    continue;
                // This program's own logs (an Export logs ZIP), the Log Sender's tool messages.
                if (low.startsWith(QLatin1String("logs/")) || low.endsWith(QLatin1String("tool_log.txt")))
                    continue;
                auto data = z.readAll(e, kMaxLogBytes);
                if (!data.ok())
                    return Error(ErrorCode::CorruptData, FW_TR("%1 cannot be read as a ZIP: %2").arg(name, data.error().message));
                const QString text = textOf(data.value());
                if (looksLikeConsoleLog(text))
                    out << LogText{name + u':' + e.name, text};
            }
            continue;
        }
        if (fi.size() > kMaxLogBytes)
            return Error(ErrorCode::InvalidArgument, FW_TR("%1 is too big to be a console log").arg(name));
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            return Error(ErrorCode::IoError, FW_TR("%1 cannot be read: %2").arg(name, f.errorString()));
        out << LogText{name, textOf(f.readAll())};
    }
    return out;
}

std::optional<Build> buildFromResult(const QJsonObject& res, const QString& source)
{
    const QJsonObject engine = res.value(QStringLiteral("engine")).toObject();
    const QJsonValue mf = engine.value(QStringLiteral("missing_functions")); // Undefined when the key is not there
    const QJsonValue check = engine.value(QStringLiteral("import_check"));
    bool checked = mf.isArray();
    QJsonArray functions = mf.toArray();
    if (check.toString() == u"NOT_CHECKED" || mf.isNull()) {
        checked = false;
        functions = {};
    } else if (!checked) {
        return std::nullopt;
    } else if (functions.isEmpty() && engine.value(QStringLiteral("title_recipe")).toBool() && !check.isObject()) {
        checked = false; // a title recipe's build without an import report
    }
    const QJsonObject opts = res.value(QStringLiteral("options")).toObject();
    // A backport result names the game under "source"; a manifest at its top.
    const QJsonObject game = res.value(QStringLiteral("source")).isObject() ? res.value(QStringLiteral("source")).toObject() : res;
    Build b;
    b.source = source;
    b.titleId = textValue(game.value(QStringLiteral("title_id")));
    b.title = textValue(game.value(QStringLiteral("title")));
    b.version = textValue(game.value(QStringLiteral("version")));
    b.targetSdk = opts.value(QStringLiteral("target_sdk")).toInt();
    b.importChecked = checked;
    for (const QJsonValue& v : std::as_const(functions))
        if (v.isObject())
            b.missing.append(v);
    b.zip = res.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
    b.created = textValue(res.value(QStringLiteral("created_at")));
    return b;
}

QList<Build> readBuilds(const QStringList& paths)
{
    QList<Build> out;
    for (const QString& p : paths)
        buildFilesIn(p, out);
    return out;
}

QList<Build> localBuilds(const QString& runsDir, const QString& titleId)
{
    QFileInfoList files;
    for (const QFileInfo& d : QDir(runsDir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QFileInfo r(QDir(d.absoluteFilePath()).filePath(QStringLiteral("result.json")));
        if (r.isFile())
            files << r;
    }
    std::stable_sort(files.begin(), files.end(), [](const QFileInfo& a, const QFileInfo& b) { return a.lastModified() < b.lastModified(); });
    if (files.size() > kMaxLocalBuilds)
        files = files.mid(files.size() - kMaxLocalBuilds);
    QStringList paths;
    for (const QFileInfo& f : files)
        paths << f.absoluteFilePath();
    QList<Build> out;
    for (const Build& b : readBuilds(paths))
        if (titleId.isEmpty() || b.titleId.compare(titleId, Qt::CaseInsensitive) == 0)
            out << b;
    return out;
}

std::optional<Build> pickBuild(const QList<Build>& builds, const QString& titleId, const QString& sdkFw)
{
    QList<Build> mine;
    for (const Build& b : builds)
        if (titleId.isEmpty() || b.titleId.compare(titleId, Qt::CaseInsensitive) == 0)
            mine << b;
    if (mine.isEmpty())
        return std::nullopt;
    if (!sdkFw.isEmpty()) {
        const QString major = sdkFw.section(u'.', 0, 0);
        for (qsizetype i = mine.size() - 1; i >= 0; --i)
            if (QString::number(mine[i].targetSdk > 0 ? mine[i].targetSdk : 4) == major)
                return mine[i];
    }
    return mine.last();
}

// ---- the console log -----------------------------------------------------------------------

QList<FatalBlock> fatalBlocks(const QString& text)
{
    static const QRegularExpression field(QStringLiteral("^# ([A-Za-z][A-Za-z ]{1,20}?):\\s*(.*)$"));
    static const QRegularExpression exc(QStringLiteral("(0x[0-9a-fA-F]+)\\s*\\(([A-Z0-9_]+)\\)"));
    static const QRegularExpression sig(QStringLiteral("(\\d+)\\s*\\((\\w+)\\)"));
    static const QRegularExpression addr(QStringLiteral("^# ([0-9a-fA-F]{8,16})\\s*$"));
    static const QRegularExpression mod(QStringLiteral("^# (/\\S+)\\s*$"));
    static const QRegularExpression range(QStringLiteral("^#\\s+xotext:\\s*([0-9a-fA-F]+):([0-9a-fA-F]+)"));
    static const QRegularExpression rip(QStringLiteral("\\brip\\s*:\\s*([0-9a-fA-F]{16})"));
    static const QRegularExpression lib(QStringLiteral("\\[(libSce\\w+)\\][^\\n]{0,140}"));
    struct Pending {
        FatalBlock b;
        QList<std::pair<QString, std::optional<std::pair<quint64, quint64>>>> modules;
    };
    QList<Pending> blocks;
    QString section;
    QString lastLib;   // what the game was doing before a block
    QString lastTitle; // the last game the console started
    forEachLine(text, [&](QStringView line, qsizetype) {
        if (blocks.isEmpty() || !line.startsWith(u'#')) {
            if (has(line, QLatin1String("[libSce")))
                if (const auto m = lib.matchView(line); m.hasMatch())
                    lastLib = m.captured();
            if (has(line, QLatin1String("PPSA")) || has(line, QLatin1String("CUSA")))
                if (const auto m = titleRe().matchView(line); m.hasMatch())
                    lastTitle = m.captured(1);
        }
        if (line.startsWith(kBlockStart)) {
            blocks.append(Pending{});
            blocks.last().b.before = scrub(lastLib).trimmed();
            blocks.last().b.titleId = lastTitle;
            section.clear();
            return;
        }
        if (blocks.isEmpty())
            return;
        Pending& cur = blocks.last();
        if (has(line, QLatin1String("Failed get module info")))
            cur.b.moduleInfoFailed = true;
        if (!line.startsWith(u'#'))
            return;
        const QString s = rightTrimmed(line.toString());
        if (const auto f = field.match(s); f.hasMatch()) {
            const QString key = f.captured(1).trimmed().toLower();
            const QString val = f.captured(2).trimmed();
            if (key == u"exception") {
                cur.b.hasException = true;
                if (const auto m = exc.match(val); m.hasMatch()) {
                    cur.b.excCode = m.captured(1).toLower();
                    cur.b.excName = m.captured(2);
                } else {
                    cur.b.excCode = clip(scrub(val), 80);
                    cur.b.excName.clear();
                }
            } else if (key == u"signal") {
                const auto m = sig.match(val);
                cur.b.hasSignal = m.hasMatch();
                cur.b.signal = m.hasMatch() ? m.captured(1).toInt() : 0;
                cur.b.signalName = m.hasMatch() ? m.captured(2) : QString();
            } else if (key == u"reason") {
                cur.b.reason = clip(scrub(val), 300);
            } else if (key == u"thread name") {
                cur.b.thread = clip(scrub(val), 120);
            } else if (key == u"thread id") {
                cur.b.threadId = val;
            } else if (key == u"proc id") {
                cur.b.pid = val;
            } else if (key == u"proc name") {
                cur.b.proc = clip(scrub(val), 120);
            } else if (key == u"backtrace" || key == u"dynamic libraries" || key == u"registers") {
                section = key;
                return;
            }
        }
        if (section == u"registers") {
            for (auto it = rip.globalMatch(s); it.hasNext();)
                cur.b.rip = it.next().captured(1).toULongLong(nullptr, 16);
        } else if (section == u"backtrace") {
            if (const auto a = addr.match(s); a.hasMatch()) {
                bool ok = false;
                const quint64 v = a.captured(1).toULongLong(&ok, 16);
                if (ok && v)
                    cur.b.backtrace << v;
            }
        } else if (section == u"dynamic libraries") {
            if (const auto m = mod.match(s); m.hasMatch()) {
                cur.modules.append({m.captured(1), std::nullopt});
                return;
            }
            if (const auto r = range.match(s); r.hasMatch() && !cur.modules.isEmpty() && !cur.modules.last().second) {
                bool ok1 = false, ok2 = false;
                const quint64 a = r.captured(1).toULongLong(&ok1, 16), e = r.captured(2).toULongLong(&ok2, 16);
                if (ok1 && ok2)
                    cur.modules.last().second = std::pair{a, e};
            }
        }
    });
    QList<FatalBlock> out;
    for (Pending& p : blocks) {
        for (const auto& [path, r] : p.modules)
            if (r)
                p.b.modules << Module{path, r->first, r->second};
        out << p.b;
    }
    return out;
}

bool isGameBlock(const FatalBlock& b)
{
    if (b.proc == u"eboot.bin")
        return true;
    return std::any_of(b.modules.cbegin(), b.modules.cend(), [](const Module& m) { return m.path.startsWith(QLatin1String("/app0/")); });
}

std::optional<FatalBlock> mainBlock(const QList<FatalBlock>& blocks)
{
    std::optional<FatalBlock> first;
    for (const FatalBlock& b : blocks) {
        if (!isGameBlock(b))
            continue;
        if (b.hasException && exceptions().contains(b.excCode))
            return b;
        if (!first)
            first = b;
    }
    return first;
}

CrashTitle crashTitle(const std::optional<FatalBlock>& block, const QStringList& titles)
{
    if (titles.size() == 1)
        return {titles.first(), QStringLiteral("only")};
    if (block && !block->titleId.isEmpty())
        return {block->titleId, QStringLiteral("before")};
    return {};
}

QList<Frame> gameFrames(const FatalBlock& b, int limit)
{
    QList<Frame> out;
    for (int i = 0; i < b.backtrace.size() && i < limit; ++i) {
        const quint64 a = b.backtrace[i];
        const auto in = std::find_if(b.modules.cbegin(), b.modules.cend(), [a](const Module& m) { return m.start <= a && a < m.end; });
        if (in == b.modules.cend() || !in->path.startsWith(QLatin1String("/app0/")))
            continue;
        // The module's first range, as the console lists it.
        const auto first = std::find_if(b.modules.cbegin(), b.modules.cend(), [&](const Module& m) { return m.path == in->path; });
        out << Frame{a, in->path, in->path.mid(6), a - first->start};
    }
    return out;
}

QStringList titles(const QString& text)
{
    QStringList out;
    for (auto it = titleRe().globalMatch(text); it.hasNext();) {
        const QString t = it.next().captured(1);
        if (!out.contains(t))
            out << t;
    }
    return out;
}

QStringList titleSdks(const QString& text)
{
    // The console's own spelling ("vesion").
    static const QRegularExpression rx(QStringLiteral("SDK vesion: PS4:([0-9a-f]{8}) PPR:([0-9a-f]{8})"));
    QSet<QString> seen;
    for (auto it = rx.globalMatch(text); it.hasNext();)
        seen.insert(it.next().captured(2));
    QStringList out(seen.cbegin(), seen.cend());
    out.sort();
    return out;
}

QString sdkWordFirmware(const QString& word)
{
    QString w = word.toLower();
    if (w.startsWith(QLatin1String("0x")))
        w = w.mid(2);
    static const QRegularExpression rx(QStringLiteral("^[0-9]{4}[0-9a-f]{4}$"));
    if (!rx.match(w).hasMatch())
        return {};
    return QStringLiteral("%1.%2").arg(w.left(2).toInt()).arg(w.mid(2, 2));
}

QString scrub(const QString& text)
{
    QString s = text;
    for (const Redaction& r : privateRedactions())
        s.replace(r.rx, r.shown);
    return withoutIp6(s);
}

QString noFolders(const QString& text)
{
    QString s = text;
    for (const Redaction& r : folderRedactions())
        s.replace(r.rx, r.shown);
    return s;
}

// ---- stops without a fatal-signal block ----------------------------------------------------

QList<LaunchFailure> launchFailures(const QString& text)
{
    // "<77> EXEC /app0/eboot.bin ..." and, within the next 60 lines (other
    // processes' lines come between), "<77> EXECFAIL error=22": the process
    // number ties them together. Read line by line: one pattern over the whole
    // text would search it again from every start of a game.
    static const QRegularExpression start(QStringLiteral("^[ \\t]*<([0-9]+)> EXEC /app0/eboot\\.bin "));
    static const QRegularExpression fail(QStringLiteral("^[ \\t]*<([0-9]+)> EXECFAIL (?:error=([0-9]+))?"));
    static const QRegularExpression small(
        QStringLiteral("the specified (GPU|CPU) page table size (0x[0-9a-fA-F]+) is smaller than the default size"));
    struct Event {
        bool isStart = false, refused = false;
        qsizetype line = 0, from = 0, matchEnd = 0, lineEnd = 0;
        QString pid, error;
    };
    QList<LaunchFailure> out;
    if (!text.contains(QLatin1String("EXECFAIL")))
        return out;
    QList<Event> events;
    qsizetype number = 0;
    forEachLine(text, [&](QStringView line, qsizetype at) {
        ++number;
        if (!has(line, QLatin1String("> EXEC")))
            return;
        if (const auto m = start.matchView(line); m.hasMatch())
            events << Event{true, false, number, at, at + m.capturedEnd(), at + line.size(), m.captured(1), {}};
        else if (const auto f = fail.matchView(line); f.hasMatch())
            events << Event{false, false, number, at, at + f.capturedEnd(), at + line.size(), f.captured(1), f.captured(2)};
    });
    QList<std::pair<qsizetype, qsizetype>> refusals; // (index of the start, index of its refusal)
    qsizetype done = 0;                               // a refusal ends the search for the starts before it
    for (qsizetype i = 0; i < events.size(); ++i) {
        if (!events[i].isStart || events[i].from < done)
            continue;
        for (qsizetype j = i + 1; j < events.size() && events[j].line - events[i].line <= 61; ++j)
            if (!events[j].isStart && !events[j].error.isEmpty() && events[j].pid == events[i].pid) {
                refusals.append({i, j});
                events[i].refused = true;
                done = events[j].matchEnd;
                break;
            }
    }
    for (const auto& [i, j] : std::as_const(refusals)) {
        const Event& s = events[i];
        // The complaint is looked for after the start or refusal before this
        // one, so one of an earlier start is never pinned on a later one.
        qsizetype from = std::max<qsizetype>(s.from - 3000, 0);
        for (const Event& e : std::as_const(events)) {
            const qsizetype end = e.isStart ? e.from : e.lineEnd;
            if (end < s.from)
                from = std::max(from, end);
        }
        LaunchFailure f;
        f.error = events[j].error.toLongLong();
        const QString before = window(text, from, s.from).toString();
        for (auto it = small.globalMatch(before); it.hasNext();) {
            const auto m = it.next();
            f.pageTable = m.captured(1);
            f.pageTableSize = m.captured(2);
        }
        const qsizetype end = events[j].matchEnd;
        f.startedLater = std::any_of(events.cbegin(), events.cend(), [end](const Event& e) { return e.isStart && !e.refused && e.from >= end; });
        out << f;
    }
    return out;
}

QList<KernelStop> kernelStops(const QString& text)
{
    static const QRegularExpression stop(QStringLiteral("\\[A53MM\\] assertion failed\\(([^)\\n]*)\\)\\s*:\\s*([^\\n]+)"));
    static const QRegularExpression state(QStringLiteral("State\\s*:\\s*(A53MM_STATE_\\w+)"));
    static const QRegularExpression suspend(QStringLiteral("Suspend App : 0x[0-9a-fA-F]+ ((?:PPSA|CUSA)[0-9]{5})"));
    static const QRegularExpression hook(QStringLiteral("\\[(?:ppr|fpkg)-resume\\]"));
    QList<KernelStop> out;
    if (!text.contains(QLatin1String("[A53MM] assertion failed(")))
        return out;
    const auto firstHook = hook.match(text);
    for (auto it = stop.globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        KernelStop k;
        k.where = m.captured(1).replace(u'\\', u'/').section(u'/', -1);
        k.check = clip(scrub(m.captured(2).trimmed()), 120);
        if (const auto st = state.matchView(window(text, m.capturedEnd(), m.capturedEnd() + 12000)); st.hasMatch())
            k.state = st.captured(1);
        const QString before = window(text, m.capturedStart() - 4000, m.capturedStart()).toString();
        for (auto s = suspend.globalMatch(before); s.hasNext();)
            k.suspending = s.next().captured(1);
        k.resumeHooks = firstHook.hasMatch() && firstHook.capturedEnd() <= m.capturedStart();
        out << k;
    }
    return out;
}

QPair<QString, QString> launchText(const LaunchFailure& f)
{
    const QString asks = QStringLiteral("The console refused to start the game (EXECFAIL error=%1): the game asks for a %2 page table of "
                                        "%3 bytes, and this firmware accepts nothing below its default size.")
                             .arg(QString::number(f.error), f.pageTable, f.pageTableSize);
    if (f.pageTable == u"GPU") {
        bool ok = false;
        const quint64 asked = f.pageTableSize.toULongLong(&ok, 16);
        if (!ok || asked >= kDefaultPageTable) // not a size the engine takes out: building again changes nothing
            return {asks, QStringLiteral("That size is not below 64 MiB, the size this program expected the console to accept, so this "
                                         "program does not change it. Report it with this log (GitHub #43): it shows what this "
                                         "firmware's default is.")};
        return {asks, QStringLiteral("The setting is in the game's sce_sys/param.json (\"kernel\" > \"gpuPageTableSize\"). From engine "
                                     "0.3.5-test9 a Target SDK 4 build leaves that size out, so the console uses its default: build the "
                                     "game again and copy the build's sce_sys/param.json to the console with the other files. If the "
                                     "game was already added on the console, remove it there and add it again, so the console reads the "
                                     "new param.json. If the log still shows this refusal after that, the console is reading the old "
                                     "file. (GitHub #43: one user's game started on FW 4.03 after this.)")};
    }
    if (!f.pageTable.isEmpty())
        return {asks, QStringLiteral("The setting is in the game's sce_sys/param.json (\"kernel\"). This program does not change that "
                                     "value: report it with the Export logs ZIP and this log.")};
    return {QStringLiteral("The console refused to start the game's eboot.bin (EXECFAIL error=%1). The game's own code never ran, so there "
                           "is no crash dump.")
                .arg(f.error),
            QStringLiteral("Check that every file of the build is on the console, then report it with the Export logs ZIP and this log.")};
}

QPair<QString, QString> kernelText(const KernelStop& k)
{
    QString when;
    if (k.state == u"A53MM_STATE_PROC_SUSPEND" || !k.suspending.isEmpty())
        when = QStringLiteral(" while %1 was being suspended (closing a game suspends it first)")
                   .arg(k.suspending.isEmpty() ? QStringLiteral("the game") : k.suspending);
    const QString hooks = k.resumeHooks
        ? QStringLiteral(" This log's kstuff build hooks suspend and resume (its [ppr-resume] lines); the one clean close seen on FW 6.02 "
                         "was with a kstuff that prints none. That is not proof of a cause, but a test with the regular kstuff release "
                         "is worth making.")
        : QString();
    return {QStringLiteral("The console's kernel stopped itself%1: memory-manager assertion %2 (%3). The console restarts after this. It is "
                           "not a crash of the game's code.")
                .arg(when, k.check, k.where),
            QStringLiteral("Seen once so far: Planet Zoo 2 on FW 6.02 when the game is closed (GitHub #37); the cause is not known.%1 Report "
                           "it with this log, and say how the game was closed and which kstuff and loader versions were running.")
                .arg(hooks)};
}

// ---- lines that name a failure --------------------------------------------------------------

QString sureText(const QString& confidence)
{
    static const QHash<QString, QString> m{
        {QStringLiteral("high"), QStringLiteral("high")},
        {QStringLiteral("medium"), QStringLiteral("medium")},
        {QStringLiteral("low"), QStringLiteral("low (a possibility, not a finding)")},
        {QStringLiteral("none"), QStringLiteral("the cause is not known from this log")},
    };
    return m.value(confidence);
}

QList<Finding> logFindings(const QString& text, const QString& firmware, const std::optional<FatalBlock>& block)
{
    static const QRegularExpression rtld46(
        QStringLiteral("\\brtld\\b[^\\n]{0,200}?\\berror\\D{0,3}46\\b|\\berror\\D{0,3}46\\b[^\\n]{0,200}?\\brtld\\b"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression noFile(
        QStringLiteral("cannot open|can't open|could not open|failed to open|no such file|\\bENOENT\\b|0x80020002"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression app0Path(QStringLiteral("/app0/[^\\s\"'<>|,;)\\]]+"));
    static const QRegularExpression saveError(QStringLiteral("0x809[fF][0-9a-fA-F]{4}"));
    static const QRegularExpression audioWord(QStringLiteral("audio|set3d|wwise|sound"), QRegularExpression::CaseInsensitiveOption);
    static const QStringList librarySuffixes{QStringLiteral(".prx"), QStringLiteral(".sprx"), QStringLiteral(".bin"),
                                             QStringLiteral(".elf"), QStringLiteral(".self")};
    const QLatin1String savePrefix("0x809f"), audioCode("0x80268001"), rtldWord("rtld"), app0("/app0/");
    const bool maySave = text.contains(savePrefix, Qt::CaseInsensitive), mayAudio = text.contains(audioCode, Qt::CaseInsensitive),
               mayRtld = text.contains(rtldWord, Qt::CaseInsensitive), mayFile = text.contains(app0);
    QStringList save, audio, rtld, files;
    if (maySave || mayAudio || mayRtld || mayFile)
        forEachLine(text, [&](QStringView line, qsizetype) {
            if (line.startsWith(u'#'))
                return;
            if (maySave && hasAnyCase(line, savePrefix) && hasAnyCase(line, QLatin1String("savedata")))
                save << line.toString();
            if (mayAudio && hasAnyCase(line, audioCode))
                audio << line.toString();
            if (mayRtld && hasAnyCase(line, rtldWord) && has(line, QLatin1String("46")) && rtld46.matchView(line).hasMatch())
                rtld << line.toString();
            if (mayFile && has(line, app0) && noFile.matchView(line).hasMatch())
                files << line.toString();
        });
    const auto quoted = [](const QStringList& lines) {
        QStringList q;
        for (qsizetype i = 0; i < lines.size() && i < kMaxEvidence; ++i)
            q << quote(lines[i]);
        return q;
    };
    const QString medium = QStringLiteral("medium"), low = QStringLiteral("low"); // nothing here is surer than medium
    QList<Finding> out;
    if (!rtld.isEmpty())
        out << finding("missing-file", QStringLiteral("The console's loader refused a library (rtld error 46)."),
                       QStringLiteral("Possible: a library that is a plain (decoded) file and not a signed one, for example a file in the "
                                      "game's fakelib folder that was replaced by hand. The console does not load those."),
                       low, quoted(rtld),
                       {QStringLiteral("which library it was, unless the line above names it"),
                        QStringLiteral("whether the game stopped because of it")},
                       QStringLiteral("Build the game again and copy every file of the build to the console, the fakelib folder too; do not "
                                      "replace its libraries with other copies. Report it with the Export logs ZIP and this log."));
    if (!files.isEmpty()) {
        QStringList paths, libs;
        for (const QString& line : std::as_const(files))
            for (auto it = app0Path.globalMatch(line); it.hasNext();) {
                QString p = it.next().captured();
                while (p.endsWith(u':') || p.endsWith(u'.'))
                    p.chop(1);
                if (!paths.contains(p))
                    paths << p;
            }
        for (const QString& p : std::as_const(paths))
            if (std::any_of(librarySuffixes.cbegin(), librarySuffixes.cend(), [&p](const QString& x) { return p.endsWith(x, Qt::CaseInsensitive); }))
                libs << p;
        const QStringList& shown = libs.isEmpty() ? paths : libs;
        const QString named = shown.mid(0, kMaxEvidence).join(QStringLiteral(", "))
            + (shown.size() > kMaxEvidence ? QStringLiteral(" \u2026") : QString());
        out << finding("missing-file",
                       !libs.isEmpty()        ? QStringLiteral("A library of the game could not be opened: %1.").arg(named)
                           : !paths.isEmpty() ? QStringLiteral("A file of the game could not be opened: %1.").arg(named)
                                              : QStringLiteral("A file of the game could not be opened."),
                       !libs.isEmpty() ? QStringLiteral("Likely: the file is not on the console, or not where the game looks for it.")
                                       : QStringLiteral("Possible: the file is not on the console. Games also look for files they can do "
                                                        "without, so this alone is not a failure."),
                       libs.isEmpty() ? low : medium, quoted(files), {QStringLiteral("whether the game stopped because of it")},
                       QStringLiteral("Check that the file is in the game's folder on the console; if it is not, copy every file of the "
                                      "build again."));
    }
    if (!save.isEmpty()) {
        const QString noSave = QStringLiteral("0x809f0008");
        QStringList codes, said;
        for (const QString& line : std::as_const(save))
            for (auto it = saveError.globalMatch(line); it.hasNext();)
                if (const QString c = it.next().captured().toLower(); !codes.contains(c))
                    codes << c;
        for (const QString& c : codes.mid(0, 4))
            said << (c == noSave ? c + QStringLiteral(" (no save data was found)") : c);
        const bool ended = block && block->hasException && (block->excCode == u"0xa0020318" || block->excCode == u"0xa0020319")
            && block->before.contains(QLatin1String("savedata"), Qt::CaseInsensitive) && saveError.match(block->before).hasMatch();
        QString cause, confidence;
        if (ended) {
            cause = QStringLiteral("Likely: the game ended itself right after this save-data error (it is the last library message before "
                                   "the game stopped).");
            confidence = medium;
        } else if (codes == QStringList{noSave}) { // kept in `explanations`; nothing the verdict or a hint is made of
            cause = QStringLiteral("0x809F0008 means that no save data was found. That is normal on a first start and is not by itself a "
                                   "failure.");
            confidence = QStringLiteral("none");
        } else {
            cause = QStringLiteral("Possible: a save-data call failed. The log does not show that the game stopped because of it.");
            confidence = low;
        }
        out << finding("save", QStringLiteral("Save data: the console's save-data library reported an error (%1).").arg(said.join(QStringLiteral(", "))),
                       cause, confidence, quoted(save),
                       {QStringLiteral("whether a save of this game was on the console"),
                        ended ? QString() : QStringLiteral("a stop of the game tied to this error")},
                       QStringLiteral("Say in the report whether the game had save data from before and whether saving fails in the game. One "
                                      "start without old save data shows whether the save is the problem."));
    }
    if (!audio.isEmpty()) {
        const bool worded = std::any_of(audio.cbegin(), audio.cend(), [](const QString& l) { return audioWord.match(l).hasMatch(); });
        const auto fw = firmwareNumber(QJsonValue(firmware));
        const bool inBand = !fw || (*fw >= kAudioBandFrom && *fw <= kAudioBandTo);
        out << finding("audio", QStringLiteral("Audio: a call was rejected with %1.").arg(kAudioSet3d),
                       QStringLiteral("Possible: sceAudioOut2Set3DLatency. On FW 6.00 to 9.60 the console has that function but rejects the "
                                      "mode newer games ask for with this error (measured: no such function on FW 4.03 to 5.50, rejected on "
                                      "FW 6.00 to 9.60, accepted from FW 10.01). A game that gives up on its audio output after it runs "
                                      "without sound.")
                           + (inBand ? QString() : QStringLiteral(" This console is on FW %1, outside that band.").arg(firmware)),
                       worded && inBand ? medium : low, quoted(audio),
                       {worded ? QString() : QStringLiteral("the call that returned it (the line does not name an audio function)"),
                        fw ? QString() : QStringLiteral("the console's firmware")},
                       QStringLiteral("Say in the report whether the game has sound, and on which firmware. Report it with the Export logs "
                                      "ZIP and this log."));
    }
    return out;
}

// ---- the explanation -----------------------------------------------------------------------

std::optional<bool> missingOn(const QJsonObject& f, const QString& firmware)
{
    bool ok = false;
    const double fw = firmware.trimmed().toDouble(&ok);
    if (!ok)
        return std::nullopt;
    if (truthy(f.value(QStringLiteral("unknown_from")))) {
        const auto lo = firmwareNumber(f.value(QStringLiteral("unknown_from")));
        const auto hi = firmwareNumber(f.value(QStringLiteral("unknown_until")));
        if (lo && fw >= *lo && (!hi || fw < *hi))
            return std::nullopt;
    }
    const auto lo = firmwareNumber(f.value(QStringLiteral("missing_from")));
    const auto hi = firmwareNumber(f.value(QStringLiteral("missing_to")));
    if (!lo || !hi)
        return std::nullopt;
    for (const QJsonValue& v : f.value(QStringLiteral("missing_fw")).toArray())
        if (firmwareNumber(v) == std::optional<double>(fw))
            return true;
    const bool within = *lo <= fw && fw <= *hi;
    // The record knows the first and last firmware and that some between have it.
    if (truthy(f.value(QStringLiteral("range_has_gaps"))) && within && fw != *lo && fw != *hi)
        return std::nullopt;
    return within;
}

QList<Candidate> candidates(const QJsonArray& missing, const QString& firmware, const QStringList& crashModules, const QJsonArray& named)
{
    QSet<QString> modules;
    for (const QString& m : crashModules)
        modules.insert(baseName(m));
    QSet<QString> namedNids;
    for (const QJsonValue& n : named)
        if (const QString nid = textValue(n.toObject().value(QStringLiteral("nid"))); !nid.isEmpty())
            namedNids.insert(nid);
    QList<Candidate> out;
    for (const QJsonValue& v : missing) {
        const QJsonObject f = v.toObject();
        const std::optional<bool> on = missingOn(f, firmware);
        if (on == std::optional<bool>(false))
            continue; // that firmware has it
        QSet<QString> usedBy;
        for (const QJsonValue& u : f.value(QStringLiteral("used_by")).toArray())
            usedBy.insert(baseName(u.toString()));
        Candidate c{f, 0, {}};
        const QString nid = textValue(f.value(QStringLiteral("nid")));
        if (!nid.isEmpty() && namedNids.contains(nid)) {
            c.score += 100;
            c.why << QStringLiteral("the game's call stack calls it");
        }
        if (on == std::optional<bool>(true)) {
            c.score += 10;
            c.why << QStringLiteral("missing on FW %1").arg(firmware);
        } else if (!firmware.isEmpty()) {
            c.why << QStringLiteral("not known whether FW %1 has it").arg(firmware);
        }
        QStringList both;
        for (const QString& m : modules)
            if (usedBy.contains(m))
                both << m;
        if (!both.isEmpty()) {
            both.sort();
            c.score += 5;
            c.why << QStringLiteral("imported by ") + both.join(QStringLiteral(", "));
        }
        if (f.value(QStringLiteral("kind")).toString() == u"LIBC_SYNC_GAP")
            c.why << QStringLiteral("used by the game's own C library");
        out << c;
    }
    std::stable_sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score)
            return a.score > b.score;
        const QString la = textValue(a.function.value(QStringLiteral("library"))), lb = textValue(b.function.value(QStringLiteral("library")));
        if (la != lb)
            return la < lb;
        return functionName(a.function) < functionName(b.function);
    });
    return out;
}

namespace {

// Two payloads that both mount a fakelib: ShadowMountPlus, and a line of
// BackPork's own. A ShadowMountPlus line that only names BackPork ("backpork
// integration: off") is not the BackPork payload running.
bool bothPayloads(const QString& text)
{
    const QLatin1String smp("shadowmount"), pork("backpork");
    if (!text.contains(smp, Qt::CaseInsensitive) || !text.contains(pork, Qt::CaseInsensitive))
        return false;
    bool other = false;
    forEachLine(text, [&](QStringView line, qsizetype) {
        other = other || (hasAnyCase(line, pork) && !hasAnyCase(line, smp));
    });
    return other;
}

// The graphics library the crash address is in ("" when it is in none, or the
// console named no modules).
QString graphicsModule(const FatalBlock& b)
{
    static const QRegularExpression rx(QStringLiteral("libSce(?:AgcDriver|Agc|VideoOut|Psml|GnmDriver|Gnm)\\.s?prx$"),
                                       QRegularExpression::CaseInsensitiveOption);
    const quint64 at = b.rip ? b.rip : b.backtrace.value(0);
    if (!at)
        return {};
    const auto in = std::find_if(b.modules.cbegin(), b.modules.cend(), [at](const Module& m) { return m.start <= at && at < m.end; });
    if (in == b.modules.cend() || !rx.match(in->path).hasMatch())
        return {};
    const QString name = in->path.section(u'/', -1);
    return in->path.startsWith(QLatin1String("/app0/")) ? QStringLiteral("the build's own %1 (fakelib)").arg(name)
                                                        : QStringLiteral("the console's %1").arg(name);
}

// The cause of a missing-function crash from the ranked candidates. Nothing is
// "likely" without evidence: a candidate with score 0 has nothing in the log
// or the record pointing to it.
Cause importCause(const QList<Candidate>& cands, const std::optional<Build>& build, bool bound)
{
    const QString high = QStringLiteral("high"), medium = QStringLiteral("medium"), low = QStringLiteral("low"), none = QStringLiteral("none");
    if (!build)
        return {QStringLiteral("Not known: no build record of this game, so the function cannot be named."), none};
    if (cands.isEmpty())
        return {build->importChecked
                    ? QStringLiteral("Not known: the build's record lists no function missing on this firmware without a replacement.")
                    : QStringLiteral("Not known: this build was not import-checked, so its record cannot say which function it is."),
                none};
    const Candidate& top = cands.first();
    const bool alone = cands.size() == 1 || top.score > cands[1].score;
    const QString fn = functionLine(top.function), why = top.why.join(QStringLiteral("; "));
    // One step less sure when the log does not tie this build record to the
    // game that crashed, in the words too.
    const QString unbound = QStringLiteral(" The log does not say that this build record is of the game that crashed.");
    if (top.score >= 100) {
        const QString cause = QStringLiteral("%1: the game's call stack calls it, and the build has no replacement for it.").arg(fn);
        return bound ? Cause{cause, high} : Cause{QStringLiteral("Likely ") + cause + unbound, medium};
    }
    if (alone && top.score >= 15)
        return bound ? Cause{QStringLiteral("Likely %1 (%2).").arg(fn, why), medium}
                     : Cause{QStringLiteral("Possibly %1 (%2).").arg(fn, why) + unbound, low};
    if (alone && top.score > 0)
        return {QStringLiteral("Possibly %1 (%2).").arg(fn, why), low};
    return {QStringLiteral("Not known: %1 function%2 of the build's record could be it, and nothing in the log points to one.")
                .arg(cands.size())
                .arg(cands.size() == 1 ? QString() : QStringLiteral("s")),
            none};
}

// What the verdict is about: the crash, else the refused start or the
// kernel's own stop, else the log's first finding (`found`), else nothing.
Finding firstFinding(const Explanation& ex, const std::optional<FatalBlock>& main, const LaunchFailure* refused, const KernelStop* stopped,
                     const QList<Finding>& found)
{
    QStringList missing;
    if (ex.firmware.isEmpty())
        missing << QStringLiteral("the console's firmware");
    const QString medium = QStringLiteral("medium"), low = QStringLiteral("low"), none = QStringLiteral("none");
    if (main) {
        QStringList evidence;
        if (main->hasException)
            evidence << QStringLiteral("exception ") + ex.exception;
        if (main->hasSignal)
            evidence << QStringLiteral("signal ") + ex.signal;
        if (!ex.reason.isEmpty())
            evidence << QStringLiteral("the console's reason: ") + ex.reason;
        if (!ex.thread.isEmpty() || !ex.proc.isEmpty())
            evidence << QStringLiteral("thread \"%1\" of %2").arg(ex.thread, ex.proc);
        const QString code = main->hasException ? main->excCode : QString();
        const char* kind = "unknown";
        Cause c = causes().value(code, {QStringLiteral("Not known: the log names the fault, not what led to it."), none});
        if (code == kNotResolved) {
            kind = "import";
            c = importCause(ex.candidates, ex.build, ex.buildBound);
            for (qsizetype i = 0; i < ex.named.size() && i < 3; ++i) {
                const QJsonObject n = ex.named[i].toObject();
                if (const QString nid = textValue(n.value(QStringLiteral("nid"))); !nid.isEmpty())
                    evidence << QStringLiteral("the call stack calls NID %1 from %2 (read from the build's files)")
                                    .arg(nid, n.value(QStringLiteral("member")).toString());
            }
            if (!ex.candidates.isEmpty() && ex.candidates.first().score > 0)
                for (const QString& w : ex.candidates.first().why)
                    if (!w.contains(QLatin1String("call stack")))
                        evidence << QStringLiteral("the build's record: ") + w;
            if (!ex.build)
                missing << QStringLiteral("a build record of this game")
                        + (ex.buildMismatch ? QStringLiteral(" (the one given is of %1, and %2 crashed)").arg(ex.mismatchBuild, ex.mismatchCrash)
                                            : QString());
            else if (!ex.build->importChecked)
                missing << QStringLiteral("an import check of this build (this build was not import-checked)");
            if (ex.build && !ex.buildBound)
                missing << QStringLiteral("which game crashed (the log does not tie the crash to one game)");
            if (ex.build && ex.named.isEmpty())
                missing << QStringLiteral("the calls on the game's stack (they are named only with the backport ZIP the console ran)");
            if (ex.callerOutsideModules || ex.moduleInfoFailed)
                missing << QStringLiteral("the module that made the call (the console could not say)");
        } else if (code == u"0xa0020104" || code == u"0xa0020106") {
            kind = "launch";
        } else if (code.startsWith(kGraphicsFamily)) {
            kind = "graphics";
            if (!causes().contains(code))
                c = {QStringLiteral("Possible: a graphics problem (judged from the code's family only)."), low};
            const bool sdk4 = ex.titleSdks.contains(QStringLiteral("4.00"));
            const bool newer = firmwareNumber(QJsonValue(ex.firmware)).value_or(0) >= 5;
            if (code == u"0xa0d0c006" && sdk4 && newer) { // the known case: an SDK 4 build on newer firmware
                c = {QStringLiteral("Likely: a Target SDK 4 build on firmware 5.00 or later. Phantom Blade Zero and Star Wars Galactic Racer "
                                    "stopped with this code that way and ran with a higher Target SDK."),
                     medium};
                evidence << QStringLiteral("the console ran a build for FW 4.00+ on firmware %1").arg(ex.firmware);
            } else if (code == u"0xa0d0c006" && sdk4) {
                evidence << QStringLiteral("the console ran a build for FW 4.00+");
            }
            if (ex.model.isEmpty())
                missing << QStringLiteral("the console model (original, Slim or Pro)");
        } else if (!main->hasException && !ex.reason.isEmpty() && reasonMeaning(ex.reason)) {
            c = {QStringLiteral("The console's own reason line says it."), medium};
        }
        if (const QString gfx = graphicsModule(*main); !gfx.isEmpty()) {
            evidence << QStringLiteral("the crash address is inside %1").arg(gfx);
            if (qstrcmp(kind, "unknown") == 0) {
                kind = "graphics";
                c = {QStringLiteral("Possible: a graphics problem; the game stopped inside %1.").arg(gfx), low};
            }
        }
        const auto save = std::find_if(found.cbegin(), found.cend(), [&](const Finding& f) { return f.kind == u"save" && f.confidence == medium; });
        if (save != found.cend() && qstrcmp(kind, "unknown") == 0) { // the game ended itself right after a save-data error
            kind = "save";
            c = {save->cause, save->confidence};
            evidence << save->evidence.mid(0, 1);
        }
        return finding(kind, ex.verdict, c.cause, c.confidence, evidence, missing, ex.advice);
    }
    if (refused) {
        const bool table = !refused->pageTable.isEmpty();
        QStringList evidence{QStringLiteral("EXECFAIL error=%1").arg(refused->error)};
        if (table)
            evidence << QStringLiteral("the kernel: the specified %1 page table size %2 is smaller than the default size")
                            .arg(refused->pageTable, refused->pageTableSize);
        else
            missing << QStringLiteral("the kernel's reason for the refusal");
        return finding("launch", ex.verdict,
                       table ? QStringLiteral("The game's param.json asks for a %1 page table smaller than this firmware accepts (the kernel's "
                                              "own line says so).")
                                   .arg(refused->pageTable)
                             : QStringLiteral("Not known: the log does not say why the kernel refused it."),
                       table ? medium : none, evidence, missing, ex.advice);
    }
    if (stopped)
        return finding("kernel", ex.verdict, QStringLiteral("Not known (seen once so far, GitHub #37)."), none,
                       {QStringLiteral("memory-manager assertion %1 (%2)").arg(stopped->check, stopped->where),
                        stopped->state.isEmpty() ? QString() : QStringLiteral("state ") + stopped->state},
                       missing, ex.advice);
    if (!found.isEmpty())
        return found.first();
    if (ex.otherCrashes > 0) // no crash of a game here
        return finding("unknown", ex.verdict, QStringLiteral("Not known: no fatal signal in this log is from a game."), none,
                       {QStringLiteral("%1 fatal signal(s) of other processes").arg(ex.otherCrashes)}, {QStringLiteral("a crash of the game")},
                       ex.advice);
    return finding("unknown", kNothingFound, {}, none, {}, {QStringLiteral("a crash, a refused start or an error line of the game")}, ex.advice,
                   "unknown");
}

} // namespace

Explanation explain(const QList<LogText>& logs, const QList<Build>& builds, const QJsonObject& identity, const QJsonArray& named,
                    const std::optional<Build>& build)
{
    QStringList texts;
    for (const LogText& l : logs)
        texts << l.text;
    const QString text = texts.join(u'\n');
    const QList<FatalBlock> blocks = fatalBlocks(text);
    const std::optional<FatalBlock> main = mainBlock(blocks);

    Explanation ex;
    ex.titles = titles(text);
    const QStringList sdks = titleSdks(text);
    for (const QString& s : sdks) {
        const QString fw = sdkWordFirmware(s);
        ex.titleSdks << (fw.isEmpty() ? s : fw);
    }
    ex.firmware = identity.value(QStringLiteral("firmware")).toObject().value(QStringLiteral("value")).toString();
    const QString model = identity.value(QStringLiteral("model")).toObject().value(QStringLiteral("value")).toString();
    ex.model = model == u"PRO" ? QStringLiteral("PS5 Pro") : model == u"BASE" ? QStringLiteral("original or Slim PS5") : QString();
    ex.crashes = int(std::count_if(blocks.cbegin(), blocks.cend(), isGameBlock));
    ex.otherCrashes = int(blocks.size()) - ex.crashes;
    ex.frames = main ? gameFrames(*main) : QList<Frame>{};

    // The build record is tied to the game that crashed, not to the last game
    // the console started: a record of another title is not used.
    const QString ran = sdks.isEmpty() ? QString() : sdkWordFirmware(sdks.last());
    QString crashed = ex.titles.isEmpty() ? QString() : ex.titles.last();
    ex.build = build;
    if (main) {
        const CrashTitle t = crash::crashTitle(main, ex.titles);
        crashed = t.titleId;
        ex.crashTitle = t.titleId;
        ex.crashTitleFrom = t.from;
        if (build && !crashed.isEmpty() && !build->titleId.isEmpty() && build->titleId.compare(crashed, Qt::CaseInsensitive) != 0) {
            ex.buildMismatch = true;
            ex.mismatchBuild = build->titleId;
            ex.mismatchCrash = crashed;
            ex.build.reset();
        }
    }
    if (main && crashed.isEmpty()) { // the log does not say which game crashed
        ex.buildBound = false;
        if (!ex.titles.isEmpty()) { // several games, none started before the crash: only a record of one of them can be meant
            if (ex.build && !ex.titles.contains(ex.build->titleId))
                ex.build.reset();
        } else if (!ex.build) {
            ex.build = pickBuild(builds, QString(), ran);
        }
    } else if (!ex.build) {
        ex.build = pickBuild(builds, crashed, ran);
    }

    // A call that the worker named from another crash's stack says nothing about this one.
    for (const QJsonValue& v : named) {
        const QJsonObject n = v.toObject();
        const QString member = n.value(QStringLiteral("member")).toString(), offset = n.value(QStringLiteral("offset")).toString();
        const bool own = !n.contains(QStringLiteral("member")) || !n.contains(QStringLiteral("offset"))
            || std::any_of(ex.frames.cbegin(), ex.frames.cend(), [&](const Frame& f) {
                   return f.member.compare(member, Qt::CaseInsensitive) == 0
                       && offset == QStringLiteral("0x") + QString::number(f.offset, 16).toUpper();
               });
        if (own)
            ex.named.append(v);
        else
            ++ex.namedOtherCrashes;
    }

    if (bothPayloads(text))
        ex.hints << QStringLiteral("Both ShadowMountPlus and BackPork appear in this log. With ShadowMountPlus 1.7's fakelib "
                                   "integration on, turn the standalone BackPork payload off: ShadowMountPlus says their fakelib "
                                   "mounts conflict.");
    if (text.contains(QLatin1String("apr_resolve_vnode error")))
        ex.hints << QStringLiteral("The AMPR library could not open a game file (apr_resolve_vnode error). Try Switch AMPR / PlayGo "
                                   "with a known-good library.");
    static const QRegularExpression playGo(QStringLiteral("needs to finish downloading|PlayGo[^\\n]{0,200}?(?:not|un)available"),
                                           QRegularExpression::CaseInsensitiveOption);
    if (playGo.match(text).hasMatch())
        ex.hints << QStringLiteral("The game thinks part of it is still downloading (PlayGo). See GitHub #36.");
    // Alarming in every kernel log of a console without PSN, and normal there (GitHub #38).
    if (text.contains(QLatin1String("[PFAuthClient][ERROR]")))
        ex.harmless << QStringLiteral("PFAuthClient errors (0x80410131): the console cannot reach PSN. Normal offline, not the cause "
                                      "of a crash.");
    if (text.contains(QLatin1String("no m.2 is connected")) || text.contains(QLatin1String("m2GetDeviceInfo")))
        ex.harmless << QStringLiteral("AutoMounter M.2 errors: there is no M.2 drive. Normal.");

    if (main) {
        ex.hasCrash = true;
        if (main->hasException)
            ex.exception = QStringLiteral("%1 (%2)").arg(main->excCode, main->excName);
        ex.signal = main->hasSignal ? main->signalName : QString();
        ex.reason = main->reason;
        ex.before = main->before;
        ex.thread = main->thread;
        ex.proc = main->proc;
        ex.moduleInfoFailed = main->moduleInfoFailed;
        ex.callerOutsideModules = !main->backtrace.isEmpty() && ex.frames.isEmpty();
        ex.notResolved = main->hasException && main->excCode == kNotResolved;
        std::optional<Meaning> meaning;
        if (main->hasException && exceptions().contains(main->excCode))
            meaning = exceptions().value(main->excCode);
        if (!meaning && !main->reason.isEmpty())
            meaning = reasonMeaning(main->reason);
        if (!meaning && main->hasSignal && signalMeanings().contains(main->signalName))
            meaning = signalMeanings().value(main->signalName);
        if (!meaning && main->hasException && main->excCode.startsWith(kGraphicsFamily))
            meaning = Meaning{QStringLiteral("Possibly a graphics fault: the console's code %1 is in the same family as the GPU page fault "
                                             "(0xa0d0c005). This program does not know this code.")
                                  .arg(ex.exception),
                              QStringLiteral("Say which model (original, Slim or Pro) and whether \"PS5 Pro console\" was ticked when you "
                                             "report it, with the Export logs ZIP and this log.")};
        if (!meaning) {
            const QString what = main->hasException && !main->excName.isEmpty() ? main->excName : QStringLiteral("a fatal signal");
            meaning = Meaning{QStringLiteral("The game stopped with %1.").arg(what),
                              QStringLiteral("Report it with the Export logs ZIP and this console log.")};
        }
        ex.verdict = meaning->what;
        ex.advice = meaning->todo;
    } else if (blocks.isEmpty()) {
        ex.verdict = QStringLiteral("No crash of a game is in this log.");
        ex.advice = kNothingFound
            + QStringLiteral(" If the game did stop, start it with the kernel log connected (PS5 connect › Kernel log, or the Log Sender "
                             "running) and save the log after it stops. If the build failed on the PC, send the Export logs ZIP "
                             "instead: a console log does not show that.");
    } else {
        ex.verdict = QStringLiteral("The log has fatal signals, but none from a game (no /app0/ module).");
        ex.advice = QStringLiteral("Start the game with the kernel log connected (PS5 connect › Kernel log, or the Log Sender running) "
                                   "and save the log after it stops.");
    }

    // A start the kernel refused and a kernel assertion leave no fatal-signal
    // block. A refusal the user got past (a later start in the same log was
    // not refused) is history, not the verdict.
    ex.launchFailures = crash::launchFailures(text);
    ex.kernelStops = crash::kernelStops(text);
    const LaunchFailure* refused = !ex.launchFailures.isEmpty() && !ex.launchFailures.last().startedLater ? &ex.launchFailures.last() : nullptr;
    const KernelStop* stopped = ex.kernelStops.isEmpty() ? nullptr : &ex.kernelStops.last();
    QList<QPair<QString, QString>> other;
    if (refused)
        other << launchText(*refused);
    if (stopped)
        other << kernelText(*stopped);
    if (!main && !other.isEmpty())
        std::tie(ex.verdict, ex.advice) = other.takeFirst();
    for (const auto& [verdict, advice] : std::as_const(other))
        ex.hints << verdict + u' ' + advice;

    if (ex.build && ex.notResolved) {
        QStringList members;
        for (const Frame& f : ex.frames)
            members << f.member;
        ex.candidates = candidates(ex.build->missing, ex.firmware, members, ex.named);
    }

    const QList<Finding> found = logFindings(text, ex.firmware, main);
    QList<Finding> telling; // a line that is normal by itself explains nothing
    for (const Finding& f : found)
        if (f.confidence != u"none")
            telling << f;
    ex.first = firstFinding(ex, main, refused, stopped, telling);
    if (ex.first.kind == u"import" && ex.first.confidence == u"none") // nothing "below" is the likely one
        ex.advice = ex.first.next = QStringLiteral("This log and the build's record do not show which function it is. Report it with the "
                                                   "Export logs ZIP and the crash dump: a replacement for the function has to be added to "
                                                   "the engine.");
    // No crash, no refusal and no kernel stop: the first finding is what the log has to say.
    const bool fromLine = !main && !refused && !stopped && !telling.isEmpty();
    if (fromLine) {
        ex.verdict += u' ' + ex.first.what;
        ex.advice = ex.first.next;
    }
    ex.explanations << ex.first;
    bool skipped = false;
    for (const Finding& f : found) {
        const bool tells = f.confidence != u"none";
        if (fromLine && tells && !skipped) {
            skipped = true; // it is `first`
            continue;
        }
        ex.explanations << f;
        if (tells)
            ex.hints << QStringLiteral("%1 %2 %3 (how sure: %4)").arg(f.what, f.cause, f.next, sureText(f.confidence));
    }
    ex.verdict = scrub(ex.verdict);
    ex.advice = scrub(ex.advice);
    for (QString& h : ex.hints)
        h = scrub(h);
    return ex;
}

QStringList reportText(const Explanation& ex, int limit)
{
    QStringList L;
    const QString who = ex.titles.isEmpty() ? QStringLiteral("unknown title") : ex.titles.join(QStringLiteral(", "));
    QStringList console{ex.firmware.isEmpty() ? QStringLiteral("firmware not known") : QStringLiteral("FW %1").arg(ex.firmware)};
    if (!ex.model.isEmpty())
        console << ex.model;
    L << QStringLiteral("Game: %1").arg(who)
             + (ex.titleSdks.isEmpty() ? QString()
                                       : QStringLiteral(" (the console ran a build for FW %1+)").arg(ex.titleSdks.join(QStringLiteral(", "))));
    L << QStringLiteral("Console: %1").arg(console.join(QStringLiteral(" · ")));
    const bool import = ex.hasCrash && ex.exception.startsWith(kNotResolved);
    if (ex.hasCrash) {
        const QString what = !ex.exception.isEmpty() ? ex.exception : !ex.signal.isEmpty() ? ex.signal : QStringLiteral("fatal signal");
        L << QStringLiteral("Crash: %1 in thread \"%2\" (%3)").arg(what, ex.thread, ex.proc);
        if (!ex.reason.isEmpty())
            L << QStringLiteral("The console's reason: %1").arg(ex.reason);
        // The game ended itself: the last thing one of Sony's libraries said is where to look (GitHub #38).
        if (!ex.before.isEmpty()
            && (ex.exception.startsWith(QLatin1String("0xa0020318")) || ex.exception.startsWith(QLatin1String("0xa0020319"))))
            L << QStringLiteral("Last library message before it: %1").arg(ex.before);
    }
    L << QString() << ex.verdict << ex.advice;
    if (const QString sure = sureText(ex.first.confidence); !sure.isEmpty() && (ex.hasCrash || ex.first.kind != u"unknown")) {
        if (!ex.first.cause.isEmpty() && !ex.verdict.contains(ex.first.cause) && !import)
            L << QStringLiteral("Cause: %1").arg(ex.first.cause);
        L << QStringLiteral("How sure of the cause: %1.").arg(sure)
                 + (ex.first.missing.isEmpty() ? QString()
                                               : QStringLiteral(" Not in this log: %1.").arg(ex.first.missing.join(QStringLiteral("; "))));
    }
    if (ex.buildMismatch)
        L << QStringLiteral("The build record given is of %1, but the game that crashed is %2: it was not used.").arg(ex.mismatchBuild, ex.mismatchCrash);

    auto nidOf = [](const QJsonValue& v) { return textValue(v.toObject().value(QStringLiteral("nid"))); };
    if (import) {
        L << QString();
        QSet<QString> known;
        for (const Candidate& c : ex.candidates)
            known.insert(textValue(c.function.value(QStringLiteral("nid"))));
        QStringList stack;
        for (const QJsonValue& n : ex.named) {
            if (known.contains(nidOf(n)) || stack.size() >= 4)
                continue;
            const QJsonObject o = n.toObject();
            const QString name = o.value(QStringLiteral("name")).toString();
            stack << QStringLiteral("%1 (NID %2) from %3").arg(name.isEmpty() ? QStringLiteral("?") : name, nidOf(n), o.value(QStringLiteral("member")).toString());
        }
        if (!stack.isEmpty())
            L << QStringLiteral("The game's call stack calls: ") + stack.join(QStringLiteral("; "))
                     + (ex.build ? QStringLiteral(". None of them is in the build's list of missing functions.") : QStringLiteral("."));
        if (!ex.build) {
            if (stack.isEmpty())
                L << QStringLiteral("No build record of this game was found, so the function cannot be named. Choose the build's "
                                    "result.json or the Export logs ZIP of the build you tested.");
        } else if (ex.candidates.isEmpty() && !ex.build->importChecked) {
            L << QStringLiteral("This build was not import-checked, so its record does not list the functions the firmware lacks: that is not "
                                "the same as nothing missing. Make an import check of the game folder (right-click the game), or send the "
                                "crash dump with the report.");
        } else if (ex.candidates.isEmpty()) {
            L << QStringLiteral("The build's record lists no function missing on this firmware without a replacement. The call may "
                                "come from a library the game loads later; send the crash dump with the report.");
        } else {
            const Candidate& top = ex.candidates.first();
            QList<Candidate> shown = ex.candidates;
            if (top.score >= 100) {
                QStringList other;
                for (const QString& w : top.why)
                    if (!w.contains(QLatin1String("call stack")))
                        other << w;
                L << QStringLiteral("Function: %1. The call stack reaches it directly").arg(functionLine(top.function))
                         + (other.isEmpty() ? QStringLiteral(".") : QStringLiteral(" (%1).").arg(other.join(QStringLiteral("; "))));
                const QList<Candidate> rest = ex.candidates.mid(1);
                if (!rest.isEmpty()) {
                    QStringList names;
                    for (int i = 0; i < rest.size() && i < limit; ++i)
                        names << functionName(rest[i].function);
                    L << QStringLiteral("Also missing here without a replacement (%1), not on the call stack: ").arg(rest.size())
                             + names.join(QStringLiteral(", ")) + (rest.size() > limit ? QStringLiteral(" …") : QString());
                }
                shown.clear();
            } else if (top.score > 0 && (ex.candidates.size() == 1 || top.score > ex.candidates[1].score)) {
                // The same words as the confidence beside it.
                const bool sure = ex.first.confidence == u"high" || ex.first.confidence == u"medium";
                L << QStringLiteral("%1: %2 (%3).")
                         .arg(sure ? QStringLiteral("Most likely function") : QStringLiteral("A possible function (not a finding)"),
                              functionLine(top.function), top.why.join(QStringLiteral("; ")));
            } else if (ex.candidates.size() == 1) { // nothing points to it: not "most likely"
                L << QStringLiteral("The build's record lists one function without a replacement, and nothing in this log points to it (the "
                                    "console's firmware is not known and no module on the call stack imports it):");
            } else {
                L << QStringLiteral("%1 functions could be it; the call stack does not single one out:").arg(ex.candidates.size());
            }
            for (int i = 0; i < shown.size() && i < limit; ++i) {
                const QJsonObject f = shown[i].function;
                const QString from = textValue(f.value(QStringLiteral("missing_from"))), to = textValue(f.value(QStringLiteral("missing_to")));
                const QString range = truthy(f.value(QStringLiteral("unknown_from")))
                    ? QStringLiteral("not known for FW %1+").arg(textValue(f.value(QStringLiteral("unknown_from"))))
                    : truthy(f.value(QStringLiteral("range_has_gaps")))
                    ? QStringLiteral("missing on some firmware from FW %1 to %2 (not on all of them)").arg(from, to)
                    : QStringLiteral("missing on FW %1–%2").arg(from, to);
                L << QStringLiteral("  • %1: %2").arg(functionLine(f), range)
                         + (shown[i].why.isEmpty() ? QString() : QStringLiteral("; ") + shown[i].why.join(QStringLiteral("; ")));
            }
            if (shown.size() > limit)
                L << QStringLiteral("  … and %1 more").arg(shown.size() - limit);
            const Build& b = *ex.build;
            QStringList rec{b.title.isEmpty() ? b.titleId : b.title};
            if (!b.version.isEmpty())
                rec << b.version;
            L << QStringLiteral("Build record: %1, Target SDK %2").arg(rec.join(u' '), QString::number(b.targetSdk > 0 ? b.targetSdk : 4));
            if (!ex.buildBound)
                L << QStringLiteral("The log does not say which game crashed, so it is not certain that this record is of the game that "
                                    "crashed.");
        }
        if (!ex.candidates.isEmpty() && ex.candidates.first().score < 100 && (ex.callerOutsideModules || ex.moduleInfoFailed))
            L << QStringLiteral("The console could not say which module made the call, so the stack does not name it; the ranking "
                                "above uses the firmware and the build's record.");
    }
    if (!ex.named.isEmpty() && !import) {
        QStringList nids;
        for (int i = 0; i < ex.named.size() && i < 6; ++i)
            nids << nidOf(ex.named[i]);
        L << QString() << QStringLiteral("Imported functions on the call stack: ") + nids.join(QStringLiteral(", "));
    }
    if (!ex.hints.isEmpty()) {
        L << QString();
        for (const QString& h : ex.hints)
            L << QStringLiteral("Also in the log: %1").arg(h);
    }
    if (!ex.harmless.isEmpty()) {
        L << QString();
        for (const QString& h : ex.harmless)
            L << QStringLiteral("Normal, not the cause: %1").arg(h);
    }
    if (ex.crashes > 1)
        L << QString() << QStringLiteral("The log holds %1 game crashes; this is the first one with a known cause.").arg(ex.crashes);
    return L;
}

QString explainedLine(const Explanation& ex)
{
    const QString what = ex.verdict.trimmed();
    if (!ex.hasCrash)
        return QStringLiteral("Console log read (no crash of a game in it): %1").arg(what);
    const QString sure = sureText(ex.first.confidence);
    return QStringLiteral("Console crash explained: %1").arg(what) + (sure.isEmpty() ? QString() : QStringLiteral(" How sure of the cause: %1.").arg(sure));
}

QJsonObject explainJob(const QStringList& logs, const QString& package)
{
    QJsonArray l;
    for (const QString& p : logs)
        l.append(QDir::toNativeSeparators(p));
    return {{QStringLiteral("cmd"), QStringLiteral("explain")},
            {QStringLiteral("logs"), l},
            {QStringLiteral("package"), package.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(QDir::toNativeSeparators(package))}};
}

} // namespace fw::bp::crash
