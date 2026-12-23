#include "app/backport/BackportDlc.h"

#include "core/OrderedJson.h"
#include "core/Tr.h"
#include "core/Zip.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <set>

namespace fw::bp::dlc {

namespace {

const QString kStore = QStringLiteral("https://store.playstation.com");
const QString kProspero = QStringLiteral("https://www.prosperopatches.com");
const QString kCidPattern = QStringLiteral("[A-Z]{2}[0-9]{4}-[A-Z]{4}[0-9]{5}_[0-9]{2}-[A-Z0-9]{16}");
constexpr qint64 kSmallLimit = 8LL << 20; // the largest ini / json file that is read whole
// Every setting the bundled dlc_emu 0.3 libraries read. dlc_emu skips an entry
// that has any other key, so nothing else is ever written.
const QStringList kIniKeys{QStringLiteral("content_id"), QStringLiteral("label"), QStringLiteral("entitlement_label"),
                           QStringLiteral("entitlement_key"), QStringLiteral("download_status"), QStringLiteral("mount_point"),
                           QStringLiteral("mountable"), QStringLiteral("service_label"), QStringLiteral("np_service_label"),
                           QStringLiteral("consumable"), QStringLiteral("is_consumable"), QStringLiteral("use_limit"),
                           QStringLiteral("active_flag"), QStringLiteral("active_date"), QStringLiteral("inactive_date")};
// What names an entry without a content ID.
const QStringList kIdentKeys{QStringLiteral("label"), QStringLiteral("entitlement_label"), QStringLiteral("service_label"),
                             QStringLiteral("np_service_label")};
constexpr qint64 kFetchLimit = 20LL << 20;
constexpr int kFetchTimeoutMs = 15000;

bool stop(const std::atomic_bool* c) { return c && c->load(); }

const QRegularExpression& cidRe()
{
    static const QRegularExpression re(u'^' + kCidPattern + u'$');
    return re;
}

// The Store's classifications that are not add-on licences: listed, left unticked, with the reason.
const QHash<QString, QString>& notDlc()
{
    static const QHash<QString, QString> m{
        {QStringLiteral("FULL_GAME"), FW_TR_NOOP("the game itself")},
        {QStringLiteral("PREMIUM_EDITION"), FW_TR_NOOP("an edition of the game (game plus DLC), not a DLC licence")},
        {QStringLiteral("GAME_BUNDLE"), FW_TR_NOOP("a bundle of games, not a DLC licence")},
        {QStringLiteral("BUNDLE"), FW_TR_NOOP("a bundle, not a DLC licence; its DLC are listed on their own")},
        {QStringLiteral("SEASON_PASS"), FW_TR_NOOP("a season pass: its DLC are listed on their own")},
        {QStringLiteral("VIRTUAL_CURRENCY"), FW_TR_NOOP("in-game currency: the publisher's servers keep it, a DLC entry does not add it")},
        {QStringLiteral("DEMO"), FW_TR_NOOP("a demo")},
        {QStringLiteral("TRIAL"), FW_TR_NOOP("a trial")},
        {QStringLiteral("UPGRADE"), FW_TR_NOOP("an upgrade of the game, not a DLC licence")},
        {QStringLiteral("THEME"), FW_TR_NOOP("a console theme, not game content")},
        {QStringLiteral("AVATAR"), FW_TR_NOOP("a console avatar, not game content")},
    };
    return m;
}

QString norm(const QString& name)
{
    QString n = name;
    n.replace(u'\\', u'/');
    while (n.startsWith(u'/'))
        n.remove(0, 1);
    while (n.endsWith(u'/'))
        n.chop(1);
    return n.toLower();
}

// The ZIP member for `rel` (any letter case, either slash), or null.
const zip::Entry* zipMember(const std::vector<zip::Entry>& entries, const QString& rel)
{
    const QString low = norm(rel);
    for (const zip::Entry& e : entries)
        if (!e.isDirectory() && norm(e.name) == low)
            return &e;
    return nullptr;
}

// exporter.find_on_disk: `rel` matched part by part, an exact name first,
// then without regard to case; the on-disk relative path of a FILE, or empty.
QString findOnDisk(const QString& root, const QString& rel)
{
    QString cur = root;
    QStringList out;
    for (const QString& part : rel.split(u'/')) {
        QDir d(cur);
        if (!d.exists())
            return {};
        const QStringList names = d.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        QString hit;
        if (names.contains(part))
            hit = part;
        else
            for (const QString& n : names)
                if (n.compare(part, Qt::CaseInsensitive) == 0) {
                    hit = n;
                    break;
                }
        if (hit.isEmpty())
            return {};
        out << hit;
        cur = d.filePath(hit);
    }
    return QFileInfo(cur).isFile() ? out.join(u'/') : QString();
}

// A small file of the game folder (dlc_emu.ini, a param.json), read whole.
Result<QByteArray> smallFile(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return Error(ErrorCode::IoError, f.errorString());
    if (f.size() > kSmallLimit)
        return Error(ErrorCode::InvalidArgument,
                     FW_TR("%1 is larger than %2 MiB; it is not read").arg(QFileInfo(path).fileName()).arg(kSmallLimit >> 20));
    return f.readAll();
}

// Why a member could not be read, as a sentence for the user.
QString zipProblem(const zip::Entry& e, const Error& error)
{
    return e.encrypted ? FW_TR("the file %1 in the ZIP is password-protected (encrypted). This program cannot open a "
                               "password-protected ZIP: make the ZIP again without a password")
                             .arg(e.name)
                       : error.message;
}

// The same for a member of a ZIP.
Result<QByteArray> smallMember(zip::Reader& z, const zip::Entry& e)
{
    if (e.uncompressedSize > quint64(kSmallLimit))
        return Error(ErrorCode::InvalidArgument, FW_TR("%1 in the ZIP is larger than %2 MiB; it is not read").arg(e.name).arg(kSmallLimit >> 20));
    auto data = z.readAll(e, kSmallLimit);
    if (!data.ok())
        return Error(data.error().code, zipProblem(e, data.error()));
    return data;
}

QString settingOf(const Settings& s, const QString& key)
{
    for (const auto& [k, v] : s)
        if (k == key)
            return v;
    return {};
}

QJsonObject settingsJob(const Settings& s)
{
    QJsonObject o;
    for (const auto& [k, v] : s)
        o.insert(k, v);
    return o;
}

// One [SECTION] of a dlc_emu.ini: its keys in the file's order, without "name".
struct IniSection {
    QString section, name;
    Settings keys;
    QString value(const QString& key) const { return settingOf(keys, key); }
};

std::vector<IniSection> parseSections(const QString& text)
{
    std::vector<IniSection> out;
    QString lastComment;
    // A header may carry a comment ("[PSAC] ; second"); one of any other name
    // still starts a new entry, so its lines never land in the entry before it.
    static const QRegularExpression sectionRe(QStringLiteral("^\\[([^\\]]*)\\]\\s*(?:[;#].*)?$"));
    static const QRegularExpression lines(QStringLiteral("\r\n|\r|\n|\v|\f|\x1c|\x1d|\x1e|\u0085|\u2028|\u2029"));
    qsizetype bom = 0; // a file saved as "UTF-8 with BOM"
    while (bom < text.size() && text.at(bom) == QChar(0xFEFF))
        ++bom;
    for (const QString& rawLine : text.mid(bom).split(lines)) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty())
            continue;
        if (line.startsWith(u'#') || line.startsWith(u';')) {
            qsizetype i = 0;
            while (i < line.size() && (line.at(i) == u'#' || line.at(i) == u';' || line.at(i) == u' '))
                ++i;
            lastComment = line.mid(i).trimmed();
            continue;
        }
        if (const auto m = sectionRe.match(line); m.hasMatch()) {
            out.push_back({m.captured(1).trimmed().toUpper(), lastComment, {}});
            lastComment.clear();
            continue;
        }
        const qsizetype eq = line.indexOf(u'=');
        if (eq < 0 || out.empty()) {
            lastComment = line; // a bare name line (as in some hand-made files)
            continue;
        }
        IniSection& cur = out.back();
        const QString key = line.left(eq).trimmed().toLower(), value = line.mid(eq + 1).trimmed();
        if (key == u"section") {
            cur.section = value;
        } else if (key == u"name") {
            cur.name = value;
        } else {
            const auto have = std::find_if(cur.keys.begin(), cur.keys.end(), [&key](const auto& kv) { return kv.first == key; });
            if (have != cur.keys.end())
                have->second = value;
            else
                cur.keys.append({key, value});
        }
    }
    return out;
}

QString fetchProblem(int status, const QByteArray& body, const QString& what)
{
    if (status == -1)
        return FW_TR("%1 could not be reached (%2)").arg(what, QString::fromUtf8(body).left(160));
    return FW_TR("%1 answered HTTP %2").arg(what).arg(status);
}

// Python's str.title() for the Store's classifications ("SEASON PASS" -> "Season Pass").
QString titleCase(const QString& s)
{
    QString out = s.toLower();
    bool start = true;
    for (QChar& c : out) {
        if (c.isLetter()) {
            if (start)
                c = c.toUpper();
            start = false;
        } else {
            start = true;
        }
    }
    return out;
}

} // namespace

bool isContentId(const QString& s) { return cidRe().match(s).hasMatch(); }

bool isTitleId(const QString& s)
{
    static const QRegularExpression re(QStringLiteral("^[A-Z]{4}[0-9]{5}$"));
    return re.match(s).hasMatch();
}

QJsonObject Entry::toJob() const
{
    QJsonObject o{{QStringLiteral("content_id"), contentId}, {QStringLiteral("name"), name}, {QStringLiteral("mount_point"), mountPoint}};
    if (hasOwnSettings()) {
        o.insert(QStringLiteral("section"), section);
        o.insert(QStringLiteral("settings"), settingsJob(settings));
    }
    return o;
}

bool Entry::hasKey() const { return !settingOf(settings, QStringLiteral("entitlement_key")).isEmpty(); }

QJsonObject KeptEntry::toJob() const
{
    return {{QStringLiteral("section"), section}, {QStringLiteral("name"), name}, {QStringLiteral("settings"), settingsJob(settings)}};
}

QJsonArray keptJob(const std::vector<KeptEntry>& kept)
{
    QJsonArray a;
    for (const KeptEntry& k : kept)
        a.append(k.toJob());
    return a;
}

QString cleanName(const QString& s)
{
    QString t = s.normalized(QString::NormalizationForm_KC);
    for (QChar& c : t)
        if (c.unicode() < 0x20 || c.unicode() == 0x7f || c.unicode() == 0x2028 || c.unicode() == 0x2029)
            c = u' ';
    t = t.simplified();
    // 120 characters (code points, as Python counts them)
    int n = 0;
    for (qsizetype i = 0; i < t.size(); ++i) {
        if (n == 120)
            return t.left(i).trimmed();
        if (t.at(i).isHighSurrogate() && i + 1 < t.size())
            ++i;
        ++n;
    }
    return t;
}

Identity paramIdentity(const QByteArray& data)
{
    Identity out;
    QJsonParseError pe;
    QByteArray bytes = data;
    if (bytes.startsWith("\xEF\xBB\xBF"))
        bytes.remove(0, 3);
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    const QJsonObject pj = doc.object();
    auto text = [](const QJsonValue& v) {
        if (v.isString())
            return v.toString();
        if (v.isDouble())
            return QString::number(v.toDouble(), 'g', 17);
        return QString();
    };
    const QString cid = text(pj.value(QStringLiteral("contentId"))).trimmed().toUpper();
    if (isContentId(cid))
        out.contentId = cid;
    const QString tid = text(pj.value(QStringLiteral("titleId"))).trimmed().toUpper();
    if (isTitleId(tid))
        out.titleId = tid;
    else if (!cid.isEmpty())
        out.titleId = cid.mid(7, 9);
    const QJsonValue loc = pj.value(QStringLiteral("localizedParameters"));
    if (loc.isObject()) {
        const QJsonObject l = loc.toObject();
        QString lang = l.value(QStringLiteral("defaultLanguage")).toString();
        if (lang.isEmpty())
            lang = QStringLiteral("en-US");
        const QJsonValue names = l.value(lang).isObject() ? l.value(lang) : l.value(QStringLiteral("en-US"));
        if (names.isObject() && names.toObject().value(QStringLiteral("titleName")).isString())
            out.title = names.toObject().value(QStringLiteral("titleName")).toString().trimmed();
    }
    const QJsonValue ver = pj.value(QStringLiteral("contentVersion"));
    if (ver.isString())
        out.version = ver.toString().trimmed();
    return out;
}

Identity identity(const QString& src)
{
    const QFileInfo fi(src);
    if (fi.isDir()) {
        const QString rel = findOnDisk(src, QStringLiteral("sce_sys/param.json"));
        if (rel.isEmpty())
            return {};
        const auto data = smallFile(QDir(src).filePath(rel));
        return data.ok() ? paramIdentity(data.value()) : Identity{};
    }
    if (!fi.isFile())
        return {};
    zip::Reader z;
    if (!z.open(src).ok())
        return {};
    const zip::Entry* m = zipMember(z.entries(), QStringLiteral("sce_sys/param.json"));
    if (!m)
        return {};
    const auto data = smallMember(z, *m);
    return data.ok() ? paramIdentity(data.value()) : Identity{};
}

QPair<QString, QString> parseQuery(const QString& text)
{
    const QString t = text.trimmed().toUpper();
    static const QRegularExpression any(kCidPattern);
    const QRegularExpressionMatch m = any.match(t);
    if (m.hasMatch())
        return {m.captured(0).mid(7, 9), m.captured(0)};
    static const QRegularExpression tid(QStringLiteral("(?<![A-Z])([A-Z]{4}[0-9]{5})(?![0-9])"));
    const QRegularExpressionMatch n = tid.match(t);
    return n.hasMatch() ? QPair<QString, QString>{n.captured(1), QString()} : QPair<QString, QString>{};
}

std::vector<IniEntry> parseIni(const QString& text)
{
    std::vector<IniEntry> out;
    for (const IniSection& s : parseSections(text)) {
        const QString cid = s.value(QStringLiteral("content_id"));
        if (isContentId(cid.toUpper()))
            out.push_back({s.section, cid, s.name, s.value(QStringLiteral("mount_point"))});
    }
    return out;
}

IniRead iniEntries(const QString& text, const QString& source)
{
    const QString cidKey = QStringLiteral("content_id"), mountKey = QStringLiteral("mount_point");
    IniRead res;
    for (const IniSection& s : parseSections(text)) {
        Settings own;
        QStringList unknown;
        for (const auto& kv : s.keys) {
            if (kv.first == cidKey || kv.first == mountKey)
                continue;
            if (kIniKeys.contains(kv.first))
                own.append(kv);
            else
                unknown << kv.first;
        }
        const QString cid = s.value(cidKey).toUpper(), mount = s.value(mountKey);
        const bool ok = isContentId(cid);
        QString ident;
        for (const QString& k : kIdentKeys)
            if (ident.isEmpty())
                ident = settingOf(own, k);
        const QString who = ok ? cid.right(16) : !ident.isEmpty() ? ident : FW_TR("an entry");
        if (s.section != u"PSAC" && s.section != u"PSAL") {
            res.notes << FW_TR("dlc_emu.ini: [%1] is not a dlc_emu 0.3 section, so %2 is left out").arg(s.section, who);
            continue;
        }
        if (!unknown.isEmpty()) {
            unknown.sort();
            res.notes << FW_TR("dlc_emu.ini: %1 of %2 is not a dlc_emu 0.3 setting and is left out (dlc_emu skips an entry that has one)")
                             .arg(unknown.join(QStringLiteral(", ")), who);
        }
        if (ok) {
            Entry e;
            e.contentId = cid;
            e.name = s.name;
            e.mountPoint = mount;
            e.sources = {source};
            e.section = s.section;
            e.settings = own;
            res.entries.push_back(e);
        } else if (cid.isEmpty() && !ident.isEmpty()) {
            if (!mount.isEmpty())
                own.append({mountKey, mount});
            res.kept.push_back({s.section, s.name, own});
        } else {
            res.notes << FW_TR("dlc_emu.ini: %1 is not a 36-character content ID, so it is left out")
                             .arg(cid.isEmpty() ? FW_TR("an entry without a content ID") : cid);
        }
    }
    return res;
}

QStringList scanContentIds(const std::function<QByteArray(qint64)>& read, const QString& titleId, qint64 limit)
{
    const QRegularExpression pat(QStringLiteral("(?<![A-Z0-9])([A-Z]{2}[0-9]{4}-") + QRegularExpression::escape(titleId)
                                 + QStringLiteral("_[0-9]{2}-[A-Z0-9]{16})(?![A-Z0-9])"));
    QStringList found;
    QByteArray tail;
    qint64 total = 0;
    while (total < limit) {
        const QByteArray chunk = read(1 << 22);
        if (chunk.isEmpty())
            break;
        total += chunk.size();
        const QByteArray buf = tail + chunk;
        const QString text = QString::fromLatin1(buf);
        for (auto it = pat.globalMatch(text); it.hasNext();) {
            const QString cid = it.next().captured(1);
            if (!found.contains(cid))
                found << cid;
        }
        tail = buf.right(64);
    }
    return found;
}

namespace {

bool sameKept(const KeptEntry& a, const KeptEntry& b) { return a.toJob() == b.toJob(); }

void addKept(std::vector<KeptEntry>& to, const std::vector<KeptEntry>& from)
{
    for (const KeptEntry& k : from)
        if (std::none_of(to.cbegin(), to.cend(), [&k](const KeptEntry& have) { return sameKept(have, k); }))
            to.push_back(k);
}

// Ticked first, then by name.
void sortEntries(std::vector<Entry>& entries)
{
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.ticked != b.ticked)
            return a.ticked;
        return (a.name.isEmpty() ? a.label() : a.name).toLower() < (b.name.isEmpty() ? b.label() : b.name).toLower();
    });
}

} // namespace

Offline offlineFind(const QString& src, const QString& titleId, const std::atomic_bool* cancel, bool* cancelled)
{
    Offline res;
    if (cancelled)
        *cancelled = false;
    const QFileInfo fi(src);
    auto addIni = [&](const QString& text) {
        IniRead ini = iniEntries(text);
        res.entries.insert(res.entries.end(), ini.entries.begin(), ini.entries.end());
        res.notes << ini.notes;
        addKept(res.kept, ini.kept);
    };
    auto unreadable = [&](const QString& why) { res.notes << FW_TR("%1 could not be read completely: %2").arg(fi.fileName(), why); };
    static const QRegularExpression addcont(QStringLiteral("^(addcont[0-9]{1,2}|dlc[0-9]{1,2})$"), QRegularExpression::CaseInsensitiveOption);
    auto addFolder = [&](const QString& dirName, const Identity& ident) {
        const QString cid = ident.contentId;
        if (!cid.isEmpty() && (titleId.isEmpty() || cid.mid(7, 9) == titleId)) {
            Entry en;
            en.contentId = cid;
            en.name = ident.title;
            en.mountPoint = QStringLiteral("/app0/") + dirName;
            en.sources = {QStringLiteral("DLC data folder ") + dirName};
            res.entries.push_back(en);
        } else if (cid.isEmpty()) {
            res.notes << FW_TR("%1 has no sce_sys/param.json naming its DLC, so it is not used").arg(dirName);
        }
    };
    auto addEboot = [&](const QStringList& cids) {
        for (const QString& cid : cids) {
            Entry en;
            en.contentId = cid;
            en.sources = {QStringLiteral("eboot.bin")};
            res.entries.push_back(en);
        }
    };
    if (fi.isDir()) {
        const QString ini = findOnDisk(src, QString::fromLatin1(kIni));
        if (!ini.isEmpty()) {
            const auto data = smallFile(QDir(src).filePath(ini));
            if (!data.ok()) {
                unreadable(data.error().message);
                return res;
            }
            addIni(QString::fromUtf8(data.value()));
        }
        QStringList dirs = QDir(src).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
        std::sort(dirs.begin(), dirs.end()); // Python's sorted(): by code point
        for (const QString& d : dirs) {
            if (!addcont.match(d).hasMatch())
                continue;
            const QString dir = QDir(src).filePath(d);
            const QString prm = findOnDisk(dir, QStringLiteral("sce_sys/param.json"));
            Identity ident;
            if (!prm.isEmpty()) {
                const auto data = smallFile(QDir(dir).filePath(prm));
                if (!data.ok()) {
                    unreadable(data.error().message);
                    return res;
                }
                ident = paramIdentity(data.value());
            }
            addFolder(d, ident);
        }
        const QString eb = findOnDisk(src, QStringLiteral("eboot.bin"));
        if (!eb.isEmpty() && !titleId.isEmpty()) {
            if (stop(cancel)) {
                if (cancelled)
                    *cancelled = true;
                return res;
            }
            QFile f(QDir(src).filePath(eb));
            if (!f.open(QIODevice::ReadOnly)) {
                unreadable(f.errorString());
                return res;
            }
            addEboot(scanContentIds([&f](qint64 n) { return f.read(n); }, titleId));
        }
    } else if (fi.isFile()) {
        zip::Reader z;
        const Status st = z.open(src);
        if (!st.ok()) {
            unreadable(st.error().message);
            return res;
        }
        if (const zip::Entry* m = zipMember(z.entries(), QString::fromLatin1(kIni))) {
            const auto data = smallMember(z, *m);
            if (!data.ok()) {
                unreadable(data.error().message);
                return res;
            }
            addIni(QString::fromUtf8(data.value()));
        }
        std::set<QString> tops;
        for (const zip::Entry& e : z.entries()) {
            const QString n = norm(e.name);
            if (n.contains(u'/'))
                tops.insert(n.section(u'/', 0, 0));
        }
        for (const QString& d : tops) {
            if (!addcont.match(d).hasMatch())
                continue;
            Identity ident;
            if (const zip::Entry* pm = zipMember(z.entries(), d + QStringLiteral("/sce_sys/param.json"))) {
                const auto data = smallMember(z, *pm);
                if (!data.ok()) {
                    unreadable(data.error().message);
                    return res;
                }
                ident = paramIdentity(data.value());
            }
            addFolder(d, ident);
        }
        const zip::Entry* eb = zipMember(z.entries(), QStringLiteral("eboot.bin"));
        if (eb && !titleId.isEmpty()) {
            if (stop(cancel)) {
                if (cancelled)
                    *cancelled = true;
                return res;
            }
            zip::EntryReader r;
            const Status os = r.open(src, *eb);
            if (!os.ok()) {
                unreadable(zipProblem(*eb, os.error()));
                return res;
            }
            QString readError;
            const QStringList cids = scanContentIds(
                [&r, &readError](qint64 n) {
                    QByteArray b(int(n), Qt::Uninitialized);
                    auto got = r.read(b.data(), n);
                    if (!got.ok()) {
                        readError = got.error().message;
                        return QByteArray();
                    }
                    b.truncate(int(got.value()));
                    return b;
                },
                titleId);
            if (!readError.isEmpty()) {
                unreadable(readError);
                return res;
            }
            addEboot(cids);
        }
    }
    return res;
}

// ---- online ---------------------------------------------------------------------------------

bool onlineAllowed() { return !(qEnvironmentVariableIsSet("FW_OFFLINE") && qgetenv("FW_OFFLINE") != "0"); }

Fetch httpFetch()
{
    return [](const QString& url, const QByteArray* post, const QList<QPair<QByteArray, QByteArray>>& headers) -> QPair<int, QByteArray> {
        if (!url.startsWith(QLatin1String("https://")))
            return {-1, QByteArrayLiteral("not an https address")};
        if (!onlineAllowed())
            return {-1, QByteArrayLiteral("online lookups are off (FW_OFFLINE)")};
        // A test program never reaches a web site, whatever its environment
        // (as power actions are refused in any tst_ program).
        if (QCoreApplication::instance()
            && QFileInfo(QCoreApplication::applicationFilePath()).baseName().startsWith(QLatin1String("tst_")))
            return {-1, QByteArrayLiteral("online lookups are off in a test program")};
        QNetworkAccessManager nam;
        QNetworkRequest req{QUrl(url)};
        req.setRawHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0 Safari/537.36");
        req.setRawHeader("Accept-Language", "en-GB,en;q=0.8");
        for (const auto& h : headers)
            req.setRawHeader(h.first, h.second);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        req.setTransferTimeout(kFetchTimeoutMs);
        QNetworkReply* reply = post ? nam.post(req, *post) : nam.get(req);
        QEventLoop loop;
        QByteArray body;
        bool tooLarge = false;
        QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] {
            body += reply->readAll();
            if (body.size() > kFetchLimit) {
                tooLarge = true;
                reply->abort();
            }
        });
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        loop.exec();
        body += reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QNetworkReply::NetworkError err = reply->error();
        const QString errText = reply->errorString();
        delete reply;
        if (tooLarge)
            body.truncate(int(kFetchLimit));
        if (status > 0 && status != 200)
            return {status, QByteArray()};
        if (err != QNetworkReply::NoError && !tooLarge)
            return {-1, errText.toUtf8()};
        return {status > 0 ? status : 200, body};
    };
}

Lookup prosperoLookup(const QString& titleId, const Fetch& fetch)
{
    Lookup res;
    auto [st, body] = fetch(kProspero + u'/' + titleId, nullptr, {});
    if (st == 404) {
        // The site's own "not found" page: it does not list this game (GTA VI,
        // PPSA38500). Engine 0.3.5-test6 and later say so instead of "HTTP 404".
        res.warnings << FW_TR("ProsperoPatches has no page for %1").arg(titleId);
        return res;
    }
    if (st != 200) {
        res.warnings << fetchProblem(st, body, QStringLiteral("ProsperoPatches"));
        return res;
    }
    const QString html = QString::fromUtf8(body);
    const QRegularExpression cidAt(QStringLiteral("Content ID\\s*</strong>\\s*(") + kCidPattern + u')');
    const QRegularExpressionMatch m = cidAt.match(html);
    if (m.hasMatch() && m.captured(1).mid(7, 9) == titleId)
        res.found = m.captured(1);
    QRegularExpressionMatch k = QRegularExpression(QStringLiteral("id=\"dynac\"[^>]*data-key=\"([0-9a-f]{16,128})\"")).match(html);
    if (!k.hasMatch())
        k = QRegularExpression(QStringLiteral("data-titleid=\"") + QRegularExpression::escape(titleId)
                               + QStringLiteral("\"[^>]*data-key=\"([0-9a-f]{16,128})\""))
                .match(html);
    if (!k.hasMatch()) {
        res.warnings << FW_TR("ProsperoPatches has no add-on list for this title");
        return res;
    }
    // json.dumps({"titleid": ..., "key": ...})
    const QByteArray post = QByteArrayLiteral("{\"titleid\": \"") + titleId.toUtf8() + QByteArrayLiteral("\", \"key\": \"")
        + k.captured(1).toUtf8() + QByteArrayLiteral("\"}");
    auto [st2, body2] = fetch(kProspero + QStringLiteral("/api/internal/loadac"), &post,
                              {{"Content-Type", "application/json"},
                               {"Accept", "application/json"},
                               {"X-Requested-With", "XMLHttpRequest"},
                               {"Referer", (kProspero + u'/' + titleId).toUtf8()}});
    if (st2 != 200) {
        res.warnings << fetchProblem(st2, body2, FW_TR("The ProsperoPatches add-on list"));
        return res;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(body2);
    if (doc.isNull()) {
        res.warnings << FW_TR("The ProsperoPatches add-on list could not be read");
        return res;
    }
    for (const QJsonValue& v : doc.object().value(QStringLiteral("items")).toArray()) {
        const QJsonObject it = v.toObject();
        const QString cid = it.value(QStringLiteral("contentid")).toVariant().toString().toUpper();
        if (!isContentId(cid) || cid.mid(7, 9) != titleId)
            continue;
        Entry e;
        e.contentId = cid;
        e.name = cleanName(it.value(QStringLiteral("name")).toVariant().toString());
        const QJsonValue size = it.value(QStringLiteral("filesize"));
        e.size = (size.isNull() || size.isUndefined() || size == QJsonValue(false) || size == QJsonValue(0) || size == QJsonValue(QString()))
            ? QString()
            : size.toVariant().toString();
        e.sources = {QStringLiteral("Sony add-on package (ProsperoPatches)")};
        res.entries.push_back(e);
    }
    return res;
}

namespace {
struct Product {
    QString id;
    QHash<QString, QString> fields;
};
// dlc._walk_products, in document order (Python's json keeps it; QJsonObject
// sorts the keys, which could change which name a product keeps).
void walkProducts(const json::Value& obj, const QRegularExpression& pat, std::vector<Product>& found, QHash<QString, size_t>& index)
{
    if (obj.isObject()) {
        const json::Value& id = obj.value(QStringLiteral("id"));
        if (id.isString() && obj.value(QStringLiteral("__typename")).toString() == QLatin1String("Product") && pat.match(id.toString()).hasMatch()) {
            const QString key = id.toString();
            if (!index.contains(key)) {
                index.insert(key, found.size());
                found.push_back({key, {}});
            }
            Product& d = found[index.value(key)];
            for (const char* k : {"name", "storeDisplayClassification", "localizedStoreDisplayClassification", "npTitleId"}) {
                const QString kk = QLatin1String(k);
                if (obj.value(kk).isString() && !d.fields.contains(kk))
                    d.fields.insert(kk, obj.value(kk).toString());
            }
        }
        for (const QString& k : obj.keys())
            walkProducts(obj.value(k), pat, found, index);
    } else if (obj.isArray()) {
        for (int i = 0; i < obj.size(); ++i)
            walkProducts(obj.at(i), pat, found, index);
    }
}
} // namespace

Lookup storeLookup(const QString& contentId, const Fetch& fetch)
{
    static const QHash<QString, QString> locales{{QStringLiteral("UP"), QStringLiteral("en-us")}, {QStringLiteral("EP"), QStringLiteral("en-gb")},
                                                 {QStringLiteral("JP"), QStringLiteral("ja-jp")}, {QStringLiteral("HP"), QStringLiteral("en-hk")},
                                                 {QStringLiteral("KP"), QStringLiteral("ko-kr")}, {QStringLiteral("IP"), QStringLiteral("en-in")}};
    Lookup res;
    const QString loc = locales.value(contentId.left(2), QStringLiteral("en-gb"));
    auto [st, body] = fetch(QStringLiteral("%1/%2/product/%3").arg(kStore, loc, contentId), nullptr, {});
    if (st != 200) {
        res.warnings << fetchProblem(st, body, FW_TR("The PlayStation Store"));
        return res;
    }
    const QString html = QString::fromUtf8(body);
    const QRegularExpression pat(QStringLiteral("^[A-Z]{2}[0-9]{4}-") + QRegularExpression::escape(contentId.mid(7, 9))
                                 + QStringLiteral("_[0-9]{2}-[A-Z0-9]{16}$"));
    static const QRegularExpression scripts(QStringLiteral("<script[^>]*type=\"application/json\"[^>]*>(.*?)</script>"),
                                            QRegularExpression::DotMatchesEverythingOption);
    std::vector<Product> found;
    QHash<QString, size_t> index;
    for (auto it = scripts.globalMatch(html); it.hasNext();) {
        const auto doc = json::parse(it.next().captured(1).toUtf8());
        if (doc.ok())
            walkProducts(doc.value(), pat, found, index);
    }
    if (found.empty()) {
        // No product data at all, not even the game itself (GTA VI: an empty
        // page with status 200), so the page says nothing about add-ons. A
        // listed game shows up with its own ID even when it has no add-ons.
        res.warnings << FW_TR("The PlayStation Store has no product page for %1 (%2 store)").arg(contentId, loc);
        return res;
    }
    for (const Product& p : found) {
        const QString cls = p.fields.value(QStringLiteral("storeDisplayClassification"));
        if (p.id == contentId) {
            res.found = cleanName(p.fields.value(QStringLiteral("name")));
            continue;
        }
        QString kind = p.fields.value(QStringLiteral("localizedStoreDisplayClassification"));
        if (kind.isEmpty())
            kind = titleCase(QString(cls).replace(u'_', u' '));
        Entry e;
        e.contentId = p.id;
        e.name = cleanName(p.fields.value(QStringLiteral("name")));
        e.kind = kind;
        e.sources = {QStringLiteral("PlayStation Store")};
        if (notDlc().contains(cls)) {
            e.ticked = false;
            e.reason = i18n::translate(notDlc().value(cls));
        }
        res.entries.push_back(e);
    }
    if (res.entries.empty())
        res.warnings << FW_TR("The PlayStation Store lists the game but no add-ons for it");
    return res;
}

std::vector<Entry> merge(const std::vector<std::vector<Entry>>& groups, const QString& baseCid, bool onlineOk)
{
    const QString prefix = baseCid.left(6);
    std::vector<Entry> by;
    QHash<QString, size_t> index;
    QHash<QString, QString> storeReason;
    for (const auto& group : groups) {
        for (const Entry& e : group) {
            const QString cid = e.contentId.toUpper();
            if (cid == baseCid || (!baseCid.isEmpty() && cid.right(16) == baseCid.right(16)))
                continue;
            if (!prefix.isEmpty() && cid.left(6) != prefix)
                continue;
            const QString key = cid.right(16);
            if (!e.reason.isEmpty() && e.sources.contains(QStringLiteral("PlayStation Store")) && !storeReason.contains(key))
                storeReason.insert(key, e.reason);
            if (!index.contains(key)) {
                Entry n;
                n.contentId = cid;
                n.name = e.name;
                n.kind = e.kind;
                n.size = e.size;
                n.mountPoint = e.mountPoint;
                n.sources = e.sources;
                n.section = e.section;
                n.settings = e.settings;
                index.insert(key, by.size());
                by.push_back(n);
                continue;
            }
            Entry& have = by[index.value(key)];
            if (!e.settings.isEmpty() && have.settings.isEmpty()) { // the entry a dlc_emu.ini described, found again elsewhere
                have.section = e.section;
                have.settings = e.settings;
            }
            for (const QString& s : e.sources)
                if (!have.sources.contains(s))
                    have.sources << s;
            if (!e.name.isEmpty() && (e.sources.contains(QStringLiteral("PlayStation Store")) || have.name.isEmpty()))
                have.name = e.name; // the store's name reads best
            if (have.kind.isEmpty())
                have.kind = e.kind;
            if (have.size.isEmpty())
                have.size = e.size;
            if (have.mountPoint.isEmpty())
                have.mountPoint = e.mountPoint;
        }
    }
    for (Entry& e : by) {
        const bool real = std::any_of(e.sources.begin(), e.sources.end(), [](const QString& s) {
            return s.startsWith(QLatin1String("Sony add-on package")) || s.startsWith(QLatin1String("DLC data folder"))
                || s.startsWith(QLatin1String(kOwnIni)) || s.startsWith(QLatin1String(kChosenIni));
        });
        if (real) {
            e.ticked = true;
            e.reason.clear();
        } else if (storeReason.contains(e.label())) {
            e.ticked = false;
            e.reason = storeReason.value(e.label());
        } else if (e.sources.contains(QStringLiteral("PlayStation Store"))) {
            e.ticked = true;
            e.reason.clear();
        } else if (onlineOk) { // only in eboot.bin, and the online lists worked
            e.ticked = false;
            e.reason = FW_TR("only found inside eboot.bin, not in the store's add-on lists");
        } else {
            e.ticked = true;
            e.reason.clear();
        }
    }
    sortEntries(by);
    return by;
}

Result<Found> findDlc(const QString& query, const QStringList& paths, bool online, const Fetch& fetch, const std::atomic_bool* cancel)
{
    auto [tid, cid] = parseQuery(query);
    QString title;
    QStringList ps;
    for (const QString& p : paths)
        if (!p.isEmpty())
            ps << p;
    for (const QString& p : ps) {
        const Identity ident = identity(p);
        if (!ident.contentId.isEmpty() && (tid.isEmpty() || ident.contentId.mid(7, 9) == tid)) {
            if (cid.isEmpty())
                cid = ident.contentId;
            if (tid.isEmpty())
                tid = ident.contentId.mid(7, 9);
        }
        if (tid.isEmpty())
            tid = ident.titleId;
        if (title.isEmpty())
            title = ident.title;
    }
    if (tid.isEmpty())
        return Error(ErrorCode::InvalidArgument, FW_TR("Type the game's ID (for example PPSA12345) or choose its game folder"));
    Found res;
    res.titleId = tid;
    res.contentId = cid;
    res.title = title;
    std::vector<std::vector<Entry>> groups;
    for (const QString& p : ps) {
        if (stop(cancel))
            return Error::cancelled();
        bool cancelled = false;
        Offline off = offlineFind(p, tid, cancel, &cancelled);
        if (cancelled)
            return Error::cancelled();
        groups.push_back(std::move(off.entries));
        res.warnings << off.notes;
        addKept(res.kept, off.kept);
    }
    bool onlineOk = false;
    if (online) {
        if (stop(cancel))
            return Error::cancelled();
        Lookup pp = prosperoLookup(tid, fetch);
        res.warnings << pp.warnings;
        if (!pp.entries.empty()) {
            onlineOk = true;
            res.sourcesOk << QStringLiteral("ProsperoPatches");
        }
        groups.push_back(std::move(pp.entries));
        if (res.contentId.isEmpty())
            res.contentId = pp.found;
        if (!res.contentId.isEmpty()) {
            if (stop(cancel))
                return Error::cancelled();
            Lookup st = storeLookup(res.contentId, fetch);
            res.warnings << st.warnings;
            if (!st.entries.empty()) {
                onlineOk = true;
                res.sourcesOk << QStringLiteral("PlayStation Store");
            }
            groups.push_back(std::move(st.entries));
            if (res.title.isEmpty())
                res.title = st.found;
        } else {
            res.warnings << FW_TR("The game's content ID is not known, so the PlayStation Store was not asked; choose the game folder or "
                                  "type its content ID");
        }
    }
    res.entries = merge(groups, res.contentId, onlineOk);
    // An entry of the package's own list that the merge leaves out is said, never dropped silently.
    std::set<QString> have, lost;
    for (const Entry& e : res.entries)
        have.insert(e.label());
    const QString base = res.contentId.toUpper();
    for (const auto& group : groups)
        for (const Entry& e : group)
            if (const QString label = e.label().toUpper();
                e.sources.contains(QLatin1String(kOwnIni)) && !have.contains(label) && label != base.right(16))
                lost.insert(e.contentId.toUpper());
    if (!lost.empty())
        res.warnings << FW_TR("the package's dlc_emu.ini lists %1 DLC with another store region's content ID (%2, this game is %3): left "
                              "out. If they belong to this copy of the game, add them with \"Read a dlc_emu.ini…\".")
                            .arg(QString::number(lost.size()), lost.begin()->left(6), base.isEmpty() ? FW_TR("unknown") : base.left(6));
    return res;
}

// ---- a dlc_emu.ini the user picks, and what the window shows --------------------------------

Result<IniAdded> addIni(Found& found, const QString& text)
{
    const IniRead ini = iniEntries(text, QString::fromLatin1(kChosenIni));
    IniAdded res;
    res.notes = ini.notes;
    std::vector<Entry> mine;
    for (const Entry& e : ini.entries)
        if (e.contentId.mid(7, 9) == found.titleId)
            mine.push_back(e);
    if (const size_t skipped = ini.entries.size() - mine.size(); skipped == 1)
        res.notes << FW_TR("1 entry of that file belongs to another game and is not used");
    else if (skipped)
        res.notes << FW_TR("%1 entries of that file belong to another game and are not used").arg(skipped);
    if (mine.empty() && ini.kept.empty())
        return Error(ErrorCode::InvalidArgument, FW_TR("That file has no dlc_emu entry for %1").arg(found.titleId));
    for (const Entry& e : mine) {
        const auto have = std::find_if(found.entries.begin(), found.entries.end(), [&e](const Entry& h) { return h.label() == e.label(); });
        if (have == found.entries.end()) {
            found.entries.push_back(e);
            ++res.added;
            continue;
        }
        have->section = e.section;
        have->settings = e.settings;
        if (!e.mountPoint.isEmpty())
            have->mountPoint = e.mountPoint;
        if (have->name.isEmpty())
            have->name = e.name;
        if (!have->sources.contains(e.sources.first()))
            have->sources << e.sources.first();
        have->ticked = true;
        have->reason.clear();
        ++res.updated;
    }
    addKept(found.kept, ini.kept);
    sortEntries(found.entries);
    return res;
}

Result<Found> readIniFile(const QString& path, const std::optional<Found>& current, const QString& query, const Identity& package)
{
    const QString name = QFileInfo(path).fileName();
    const auto refused = [&name](const QString& why) { return Error(ErrorCode::InvalidArgument, FW_TR("%1 was not read: %2").arg(name, why)); };
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return refused(f.errorString());
    const QByteArray data = f.read(kIniLimit + 1);
    if (data.size() > kIniLimit)
        return refused(FW_TR("That file is larger than the %1 KiB dlc_emu reads").arg(kIniLimit / 1024));
    const QString text = QString::fromUtf8(data);
    Found found;
    if (current) {
        found = *current;
    } else { // no search has worked yet: the file itself names the game
        found.titleId = parseQuery(query).first;
        if (found.titleId.isEmpty())
            found.titleId = package.titleId;
        if (found.titleId.isEmpty())
            if (const std::vector<IniEntry> first = parseIni(text); !first.empty())
                found.titleId = first.front().contentId.toUpper().mid(7, 9);
        if (found.titleId.isEmpty())
            return refused(FW_TR("Type the game's ID first, or press Find DLC"));
        found.contentId = package.contentId;
        found.title = package.title;
    }
    const auto added = addIni(found, text);
    if (!added.ok())
        return refused(added.error().message);
    found.warnings = QStringList{FW_TR("Read %1: %2 DLC took its settings, %3 added.")
                                     .arg(name, QString::number(added.value().updated), QString::number(added.value().added))}
        + added.value().notes;
    return found;
}

void setTicks(Found& found, const QHash<QString, bool>& ticked)
{
    for (Entry& e : found.entries)
        e.ticked = ticked.value(e.label(), e.ticked);
}

bool needsAppContent(const Found& found)
{
    const QString mount = QStringLiteral("mount_point");
    return std::any_of(found.entries.cbegin(), found.entries.cend(),
                       [&](const Entry& e) { return !e.mountPoint.isEmpty() || !settingOf(e.settings, mount).isEmpty(); })
        || std::any_of(found.kept.cbegin(), found.kept.cend(), [&](const KeptEntry& k) { return !settingOf(k.settings, mount).isEmpty(); });
}

QString statusText(const Found& found)
{
    const auto count = [&found](auto&& test) { return std::count_if(found.entries.cbegin(), found.entries.cend(), test); };
    const auto dl = count([](const Entry& e) { return e.reason.isEmpty(); });
    const auto own = count([](const Entry& e) { return e.hasOwnSettings(); });
    const auto keys = count([](const Entry& e) { return e.hasKey(); });
    const QString where = found.sourcesOk.isEmpty() ? FW_TR("the game's own files only") : found.sourcesOk.join(FW_TR(" and "));
    const QString game = QStringLiteral("%1 %2").arg(found.titleId, found.title).trimmed();
    QString text = found.entries.empty() ? FW_TR("%1: no DLC found.").arg(game)
                                         : FW_TR("%1: %2 DLC found (%3).").arg(game, QString::number(dl), where);
    if (own || !found.kept.empty()) {
        const QString o = QString::number(own), k = QString::number(keys), other = QString::number(found.kept.size());
        text += u'\n'
            + (found.kept.empty() ? FW_TR("From a dlc_emu.ini: %1 DLC keep their own settings (%2 with an entitlement key).").arg(o, k)
               : found.kept.size() == 1
                   ? FW_TR("From a dlc_emu.ini: %1 DLC keep their own settings (%2 with an entitlement key); 1 other entry of it (no content "
                           "ID) is kept as it is.")
                         .arg(o, k)
                   : FW_TR("From a dlc_emu.ini: %1 DLC keep their own settings (%2 with an entitlement key); %3 other entries of it (no "
                           "content ID) are kept as they are.")
                         .arg(o, k, other));
    }
    for (const QString& w : found.warnings.mid(0, 4))
        text += u'\n' + (w.size() > 400 ? w.left(399) + QStringLiteral("…") : w);
    return text;
}

QString entryText(const Entry& e)
{
    QStringList bits{e.name.isEmpty() ? e.label() : e.name};
    for (const QString& x : {e.kind, e.size})
        if (!x.isEmpty())
            bits << x;
    if (!e.mountPoint.isEmpty())
        bits << FW_TR("data in %1").arg(e.mountPoint);
    if (e.hasKey())
        bits << FW_TR("entitlement key");
    else if (e.hasOwnSettings())
        bits << FW_TR("own settings");
    return bits.join(QStringLiteral("  ·  ")).left(110);
}

QString entryTip(const Entry& e)
{
    QString t = FW_TR("%1\nFound in: %2").arg(e.contentId, e.sources.join(QStringLiteral(", ")));
    if (!e.reason.isEmpty())
        t += u'\n' + FW_TR("Left unticked: %1").arg(e.reason);
    if (e.hasOwnSettings()) {
        QStringList own;
        for (const auto& [k, v] : e.settings)
            own << k + u'=' + (k == u"entitlement_key" ? FW_TR("(set)") : v); // the key itself is never shown
        t += u'\n' + FW_TR("Kept from the dlc_emu.ini: [%1] %2").arg(e.section, own.join(QStringLiteral(", ")));
    }
    return t;
}

} // namespace fw::bp::dlc
