#include "app/backport/BackportCore.h"

#include "app/backport/BackportConsoleFw.h"
#include "app/backport/BackportHost.h"
#include "core/FileUtil.h"
#include "core/Tr.h"
#include "core/Zip.h"
#include "engines/backport/CanonicalTrio.h"
#include "engines/backport/GameMetadata.h"
#include "engines/backport/SceParam.h"
#include "engines/backport/SdkTable.h"
#include "engines/backport/SelfReader.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QLocale>
#include <QMutex>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QSysInfo>
#include <QThread>
#include <QUrl>
#include <QtEndian>

#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>
#include <string_view>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fw::bp {

namespace {

bool cancelled(const std::atomic_bool* c) { return c && c->load(); }

// A param.json, settings.json or journal is a few KiB; a far larger file is
// not one of them and is not read into memory to find that out (a damaged or
// crafted dump). The ledger grows with every apply and gets more room.
constexpr qint64 kMaxJsonBytes = 8LL * 1024 * 1024;
constexpr qint64 kMaxLedgerBytes = 64LL * 1024 * 1024;
// jsonsafe.MAX_DEPTH: a document nested deeper is damaged, on every system.
constexpr int kMaxJsonDepth = 200;

// A JSON document as Python's json module reads and writes it. settings.json
// is shared with the standalone program: QJsonDocument would sort its keys,
// turn 5.0 into 5 and round numbers above 2^63, in keys this app does not even
// know. This keeps the order of the keys and the spelling of every number.
struct Json {
    enum Type { Null, Bool, Int, Float, Text, List, Object };
    Type type = Null;
    bool boolean = false;
    QByteArray number; // Int, Float: as the document spells it
    QString text;
    QStringList keys;        // Object: the name of each item
    std::vector<Json> items; // List, Object

    static Json fromText(const QString& s)
    {
        Json j;
        j.type = Text;
        j.text = s;
        return j;
    }
    static Json fromInt(qint64 n)
    {
        Json j;
        j.type = Int;
        j.number = QByteArray::number(n);
        return j;
    }
    static Json fromBool(bool b)
    {
        Json j;
        j.type = Bool;
        j.boolean = b;
        return j;
    }
    static Json empty(Type type)
    {
        Json j;
        j.type = type;
        return j;
    }
    const Json* find(const QString& key) const
    {
        const qsizetype i = type == Object ? keys.indexOf(key) : -1;
        return i < 0 ? nullptr : &items[size_t(i)];
    }
    void set(const QString& key, Json value)
    {
        const qsizetype i = keys.indexOf(key);
        if (i >= 0) {
            items[size_t(i)] = std::move(value);
            return;
        }
        keys << key;
        items.push_back(std::move(value));
    }
    void remove(const QString& key)
    {
        const qsizetype i = keys.indexOf(key);
        if (i < 0)
            return;
        keys.removeAt(i);
        items.erase(items.begin() + i);
    }
    QString textAt(const char* key) const
    {
        const Json* v = find(QLatin1String(key));
        return v && v->type == Text ? v->text : QString();
    }
};

// json.JSONDecoder: reads one value at `pos` of UTF-8 text.
class JsonReader {
public:
    explicit JsonReader(QByteArrayView data, qsizetype at = 0) : d(data), pos(at) {}

    // The whole text as one document.
    std::optional<Json> document()
    {
        skipSpace();
        Json v;
        if (!value(v, 0))
            return std::nullopt;
        skipSpace();
        if (pos != d.size())
            return std::nullopt;
        return v;
    }
    // One value that may have anything after it (raw_decode).
    std::optional<Json> first()
    {
        Json v;
        if (!value(v, 0))
            return std::nullopt;
        return v;
    }

private:
    char at(qsizetype i) const { return i < d.size() ? d[i] : '\0'; }
    void skipSpace()
    {
        while (pos < d.size() && (d[pos] == ' ' || d[pos] == '\t' || d[pos] == '\n' || d[pos] == '\r'))
            ++pos;
    }
    bool word(const char* w)
    {
        const QByteArrayView v(w);
        if (!d.sliced(pos).startsWith(v))
            return false;
        pos += v.size();
        return true;
    }
    bool value(Json& out, int depth)
    {
        if (pos >= d.size())
            return false;
        switch (d[pos]) {
        case '{':
        case '[':
            return container(out, depth + 1);
        case '"':
            out.type = Json::Text;
            return string(out.text);
        case 't':
            out = Json::fromBool(true);
            return word("true");
        case 'f':
            out = Json::fromBool(false);
            return word("false");
        case 'n':
            out = Json();
            return word("null");
        default:
            return number(out);
        }
    }
    bool container(Json& out, int depth)
    {
        if (depth > kMaxJsonDepth)
            return false;
        const bool object = d[pos] == '{';
        const char close = object ? '}' : ']';
        out.type = object ? Json::Object : Json::List;
        QHash<QString, qsizetype> index; // the last of two equal keys counts, in the place of the first
        ++pos;
        skipSpace();
        if (at(pos) == close) {
            ++pos;
            return true;
        }
        for (;;) {
            QString key;
            if (object) {
                skipSpace();
                if (at(pos) != '"' || !string(key))
                    return false;
                skipSpace();
                if (at(pos) != ':')
                    return false;
                ++pos;
            }
            skipSpace();
            Json v;
            if (!value(v, depth))
                return false;
            if (object) {
                if (const auto it = index.constFind(key); it != index.constEnd()) {
                    out.items[size_t(*it)] = std::move(v);
                } else {
                    index.insert(key, out.keys.size());
                    out.keys << key;
                    out.items.push_back(std::move(v));
                }
            } else {
                out.items.push_back(std::move(v));
            }
            skipSpace();
            const char c = at(pos);
            ++pos;
            if (c == close)
                return true;
            if (c != ',')
                return false;
        }
    }
    bool number(Json& out)
    {
        for (const char* w : {"NaN", "Infinity", "-Infinity"}) // the parser of the other program reads them
            if (word(w)) {
                out.type = Json::Float;
                out.number = w;
                return true;
            }
        auto digit = [this](qsizetype i) { return at(i) >= '0' && at(i) <= '9'; };
        const qsizetype start = pos;
        qsizetype i = pos + (at(pos) == '-' ? 1 : 0);
        if (!digit(i))
            return false;
        if (at(i) == '0')
            ++i;
        else
            while (digit(i))
                ++i;
        out.type = Json::Int;
        if (at(i) == '.' && digit(i + 1)) {
            out.type = Json::Float;
            for (++i; digit(i);)
                ++i;
        }
        if (at(i) == 'e' || at(i) == 'E') {
            const qsizetype sign = at(i + 1) == '+' || at(i + 1) == '-' ? 1 : 0;
            if (digit(i + 1 + sign)) {
                out.type = Json::Float;
                for (i += 1 + sign; digit(i);)
                    ++i;
            }
        }
        out.number = d.sliced(start, i - start).toByteArray();
        pos = i;
        return true;
    }
    bool string(QString& out)
    {
        out.clear();
        ++pos; // the opening quote
        for (;;) {
            const qsizetype start = pos;
            while (pos < d.size() && d[pos] != '"' && d[pos] != '\\' && uchar(d[pos]) >= 0x20)
                ++pos;
            if (pos >= d.size())
                return false;
            const QByteArrayView part = d.sliced(start, pos - start);
            if (!QUtf8StringView(part.data(), part.size()).isValidUtf8())
                return false;
            if (part.startsWith("\xEF\xBB\xBF")) // fromUtf8() would drop it
                out += QChar(0xFEFF);
            out += QString::fromUtf8(part);
            const char c = d[pos++];
            if (c == '"')
                return true;
            if (c != '\\' || pos >= d.size()) // a control character is not allowed in a text
                return false;
            const char e = d[pos++];
            static constexpr char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            if (e == 'u') {
                if (d.size() - pos < 4)
                    return false;
                uint code = 0;
                for (int n = 0; n < 4; ++n) {
                    const char h = d[pos++];
                    const int v = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                    if (v < 0)
                        return false;
                    code = code * 16 + uint(v);
                }
                out += QChar(char16_t(code));
                continue;
            }
            const char* hit = e ? std::strchr(from, e) : nullptr;
            if (!hit)
                return false;
            out += QLatin1Char(to[hit - from]);
        }
    }

    QByteArrayView d;
    qsizetype pos;
};

// The inside of a text as json.dumps writes it (without the quotes). Half of a
// surrogate pair, which UTF-8 cannot hold, is always escaped.
QString jsonEscaped(const QString& s, bool asciiOnly)
{
    QString out;
    out.reserve(s.size() + 8);
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        switch (c.unicode()) {
        case '"':
            out += QLatin1String("\\\"");
            continue;
        case '\\':
            out += QLatin1String("\\\\");
            continue;
        case '\n':
            out += QLatin1String("\\n");
            continue;
        case '\r':
            out += QLatin1String("\\r");
            continue;
        case '\t':
            out += QLatin1String("\\t");
            continue;
        case '\f':
            out += QLatin1String("\\f");
            continue;
        case '\b':
            out += QLatin1String("\\b");
            continue;
        default:
            break;
        }
        const bool pair = c.isHighSurrogate() && i + 1 < s.size() && s[i + 1].isLowSurrogate();
        if (pair && !asciiOnly) {
            out += c;
            out += s[++i];
        } else if (c.unicode() < 0x20 || c.isSurrogate() || (asciiOnly && c.unicode() > 0x7e)) {
            out += QStringLiteral("\\u%1").arg(uint(c.unicode()), 4, 16, QLatin1Char('0'));
        } else {
            out += c;
        }
    }
    return out;
}

// json.dumps(value, indent=1, ensure_ascii=False)
void dumpJson(const Json& v, QByteArray& out, int level = 0)
{
    auto quoted = [](const QString& s) { return '"' + jsonEscaped(s, false).toUtf8() + '"'; };
    switch (v.type) {
    case Json::Null:
        out += "null";
        return;
    case Json::Bool:
        out += v.boolean ? "true" : "false";
        return;
    case Json::Int:
    case Json::Float:
        out += v.number;
        return;
    case Json::Text:
        out += quoted(v.text);
        return;
    default:
        break;
    }
    const bool object = v.type == Json::Object;
    if (v.items.empty()) {
        out += object ? "{}" : "[]";
        return;
    }
    out += object ? '{' : '[';
    for (size_t i = 0; i < v.items.size(); ++i) {
        out += i ? ",\n" : "\n";
        out += QByteArray(level + 1, ' ');
        if (object)
            out += quoted(v.keys[qsizetype(i)]) + ": ";
        dumpJson(v.items[i], out, level + 1);
    }
    out += '\n' + QByteArray(level, ' ') + (object ? '}' : ']');
}

QJsonValue toQJson(const Json& v)
{
    switch (v.type) {
    case Json::Bool:
        return v.boolean;
    case Json::Int: {
        bool ok = false;
        const qint64 n = v.number.toLongLong(&ok);
        return ok ? QJsonValue(n) : QJsonValue(v.number.toDouble());
    }
    case Json::Float:
        return v.number.toDouble();
    case Json::Text:
        return v.text;
    case Json::List: {
        QJsonArray a;
        for (const Json& i : v.items)
            a.append(toQJson(i));
        return a;
    }
    case Json::Object: {
        QJsonObject o;
        for (size_t i = 0; i < v.items.size(); ++i)
            o.insert(v.keys[qsizetype(i)], toQJson(v.items[i]));
        return o;
    }
    default:
        return {};
    }
}

QByteArrayView withoutBom(QByteArrayView b) { return b.startsWith("\xEF\xBB\xBF") ? b.sliced(3) : b; }

enum class FileRead { Ok, Missing, Unreadable };
// The whole file. One that is there but cannot be read is tried again after
// each pause (milliseconds): another handle (a virus scanner, a sync program,
// the standalone program's save) lets go well within that time.
FileRead readWholeFile(const QString& path, std::initializer_list<int> pauses, qint64 maxBytes, QByteArray* bytes, QString* why)
{
    for (auto pause = pauses.begin();; ++pause) {
        QFile f(toLongPath(path));
        QString error;
        if (f.open(QIODevice::ReadOnly)) {
            if (f.size() > maxBytes) {
                *why = QStringLiteral("larger than %1").arg(formatBytes(maxBytes));
                return FileRead::Unreadable;
            }
            *bytes = f.readAll();
            if (f.error() == QFileDevice::NoError)
                return FileRead::Ok;
            error = f.errorString();
        } else {
            error = f.errorString();
            const QFileInfo fi(path);
            if (!fi.exists() && !fi.isSymLink())
                return FileRead::Missing;
            if (fi.isDir())
                pause = pauses.end(); // nothing that goes away by waiting
        }
        if (pause == pauses.end()) {
            *why = error;
            return FileRead::Unreadable;
        }
        QThread::msleep(ulong(*pause));
    }
}

// `why` (optional) says why the file gave no object: empty for "there is no
// such file", otherwise the reason it could not be opened or parsed.
QJsonObject readJsonObject(const QString& path, bool* ok = nullptr, QString* why = nullptr, qint64 maxBytes = kMaxJsonBytes)
{
    if (ok)
        *ok = false;
    QByteArray bytes;
    QString reason;
    const FileRead read = readWholeFile(path, {}, maxBytes, &bytes, &reason);
    std::optional<Json> doc;
    if (read == FileRead::Ok) {
        doc = JsonReader(withoutBom(bytes)).document();
        if (!doc)
            reason = QStringLiteral("it is not valid JSON");
        else if (doc->type != Json::Object)
            reason = QStringLiteral("it does not hold a JSON object");
    }
    if (why)
        *why = reason;
    if (!doc || doc->type != Json::Object)
        return {};
    if (ok)
        *ok = true;
    return toQJson(*doc).toObject();
}

// The version of the list of keys below (settings.SCHEMA). A file without it
// is from 0.3.5 or older: the same keys, less the former option keys.
constexpr qint64 kSettingsSchema = 1;

struct SettingsRead {
    SettingsFile state = SettingsFile::Missing;
    Json object = Json::empty(Json::Object); // Ok only
    QString why;
};
// settings.json as it is now. A file with nothing in it counts as Missing
// (there is nothing to lose); any other content that is not a JSON object is
// Damaged; a file that cannot be read is Unreadable and must never be replaced.
SettingsRead readSettings()
{
    SettingsRead r;
    QByteArray bytes;
    const FileRead read = readWholeFile(folders().settingsPath, {20, 50, 100, 200}, kMaxJsonBytes, &bytes, &r.why);
    if (read == FileRead::Unreadable)
        r.state = SettingsFile::Unreadable;
    if (read != FileRead::Ok || bytes.trimmed().isEmpty())
        return r;
    auto doc = JsonReader(withoutBom(bytes)).document();
    if (doc && doc->type == Json::Object) {
        r.state = SettingsFile::Ok;
        r.object = std::move(*doc);
        return r;
    }
    r.state = SettingsFile::Damaged;
    r.why = doc ? QStringLiteral("it does not hold a JSON object") : QStringLiteral("it is not valid JSON");
    return r;
}

// A whole number and nothing else: 5.0 is not one, and neither is true.
std::optional<qint64> wholeNumber(const Json* v)
{
    if (!v || v->type != Json::Int)
        return std::nullopt;
    bool ok = false;
    const qint64 n = v->number.toLongLong(&ok);
    if (ok)
        return n;
    return v->number.startsWith('-') ? std::numeric_limits<qint64>::min() : std::numeric_limits<qint64>::max();
}

// " ".join(text.split())[:limit], counted in characters (not UTF-16 units).
QString oneLine(const QString& text, int limit)
{
    static const QRegularExpression space(QStringLiteral("[\\s\\x{1c}-\\x{1f}\\x{85}]+"), QRegularExpression::UseUnicodePropertiesOption);
    const QString s = text.split(space, Qt::SkipEmptyParts).join(u' ');
    qsizetype end = 0;
    for (int n = 0; n < limit && end < s.size(); ++n)
        end += s[end].isHighSurrogate() && end + 1 < s.size() && s[end + 1].isLowSurrogate() ? 2 : 1;
    return s.left(end);
}

QString knownModel(const QString& model)
{
    static const QStringList models = {QStringLiteral("ps5"), QStringLiteral("slim"), QStringLiteral("pro")};
    return models.contains(model) ? model : QString();
}

// Two names of one file or folder (a mapped drive, another letter case on a
// file system that ignores it, a hard link).
struct FileId {
    quint64 volume = 0, index = 0;
    bool operator==(const FileId&) const = default;
};
std::optional<FileId> fileId(const QString& path)
{
#ifdef Q_OS_WIN
    const std::wstring p = toLongPath(QDir::toNativeSeparators(path)).toStdWString();
    HANDLE h = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info;
    const bool ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok)
        return std::nullopt;
    return FileId{info.dwVolumeSerialNumber, (quint64(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
#else
    struct stat st;
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return std::nullopt;
    return FileId{quint64(st.st_dev), quint64(st.st_ino)};
#endif
}

// Equal to or inside, with links resolved on both sides.
bool within(const QString& child, const QString& parent)
{
    const QString c = normKey(child), p = normKey(parent);
    if (c.isEmpty() || p.isEmpty())
        return false;
    if (c == p)
        return true;
    const QString pp = p.endsWith(u'\\') || p.endsWith(u'/') ? p : p + QDir::separator();
    return c.startsWith(pp);
}

// within(), and also true when a folder on child's way up is the very folder
// `parent` under a name normKey() does not see through (exporter._same_or_inside).
bool sameOrInside(const QString& child, const QString& parent)
{
    if (within(child, parent))
        return true;
    if (child.isEmpty() || parent.isEmpty() || !QFileInfo(parent).isDir())
        return false;
    const auto want = fileId(parent);
    if (!want)
        return false;
    for (QString p = QDir::cleanPath(QFileInfo(child).absoluteFilePath());;) {
        if (fileId(p) == want)
            return true;
        const QString up = QFileInfo(p).path();
        if (up == p || up.isEmpty())
            return false;
        p = up;
    }
}

// Names a place on its own: on Windows with its drive or server ("\out" and
// "C:out" depend on the current drive or folder).
bool isFullPath(const QString& path)
{
#ifdef Q_OS_WIN
    const QString p = QDir::toNativeSeparators(path);
    return p.startsWith(QLatin1String("\\\\")) || (p.size() >= 3 && p[0].isLetter() && p[1] == u':' && p[2] == u'\\');
#else
    return QDir::isAbsolutePath(path);
#endif
}

QString findOnDisk(const QString& dir, const QString& name)
{
    QDir d(dir);
    if (!d.exists())
        return {};
    for (const QString& e : d.entryList(QDir::Files | QDir::Hidden | QDir::System))
        if (e.compare(name, Qt::CaseInsensitive) == 0)
            return d.filePath(e);
    return {};
}

QString versionText(const QJsonValue& v)
{
    const auto p = backport::parsePs5VersionField(v.toVariant());
    if (!p)
        return {};
    return QStringLiteral("%1.%2").arg(p->first).arg(p->second, 2, 10, QLatin1Char('0'));
}

QString ebootSdk(const QString& folder)
{
    QFile f(toLongPath(QDir(folder).filePath(QStringLiteral("eboot.bin"))));
    if (!f.open(QIODevice::ReadOnly) || f.size() >= 600LL * 1000 * 1000)
        return {};
    QByteArray data = f.readAll();
    if (backport::selfio::hasSelfMagic(data)) {
        auto elf = backport::selfio::unwrap(data);
        if (!elf.ok())
            return {};
        data = elf.value();
    }
    quint32 ps5 = 0;
    if (!backport::elfSdkMajor(data, &ps5) || ps5 == 0)
        return {};
    return backport::sdkVersionText(ps5);
}

// The major of an SDK as it is written ("7.00": 7).
std::optional<int> leadingNumber(const QString& sdk)
{
    static const QRegularExpression lead(QStringLiteral("^\\s*(\\d+)"));
    const auto m = lead.match(sdk);
    return m.hasMatch() ? std::optional<int>(m.captured(1).toInt()) : std::nullopt;
}

const QStringList& skipNames()
{
    static const QStringList n = {QStringLiteral("$recycle.bin"), QStringLiteral("system volume information"),
                                  QStringLiteral("windows"), QStringLiteral("program files"),
                                  QStringLiteral("program files (x86)"), QStringLiteral("programdata"),
                                  QStringLiteral("appdata"), QStringLiteral("__pycache__"), QStringLiteral(".git")};
    return n;
}

} // namespace

QString nativeFolder(const QString& path)
{
    const QString p = path.trimmed();
    return p.isEmpty() ? QString() : QDir::toNativeSeparators(QDir::cleanPath(p));
}

QString normKey(const QString& path)
{
    if (path.isEmpty())
        return {};
    QFileInfo fi(path);
    QString p = fi.canonicalFilePath();
    if (p.isEmpty()) {
        // A folder that does not exist yet (an output to be created): its
        // nearest existing parent canonical, the rest as written. Otherwise a
        // link on the way (macOS: /var is /private/var, /tmp is /private/tmp)
        // makes "inside the game folder" compare two spellings of one folder.
        const QString abs = QDir::cleanPath(fi.absoluteFilePath());
        QString head = abs, tail;
        while (!head.isEmpty() && !QFileInfo::exists(head)) {
            const qsizetype cut = head.lastIndexOf(u'/');
            if (cut <= 0)
                break;
            tail = head.mid(cut) + tail;
            head = head.left(cut);
        }
        const QString canonHead = QFileInfo(head).canonicalFilePath();
        p = canonHead.isEmpty() ? abs : QDir::cleanPath(canonHead + tail);
    }
    p = QDir::toNativeSeparators(p);
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    p = p.toLower(); // NTFS, and APFS as macOS formats it, ignore letter case
#endif
    while (p.size() > 3 && (p.endsWith(u'\\') || p.endsWith(u'/')))
        p.chop(1);
    return p;
}

// ---- game packages (fpkg.py) ------------------------------------------------------------

namespace {

constexpr qint64 kParamWindow = 1LL << 30; // param.json is looked for in the last 1 GiB
constexpr qint64 kParamBlock = 8LL << 20;
constexpr qint64 kParamObjectMax = 1LL << 16;
// Bytes of work (read, plus decoded for each brace tried) before the search
// gives up: a crafted tail of braces and keys stops here.
constexpr qint64 kParamBudget = kParamWindow + (256LL << 20);
constexpr qint64 kPackageEstimate = 1LL << 30; // gui.PKG_ESTIMATE: its real list is read during the build

#ifdef Q_OS_WIN
const QString kCliName = QStringLiteral("fpkg-cli.exe");
#else
const QString kCliName = QStringLiteral("fpkg-cli");
#endif

// bytes.rfind(needle, from, to): the last start with the whole needle in [from, to).
qsizetype lastIndexIn(const QByteArray& data, std::string_view needle, qint64 from, qint64 to)
{
    from = std::max<qint64>(from, 0);
    to = std::min<qint64>(to, data.size());
    if (to - from < qint64(needle.size()))
        return -1;
    const size_t hit = std::string_view(data.constData() + from, size_t(to - from)).rfind(needle);
    return hit == std::string_view::npos ? -1 : qsizetype(from + qint64(hit));
}

// param.json of the package: the last JSON object with "contentId" and
// "contentVersion" whose key lies in the last kParamWindow bytes.
std::optional<QJsonObject> findParamJson(const QString& path, const std::atomic_bool* cancel)
{
    static constexpr std::string_view needle = "\"contentId\"";
    QFile f(toLongPath(path));
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    const qint64 size = f.size(), floor = std::max<qint64>(0, size - kParamWindow);
    qint64 spent = 0;
    for (qint64 end = size; end > floor && spent < kParamBudget;) {
        if (cancelled(cancel))
            return std::nullopt;
        const qint64 start = std::max(floor, end - kParamBlock);
        // The keys of this block; the object's brace may lie before the block
        // and its text may run past it, so both sides are read too.
        const qint64 base = std::max<qint64>(0, start - kParamObjectMax);
        if (!f.seek(base))
            return std::nullopt;
        const QByteArray data = f.read(std::min(size, end + kParamObjectMax) - base);
        if (data.isEmpty())
            return std::nullopt;
        spent += data.size();
        // A key that starts in this block may end in the next one.
        qsizetype key = lastIndexIn(data, needle, start - base, end - base + qint64(needle.size()) - 1);
        while (key >= 0 && spent < kParamBudget) {
            const qint64 low = std::max<qint64>(0, key - kParamObjectMax);
            qsizetype brace = lastIndexIn(data, "{", low, key);
            for (int tries = 0; brace >= 0 && tries < 32 && spent < kParamBudget; ++tries) { // the object may nest
                const qint64 length = std::min<qint64>(kParamObjectMax, data.size() - brace);
                spent += length;
                const auto object = JsonReader(QByteArrayView(data).sliced(brace, length)).first();
                if (object && object->find(QStringLiteral("contentVersion")) && object->find(QStringLiteral("contentId")))
                    return toQJson(*object).toObject();
                brace = lastIndexIn(data, "{", low, brace);
            }
            key = lastIndexIn(data, needle, start - base, key);
        }
        end = start;
    }
    return std::nullopt;
}

struct PackageInfo {
    PackageHeader header;
    std::optional<QJsonObject> param;
};
// Header and param.json, read once per file as it is now (a scan asks twice).
PackageInfo packageInfo(const QString& path, const std::atomic_bool* cancel = nullptr)
{
    static QMutex mutex;
    static QHash<QString, PackageInfo> cache;
    const QFileInfo fi(path);
    const QString key = QStringLiteral("%1|%2|%3").arg(normKey(path)).arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch());
    {
        const QMutexLocker lock(&mutex);
        if (const auto it = cache.constFind(key); it != cache.constEnd())
            return *it;
    }
    PackageInfo info;
    info.header = readPackageHeader(path);
    if (info.header.kind == QLatin1String("fih") && !info.header.isSigned && info.header.plaintext)
        info.param = findParamJson(path, cancel);
    if (!cancelled(cancel) && info.header.kind != QLatin1String("unreadable")) {
        const QMutexLocker lock(&mutex);
        if (cache.size() > 4096)
            cache.clear();
        cache.insert(key, info);
    }
    return info;
}

// For the scan: a PS5 package that is not an add-on. One whose param.json
// cannot be read is kept, and so is a retail one: the list says why it cannot
// be built.
bool looksLikeGamePackage(const QString& path, const std::atomic_bool* cancel)
{
    const PackageInfo info = packageInfo(path, cancel);
    return info.header.kind == QLatin1String("fih")
        && (!info.param || info.param->contains(QStringLiteral("applicationCategoryType")) || info.param->contains(QStringLiteral("sdkVersion")));
}

QString headerProblem(const PackageHeader& h, const QString& name)
{
    if (h.kind == QLatin1String("unreadable"))
        return FW_TR("%1 could not be read (%2).").arg(name, h.error);
    if (h.kind == QLatin1String("small") || h.kind == QLatin1String("unknown"))
        return FW_TR("%1 is not a PS5 package (no FIH header).").arg(name);
    if (h.kind == QLatin1String("ps4"))
        return FW_TR("%1 is a PS4 package. This program backports PS5 games.").arg(name);
    if (h.kind == QLatin1String("lih"))
        return FW_TR("%1 is an update (delta) package: it only holds what changed and cannot be read on its own. "
                     "Use the game's full package.")
            .arg(name);
    if (h.isSigned)
        return FW_TR("%1 is a retail (signed, encrypted) package. Retail packages cannot be read on a PC; only fake "
                     "packages (FPKG, made from a dump) can be used. Dump the game from a console instead.")
            .arg(name);
    return {};
}

QString titleIdFromName(const QString& name)
{
    static const QRegularExpression ppsa(QStringLiteral("(?i)PPSA\\d{5}"));
    const auto m = ppsa.match(name);
    return m.hasMatch() ? m.captured(0).toUpper() : QString();
}

// gui_bridge._param_title: the default language's name, English, any other.
QString paramTitle(const QJsonObject& param)
{
    const QJsonObject loc = param.value(QStringLiteral("localizedParameters")).toObject();
    QStringList order = {loc.value(QStringLiteral("defaultLanguage")).toString(), QStringLiteral("en-US"), QStringLiteral("en-GB")};
    order += loc.keys();
    for (const QString& lang : std::as_const(order))
        if (const QString t = loc.value(lang).toObject().value(QStringLiteral("titleName")).toString().trimmed(); !t.isEmpty())
            return t;
    return {};
}

// scanner.package_metadata
void readPackage(Game& g)
{
    const QFileInfo fi(g.path);
    const PackageInfo info = packageInfo(g.path);
    g.isPackage = true;
    g.ebootPresent = false;
    g.error = headerProblem(info.header, fi.fileName());
    if (info.param) {
        g.titleId = info.param->value(QStringLiteral("titleId")).toString().trimmed().toUpper();
        g.version = info.param->value(QStringLiteral("contentVersion")).toString().trimmed();
        g.title = paramTitle(*info.param);
        const QString sdk = versionText(info.param->value(QStringLiteral("sdkVersion")));
        const QString fw = versionText(info.param->value(QStringLiteral("requiredSystemSoftwareVersion")));
        g.sdk = plausibleVersion(sdk) ? sdk : QString();
        g.fw = plausibleVersion(fw) ? fw : QString();
    } else if (g.error.isEmpty()) {
        g.notes << FW_TR("Its details cannot be read without unpacking it; the build reads them from the package");
    }
    if (g.titleId.isEmpty())
        g.titleId = titleIdFromName(fi.fileName());
    if (g.title.isEmpty())
        g.title = nameFromFolder(fi.completeBaseName()).first;
    g.notes << FW_TR("Game package (.pkg): the build takes out only the files it needs (needs fpkg-cli)");
}

} // namespace

PackageHeader readPackageHeader(const QString& path)
{
    PackageHeader h;
    QFile f(toLongPath(path));
    if (!f.open(QIODevice::ReadOnly)) {
        h.kind = QStringLiteral("unreadable");
        h.error = f.errorString();
        return h;
    }
    h.size = f.size();
    const QByteArray head = f.read(0x60);
    if (f.error() != QFileDevice::NoError) {
        h.kind = QStringLiteral("unreadable");
        h.error = f.errorString();
        return h;
    }
    if (h.size < 4096 || head.size() < 0x60) {
        h.kind = QStringLiteral("small");
        return h;
    }
    if (head.startsWith("\x7f" "LIH"))
        h.kind = QStringLiteral("lih");
    else if (head.startsWith("\x7f" "CNT"))
        h.kind = QStringLiteral("ps4");
    if (!head.startsWith("\x7f" "FIH"))
        return h;
    h.kind = QStringLiteral("fih");
    h.isSigned = head[5] != 0;
    h.digest = head.mid(0x30, 32);
    const quint64 superblock = qFromLittleEndian<quint64>(head.constData() + 0x20);
    if (superblock > 0 && superblock <= quint64(h.size - 0x380) && f.seek(qint64(superblock)))
        h.plaintext = f.read(0x380).mid(0x370, 16) == "PPRPLAIN-NOAUTH!";
    return h;
}

bool isPackagePath(const QString& path)
{
    return path.endsWith(QLatin1String(".pkg"), Qt::CaseInsensitive) && QFileInfo(path).isFile();
}

QString packageProblem(const QString& path, const QString& name)
{
    return headerProblem(readPackageHeader(path), name.isEmpty() ? QFileInfo(path).fileName() : name);
}

QJsonObject packageParamJson(const QString& path, const std::atomic_bool* cancel)
{
    return packageInfo(path, cancel).param.value_or(QJsonObject());
}

QString locateFpkgCli(const QString& setting, QString* why)
{
    auto refuse = [why](const QString& reason) {
        if (why)
            *why = reason;
        return QString();
    };
    if (why)
        why->clear();
    const QString help = FW_TR("fpkg-cli is the command-line program of PSVIETHOA FPKG Builder (fpkg-cli.exe in its fpkg-cli folder). "
                               "This program does not include it: choose your own copy under Game packages (.pkg) in the Backport settings, or "
                               "in Settings › Tools.");
    QStringList tried;
    for (const auto& [value, where] : {std::pair{setting, FW_TR("Backport settings")},
                                       std::pair{qEnvironmentVariable("D97_FPKG_CLI"), QStringLiteral("D97_FPKG_CLI")},
                                       std::pair{qEnvironmentVariable("FW_FPKG_CLI"), QStringLiteral("FW_FPKG_CLI")}}) {
        QString raw = value.trimmed();
        while (raw.startsWith(u'"'))
            raw.remove(0, 1);
        while (raw.endsWith(u'"'))
            raw.chop(1);
        if (value.trimmed().isEmpty())
            continue;
        QStringList candidates;
        if (!raw.isEmpty()) {
            if (raw == u'~' || raw.startsWith(QLatin1String("~/")) || raw.startsWith(QLatin1String("~\\")))
                raw = QDir::homePath() + raw.mid(1);
            raw = QDir::cleanPath(QDir::fromNativeSeparators(raw));
            if (QFileInfo(raw).isFile())
                candidates = {raw};
            else
                candidates = {QDir(raw).filePath(kCliName), QDir(raw).filePath(QStringLiteral("fpkg-cli/") + kCliName)};
        }
        for (const QString& c : std::as_const(candidates)) {
            const QFileInfo fi(c);
            if (!fi.isFile())
                continue;
            const QString shown = QDir::toNativeSeparators(c);
            if (fi.fileName().compare(kCliName, Qt::CaseInsensitive) != 0)
                return refuse(FW_TR("Expected %1, but %2 was chosen (%3).").arg(kCliName, fi.fileName(), where));
            if (fi.size() < (1 << 20))
                return refuse(FW_TR("%1 is too small to be the self-contained fpkg-cli program (%2).").arg(shown, where));
#ifndef Q_OS_WIN
            if (!fi.isExecutable())
                return refuse(FW_TR("%1 is not marked as executable (chmod +x) (%2).").arg(shown, where));
#endif
            return shown;
        }
        tried << QStringLiteral("%1 (%2)").arg(value.trimmed(), where);
    }
    if (!tried.isEmpty())
        return refuse(FW_TR("%1 was not found at %2.").arg(kCliName, tried.join(QStringLiteral("; "))) + u' ' + help);
    return refuse(FW_TR("%1 is not set.").arg(kCliName) + u' ' + help);
}

// ---- discovery -----------------------------------------------------------------------

QStringList discoverGames(const QStringList& roots, int depth, const QStringList& excludes, const std::atomic_bool* cancel)
{
    QStringList ex;
    for (const QString& e : excludes)
        if (!e.trimmed().isEmpty())
            ex << normKey(e);
    auto excluded = [&](const QString& path) {
        const QString k = normKey(path);
        for (const QString& e : ex) {
            if (k == e)
                return true;
            const QString pref = e.endsWith(QDir::separator()) ? e : e + QDir::separator();
            if (k.startsWith(pref))
                return true;
        }
        return false;
    };
    QStringList found;
    QSet<QString> seen, visited;
    auto add = [&](const QString& path) {
        const QString key = normKey(path);
        if (seen.contains(key))
            return;
        seen.insert(key);
        found << QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    };
    std::function<void(const QString&, int)> walk = [&](const QString& dir, int level) {
        if (cancelled(cancel))
            return;
        const QString key = normKey(dir);
        if (visited.contains(key))
            return; // junction loop
        visited.insert(key);
        if (excluded(dir))
            return;
        const QFileInfo eboot(QDir(dir).filePath(QStringLiteral("eboot.bin")));
        if (eboot.isFile()) {
            add(dir);
            return; // a game folder is not searched further
        }
        if (level >= depth)
            return;
        // A game package beside other things is a game of its own.
        for (const QFileInfo& f : QDir(dir).entryInfoList({QStringLiteral("*.pkg")}, QDir::Files | QDir::Hidden | QDir::System))
            if (!cancelled(cancel) && looksLikeGamePackage(f.absoluteFilePath(), cancel))
                add(f.absoluteFilePath());
        const QFileInfoList subs = QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
        for (const QFileInfo& s : subs) {
            const QString n = s.fileName().toLower();
            if (n.startsWith(u'$') || skipNames().contains(n))
                continue;
            walk(s.absoluteFilePath(), level + 1);
        }
    };
    for (const QString& r : roots)
        if (QFileInfo(r).isDir())
            walk(QFileInfo(r).absoluteFilePath(), 0);
        else if (isPackagePath(r) && !excluded(r)) // a package added on its own
            add(r);
    std::sort(found.begin(), found.end(), [](const QString& a, const QString& b) { return a.toLower() < b.toLower(); });
    return found;
}

bool plausibleVersion(const QString& v)
{
    static const QRegularExpression re(QStringLiteral("^(\\d+)\\.(\\d\\d)$"));
    const auto m = re.match(v);
    if (!m.hasMatch())
        return false;
    const int n = m.captured(1).toInt();
    return n >= 1 && n <= 30;
}

std::pair<QString, QString> nameFromFolder(const QString& name)
{
    static const QRegularExpression verRe(QStringLiteral("(?<!\\d)(\\d{2}\\.\\d{3}\\.\\d{3})(?!\\d)"));
    static const QRegularExpression junk1(QStringLiteral("(?i)_?backup_\\d{8}_\\d{6}|PPSA\\d{5}|CUSA\\d{5}|-?app0|-?patch0|\\[[^\\]]*\\]"));
    static const QRegularExpression emptyParens(QStringLiteral("\\(\\s*\\)"));
    static const QRegularExpression junk2(QStringLiteral("(?i)\\b(?:v|ver)?\\d{2}\\.\\d{3}(?:\\.\\d{3})?\\b|\\bFW\\s*\\d\\.?xx\\b|\\b\\d\\.?xx\\b"));
    static const QRegularExpression collapse(QStringLiteral("[_\\s\\-\\.]+"));
    QString version;
    const auto vm = verRe.match(name);
    if (vm.hasMatch())
        version = vm.captured(1);
    const QString gap = QStringLiteral(" "); // what goes leaves a space: "Game[DLC]Name" is two words
    QString t = name;
    t.replace(junk1, gap);
    if (!version.isEmpty())
        t.replace(version, gap);
    t.replace(u'_', u' ');
    t.replace(junk2, gap);
    t.replace(emptyParens, gap);
    t.replace(collapse, QStringLiteral(" "));
    static const QString strip = QStringLiteral(" -.()");
    while (!t.isEmpty() && strip.contains(t.front()))
        t.remove(0, 1);
    while (!t.isEmpty() && strip.contains(t.back()))
        t.chop(1);
    return {t, version};
}

Game readGame(const QString& folder) { return readGame(folder, readLedger()); }

Game readGame(const QString& folder, const QJsonArray& ledger)
{
    Game g;
    g.path = QDir::toNativeSeparators(folder);
    g.key = normKey(folder);
    if (isPackagePath(folder)) {
        readPackage(g);
        return g;
    }
    try {
        const QDir dir(folder);
        const QString paramPath = dir.filePath(QStringLiteral("sce_sys/param.json"));
        bool ok = false;
        const QJsonObject param = readJsonObject(paramPath, &ok);
        g.ebootPresent = QFileInfo(dir.filePath(QStringLiteral("eboot.bin"))).isFile();
        const QString icon = dir.filePath(QStringLiteral("sce_sys/icon0.png"));
        if (QFileInfo(icon).isFile())
            g.icon = icon;
        if (ok) {
            g.titleId = param.value(QStringLiteral("titleId")).toString().trimmed().toUpper();
            g.version = param.value(QStringLiteral("contentVersion")).toString().trimmed();
            g.title = paramTitle(param);
            const QString sdk = versionText(param.value(QStringLiteral("sdkVersion")));
            const QString fw = versionText(param.value(QStringLiteral("requiredSystemSoftwareVersion")));
            if (!sdk.isEmpty()) {
                if (plausibleVersion(sdk))
                    g.sdk = sdk;
                else
                    g.notes << FW_TR("param.json sdkVersion reads as %1, which is not an SDK; using eboot.bin").arg(sdk);
            }
            if (!fw.isEmpty()) {
                if (plausibleVersion(fw))
                    g.fw = fw;
                else
                    g.notes << FW_TR("param.json requiredSystemSoftwareVersion reads as %1, which is not a firmware").arg(fw);
            }
        }
        if (g.sdk.isEmpty()) {
            const QString s = ebootSdk(folder);
            if (plausibleVersion(s)) {
                g.sdk = s;
                g.notes << FW_TR("SDK read from eboot.bin (param.json has none or an invalid value)");
            }
        }
        const QString folderName = QFileInfo(folder).fileName();
        if (g.titleId.isEmpty())
            g.titleId = titleIdFromName(folderName);
        if (g.title.isEmpty() || g.version.isEmpty()) {
            const auto [t, v] = nameFromFolder(folderName);
            bool used = false;
            if (g.title.isEmpty() && !t.isEmpty()) {
                g.title = t;
                used = true;
            }
            if (g.version.isEmpty() && !v.isEmpty()) {
                g.version = v;
                used = true;
            }
            if (used)
                g.notes << FW_TR("Title and version read from the folder name (param.json has none)");
        }
        // Already backported: any canonical trio member, by size and SHA-256.
        const QString fakelib = dir.filePath(QStringLiteral("fakelib"));
        int hits = 0, present = 0;
        for (const auto& lib : backport::kCanonicalTrio) {
            const QString p = findOnDisk(fakelib, QString::fromLatin1(lib.name));
            if (p.isEmpty())
                continue;
            ++present;
            const QFileInfo fi(p);
            if (fi.size() != lib.size)
                continue;
            auto h = sha256File(p, {});
            if (h.ok() && h.value().compare(QLatin1String(lib.sha256), Qt::CaseInsensitive) == 0)
                ++hits;
        }
        if (hits > 0) {
            g.alreadyBackported = true;
            g.notes << FW_TR("%1 canonical backport fakelib(s) already present in this folder").arg(hits);
        } else if (present == 3) {
            g.notes << FW_TR("fakelib holds another tool's AGC / AGCDriver / PSML: the build replaces them with this "
                                      "program's set and the originals backup keeps the dump's copies");
        }
        g.appliedRecord = activeLedgerRecord(folder, ledger, true);
    } catch (const std::exception& e) {
        g.error = FW_TR("Error: %1").arg(QString::fromLocal8Bit(e.what()));
    }
    return g;
}

bool liftSdkFromEboot(Game& game)
{
    game.ebootSdkRead = true;
    const auto own = leadingNumber(game.sdk);
    if (game.isPackage || !own)
        return false;
    const QString sdk = ebootSdk(game.path);
    if (!plausibleVersion(sdk) || sdk.section(u'.', 0, 0).toInt() <= *own)
        return false;
    game.notes << FW_TR("param.json says SDK %1, but eboot.bin is built for SDK %2; using eboot.bin").arg(game.sdk, sdk);
    game.sdk = sdk;
    return true;
}

bool ebootCanRaise(const Game& game)
{
    if (game.ebootSdkRead || game.isPackage)
        return false;
    return game.ebootPresent ? *game.ebootPresent : QFileInfo(QDir(game.path).filePath(QStringLiteral("eboot.bin"))).isFile();
}

qint64 executableBytes(const QString& folder, const std::atomic_bool* cancel)
{
    static const QStringList suffixes = {QString(), QStringLiteral("bin"), QStringLiteral("prx"), QStringLiteral("sprx"),
                                         QStringLiteral("elf"), QStringLiteral("self"), QStringLiteral("so")};
    qint64 total = 0;
    QDirIterator it(folder, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (cancelled(cancel))
            break;
        const QFileInfo fi(it.next());
        const QString name = fi.fileName();
        if (name.compare(QLatin1String("param.json"), Qt::CaseInsensitive) == 0) {
            total += fi.size();
            continue;
        }
        if (!suffixes.contains(fi.suffix().toLower()))
            continue;
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray head = f.read(4);
        if (head == QByteArray("\x7f" "ELF", 4) || head == QByteArray("\x4f\x15\x3d\x1d", 4) || head == QByteArray("\x54\x14\xf5\xee", 4))
            total += fi.size();
    }
    return total;
}

// ---- ledger --------------------------------------------------------------------------

namespace {
// The journal a record names, when it can be read and holds an object whose
// state is text; otherwise nullopt ("not known", never "nothing applied").
std::optional<QJsonObject> readJournal(const QJsonObject& record)
{
    const QJsonValue name = record.value(QStringLiteral("journal"));
    if (!name.isString() || name.toString().isEmpty())
        return std::nullopt;
    bool ok = false;
    const QJsonObject j = readJsonObject(name.toString(), &ok);
    if (!ok || (j.contains(QStringLiteral("state")) && !j.value(QStringLiteral("state")).isString()))
        return std::nullopt;
    return j;
}
// An undo that could not put every file back but left none of the backport's
// files in the folder (0.3.5 writes backport_files_left): finished with.
bool undoLeftNothing(const QJsonObject& journal)
{
    return journal.value(QStringLiteral("state")).toString() == QLatin1String("ROLLBACK_INCOMPLETE")
        && journal.value(QStringLiteral("backport_files_left")).isBool() && !journal.value(QStringLiteral("backport_files_left")).toBool();
}
} // namespace

bool isActiveLedgerState(const QString& state)
{
    return state == QLatin1String("APPLIED") || isUnfinishedLedgerState(state);
}

bool isUnfinishedLedgerState(const QString& state)
{
    return state == QLatin1String("IN_PROGRESS") || state == QLatin1String("ROLLBACK_INCOMPLETE") || state == QLatin1String("RESTORING");
}

namespace {
// exporter.safe_member: a path that stays inside the game folder and that
// Windows can use as a file name.
bool isSafeMember(const QString& name)
{
    static const QRegularExpression device(QStringLiteral("^(?:con|prn|aux|nul|conin\\$|conout\\$|(?:com|lpt)[1-9\\x{b9}\\x{b2}\\x{b3}]) *$"),
                                           QRegularExpression::CaseInsensitiveOption);
    if (name.isEmpty() || name.contains(u'\\') || name.contains(u':') || name.startsWith(u'/'))
        return false;
    const QStringList parts = name.split(u'/', Qt::SkipEmptyParts);
    for (const QString& p : parts) {
        if (p == QLatin1String("..") || p.endsWith(u' ') || p.endsWith(u'.') || device.match(p.section(u'.', 0, 0)).hasMatch())
            return false;
        for (const QChar c : p)
            if (c.unicode() < 32 || QStringView(u"<>\"|?*").contains(c))
                return false;
    }
    return !parts.isEmpty();
}

// exporter.find_on_disk: the file `rel` under `root`, each part in any letter
// case; "" when there is none. `unknown` is set when a folder cannot be read.
QString findBelow(const QString& root, const QString& rel, bool* unknown)
{
    QString cur = root;
    const QStringList parts = rel.split(u'/');
    for (const QString& part : parts) {
        const QDir d(cur);
        if (!d.exists())
            return {};
        if (!d.isReadable()) {
            *unknown = true;
            return {};
        }
        const QStringList names = d.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
        QString hit = names.contains(part) ? part : QString();
        for (qsizetype i = 0; hit.isEmpty() && i < names.size(); ++i)
            if (names[i].compare(part, Qt::CaseInsensitive) == 0)
                hit = names[i];
        if (hit.isEmpty())
            return {};
        cur = d.filePath(hit);
    }
    return QFileInfo(cur).isFile() ? cur : QString();
}

// SHA-256 of a file, read again only when it changed. A file changed in the
// last 2 seconds is not remembered: another write within one tick of the clock
// would otherwise keep the old answer. "" when it cannot be read.
QString cachedSha(const QString& path)
{
    static QMutex mutex;
    static QHash<QString, QString> cache;
    const QFileInfo fi(path);
    const QString key = QStringLiteral("%1|%2|%3").arg(path).arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch());
    {
        const QMutexLocker lock(&mutex);
        if (const auto it = cache.constFind(key); it != cache.constEnd())
            return *it;
    }
    const auto h = sha256File(path, {});
    if (!h.ok())
        return {};
    const QString sha = h.value().toLower();
    if (fi.lastModified().msecsTo(QDateTime::currentDateTime()) > 2000) {
        const QMutexLocker lock(&mutex);
        if (cache.size() > 4096)
            cache.clear();
        cache.insert(key, sha);
    }
    return sha;
}

// exporter._derived: the files this program's own PS5 Pro and AMPR / PlayGo
// jobs made from an applied folder (path -> SHA-256s). They count as the
// backport's own.
std::vector<std::pair<QString, QStringList>> derivedFiles(const QJsonObject& from)
{
    std::vector<std::pair<QString, QStringList>> out;
    const QJsonObject d = from.value(QStringLiteral("derived")).toObject();
    for (auto it = d.begin(); it != d.end(); ++it) {
        QStringList shas;
        for (const QJsonValue& v : it.value().toObject().value(QStringLiteral("sha256")).toArray())
            if (!v.toString().isEmpty())
                shas << v.toString();
        if (!it.key().isEmpty() && !shas.isEmpty())
            out.emplace_back(it.key(), shas);
    }
    return out;
}

// exporter._journal_problem: whether an apply journal is complete enough to be
// worked from.
bool journalComplete(const QJsonObject& j)
{
    if (j.value(QStringLiteral("game_dir")).toString().trimmed().isEmpty() || !j.value(QStringLiteral("ops")).isArray())
        return false;
    for (const QJsonValue& v : j.value(QStringLiteral("ops")).toArray()) {
        const QJsonObject op = v.toObject();
        const QString action = op.value(QStringLiteral("action")).toString();
        const QJsonValue renameTo = op.value(QStringLiteral("rename_to"));
        if (!op.value(QStringLiteral("rel")).isString() || !op.value(QStringLiteral("new_sha256")).isString()
            || (action != QLatin1String("replaced") && action != QLatin1String("added"))
            || !(renameTo.isUndefined() || renameTo.isNull() || renameTo.isString())
            || (action == QLatin1String("replaced") && !op.value(QStringLiteral("original_sha256")).isString()))
            return false;
    }
    const QJsonValue dirs = j.value(QStringLiteral("created_dirs"));
    if (dirs.isUndefined())
        return true;
    const QJsonArray list = dirs.toArray();
    return dirs.isArray() && std::all_of(list.begin(), list.end(), [](const QJsonValue& v) { return v.isString(); });
}

// exporter._holds_backport_files: whether a file of this apply is in the game
// folder with the backport's bytes, under any of its names. True when that
// cannot be told.
bool holdsBackportFiles(const QJsonObject& journal)
{
    const QString game = journal.value(QStringLiteral("game_dir")).toString();
    auto holds = [&game](const QString& name, const QStringList& shas) {
        if (!isSafeMember(name) || !within(QDir(game).filePath(name), game))
            return true;
        bool unknown = false;
        const QString disk = findBelow(game, name, &unknown);
        if (disk.isEmpty())
            return unknown;
        const QString sha = cachedSha(disk);
        return sha.isEmpty() || shas.contains(sha);
    };
    for (const QJsonValue& v : journal.value(QStringLiteral("ops")).toArray()) {
        const QJsonObject op = v.toObject();
        for (const char* key : {"rel", "rename_to"}) {
            const QString name = op.value(QLatin1String(key)).toString();
            if (name.isEmpty())
                continue;
            for (const QString& n : {name, name + QStringLiteral(".d97case")}) // the second: an interrupted rename
                if (holds(n, {op.value(QStringLiteral("new_sha256")).toString()}))
                    return true;
        }
    }
    for (const auto& [rel, shas] : derivedFiles(journal))
        if (holds(rel, shas))
            return true;
    return false;
}

// ledger._state: the state a readable journal stands for. PREPARING normally
// means that nothing was written, but the write of the next state can be lost
// (a power cut, a backup drive that drops out): with files of the apply in the
// folder it is an unfinished apply.
QString effectiveState(const QJsonObject& journal, const QString& fallback = {})
{
    const QString state = journal.value(QStringLiteral("state")).toString(fallback);
    if (state != QLatin1String("PREPARING") || !journalComplete(journal) || journal.value(QStringLiteral("ops")).toArray().isEmpty())
        return state;
    return holdsBackportFiles(journal) ? QStringLiteral("IN_PROGRESS") : state;
}

// ledger._files_still_applied: whether at least one file the apply wrote is in
// the folder with the bytes it wrote. The careful answer (true) stands when
// nothing names the files, the folder cannot be reached or a file cannot be read.
bool filesStillApplied(const QString& gameDir, const QJsonObject& row, const QJsonObject& journal)
{
    struct Applied {
        QString rel;
        QStringList shas;
        std::optional<qint64> size;
    };
    std::vector<Applied> files;
    const QJsonObject sizes = row.value(QStringLiteral("sizes")).toObject();
    auto sizeOf = [&sizes](const QString& rel) -> std::optional<qint64> {
        const QJsonValue v = sizes.value(rel);
        return v.isDouble() ? std::optional<qint64>(v.toInteger(-1)) : std::nullopt;
    };
    auto add = [&files](const QString& rel, const QString& sha, std::optional<qint64> size) {
        const bool known = std::any_of(files.begin(), files.end(), [&rel](const Applied& a) { return a.rel == rel; });
        if (!rel.isEmpty() && !known)
            files.push_back({rel, {sha}, size});
    };
    const QJsonObject recorded = row.value(QStringLiteral("files")).toObject();
    for (auto it = recorded.begin(); it != recorded.end(); ++it)
        if (it.value().isString())
            add(it.key(), it.value().toString(), sizeOf(it.key()));
    for (const QJsonValue& v : journal.value(QStringLiteral("ops")).toArray()) {
        const QJsonObject op = v.toObject();
        if (!op.value(QStringLiteral("new_sha256")).isString())
            continue;
        for (const char* key : {"rel", "rename_to"})
            add(op.value(QLatin1String(key)).toString(), op.value(QStringLiteral("new_sha256")).toString(),
                sizeOf(op.value(QStringLiteral("rel")).toString()));
    }
    if (files.empty() || !QFileInfo(gameDir).isDir())
        return true;
    for (const QJsonObject& from : {row, journal})
        for (const auto& [rel, shas] : derivedFiles(from))
            files.push_back({rel, shas, std::nullopt});
    for (const Applied& a : files) {
        bool unknown = false;
        const QString disk = findBelow(gameDir, a.rel, &unknown);
        if (unknown)
            return true;
        if (disk.isEmpty() || (a.size && QFileInfo(disk).size() != *a.size))
            continue;
        const QString sha = cachedSha(disk);
        if (sha.isEmpty() || a.shas.contains(sha))
            return true;
    }
    return false;
}
} // namespace

QJsonArray readLedger(QString* problem)
{
    QByteArray bytes;
    QString why;
    const FileRead read = readWholeFile(folders().ledgerPath, {10, 20, 50, 100, 200}, kMaxLedgerBytes, &bytes, &why);
    if (problem)
        *problem = read != FileRead::Unreadable
            ? QString()
            : FW_TR("The record of applied backports (%1) cannot be read right now (%2), so this program cannot tell whether "
                    "this game folder already holds a backport. Nothing was changed. Close other programs that may be using "
                    "that file, then try again.")
                  .arg(QDir::toNativeSeparators(folders().ledgerPath), why);
    QJsonArray out;
    if (read != FileRead::Ok)
        return out;
    const auto doc = JsonReader(withoutBom(bytes)).document();
    const Json* rows = doc ? doc->find(QStringLiteral("applied")) : nullptr;
    if (rows && rows->type == Json::List)
        for (const Json& r : rows->items)
            if (r.type == Json::Object) // a damaged or hand-edited row is left out
                out.append(toQJson(r));
    return out;
}

QJsonObject activeLedgerRecord(const QString& gameDir) { return activeLedgerRecord(gameDir, readLedger()); }

QJsonObject activeLedgerRecord(const QString& gameDir, const QJsonArray& ledger, bool checkFiles)
{
    const QString key = normKey(gameDir);
    for (qsizetype i = ledger.size() - 1; i >= 0; --i) { // the newest is the last
        QJsonObject r = ledger.at(i).toObject();
        const QString recorded = r.value(QStringLiteral("state")).toString();
        if (!isActiveLedgerState(recorded) || normKey(r.value(QStringLiteral("game_dir")).toString()) != key)
            continue;
        // A readable journal has the last word (an apply whose restore was
        // started says RESTORING there); an unreadable one keeps the folder
        // flagged by its record while the applied files are there.
        const auto j = readJournal(r);
        if (j) {
            if (undoLeftNothing(*j))
                continue;
            const QString state = effectiveState(*j, recorded);
            if (!isActiveLedgerState(state))
                continue;
            r.insert(QStringLiteral("state"), state);
            if (isUnfinishedLedgerState(state))
                return r;
        }
        if (!checkFiles || filesStillApplied(gameDir, r, j.value_or(QJsonObject())))
            return r;
    }
    return {};
}

std::vector<QJsonObject> unfinishedApplies(int quietSeconds)
{
    std::vector<QJsonObject> out;
    const QDateTime now = QDateTime::currentDateTime();
    const QJsonArray ledger = readLedger();
    for (const QJsonValue& v : ledger) {
        QJsonObject r = v.toObject();
        if (!isActiveLedgerState(r.value(QStringLiteral("state")).toString()))
            continue;
        const auto j = readJournal(r);
        if (!j)
            continue;
        const QString js = effectiveState(*j);
        if (!isUnfinishedLedgerState(js) || undoLeftNothing(*j))
            continue;
        // A game folder that is gone has nothing to restore into.
        QString gameDir = j->value(QStringLiteral("game_dir")).toString();
        if (gameDir.isEmpty())
            gameDir = r.value(QStringLiteral("game_dir")).toString();
        if (!gameDir.isEmpty() && !QFileInfo(gameDir).isDir())
            continue;
        r.insert(QStringLiteral("state"), js);
        // Keys only PS5 Backport GUI 0.3.5 writes: that program knows this journal best.
        r.insert(QStringLiteral("written_by_035"), j->contains(QStringLiteral("worker_started")) || j->contains(QStringLiteral("backport_files_left"))
                                                       || j->contains(QStringLiteral("derived")) || j->contains(QStringLiteral("record_derived")));
        const QString journal = r.value(QStringLiteral("journal")).toString();
        // A journal that was written a moment ago belongs to an apply that is
        // most likely still running (in the standalone PS5 Backport GUI).
        const QDateTime written = QFileInfo(journal).lastModified();
        if (quietSeconds > 0 && written.isValid() && written.secsTo(now) < quietSeconds)
            continue;
        out.push_back(r);
    }
    return out;
}

std::vector<QJsonObject> interruptedApplies()
{
    // The ledger cannot tell an interrupted apply from one in progress in
    // another program, so nothing is offered while that program runs.
    if (foreignEngineRunning())
        return {};
    return unfinishedApplies(kApplyQuietSeconds);
}

// ---- settings ------------------------------------------------------------------------

std::optional<Console> cleanConsole(const Console& console)
{
    const QString firmware = consolefw::norm(console.firmware);
    if (firmware.isEmpty())
        return std::nullopt;
    return Console{oneLine(console.name, kMaxConsoleName), firmware, knownModel(console.model)};
}

QList<Console> cleanConsoles(const QList<Console>& consoles)
{
    QList<Console> out;
    for (const Console& c : consoles)
        if (const auto clean = cleanConsole(c); clean && !out.contains(*clean))
            out << *clean;
    return out.mid(0, kMaxConsoles);
}

QString consoleModelText(const QString& model)
{
    if (model == QLatin1String("ps5"))
        return FW_TR("PS5 (original)");
    if (model == QLatin1String("slim"))
        return QStringLiteral("PS5 Slim");
    if (model == QLatin1String("pro"))
        return QStringLiteral("PS5 Pro");
    return FW_TR("Model not set");
}

QString consoleLabel(const Console& console)
{
    QStringList parts;
    if (!console.name.isEmpty())
        parts << console.name;
    parts << QStringLiteral("FW ") + console.firmware << consoleModelText(console.model);
    return parts.join(QStringLiteral(" \u00b7 "));
}

Settings loadSettings(SettingsFile* state, QString* error)
{
    Settings s;
    const SettingsRead read = readSettings();
    if (state)
        *state = read.state;
    if (error)
        *error = read.why;
    const Json& o = read.object;
    if (const Json* roots = o.find(QStringLiteral("scan_roots")); roots && roots->type == Json::List)
        for (const Json& r : roots->items)
            if (r.type == Json::Text && !r.text.trimmed().isEmpty())
                s.scanRoots << QDir::toNativeSeparators(r.text);
    s.outputDir = nativeFolder(o.textAt("output_dir"));
    s.backupDir = nativeFolder(o.textAt("backup_dir"));
    if (const auto depth = wholeNumber(o.find(QStringLiteral("scan_depth"))))
        s.scanDepth = int(std::clamp<qint64>(*depth, 1, 12));
    s.consoleFw = consolefw::norm(o.textAt("console_fw"));
    s.consoleModel = knownModel(o.textAt("console_model"));
    s.consoleName = oneLine(o.textAt("console_name"), kMaxConsoleName);
    if (const Json* saved = o.find(QStringLiteral("consoles")); saved && saved->type == Json::List)
        for (const Json& c : saved->items)
            s.consoles << Console{c.textAt("name"), c.textAt("firmware"), c.textAt("model")};
    s.consoles = cleanConsoles(s.consoles);
    s.fpkgCli = o.textAt("fpkg_cli");
    if (const Json* update = o.find(QStringLiteral("update_pkg")))
        s.updatePkg = update->type == Json::Bool && update->boolean;
    return s;
}

QString settingsProblem(SettingsFile state, const QString& error)
{
    const QString file = QDir::toNativeSeparators(folders().settingsPath);
    if (state == SettingsFile::Unreadable)
        return FW_TR("The settings file (%1) is there but could not be read (%2). This run uses the default settings, and "
                     "that file is left as it is: nothing is saved over it until it can be read again.")
            .arg(file, error);
    if (state == SettingsFile::Damaged)
        return FW_TR("The settings file (%1) is damaged (not the expected JSON), so this run uses the default settings. "
                     "When settings are next saved it is kept beside the new one as settings.json.damaged-<time>: your "
                     "folders may still be readable in it.")
            .arg(file);
    return {};
}

bool saveSettings(const Settings& s, int keys, QString* error)
{
    auto refuse = [error](const QString& why) {
        if (error)
            *error = why;
        return false;
    };
    QString err;
    if (!ensureFolders(&err))
        return refuse(err);
    // The file is shared with the standalone program: start from what it holds
    // right now and change only the asked keys, so nothing that program wrote
    // since (or a key this app does not know) is lost.
    const QString path = folders().settingsPath;
    const SettingsRead read = readSettings();
    if (read.state == SettingsFile::Unreadable)
        return refuse(FW_TR("%1 cannot be read (%2); it was left as it is").arg(QDir::toNativeSeparators(path), read.why));
    if (read.state != SettingsFile::Ok)
        keys = AllSettingsKeys; // nothing to merge into
    Json file = read.object;
    const Json* number = file.find(QStringLiteral("schema"));
    const bool hasSchema = wholeNumber(number).value_or(0) >= kSettingsSchema;
    const Json schema = hasSchema ? *number : Json::fromInt(kSettingsSchema); // a newer version's number stays
    if (!hasSchema)
        for (const char* retired : {"pro_fix", "pssr2"})
            file.remove(QLatin1String(retired));

    auto text = [](const QString& t) { return Json::fromText(t); };
    Json roots = Json::empty(Json::List), consoles = Json::empty(Json::List);
    for (const QString& r : s.scanRoots)
        roots.items.push_back(text(QDir::toNativeSeparators(r)));
    for (const Console& c : cleanConsoles(s.consoles)) {
        Json one = Json::empty(Json::Object);
        one.set(QStringLiteral("name"), text(c.name));
        one.set(QStringLiteral("firmware"), text(c.firmware));
        one.set(QStringLiteral("model"), text(c.model));
        consoles.items.push_back(one);
    }
    // Every key of the list in its order, then the unknown ones. A key this
    // save does not change (`flag`, its SettingsKey, is not asked for; 0: never
    // changed here) stays as the file has it, or gets its default when missing.
    struct Key {
        const char* name;
        int flag;
        Json fallback, value;
    };
    const Json noText = text({}), noList = Json::empty(Json::List);
    const Key known[] = {
        {"scan_roots", ScanRootsKey, noList, roots},
        {"output_dir", OutputDirKey, noText, text(nativeFolder(s.outputDir))},
        {"backup_dir", BackupDirKey, noText, text(nativeFolder(s.backupDir))},
        {"scan_depth", ScanDepthKey, Json::fromInt(6), Json::fromInt(std::clamp(s.scanDepth, 1, 12))},
        {"klog_ip", 0, noText, {}},
        {"klog_port", 0, Json::fromInt(3232), {}},
        {"klog_reconnect_ms", 0, Json::fromInt(1000), {}},
        {"klog_max_lines", 0, Json::fromInt(5000), {}},
        {"geometry", 0, noText, {}},
        {"console_fw", ConsoleKey, noText, text(consolefw::norm(s.consoleFw))},
        {"console_model", ConsoleKey, noText, text(knownModel(s.consoleModel))},
        {"console_name", ConsoleKey, noText, text(oneLine(s.consoleName, kMaxConsoleName))},
        {"consoles", ConsoleKey, noList, consoles},
        {"fpkg_cli", PackagesKey, noText, text(s.fpkgCli.trimmed())},
        {"update_pkg", PackagesKey, Json::fromBool(false), Json::fromBool(s.updatePkg)},
    };
    Json out = Json::empty(Json::Object);
    out.set(QStringLiteral("schema"), schema);
    for (const Key& k : known) {
        const QString name = QLatin1String(k.name);
        const Json* have = file.find(name);
        out.set(name, (keys & k.flag) ? k.value : have ? *have : k.fallback);
    }
    for (qsizetype i = 0; i < file.keys.size(); ++i)
        if (!out.keys.contains(file.keys[i]))
            out.set(file.keys[i], file.items[size_t(i)]);
    QByteArray bytes;
    dumpJson(out, bytes);
#ifdef Q_OS_WIN
    bytes.replace("\n", "\r\n"); // that program writes the file in text mode
#endif

    QString kept;
    if (read.state == SettingsFile::Damaged) {
        const QString stem = QStringLiteral("%1.damaged-%2").arg(path, QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
        kept = stem;
        for (int n = 2; QFileInfo::exists(kept); ++n)
            kept = QStringLiteral("%1-%2").arg(stem).arg(n);
        QString why;
        if (!renameWithoutCopying(path, kept, &why, 3))
            return refuse(FW_TR("%1 is damaged and could not be set aside (%2); nothing was saved").arg(QDir::toNativeSeparators(path), why));
    }
    const auto st = writeFileAtomic(path, bytes);
    if (st.ok())
        return true;
    if (!kept.isEmpty())
        (void)renameWithoutCopying(kept, path, nullptr, 3);
    return refuse(st.error().message);
}

bool saveSettings(const Settings& s) { return saveSettings(s, AllSettingsKeys, nullptr); }

// ---- preflight -----------------------------------------------------------------------

namespace {
std::function<qint64(const QString&)>& freeProbeForTests()
{
    static std::function<qint64(const QString&)> f;
    return f;
}
qint64 freeBytes(QString p)
{
    if (const auto& probe = freeProbeForTests())
        return probe(p);
    QFileInfo fi(p);
    while (!fi.exists()) {
        const QString parent = fi.absolutePath();
        if (parent == fi.absoluteFilePath() || parent.isEmpty())
            return 0;
        fi = QFileInfo(parent);
    }
    return QStorageInfo(fi.absoluteFilePath()).bytesAvailable();
}
// Free space the engine needs, per byte of the largest game's executables: its
// working folder peaked at 8.4 times, and its input ZIPs come on top.
constexpr qint64 kEngineSpaceFactor = 10;
QString gb(qint64 b) { return QString::number(double(b) / 1e9, 'f', 1); }
// Two existing folders on one volume (a junction counts as the volume it points to).
bool sameVolume(const QString& a, const QString& b)
{
    const QStorageInfo va(a), vb(b);
    if (!va.isValid() || !vb.isValid())
        return false;
    return va.rootPath().compare(vb.rootPath(), Qt::CaseInsensitive) == 0;
}
} // namespace

void setFreeSpaceProbeForTests(std::function<qint64(const QString&)> probe) { freeProbeForTests() = std::move(probe); }

SpaceNeed spaceNeed(qint64 executableBytes)
{
    // The backup holds the loose originals and their ZIP (PS5 Backport GUI 0.3.5: 1.6, was 1.1).
    return {qint64(double(executableBytes) * 2.2) + 50LL * 1024 * 1024, qint64(double(executableBytes) * 1.6) + 20LL * 1024 * 1024};
}

std::optional<int> sdkCeiling(const QString& gameSdk, int target, bool allowRaise)
{
    const auto own = leadingNumber(gameSdk);
    if (allowRaise || target <= 4 || !own || target <= *own)
        return std::nullopt;
    return std::max(4, *own);
}

Preflight preflight(const QString& output, const QString& backup, const QStringList& games, const std::atomic_bool* cancel,
                    const QString& fpkgCli)
{
    Preflight r;
    qint64 est = 0, largest = 0;
    for (const QString& g : games) {
        const qint64 b = isPackagePath(g) ? kPackageEstimate : executableBytes(g, cancel);
        est += b;
        largest = std::max(largest, b);
    }
    const SpaceNeed need = spaceNeed(est);
    const qint64 needOut = need.output, needBak = need.backup;
    const QString home = engineHome();
    // One whole sentence per folder and problem (the texts are shown and translated).
    struct Dest {
        QString dir;
        qint64 need;
        QString notSet, notFull, insideGame, gameInside, insideEngine, cannotCreate, cannotWrite, noSpace, lowSpace;
    };
    const Dest dests[] = {
        {output, needOut, FW_TR("Backport output folder is not set."), FW_TR("Backport output folder must be a full path: %1"),
         FW_TR("The backport output folder is inside the game folder %1."),
         FW_TR("The game folder %1 is inside the backport output folder."),
         FW_TR("The backport output folder is inside the program's engine folder."),
         FW_TR("Cannot write to the backport output folder %1: the folder cannot be created"),
         FW_TR("Cannot write to the backport output folder %1: %2"),
         FW_TR("Not enough free space for the backport output folder: about %1 GB needed, %2 GB free."),
         FW_TR("Free space on the backport output drive is low (%1 GB).")},
        {backup, needBak, FW_TR("Originals backup folder is not set."), FW_TR("Originals backup folder must be a full path: %1"),
         FW_TR("The originals backup folder is inside the game folder %1."),
         FW_TR("The game folder %1 is inside the originals backup folder."),
         FW_TR("The originals backup folder is inside the program's engine folder."),
         FW_TR("Cannot write to the originals backup folder %1: the folder cannot be created"),
         FW_TR("Cannot write to the originals backup folder %1: %2"),
         FW_TR("Not enough free space for the originals backup folder: about %1 GB needed, %2 GB free."),
         FW_TR("Free space on the originals backup drive is low (%1 GB).")},
    };
    // The two folders: the first problems found end this part (nothing is ever
    // created at a refused place), not the checks below it.
    const auto checkDestinations = [&] {
        for (const Dest& t : dests) {
            if (t.dir.isEmpty())
                r.errors << t.notSet;
            else if (!isFullPath(t.dir))
                r.errors << t.notFull.arg(t.dir);
        }
        if (!r.errors.isEmpty())
            return;
        if (sameOrInside(output, backup) || sameOrInside(backup, output))
            r.errors << FW_TR("The backport output folder and the originals backup folder must be separate (not the same "
                              "folder and not inside each other).");
        for (const QString& g : games) {
            for (const Dest& t : dests) {
                if (sameOrInside(t.dir, g))
                    r.errors << t.insideGame.arg(g);
                if (sameOrInside(g, t.dir))
                    r.errors << t.gameInside.arg(g);
            }
        }
        for (const Dest& t : dests)
            if (sameOrInside(t.dir, home))
                r.errors << t.insideEngine;
        if (!r.errors.isEmpty())
            return;
        for (const Dest& t : dests) {
            const QString& d = t.dir;
            if (!QDir().mkpath(d)) {
                r.errors << t.cannotCreate.arg(d);
                continue;
            }
            const QString probe = QDir(d).filePath(QStringLiteral(".d97_write_test_%1").arg(QCoreApplication::applicationPid()));
            QFile pf(probe);
            if (!pf.open(QIODevice::WriteOnly) || pf.write("ok") != 2) {
                r.errors << t.cannotWrite.arg(d, pf.errorString());
                pf.close();
                QFile::remove(probe); // it may have been created before the write failed
                continue;
            }
            pf.close();
            QFile::remove(probe);
            const qint64 free = freeBytes(d);
            if (free < t.need)
                r.errors << t.noSpace.arg(gb(t.need), gb(free));
            else if (free < t.need * 2)
                r.warnings << t.lowSpace.arg(gb(free));
        }
        // Each folder fits on its own; on one drive they share its free space.
        if (r.errors.isEmpty() && sameVolume(output, backup)) {
            const qint64 free = freeBytes(output);
            if (free < needOut + needBak)
                r.errors << FW_TR("Not enough free space: the backport output folder and the originals backup folder are on the same "
                                  "drive and together need about %1 GB (%2 GB free).")
                                .arg(gb(needOut + needBak), gb(free));
        }
    };
    checkDestinations();
    const qint64 engineFree = freeBytes(home);
    if (engineFree > 0 && engineFree < largest * kEngineSpaceFactor + 500LL * 1024 * 1024) {
        const QString root = QStorageInfo(QFileInfo(home).exists() ? home : QFileInfo(home).absolutePath()).rootPath();
        QString drive = QDir::toNativeSeparators(root);
        while (drive.endsWith(u'\\'))
            drive.chop(1);
        r.errors << FW_TR("Not enough free space for the backport engine's working files on %1 (%2 GB free).")
                        .arg(drive.isEmpty() ? QDir::toNativeSeparators(home) : drive, gb(engineFree));
    }
    bool packages = false;
    for (const QString& g : games) {
        if (isPackagePath(g)) {
            packages = true;
            if (const QString problem = packageProblem(g, g); !problem.isEmpty())
                r.errors << problem;
        } else if (!QFileInfo(QDir(g).filePath(QStringLiteral("eboot.bin"))).isFile()) {
            r.errors << FW_TR("%1 is no longer a game folder (no eboot.bin).").arg(g);
        }
    }
    if (packages) {
        QString why;
        if (locateFpkgCli(fpkgCli, &why).isEmpty())
            r.errors << FW_TR("Ticked game packages (.pkg) are read with fpkg-cli.") + u' ' + why;
    }
    return r;
}

// ---- AMPR / PlayGo -------------------------------------------------------------------

const std::vector<Variant>& variants()
{
    static const std::vector<Variant> v = {
        {QStringLiteral("82484486"), QStringLiteral("ampr"), FW_TR_NOOP("Known-good AMPR (82484486)"),
         FW_TR_NOOP("The AMPR the backport engine adds to Unity games that have none (BLUE REFLECTION, Trails through "
                        "Daybreak II and others confirmed on base 4.50). Try it first for Unity games."),
         QStringLiteral("experimental_outputs/known_good_fakelibs/libSceAmpr.sprx (pinned control)"),
         FW_TR_NOOP("unknown (community fakelib)"), 218678,
         QStringLiteral("8248448608f36d8c937c77bd35b9b5b037b14d781544a14a39491a9bf88bc83b")},
        {QStringLiteral("0aadd31d"), QStringLiteral("ampr"), QStringLiteral("Unreal Engine AMPR (0aadd31d)"),
         FW_TR_NOOP("The AMPR shipped with South of Midnight V3 and Borderlands 4 V2, both confirmed on base 4.50. Try it "
                        "for Unreal Engine games that load no content or play no audio (apr_resolve_vnode error 25 in the klog)."),
         QStringLiteral("FW 4xx PPSA29642 South of Midnight (01.001.000) backport files.zip"),
         FW_TR_NOOP("unknown (community fakelib)"), 303878,
         QStringLiteral("0aadd31dbe72c080d18f710fac6faf79d8fc99546c2d622f8d12cadae94a1e37")},
        {QStringLiteral("2feef6a2"), QStringLiteral("ampr"), QStringLiteral("drakmor ampr_emu 0.4.2.1 AMPR (2feef6a2)"),
         FW_TR_NOOP("drakmor's AMPR emulator, release 0.4.2.1 (folder variant). Fixed DAVE THE DIVER's start-up crash on "
                        "base 4.50 together with its PlayGo (below). Try it when a game stops right after launch with "
                        "0xa0020104 and the dump brought its own fakelib folder."),
         QStringLiteral("https://github.com/drakmor/ampr_emu (release 0.4.2.1)"),
         FW_TR_NOOP("GPL-3.0 (drakmor/ampr_emu); redistributed unchanged"), 325296,
         QStringLiteral("2feef6a2ed2d4a12b4f60a0d29b62bca003b9bce31f2702a008a9d68a93eac83")},
        {QStringLiteral("a0f20f40"), QStringLiteral("playgo"), FW_TR_NOOP("Known-good PlayGo (a0f20f40)"),
         FW_TR_NOOP("The PlayGo stub used in eight delivered backports (Unity and others; Street Fighter 6 Year 4 DLC on "
                        "Pro 13.20 among them). Try it first."),
         QStringLiteral("experimental_outputs/known_good_fakelibs/libScePlayGo.sprx (pinned control)"),
         FW_TR_NOOP("unknown (community fakelib)"), 11590,
         QStringLiteral("a0f20f40107713523ba1a3a0281fb7c4e238b2b5d3fda9354119352d9393d2f0")},
        {QStringLiteral("f5fdb0ed"), QStringLiteral("playgo"), QStringLiteral("drakmor ampr_emu 0.4.2.1 PlayGo (f5fdb0ed)"),
         FW_TR_NOOP("The PlayGo that ships with drakmor's ampr_emu 0.4.2.1. Use it together with that AMPR (DAVE THE "
                        "DIVER, base 4.50)."),
         QStringLiteral("https://github.com/drakmor/ampr_emu (release 0.4.2.1)"),
         FW_TR_NOOP("GPL-3.0 (drakmor/ampr_emu); redistributed unchanged"), 18150,
         QStringLiteral("f5fdb0ed6cc7413e6dcac79a62e0efd8cfbae04cca0bf932e7a741aed850d213")},
    };
    return v;
}

QString shortLabel(const QString& label, bool userFile, const QString& sha8)
{
    if (userFile)
        return QStringLiteral("file %1").arg(sha8);
    QString s = label;
    const int paren = s.indexOf(QStringLiteral(" ("));
    QString hash;
    if (paren >= 0) {
        hash = s.mid(paren + 2).chopped(s.endsWith(u')') ? 1 : 0);
        s = s.left(paren);
    }
    s.replace(QStringLiteral("Known-good AMPR"), QStringLiteral("known-good"));
    s.replace(QStringLiteral("Known-good PlayGo"), QStringLiteral("known-good"));
    s.remove(QStringLiteral(" AMPR"));
    s.remove(QStringLiteral(" PlayGo"));
    s.replace(QStringLiteral("Unreal Engine"), QStringLiteral("UE"));
    if (s.contains(QStringLiteral("known-good")) || s.startsWith(QStringLiteral("UE")))
        s += u' ' + hash;
    return s.trimmed();
}

UserLibrary checkUserLibrary(const QString& path, const QString& kind)
{
    UserLibrary u;
    const QString name = QFileInfo(path).fileName();
    QFile f(toLongPath(path));
    if (!f.open(QIODevice::ReadOnly)) {
        u.error = FW_TR("%1: cannot be read (%2)").arg(name, f.errorString());
        return u;
    }
    // Every known AMPR / PlayGo library is well below 1 MiB; anything far
    // larger is not one, and is not read into memory to find that out.
    if (constexpr qint64 limit = 64LL << 20; f.size() > limit) {
        u.error = FW_TR("%1 is too large to be a library (over %2 MiB)").arg(name).arg(limit >> 20);
        return u;
    }
    const QByteArray data = f.readAll();
    if (data.startsWith(QByteArray("\x7f" "ELF", 4))) {
        u.error = FW_TR("%1 is a plain ELF, not a signed library. A decoded copy (for example one downloaded from a "
                                 "console over FTP) does not load on the console. Use the signed .sprx from the library's own release.")
                      .arg(name);
        return u;
    }
    if (!data.startsWith(QByteArray("\x4f\x15\x3d\x1d", 4)) && !data.startsWith(QByteArray("\x54\x14\xf5\xee", 4))) {
        u.error = FW_TR("%1 is not a signed PS5 library (.sprx)").arg(name);
        return u;
    }
    if (data.size() < 64) {
        u.error = FW_TR("%1 is too small to be a library").arg(name);
        return u;
    }
    const QString sha = QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    u.sha8 = sha.left(8);
    for (const Variant& v : variants()) {
        if (v.sha256 == sha) {
            if (v.kind != kind) {
                const QString theirs = v.kind == QLatin1String("ampr") ? QStringLiteral("AMPR") : QStringLiteral("PlayGo");
                const QString want = kind == QLatin1String("ampr") ? QStringLiteral("AMPR") : QStringLiteral("PlayGo");
                u.error = FW_TR("%1 is the bundled %2 library %3, not a %4 library").arg(name, theirs, i18n::translate(v.label), want);
                return u;
            }
            u.ok = true;
            u.label = i18n::translate(v.label);
            return u;
        }
    }
    u.ok = true;
    u.label = FW_TR("your file %1 (%2)").arg(name, u.sha8);
    return u;
}

// ---- support ZIP (support.py) --------------------------------------------------------

namespace {
constexpr qint64 kSupportMaxFile = 64LL << 20; // larger files are left out
constexpr int kSupportMaxRuns = 60;            // newest run folders included
constexpr qint64 kSniff = 64LL << 10;          // enough of a file to tell whether it is text
const QString kContentsName = QStringLiteral("contents.txt");

// re.sub with a function: everything `re` matches is replaced by fn(match).
template <typename Fn>
QString substitute(const QString& s, const QRegularExpression& re, Fn fn)
{
    QString out;
    qsizetype last = 0;
    auto it = re.globalMatch(s);
    if (!it.hasNext())
        return s;
    out.reserve(s.size());
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        out += QStringView(s).sliced(last, m.capturedStart() - last);
        out += fn(m);
        last = m.capturedEnd();
    }
    out += QStringView(s).sliced(last);
    return out;
}

// Every way the home folder is written in logs and reports: native, forward
// slashes, inside JSON (doubled backslashes, \uXXXX), in a quoted text inside
// JSON, the 8.3 short name, as Git Bash and WSL write it, inside a file URL.
QStringList homeSpellings(const QString& home)
{
    QStringList bases{home};
#ifdef Q_OS_WIN
    wchar_t buf[1024];
    const DWORD n = GetShortPathNameW(home.toStdWString().c_str(), buf, 1024);
    if (n > 0 && n < 1024)
        bases << QString::fromWCharArray(buf, int(n));
#endif
    QStringList forms;
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:[\\\\/]"));
    for (const QString& base : std::as_const(bases)) {
        QString forward = base;
        forward.replace(u'\\', u'/');
        for (const QString& v : {base, QDir::toNativeSeparators(base), forward}) {
            const QString j = jsonEscaped(v, false);
            forms << v << j << jsonEscaped(v, true) << jsonEscaped(j, false) << jsonEscaped(j, true);
        }
        if (drive.match(base).hasMatch()) {
            const QString rest = base.left(1).toLower() + forward.mid(2);
            forms << u'/' + rest << QStringLiteral("/mnt/") + rest;
        }
        forms << QString::fromLatin1(QUrl::toPercentEncoding(forward, "/:")) << QString::fromLatin1(QUrl::toPercentEncoding(forward, "/"));
    }
    forms.removeDuplicates();
    forms.removeIf([](const QString& f) { return f.size() < 4; });
    std::sort(forms.begin(), forms.end(), [](const QString& a, const QString& b) { return a.size() > b.size(); });
    return forms;
}

// support.redact. The patterns are the original's and work on bytes: the text
// is looked at as Latin-1, one character for each byte.
class Redactor {
public:
    explicit Redactor(QString home)
    {
        if (home.isEmpty())
            home = QDir::toNativeSeparators(QDir::homePath());
        while (home.endsWith(u'\\') || home.endsWith(u'/'))
            home.chop(1);
        if (home.size() < 4)
            return;
        QStringList forms;
        for (const QString& f : homeSpellings(home))
            forms << QRegularExpression::escape(QString::fromLatin1(f.toUtf8()));
        // Not when the name goes on: C:\Users\Jo is not the start of C:\Users\John.
        m_home = pattern(QStringLiteral("(?:%1)(?![\\w-])").arg(forms.join(u'|')));
#ifdef Q_OS_WIN
        m_home.setPatternOptions(QRegularExpression::CaseInsensitiveOption);
#endif
    }

    QByteArray text(const QByteArray& data) const
    {
        QString s = QString::fromLatin1(data);
        if (!m_home.pattern().isEmpty())
            s = substitute(s, m_home, [](const auto&) { return QStringLiteral("~"); });
        s = substitute(s, windowsUser(), [](const QRegularExpressionMatch& m) {
            static const QStringList shared = {QStringLiteral("public"), QStringLiteral("default"), QStringLiteral("default user"),
                                               QStringLiteral("all users")};
            return shared.contains(m.captured(QStringLiteral("name")).toLower()) ? m.captured() : m.captured(QStringLiteral("pre")) + kUser;
        });
        s = substitute(s, unixUser(), [&s](const QRegularExpressionMatch& m) {
            static const QRegularExpression afterDrive(QStringLiteral("(?:^|[^A-Za-z0-9])[A-Za-z]:$"));
            const qsizetype at = m.capturedStart(), from = std::max<qsizetype>(0, at - 3);
            if (m.captured(QStringLiteral("name")) == QLatin1String("Shared") || afterDrive.match(s.mid(from, at - from)).hasMatch())
                return m.captured(); // C:/Users/... is the pattern's above
            return m.captured(QStringLiteral("pre")) + kUser;
        });
        s = substitute(s, mediaUser(), [](const QRegularExpressionMatch& m) { return m.captured(QStringLiteral("pre")) + kUser; });
        s = substitute(s, share(), [](const QRegularExpressionMatch& m) {
            static const QStringList userShares = {QStringLiteral("users"), QStringLiteral("user"), QStringLiteral("home"),
                                                   QStringLiteral("homes"), QStringLiteral("profiles")};
            const QString u = m.captured(QStringLiteral("u"));
            QString out = u + u + QStringLiteral("<host>") + u + QStringLiteral("<share>");
            if (m.capturedStart(QStringLiteral("next")) >= 0)
                out += u + (userShares.contains(m.captured(QStringLiteral("share")).toLower()) ? kUser : m.captured(QStringLiteral("next")));
            return out;
        });
        s = substitute(s, shareUrl(), [](const QRegularExpressionMatch& m) { return m.captured(QStringLiteral("pre")) + QStringLiteral("<host>/<share>"); });
        s = substitute(s, ip4(), [&s](const QRegularExpressionMatch& m) { return isAddress(m, s) ? kIp : m.captured(); });
        s = substitute(s, mac(), [](const auto&) { return QStringLiteral("<MAC address>"); }); // before IPv6
        s = substitute(s, ip6(), [](const QRegularExpressionMatch& m) { return isIp6(m.captured()) ? kIp : m.captured(); });
        return s.toLatin1();
    }

    // support.redact_file: UTF-16 text (with its mark, or without one when it
    // reads as such) is redacted as text and written back as UTF-16.
    QByteArray file(const QByteArray& data) const
    {
        const bool littleMark = data.startsWith("\xff\xfe"), bigMark = data.startsWith("\xfe\xff");
        const Utf16 plain = littleMark || bigMark ? Utf16::No : utf16WithoutMark(data.left(kSniff));
        if (!littleMark && !bigMark && plain == Utf16::No)
            return text(data);
        const bool big = bigMark || plain == Utf16::Big;
        const QByteArrayView body = QByteArrayView(data).sliced(littleMark || bigMark ? 2 : 0);
        if (body.size() % 2)
            return text(data);
        QString s(body.size() / 2, Qt::Uninitialized);
        for (qsizetype i = 0; i < s.size(); ++i)
            s[i] = QChar(big ? qFromBigEndian<quint16>(body.data() + 2 * i) : qFromLittleEndian<quint16>(body.data() + 2 * i));
        if (!s.isValidUtf16())
            return text(data);
        s = QString::fromUtf8(text(s.toUtf8()));
        const bool writeBig = plain == Utf16::Big; // a file with a mark is written little-endian, with its mark
        QByteArray out = plain == Utf16::No ? QByteArray("\xff\xfe") : QByteArray();
        const qsizetype at = out.size();
        out.resize(at + 2 * s.size());
        for (qsizetype i = 0; i < s.size(); ++i) {
            if (writeBig)
                qToBigEndian<quint16>(s[i].unicode(), out.data() + at + 2 * i);
            else
                qToLittleEndian<quint16>(s[i].unicode(), out.data() + at + 2 * i);
        }
        return out;
    }

    enum class Utf16 { No, Little, Big };
    // Mostly Latin text in UTF-16: every other byte is a NUL.
    static Utf16 utf16WithoutMark(const QByteArray& head)
    {
        const qsizetype n = head.size() / 2;
        if (n < 8)
            return Utf16::No;
        qsizetype even = 0, odd = 0;
        for (qsizetype i = 0; i < n; ++i) {
            even += head[2 * i] == 0;
            odd += head[2 * i + 1] == 0;
        }
        if (double(odd) >= 0.7 * double(n) && double(even) <= 0.05 * double(n))
            return Utf16::Little;
        if (double(even) >= 0.7 * double(n) && double(odd) <= 0.05 * double(n))
            return Utf16::Big;
        return Utf16::No;
    }

private:
    static inline const QString kUser = QStringLiteral("<user>");
    static inline const QString kIp = QStringLiteral("<IP address>");

    static QRegularExpression pattern(const QString& p) { return QRegularExpression(p); }
    // One character of a name in a path, also a letter JSON wrote as \uXXXX.
    static QString nameChar(bool space)
    {
        return QStringLiteral(R"RX((?:\\{1,4}u[0-9a-fA-F]{4}|[^\\/:*?"<>|%1\x00-\x1f]))RX").arg(space ? QString() : QStringLiteral("\\s"));
    }
    // X:\Users\<name> on any drive. A name with spaces is taken whole only
    // when a separator follows it, or as "Jane Doe" at the end of a line or
    // before a quote; otherwise it ends at the first space.
    static const QRegularExpression& windowsUser()
    {
        static const QRegularExpression re = pattern(QStringLiteral(R"RX((?i)(?P<pre>[a-z]:(?:\\+|/+)(?:users|documents and settings)(?:\\+|/+)))RX")
                                                     + QStringLiteral(R"RX((?P<name>%2{0,47}%1(?=[\\/])|%1+ (?-i:[A-Z])%1*(?=["'\r\n]|\z)|%1+))RX")
                                                           .arg(nameChar(false), nameChar(true)));
        return re;
    }
    static const QRegularExpression& unixUser()
    {
        static const QRegularExpression re = pattern(QStringLiteral(
            R"RX((?P<pre>(?<![\w.~>%-])(?:(?:/mnt)?/[A-Za-z])?/(?:home|Users)/)(?P<name>[^/\s:"'<>|\\,;)\]]+))RX"));
        return re;
    }
    static const QRegularExpression& mediaUser()
    {
        static const QRegularExpression re = pattern(QStringLiteral(
            R"RX((?P<pre>(?<![\w.~>%-])(?:/run)?/media/)(?P<name>[^/\s:"'<>|\\,;)\]]+)(?=/))RX"));
        return re;
    }
    // \\host\share; the leading separators are twice the one between the parts.
    static const QRegularExpression& share()
    {
        static const QRegularExpression re = pattern(QStringLiteral(
            R"RX((?<![\\\w:.~>/-])(?P<u>\\{1,4})(?P=u)(?!\\)(?P<host>[A-Za-z0-9][\w.$-]*)(?P=u)(?!\\)(?P<share>%1+)(?:(?P=u)(?!\\)(?P<next>%1+))?)RX")
                                                         .arg(nameChar(false)));
        return re;
    }
    static const QRegularExpression& shareUrl()
    {
        static const QRegularExpression re = pattern(QStringLiteral(R"RX((?i)(?P<pre>file://)(?!/)(?!localhost/)[^/\s"'<>]+/[^/\s"'<>]+)RX"));
        return re;
    }
    static const QRegularExpression& ip4()
    {
        static const QRegularExpression re = pattern(QStringLiteral(R"RX((?<![\w.])(%1)\.(%1)\.%1\.%1(?!\w|\.\d))RX")
                                                         .arg(QStringLiteral(R"RX((?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d))RX")));
        return re;
    }
    static const QRegularExpression& ip6()
    {
        static const QRegularExpression re = pattern(QStringLiteral(R"RX((?<![\w:.])(?:[0-9A-Fa-f]{0,4}:){2,7}[0-9A-Fa-f]{0,4}(?![\w:]))RX"));
        return re;
    }
    static const QRegularExpression& mac()
    {
        static const QRegularExpression re = pattern(QStringLiteral(
            R"RX((?<![0-9A-Fa-f:-])[0-9A-Fa-f]{2}([:-])(?:[0-9A-Fa-f]{2}\1){4}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:-]))RX"));
        return re;
    }

    // Four numbers with dots are also a version: an address outside the home
    // networks is kept when a version word leads up to it or "-word" follows.
    static bool isAddress(const QRegularExpressionMatch& m, const QString& s)
    {
        const int a = m.captured(1).toInt(), b = m.captured(2).toInt();
        if (a == 0 || a == 127 || a == 255) // no host, this PC itself, a network mask
            return false;
        if (a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254) || (a == 100 && b >= 64 && b <= 127))
            return true;
        static const QRegularExpression versionBefore(QStringLiteral(
            R"RX((?i)(?:[a-z0-9]-|[a-z]/)$|(?:version|\bver|sdk|firmware|\bfw|kernel|engine|emu|release|build|revision|python|unreal|platform)\b[\s:=(\["'v]{0,6}$)RX"));
        static const QRegularExpression wordAfter(QStringLiteral("^-[A-Za-z]"));
        const qsizetype at = m.capturedStart(), from = std::max<qsizetype>(0, at - 48);
        const QString before = s.mid(from, at - from);
        return !versionBefore.match(before.mid(before.lastIndexOf(u'\n') + 1)).hasMatch() && !wordAfter.match(s.mid(m.capturedEnd(), 2)).hasMatch();
    }
    static bool isIp6(const QString& s)
    {
        if (s.count(u':') < 3 || std::none_of(s.begin(), s.end(), [](QChar c) { return c >= u'0' && c <= u'9'; }))
            return false;
        const qsizetype gap = s.indexOf(QLatin1String("::"));
        const QStringList groups = s.split(u':', Qt::SkipEmptyParts);
        if (gap < 0) {
            if (groups.size() != 8 || s.count(u':') != 7)
                return false;
            if (std::all_of(groups.begin(), groups.end(), [](const QString& g) { return g.size() <= 2; }))
                return false; // the bytes of a hex dump
        } else if (groups.size() > 7 || s.indexOf(QLatin1String("::"), gap + 1) >= 0 || (s.startsWith(u':') && gap != 0)
                   || (s.endsWith(u':') && gap != s.size() - 2)) {
            return false;
        }
        // Not this PC's own ::1, nor ::
        for (qsizetype i = 0; i < groups.size(); ++i) {
            const uint v = groups[i].toUInt(nullptr, 16);
            if (v > 1 || (v == 1 && (i != groups.size() - 1 || s.endsWith(u':'))))
                return true;
        }
        return false;
    }

    QRegularExpression m_home;
};

// support.kind_of: false for a file whose text is redacted (a known text
// suffix, UTF-16 text, or a first 64 KiB with no NUL byte or hardly any
// control bytes), true for one that is added as it is.
bool isRawFile(const QFileInfo& fi)
{
    static const QStringList text = {QString(), QStringLiteral("json"), QStringLiteral("log"), QStringLiteral("txt"),
                                     QStringLiteral("md"), QStringLiteral("csv"), QStringLiteral("py")};
    const QString name = fi.fileName();
    if (name.lastIndexOf(u'.') <= 0 || text.contains(fi.suffix().toLower()))
        return false;
    QFile f(toLongPath(fi.absoluteFilePath()));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray head = f.read(kSniff);
    if (head.startsWith("\xff\xfe") || head.startsWith("\xfe\xff") || !head.contains('\0')
        || Redactor::utf16WithoutMark(head) != Redactor::Utf16::No)
        return false;
    const auto odd = std::count_if(head.begin(), head.end(), [](char c) {
        return uchar(c) < 32 && c != '\t' && c != '\n' && c != '\f' && c != '\r' && c != 27;
    });
    return head.size() < 512 || odd * 500 > head.size();
}

QString describeMember(const QString& name)
{
    const QString base = name.section(u'/', -1);
    if (name.startsWith(QLatin1String("logs/runs/"))) {
        if (name.contains(QLatin1String("/engine_reports/")))
            return QStringLiteral("A report the engine wrote during one job");
        if (base == QLatin1String("activity.log"))
            return QStringLiteral("What one job did, line by line");
        if (base == QLatin1String("result.json"))
            return QStringLiteral("The result of one job");
        if (base == QLatin1String("engine_build_log.txt"))
            return QStringLiteral("The engine's build log of one job");
        if (base.startsWith(QLatin1String("engine_")))
            return QStringLiteral("The engine's record of one job");
        return QStringLiteral("A file from the log folder of one job");
    }
    if (name.startsWith(QLatin1String("logs/")))
        return base.startsWith(QLatin1String("app_")) ? QStringLiteral("The program's log of one day")
                                                      : QStringLiteral("A file from the program's log folder");
    return QStringLiteral("This app's own log");
}

// support._drive: free and total space, file system and type of the drive
// that holds `folder`. No volume label and no share name: they can hold a
// personal name.
QJsonObject driveFacts(const QString& folder)
{
    QString p = QDir::cleanPath(folder);
    while (!QFileInfo::exists(p) && QFileInfo(p).path() != p)
        p = QFileInfo(p).path();
    const QStorageInfo volume(p);
    QJsonObject o{{QStringLiteral("path"), QDir::toNativeSeparators(folder)},
                  {QStringLiteral("free_bytes"), volume.bytesAvailable()},
                  {QStringLiteral("total_bytes"), volume.bytesTotal()},
                  {QStringLiteral("file_system"), QString::fromLatin1(volume.fileSystemType())}};
#ifdef Q_OS_WIN
    static const char* const types[] = {"unknown", "no root", "removable", "fixed", "network", "cd/dvd", "ram disk"};
    QString root = QDir::toNativeSeparators(volume.rootPath());
    if (!root.endsWith(u'\\'))
        root += u'\\';
    const UINT type = GetDriveTypeW(root.toStdWString().c_str());
    o.insert(QStringLiteral("drive_type"), QString::fromLatin1(type < std::size(types) ? types[type] : "unknown"));
    o.insert(QStringLiteral("drive"), root.size() == 3 && root[1] == u':' ? root : QStringLiteral("(a network share or mounted folder)"));
#endif
    return o;
}

// support.pc_facts: what explains most failures on the PC side.
QJsonObject pcFacts(const SupportRequest& request)
{
    QJsonObject o{{QStringLiteral("cpu_count"), QThread::idealThreadCount()}};
    QJsonObject memory;
#ifdef Q_OS_WIN
    const QSettings fs(QStringLiteral("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\FileSystem"), QSettings::NativeFormat);
    o.insert(QStringLiteral("long_paths_enabled"), fs.value(QStringLiteral("LongPathsEnabled"), 0).toInt() == 1);
    o.insert(QStringLiteral("code_page"), QStringLiteral("cp%1").arg(GetACP()));
    MEMORYSTATUSEX m;
    m.dwLength = sizeof(m);
    if (GlobalMemoryStatusEx(&m))
        memory = {{QStringLiteral("total_bytes"), qint64(m.ullTotalPhys)}, {QStringLiteral("free_bytes"), qint64(m.ullAvailPhys)}};
#else
    const qint64 page = ::sysconf(_SC_PAGESIZE);
    memory.insert(QStringLiteral("total_bytes"), qint64(::sysconf(_SC_PHYS_PAGES)) * page);
#ifdef _SC_AVPHYS_PAGES
    memory.insert(QStringLiteral("free_bytes"), qint64(::sysconf(_SC_AVPHYS_PAGES)) * page);
#endif
#endif
    o.insert(QStringLiteral("memory"), memory);
    QJsonObject drives;
    for (const auto& [key, folder] : {std::pair{QStringLiteral("output_dir"), request.outputDir}, std::pair{QStringLiteral("backup_dir"), request.backupDir},
                                      std::pair{QStringLiteral("engine_home"), engineHome()}, std::pair{QStringLiteral("data_dir"), folders().dataDir},
                                      std::pair{QStringLiteral("temp"), QDir::tempPath()}})
        if (!folder.isEmpty())
            drives.insert(key, driveFacts(folder));
    o.insert(QStringLiteral("drives"), drives);
    return o;
}

// One file of the ZIP: made here (`path` empty, `data` already redacted) or
// read when the ZIP is written.
struct Member {
    SupportItem item;
    QByteArray data;
    QString path;
};

// support._plan: every file the ZIP gets, contents.txt first. Nothing is
// written, and a log file is only looked at.
std::vector<Member> supportPlan(const SupportRequest& request, const Redactor& redactor)
{
    std::vector<Member> members;
    QStringList leftOut;
    const QString created = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    auto made = [&members](const QString& name, const QString& description, const QByteArray& data) {
        members.push_back({{name, data.size(), false, description}, data, {}});
    };
    auto file = [&](const QString& path, const QString& name, const QString& description) {
        const QFileInfo fi(path);
        if (!fi.isFile())
            return;
        if (fi.size() > kSupportMaxFile)
            leftOut << QStringLiteral("%1 (larger than %2 MB)").arg(name, QString::number(kSupportMaxFile >> 20));
        else
            members.push_back({{name, fi.size(), isRawFile(fi), description}, {}, fi.absoluteFilePath()});
    };

    const Folders f = folders();
    const QStringList engines = QDir(engineHome()).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    QJsonObject sys{{QStringLiteral("app"), QStringLiteral("exFAT Image Builder (Backport tab)")},
                    {QStringLiteral("version"), QCoreApplication::applicationVersion()},
                    {QStringLiteral("engine"), QStringLiteral("PS5 Backport GUI %1").arg(QLatin1String(kEngineVersion))},
                    {QStringLiteral("backend"), request.engineRevision},
                    {QStringLiteral("platform"), QSysInfo::prettyProductName()},
                    {QStringLiteral("created"), created},
                    {QStringLiteral("engine_home"), QDir::toNativeSeparators(engineHome())},
                    {QStringLiteral("engines"), QJsonArray::fromStringList(engines)},
                    {QStringLiteral("note"), request.note},
                    {QStringLiteral("pc"), pcFacts(request)}};
    for (auto it = request.extra.begin(); it != request.extra.end(); ++it)
        if (!sys.contains(it.key()))
            sys.insert(it.key(), it.value());
    // The whole file is redacted: the note quotes result headlines, and those
    // can name a folder in the user's home folder.
    made(QStringLiteral("SYSTEM.json"), QStringLiteral("This PC and this program: versions, drives, memory, the note you wrote"),
         redactor.text(QJsonDocument(sys).toJson()));

    SettingsRead settings = readSettings();
    const QString settingsName = QStringLiteral("config/settings.json");
    if (settings.state == SettingsFile::Ok) {
        settings.object.remove(QStringLiteral("klog_ip"));
        QByteArray bytes;
        dumpJson(settings.object, bytes);
        made(settingsName, QStringLiteral("Your settings, without the console address"), redactor.text(bytes));
    } else if (settings.state != SettingsFile::Missing) {
        // Why it is missing. Its text is not copied: it may hold the console's address.
        made(settingsName + QStringLiteral(".error"), QStringLiteral("Why the settings file could not be read (its text is not copied)"),
             redactor.text(QStringLiteral("settings.json could not be read: %1\n").arg(settings.why).toUtf8()));
    }
    file(f.ledgerPath, QStringLiteral("config/applied_backports.json"), QStringLiteral("The record of backports applied to game folders"));

    for (const QFileInfo& fi : QDir(f.logDir).entryInfoList({QStringLiteral("*.log")}, QDir::Files, QDir::Name)) {
        const QString name = QStringLiteral("logs/") + fi.fileName();
        file(fi.absoluteFilePath(), name, describeMember(name));
    }
    QFileInfoList runs = QDir(f.runsDir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time | QDir::Reversed);
    if (runs.size() > kSupportMaxRuns) {
        leftOut << QStringLiteral("%1 older job folders (the newest %2 are included)").arg(runs.size() - kSupportMaxRuns).arg(kSupportMaxRuns);
        runs = runs.mid(runs.size() - kSupportMaxRuns);
    }
    for (const QFileInfo& run : std::as_const(runs)) {
        const QDir dir(run.absoluteFilePath());
        QDirIterator it(dir.path(), QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString p = it.next();
            const QString name = QStringLiteral("logs/runs/%1/%2").arg(run.fileName(), dir.relativeFilePath(p));
            file(p, name, describeMember(name));
        }
    }
    for (const QString& p : request.hostLogFiles) {
        const QString name = QStringLiteral("host/") + QFileInfo(p).fileName();
        file(p, name, describeMember(name));
    }

    // contents.txt. The fixed text is written as it is (its examples must stay
    // readable); the lines made from file names are redacted.
    const QString head = QStringLiteral(
        "exFAT Image Builder (Backport tab), PS5 Backport GUI %1: logs for support\n"
        "Made on this PC on %2. Nothing was uploaded or sent anywhere: this ZIP leaves the PC only when you share it.\n"
        "\n"
        "It holds this program's own logs, its settings and a short description of this PC. No game files.\n"
        "\n"
        "Replaced in every text file before it was added:\n"
        "- your user folder -> ~ ; another account's folder (X:\\Users\\name, /home/name, /Users/name) -> <user>\n"
        "- a network share (\\\\computer\\share) -> \\\\<host>\\<share>\n"
        "- a network address -> <IP address> (not 127.0.0.1) ; a network card's address -> <MAC address>\n"
        "- the console address in the settings is left out\n"
        "Still in it: the names of the game, output and backup folders you chose, and the games' names.\n"
        "A file marked \"raw binary\" is not text: it was added as it is, and nothing in it was replaced.\n"
        "\n").arg(QLatin1String(kEngineVersion), created);
    QStringList engineParts;
    if (!request.engineRevision.isEmpty())
        engineParts << request.engineRevision + QStringLiteral(" (built in)");
    if (!engines.isEmpty())
        engineParts << QStringLiteral("in the engine folder: ") + engines.join(QStringLiteral(", "));
    QStringList lines{QStringLiteral("Engine: ") + (engineParts.isEmpty() ? QStringLiteral("not known") : engineParts.join(QStringLiteral("; "))),
                      QString(), QStringLiteral("Files (%1):").arg(members.size() + 1)};
    auto line = [](const QString& kind, const QString& size, const QString& name, const QString& description) {
        return QStringLiteral("  ") + kind.leftJustified(13) + u' ' + size.rightJustified(12) + QStringLiteral("  ") + name + QStringLiteral("  -  ") + description;
    };
    lines << line(QStringLiteral("redacted text"), QString(), kContentsName, QStringLiteral("This list"));
    for (const Member& m : members)
        lines << line(m.item.raw ? QStringLiteral("raw binary") : QStringLiteral("redacted text"), QLocale(QLocale::English, QLocale::UnitedStates).toString(m.item.size),
                      m.item.name, m.item.description);
    if (!leftOut.isEmpty()) {
        lines << QString() << QStringLiteral("Left out:");
        for (const QString& l : std::as_const(leftOut))
            lines << QStringLiteral("  ") + l;
    }
    const QByteArray contents = head.toUtf8() + redactor.text((lines.join(u'\n') + u'\n').toUtf8());
    members.insert(members.begin(), Member{{kContentsName, contents.size(), false,
                                            QStringLiteral("This list: every file in the ZIP and what was replaced in the text files")},
                                           contents,
                                           {}});
    return members;
}

QString supportFolder()
{
    QString desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
#ifndef Q_OS_WIN
    // support.default_dir: the (XDG) Desktop when that folder exists, else home.
    if (!QFileInfo(desktop).isDir())
        desktop.clear();
#endif
    return desktop.isEmpty() ? QDir::homePath() : desktop;
}
} // namespace

QByteArray redactSupportText(const QByteArray& data, const QString& home) { return Redactor(home).text(data); }
QByteArray redactSupportFile(const QByteArray& data, const QString& home) { return Redactor(home).file(data); }

std::vector<SupportItem> supportPreview(const SupportRequest& request)
{
    std::vector<SupportItem> out;
    for (const Member& m : supportPlan(request, Redactor({})))
        out.push_back(m.item);
    return out;
}

QString supportPreviewText(const std::vector<SupportItem>& items)
{
    constexpr qsizetype shown = 6;
    qint64 bytes = 0;
    QStringList raw;
    for (const SupportItem& i : items) {
        bytes += i.size;
        if (i.raw)
            raw << i.name;
    }
    const QString size = QString::number(double(bytes) / 1048576.0, 'f', 1);
    QStringList text{items.size() == 1
                         ? FW_TR("The ZIP will hold 1 file, about %1 MB before packing: this program's logs only, no game files.").arg(size)
                         : FW_TR("The ZIP will hold %1 files, about %2 MB before packing: this program's logs only, no game files.")
                               .arg(QString::number(items.size()), size),
                     FW_TR("In the text files your user folder is shown as ~ and network addresses are left out. The names of the "
                           "game and output folders you chose stay in them.")};
    if (!raw.isEmpty()) {
        QStringList lines{raw.size() == 1
                              ? FW_TR("1 file goes in as it is (not text, so nothing in it is replaced):")
                              : FW_TR("%1 files go in as they are (not text, so nothing in them is replaced):").arg(raw.size())};
        for (const QString& name : raw.mid(0, shown))
            lines << QStringLiteral("  ") + name;
        if (raw.size() > shown)
            lines << QStringLiteral("  ") + FW_TR("… and %1 more").arg(raw.size() - shown);
        text << lines.join(u'\n');
    }
    text << FW_TR("%1 in the ZIP lists every file and what was replaced. Nothing is uploaded or sent: the ZIP stays on this PC "
                  "until you share it.")
                .arg(kContentsName)
         << FW_TR("Save the ZIP?");
    return text.join(QStringLiteral("\n\n"));
}

QString makeSupportZip(const SupportRequest& request)
{
    const QDir dir(request.destDir.isEmpty() ? supportFolder() : request.destDir);
    if (!dir.mkpath(QStringLiteral(".")))
        return u'!' + FW_TR("Could not create %1").arg(QDir::toNativeSeparators(dir.absolutePath()));
    // A ZIP of the same second is never written over.
    const QString stem = QStringLiteral("PS5BackportGUI_logs_%1").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    QString path = dir.filePath(stem + QStringLiteral(".zip"));
    for (int n = 2; QFileInfo::exists(path) || QFileInfo::exists(PartFile::partPathFor(path)); ++n)
        path = dir.filePath(QStringLiteral("%1 (%2).zip").arg(stem).arg(n));
    const Redactor redactor({});
    const std::vector<Member> members = supportPlan(request, redactor);
    zip::Writer w;
    auto st = w.open(path, false);
    for (const Member& m : members) {
        if (!st.ok())
            break;
        if (m.path.isEmpty()) {
            st = w.addData(m.item.name, m.data);
            continue;
        }
        QByteArray bytes;
        QString why;
        if (readWholeFile(m.path, {50, 150}, kSupportMaxFile + (1 << 20), &bytes, &why) == FileRead::Ok)
            st = w.addData(m.item.name, m.item.raw ? bytes : redactor.file(bytes), zip::Method::Deflate, QFileInfo(m.path).lastModified());
        else // one file that went away or is locked does not cost the user the others
            st = w.addData(m.item.name + QStringLiteral(".error"),
                           redactor.text(QStringLiteral("%1 could not be read: %2\n").arg(m.item.name, why).toUtf8()));
    }
    if (st.ok())
        st = w.finish(true);
    return st.ok() ? path : u'!' + st.error().message;
}

QString makeSupportZip(const QString& note, const QString& engineRevision, const QStringList& hostLogFiles)
{
    SupportRequest r;
    r.note = note;
    r.engineRevision = engineRevision;
    r.hostLogFiles = hostLogFiles;
    return makeSupportZip(r);
}

void appendAppLog(const QString& level, const QString& message)
{
    const Folders f = folders();
    QDir().mkpath(f.logDir);
    QFile lf(QDir(f.logDir).filePath(QStringLiteral("app_%1.log").arg(QDate::currentDate().toString(QStringLiteral("yyyyMMdd")))));
    // The standalone program appends to the same file: one unbuffered write
    // per line keeps the lines of the two whole.
    if (!lf.open(QIODevice::Append | QIODevice::Text | QIODevice::Unbuffered))
        return;
    const QString line = QStringLiteral("%1 [%2] %3\n").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")), level, message);
    lf.write(line.toUtf8());
}

} // namespace fw::bp
