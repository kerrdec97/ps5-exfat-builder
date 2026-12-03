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

namespace fw::bp::crash {

namespace {

constexpr qint64 kMaxLogBytes = 64LL * 1024 * 1024; // a kernel log is a few MB; a bigger text file is not one
constexpr qint64 kMaxRecordBytes = 32LL * 1024 * 1024;
constexpr int kMaxLocalBuilds = 400;
const QString kBlockStart = QStringLiteral("# A user thread receives a fatal signal");
const QString kNotResolved = QStringLiteral("0xa0020101");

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
                       "(save data, sign-in, downloads). Offline mode, or starting without old save data, can help.");
    static const QHash<QString, Meaning> m{
        {kNotResolved,
         {QStringLiteral("The game called a system function that this firmware does not have."),
          QStringLiteral("The function named below is the likely one. Report it with the Export logs ZIP: a replacement for it "
                         "has to be added to the engine.")}},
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
    };
    return m;
}

const QHash<QString, Meaning>& signalMeanings()
{
    static const QString report = QStringLiteral("Report it with the Export logs ZIP and the console log; a crash dump helps most.");
    static const QHash<QString, Meaning> m{
        {QStringLiteral("SIGILL"),
         {QStringLiteral("The game ran an instruction the console refused (illegal instruction)."),
          QStringLiteral("If another backport tool replaced a missing function with a trap, the game called it. Report it with "
                         "the logs.")}},
        {QStringLiteral("SIGSEGV"), {QStringLiteral("The game read or wrote memory it does not own (segmentation fault)."), report}},
        {QStringLiteral("SIGBUS"), {QStringLiteral("The game hit a bad memory access (bus error)."), report}},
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
    return s;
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
    const QJsonValue mf = engine.value(QStringLiteral("missing_functions"));
    if (!mf.isArray())
        return std::nullopt;
    const QJsonObject opts = res.value(QStringLiteral("options")).toObject();
    // A backport result names the game under "source"; a manifest at its top.
    const QJsonObject game = res.value(QStringLiteral("source")).isObject() ? res.value(QStringLiteral("source")).toObject() : res;
    Build b;
    b.source = source;
    b.titleId = textValue(game.value(QStringLiteral("title_id")));
    b.title = textValue(game.value(QStringLiteral("title")));
    b.version = textValue(game.value(QStringLiteral("version")));
    b.targetSdk = opts.value(QStringLiteral("target_sdk")).toInt();
    for (const QJsonValue& v : mf.toArray())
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
    struct Pending {
        FatalBlock b;
        QList<std::pair<QString, std::optional<std::pair<quint64, quint64>>>> modules;
    };
    QList<Pending> blocks;
    QString section;
    for (const QString& line : text.split(u'\n')) {
        if (line.startsWith(kBlockStart)) {
            blocks.append(Pending{});
            section.clear();
            continue;
        }
        if (blocks.isEmpty())
            continue;
        Pending& cur = blocks.last();
        if (line.contains(QLatin1String("Failed get module info")))
            cur.b.moduleInfoFailed = true;
        if (!line.startsWith(u'#'))
            continue;
        const QString s = rightTrimmed(line);
        if (const auto f = field.match(s); f.hasMatch()) {
            const QString key = f.captured(1).trimmed().toLower();
            const QString val = f.captured(2).trimmed();
            if (key == u"exception") {
                cur.b.hasException = true;
                if (const auto m = exc.match(val); m.hasMatch()) {
                    cur.b.excCode = m.captured(1).toLower();
                    cur.b.excName = m.captured(2);
                } else {
                    cur.b.excCode = val;
                    cur.b.excName.clear();
                }
            } else if (key == u"signal") {
                const auto m = sig.match(val);
                cur.b.hasSignal = m.hasMatch();
                cur.b.signal = m.hasMatch() ? m.captured(1).toInt() : 0;
                cur.b.signalName = m.hasMatch() ? m.captured(2) : QString();
            } else if (key == u"reason") {
                cur.b.reason = val.left(300);
            } else if (key == u"thread name") {
                cur.b.thread = val;
            } else if (key == u"thread id") {
                cur.b.threadId = val;
            } else if (key == u"proc id") {
                cur.b.pid = val;
            } else if (key == u"proc name") {
                cur.b.proc = val;
            } else if (key == u"backtrace" || key == u"dynamic libraries" || key == u"registers") {
                section = key;
                continue;
            }
        }
        if (section == u"backtrace") {
            if (const auto a = addr.match(s); a.hasMatch()) {
                bool ok = false;
                const quint64 v = a.captured(1).toULongLong(&ok, 16);
                if (ok && v)
                    cur.b.backtrace << v;
            }
        } else if (section == u"dynamic libraries") {
            if (const auto m = mod.match(s); m.hasMatch()) {
                cur.modules.append({m.captured(1), std::nullopt});
                continue;
            }
            if (const auto r = range.match(s); r.hasMatch() && !cur.modules.isEmpty() && !cur.modules.last().second) {
                bool ok1 = false, ok2 = false;
                const quint64 a = r.captured(1).toULongLong(&ok1, 16), e = r.captured(2).toULongLong(&ok2, 16);
                if (ok1 && ok2)
                    cur.modules.last().second = std::pair{a, e};
            }
        }
    }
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
    static const QRegularExpression rx(QStringLiteral("(?:createApp|launchApp\\(|titleId = |titleId=)\\s*((?:PPSA|CUSA)\\d{5})"));
    QStringList out;
    for (auto it = rx.globalMatch(text); it.hasNext();) {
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
    return *lo <= fw && fw <= *hi;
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

Explanation explain(const QList<LogText>& logs, const QList<Build>& builds, const QJsonObject& identity, const QJsonArray& named,
                    const std::optional<Build>& build)
{
    QStringList texts;
    for (const LogText& l : logs)
        texts << l.text;
    const QString text = texts.join(u'\n');
    const QList<FatalBlock> blocks = fatalBlocks(text);
    QList<FatalBlock> game;
    for (const FatalBlock& b : blocks)
        if (isGameBlock(b))
            game << b;
    // The first crash with a known cause, else the first crash of the game.
    const FatalBlock* main = nullptr;
    for (const FatalBlock& b : game)
        if (b.hasException && exceptions().contains(b.excCode)) {
            main = &b;
            break;
        }
    if (!main && !game.isEmpty())
        main = &game.first();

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
    ex.build = build ? build
                     : pickBuild(builds, ex.titles.isEmpty() ? QString() : ex.titles.last(),
                                 sdks.isEmpty() ? QString() : sdkWordFirmware(sdks.last()));
    ex.frames = main ? gameFrames(*main) : QList<Frame>{};
    ex.named = named;
    ex.crashes = int(game.size());
    ex.otherCrashes = int(blocks.size() - game.size());

    if (text.contains(QLatin1String("shadowmount"), Qt::CaseInsensitive) && text.contains(QLatin1String("backpork"), Qt::CaseInsensitive))
        ex.hints << QStringLiteral("Both ShadowMountPlus and BackPork appear in this log. With ShadowMountPlus 1.7's fakelib "
                                   "integration on, turn the standalone BackPork payload off: ShadowMountPlus says their fakelib "
                                   "mounts conflict.");
    if (text.contains(QLatin1String("apr_resolve_vnode error")))
        ex.hints << QStringLiteral("The AMPR library could not open a game file (apr_resolve_vnode error). Try Switch AMPR / PlayGo "
                                   "with a known-good library.");
    static const QRegularExpression playGo(QStringLiteral("needs to finish downloading|PlayGo.*(?:not|un)available"),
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
        if (!meaning) {
            const QString what = main->hasException && !main->excName.isEmpty() ? main->excName : QStringLiteral("a fatal signal");
            meaning = Meaning{QStringLiteral("The game stopped with %1.").arg(what),
                              QStringLiteral("Report it with the Export logs ZIP and this console log.")};
        }
        ex.verdict = meaning->what;
        ex.advice = meaning->todo;
    } else {
        ex.verdict = blocks.isEmpty() ? QStringLiteral("No crash of a game is in this log.")
                                      : QStringLiteral("The log has fatal signals, but none from a game (no /app0/ module).");
        ex.advice = QStringLiteral("Start the game with the kernel log connected (PS5 connect › Kernel log, or the Log Sender running) "
                                   "and save the log after it stops.");
    }
    if (ex.build && ex.notResolved) {
        QStringList members;
        for (const Frame& f : ex.frames)
            members << f.member;
        ex.candidates = candidates(ex.build->missing, ex.firmware, members, named);
    }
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
    if (ex.hasCrash) {
        const QString what = !ex.exception.isEmpty() ? ex.exception : !ex.signal.isEmpty() ? ex.signal : QStringLiteral("fatal signal");
        L << QStringLiteral("Crash: %1 in thread \"%2\" (%3)").arg(what, ex.thread, ex.proc);
        if (!ex.reason.isEmpty())
            L << QStringLiteral("The console's reason: %1").arg(ex.reason);
    }
    L << QString() << ex.verdict << ex.advice;

    auto nidOf = [](const QJsonValue& v) { return textValue(v.toObject().value(QStringLiteral("nid"))); };
    if (ex.hasCrash && ex.notResolved) {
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
            } else if (ex.candidates.size() == 1 || ex.candidates[0].score > ex.candidates[1].score) {
                L << QStringLiteral("Most likely function: %1 (%2).").arg(functionLine(top.function), top.why.join(QStringLiteral("; ")));
            } else {
                L << QStringLiteral("%1 functions could be it; the call stack does not single one out:").arg(ex.candidates.size());
            }
            for (int i = 0; i < shown.size() && i < limit; ++i) {
                const QJsonObject f = shown[i].function;
                const QString range = truthy(f.value(QStringLiteral("unknown_from")))
                    ? QStringLiteral("not known for FW %1+").arg(textValue(f.value(QStringLiteral("unknown_from"))))
                    : QStringLiteral("missing on FW %1–%2")
                          .arg(textValue(f.value(QStringLiteral("missing_from"))), textValue(f.value(QStringLiteral("missing_to"))));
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
        }
        if (!ex.candidates.isEmpty() && ex.candidates.first().score < 100 && (ex.callerOutsideModules || ex.moduleInfoFailed))
            L << QStringLiteral("The console could not say which module made the call, so the stack does not name it; the ranking "
                                "above uses the firmware and the build's record.");
    }
    if (!ex.named.isEmpty() && !(ex.hasCrash && ex.notResolved)) {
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
