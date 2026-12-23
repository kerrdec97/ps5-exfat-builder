#include "app/backport/BackportDumpCheck.h"

#include "core/Tr.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QtEndian>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <functional>
#include <map>
#include <utility>

#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// A port of dumpcheck.py (0.3.6-test9). Each rule is the engine's or its
// worker's own refusal rule, read from the file instead of found by trying;
// the names in the comments (make_baseline.*, worker.*) are the engine's. The
// order of the findings, the texts and the error names follow the original.

namespace fw::bp::dumpcheck {

namespace {

namespace fs = std::filesystem;
using namespace Qt::StringLiterals;

const QString kStop = QStringLiteral("STOP"), kWarn = QStringLiteral("WARN"), kInfo = QStringLiteral("INFO");
const QString kOk = QStringLiteral("OK"), kIncomplete = QStringLiteral("INCOMPLETE");

constexpr qint64 kHead = 1 << 16;
constexpr qint64 kMinExecutable = 64;           // an ELF64 header; the engine collects no executable shorter than this
constexpr qint64 kMaxEbootScan = 64LL << 20;    // an eboot up to this size is searched for the modules it loads by name
constexpr qint64 kMaxParamJson = 64LL << 20;    // a param.json is a few KiB; a larger file is not one
constexpr int kMaxSuffixless = 40;              // files without a suffix whose header is read; the others are only counted
constexpr int kMaxNamed = 5;                    // file names in one finding's text
constexpr quint64 kMaxHeaderTable = 4ULL << 20; // a larger program header table is not read (no real module has one)
constexpr int kSelfTable = 32;                  // a container's header; its entry table (32 bytes each) follows
constexpr int kElfHeader = 64, kPhdr = 56;

constexpr quint32 kProcParam = 0x61000001, kModuleParam = 0x61000002, kSceVersion = 0x6FFFFF01;

// ---- files ------------------------------------------------------------------------------

bool isCancelled(const std::atomic_bool* c) { return c && c->load(); }

// The name the original's report gives an error (its exception's name).
QString errnoName(int e)
{
    switch (e) {
    case EACCES:
    case EPERM: return u"PermissionError"_s;
    case ENOENT: return u"FileNotFoundError"_s;
    case ENOTDIR: return u"NotADirectoryError"_s;
    case EISDIR: return u"IsADirectoryError"_s;
    case ETIMEDOUT: return u"TimeoutError"_s;
    default: return u"OSError"_s;
    }
}

QString errorName(const std::error_code& ec)
{
#ifdef Q_OS_WIN
    switch (ec.value()) { // Win32 codes
    case 2: case 3: case 15: case 18: case 53: case 67: case 161: case 206: return errnoName(ENOENT);
    case 5: case 16: case 65: case 82: case 83: case 108: case 132: case 158: case 167: return errnoName(EACCES);
    case 267: return errnoName(ENOTDIR);
    default: return errnoName(ec.value() >= 19 && ec.value() <= 36 ? EACCES : EIO);
    }
#else
    return errnoName(ec.value());
#endif
}

// The folder as the system calls take it. Windows: always with the long-path
// prefix, so that a game tree deeper than MAX_PATH is read as well.
fs::path nativePath(const QString& path)
{
#ifdef Q_OS_WIN
    QString p = QDir::toNativeSeparators(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
    if (!p.startsWith("\\\\?\\"_L1))
        p = p.startsWith("\\\\"_L1) ? "\\\\?\\UNC\\"_L1 + p.mid(2) : "\\\\?\\"_L1 + p;
    return fs::path(p.toStdWString());
#else
    return fs::path(QFile::encodeName(path).toStdString());
#endif
}

QString nameOf(const fs::path& p)
{
#ifdef Q_OS_WIN
    return QString::fromStdWString(p.filename().native());
#else
    return QFile::decodeName(p.filename().c_str());
#endif
}

// A file opened for reading that keeps the system's reason for a failure
// (QFile only has a translated text). It lets other programs go on writing and
// is not handed to a child process.
class Reader {
public:
    explicit Reader(const fs::path& path)
    {
#ifdef Q_OS_WIN
        m_error = _wsopen_s(&m_fd, path.c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT, _SH_DENYNO, _S_IREAD);
#else
        // O_NONBLOCK: a pipe somebody left in the folder must not hang the check.
        m_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (m_fd < 0)
            m_error = errno;
#endif
    }
    ~Reader()
    {
        if (m_fd >= 0)
#ifdef Q_OS_WIN
            _close(m_fd);
#else
            ::close(m_fd);
#endif
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    int error() const { return m_error; } // 0: fine so far

    // Up to `n` bytes at `at`; fewer at the end of the file or on an error.
    QByteArray read(qint64 at, qint64 n)
    {
        if (m_error || n <= 0 || !seek(at))
            return {};
        QByteArray out(n, Qt::Uninitialized);
        qint64 have = 0;
        while (have < n) {
            const int want = int(std::min<qint64>(n - have, 1 << 20));
#ifdef Q_OS_WIN
            const qint64 got = _read(m_fd, out.data() + have, unsigned(want));
#else
            const qint64 got = ::read(m_fd, out.data() + have, size_t(want));
            if (got < 0 && errno == EINTR)
                continue;
#endif
            if (got < 0)
                m_error = errno;
            if (got <= 0)
                break;
            have += got;
        }
        out.truncate(have);
        return out;
    }

private:
    bool seek(qint64 at)
    {
#ifdef Q_OS_WIN
        const bool ok = _lseeki64(m_fd, at, SEEK_SET) >= 0;
#else
        const bool ok = ::lseek(m_fd, off_t(at), SEEK_SET) >= 0 || errno == ESPIPE;
#endif
        if (!ok)
            m_error = errno;
        return ok;
    }

    int m_fd = -1;
    int m_error = 0;
};

struct Entry {
    QString name;
    fs::path path;
    bool dir = false;      // a folder, or a link to one
    bool link = false;     // a symbolic link: a linked folder is not entered
    bool junction = false; // Windows: entered, like the original does
};

// The entries of a folder, in the system's order; the error's name, or empty.
QString listFolder(const fs::path& dir, std::vector<Entry>& out)
{
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    while (!ec && it != fs::directory_iterator()) {
        Entry e;
        e.path = it->path();
        e.name = nameOf(e.path);
        std::error_code ignored; // what cannot be looked at is not a folder
        e.dir = it->is_directory(ignored);
        const fs::file_type type = it->symlink_status(ignored).type();
        e.link = type == fs::file_type::symlink;
#ifdef _MSC_VER
        e.junction = type == fs::file_type::junction;
#endif
        out.push_back(std::move(e));
        it.increment(ec);
    }
    if (ec)
        out.clear();
    return ec ? errorName(ec) : QString();
}

// By code point, as the original sorts (QString compares UTF-16 units).
bool before(const QString& a, const QString& b)
{
    const auto rank = [](QChar c) { // surrogates after every other unit
        const int u = c.unicode();
        return u < 0xD800 ? u : u >= 0xE000 ? u - 0x800 : u + 0x2000;
    };
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
                                        [&](QChar x, QChar y) { return rank(x) < rank(y); });
}

QStringList sorted(QStringList names)
{
    std::sort(names.begin(), names.end(), before);
    return names;
}

// ---- headers ----------------------------------------------------------------------------

quint16 u16(const QByteArray& b, qint64 at) { return qFromLittleEndian<quint16>(b.constData() + at); }
quint32 u32(const QByteArray& b, qint64 at) { return qFromLittleEndian<quint32>(b.constData() + at); }
quint64 u64(const QByteArray& b, qint64 at) { return qFromLittleEndian<quint64>(b.constData() + at); }

// The sum of two 64-bit header fields. The fields of a damaged or encrypted
// header can be anything, so the sum keeps its carry instead of wrapping round
// to a small number that would look fine.
struct Sum {
    quint64 low = 0;
    quint64 carry = 0;
    Sum(quint64 a, quint64 b = 0) : low(a + b), carry(low < a ? 1 : 0) {}
    Sum plus(quint64 b) const
    {
        Sum s(low, b);
        s.carry += carry;
        return s;
    }
    bool operator>(const Sum& o) const { return carry != o.carry ? carry > o.carry : low > o.low; }
    QString digits() const
    {
        QByteArray d; // from the last digit
        quint64 hi = carry, lo = low;
        do { // (hi * 2^64 + lo) / 10; 2^64 = 10 * 1844674407370955161 + 6, and hi is 0 to 2
            const quint64 rest = hi * 6 + lo % 10;
            d.append(char('0' + rest % 10));
            lo = hi * 1844674407370955161ULL + lo / 10 + rest / 10;
            hi = 0;
        } while (lo);
        std::reverse(d.begin(), d.end());
        return QString::fromLatin1(d);
    }
};

struct SelfEntry {
    quint64 props, offset, encoded, decoded;
    bool encrypted() const { return (props >> 1) & 1; }
    bool compressed() const { return (props >> 3) & 1; }
    bool hasBlocks() const { return (props >> 11) & 1; } // holds a segment's bytes
    size_t segment() const { return size_t((props >> 20) & 0xFFFF); }
};

struct Phdr {
    quint32 type;
    quint64 offset, filesz;
};

bool isElf(const QByteArray& b, qint64 at = 0) { return b.size() >= at + 4 && memcmp(b.constData() + at, "\x7f" "ELF", 4) == 0; }
bool isSelf(const QByteArray& b)
{
    return b.size() >= 4 && (memcmp(b.constData(), "\x4f\x15\x3d\x1d", 4) == 0 || memcmp(b.constData(), "\x54\x14\xf5\xee", 4) == 0);
}
bool isParam(quint32 type) { return type == kProcParam || type == kModuleParam; }
qint64 align16(qint64 n) { return (n + 15) & ~qint64(15); }

// '9.00' for 0x09000001, as the engine reads it: the first four hex digits,
// when they are decimal.
QString sdkText(quint32 value)
{
    const int hi = int(value >> 24), lo = int((value >> 16) & 0xFF);
    const auto bcd = [](int b) { return (b >> 4) < 10 && (b & 15) < 10 ? (b >> 4) * 10 + (b & 15) : -1; };
    if (bcd(hi) < 0 || bcd(lo) < 0)
        return {};
    return u"%1.%2"_s.arg(bcd(hi)).arg(bcd(lo), 2, 10, QLatin1Char('0'));
}

// make_baseline.has_sce_param: true when the program headers in the file's
// first 64 KiB include a PS5 process or module parameter segment, false when
// they are readable and include neither, nullopt when they cannot be read.
std::optional<bool> hasSceParam(const QByteArray& head)
{
    qint64 base = 0;
    if (isSelf(head)) {
        if (head.size() < kSelfTable)
            return std::nullopt;
        base = align16(kSelfTable + qint64(u16(head, 24)) * 32);
    }
    if (head.size() < base + kElfHeader || !isElf(head, base))
        return std::nullopt;
    const quint64 phoff = u64(head, base + 32);
    const quint64 phentsize = u16(head, base + 54), phnum = u16(head, base + 56);
    if (!phnum || phentsize < kPhdr || Sum(phoff, quint64(base) + phnum * phentsize) > Sum(quint64(head.size())))
        return std::nullopt;
    for (quint64 i = 0; i < phnum; ++i)
        if (isParam(u32(head, base + qint64(phoff + i * phentsize))))
            return true;
    return false;
}

struct Cut {
    Sum need;
    QString what;
};

// make_baseline.self_cut_off on a container's entry table and program headers:
// what its own header needs at least when it is certainly cut off. A data
// block ends past the end of the file; or the version block, which has no
// entry, is short (accepted: 16-byte aligned after the last data block,
// unaligned and ending the file exactly, or absent with fewer than 16 zero
// bytes after the last block). A block marked encrypted or compressed, or a
// segment mapping the engine does not accept, ends the rule.
std::optional<Cut> selfCutOff(const std::vector<SelfEntry>& entries, const std::vector<Phdr>& phdrs, quint64 size,
                              const std::function<QByteArray(qint64, qint64)>& read)
{
    QSet<size_t> covered;
    quint64 dataEnd = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        const SelfEntry& e = entries[i];
        if (e.encrypted() || e.compressed())
            return std::nullopt;
        const Sum end(e.offset, e.encoded);
        if (end > size)
            return Cut{end, u"data block %1"_s.arg(i)};
        dataEnd = std::max(dataEnd, end.low);
        if (!e.hasBlocks())
            continue;
        if (e.segment() >= phdrs.size() || e.encoded != e.decoded)
            return std::nullopt;
        covered.insert(e.segment());
    }
    const quint64 aligned = quint64(align16(qint64(dataEnd)));
    for (size_t i = 0; i < phdrs.size(); ++i) {
        const Phdr& p = phdrs[i];
        if (p.type != kSceVersion || !p.filesz || covered.contains(i))
            continue;
        if (!(Sum(aligned, p.filesz) > size) || size - dataEnd == p.filesz)
            continue;
        if (size - dataEnd < 16) {
            const QByteArray rest = read(qint64(dataEnd), qint64(size - dataEnd));
            if (std::all_of(rest.begin(), rest.end(), [](char c) { return c == 0; }))
                continue;
        }
        const Sum unaligned(dataEnd, p.filesz);
        return Cut{unaligned > size ? unaligned : Sum(aligned, p.filesz), u"version block"_s};
    }
    return std::nullopt;
}

// make_baseline.plain_cut_off on a plain ELF's program headers (its table is
// known to fit): the file bytes of a segment the conversion carries end past
// the end of the file, or an end block starts inside the file and ends past
// it. A missing end block is accepted (a cut exactly at its start cannot be
// told from a module that ships none).
std::optional<Cut> plainCutOff(const std::vector<Phdr>& phdrs, quint64 size)
{
    const auto carried = [](quint32 type) -> QString {
        switch (type) {
        case 1: return u"PT_LOAD"_s;
        case 2: return u"PT_DYNAMIC"_s;
        case 0x61000000: return u"PT_SCE_DYNLIBDATA"_s;
        case kProcParam: return u"PT_SCE_PROCPARAM"_s;
        case kModuleParam: return u"PT_SCE_MODULE_PARAM"_s;
        case 0x61000010: return u"PT_SCE_RELRO"_s;
        default: return {};
        }
    };
    std::optional<Cut> worst, partial;
    for (const Phdr& p : phdrs) {
        const Sum end(p.offset, p.filesz);
        if (!p.filesz || !(end > size))
            continue;
        if (const QString name = carried(p.type); !name.isEmpty()) {
            if (!worst || end > worst->need)
                worst = Cut{end, u"segment "_s + name};
        } else if ((p.type == kSceVersion || p.type == 0x6FFFFF00) && p.offset < size && !partial) {
            partial = Cut{end, p.type == kSceVersion ? u"version block"_s : u"comment block"_s};
        }
    }
    return worst ? worst : partial;
}

// Where the bytes of program header `index` are in the file: at its own offset
// in a plain ELF; in a container, in the data block of the segment that holds
// them (its own, or the loaded segment around it).
std::optional<Sum> fileOffset(bool plain, size_t index, const std::vector<Phdr>& phdrs, const std::vector<SelfEntry>& entries)
{
    const Phdr& p = phdrs[index];
    if (plain)
        return Sum(p.offset);
    std::optional<Sum> best;
    for (const SelfEntry& e : entries) {
        if (!e.hasBlocks() || e.segment() >= phdrs.size() || e.encoded != e.decoded)
            continue;
        const Phdr& s = phdrs[e.segment()];
        if (s.offset > p.offset || Sum(p.offset, 0x18) > Sum(s.offset, e.encoded))
            continue;
        const Sum at(e.offset, p.offset - s.offset);
        if (e.segment() == index)
            return at;
        if (!best)
            best = at;
    }
    return best;
}

FileState inspect(const fs::path& path)
{
    FileState out;
    std::error_code ec;
    const auto fileSize = fs::file_size(path, ec);
    if (ec) {
        out.error = errorName(ec);
        return out;
    }
    const qint64 size = out.size = qint64(fileSize);
    if (size == 0) {
        out.kind = u"empty"_s;
        return out;
    }
    Reader file(path);
    const QByteArray head = file.read(0, kHead);
    if (file.error()) {
        out.error = errnoName(file.error());
        return out;
    }
    const auto read = [&](qint64 at, qint64 n) { return at + n <= head.size() ? head.mid(at, n) : file.read(at, n); };

    const bool plain = isElf(head);
    if (!plain && !isSelf(head)) {
        out.kind = std::all_of(head.begin(), head.end(), [](char c) { return c == 0; }) ? u"zero"_s : u"other"_s;
        return out;
    }
    out.kind = plain ? u"elf"_s : u"self"_s;
    out.moduleInfo = hasSceParam(head);
    const auto cutOff = [&](const Sum& need, const QString& what) {
        out.need = need.digits();
        out.what = what;
    };
    if (size < kMinExecutable) {
        cutOff(quint64(kMinExecutable), u"file header"_s);
        return out;
    }
    if (head.size() < kMinExecutable)
        return out; // it became shorter while it was read
    qint64 base = 0;
    std::vector<SelfEntry> entries;
    if (!plain) {
        const qint64 count = u16(head, 24), tableEnd = kSelfTable + count * 32;
        base = align16(tableEnd);
        if (tableEnd > size) {
            cutOff(quint64(tableEnd), u"entry table"_s);
            return out;
        }
        const QByteArray raw = read(kSelfTable, count * 32);
        if (raw.size() < count * 32)
            return out;
        for (qint64 i = 0; i < count; ++i) {
            entries.push_back({u64(raw, i * 32), u64(raw, i * 32 + 8), u64(raw, i * 32 + 16), u64(raw, i * 32 + 24)});
            out.encrypted = out.encrypted || entries.back().encrypted();
            out.compressed = out.compressed || entries.back().compressed();
        }
        if (base + kElfHeader > size) {
            cutOff(quint64(base + kElfHeader), u"ELF header"_s);
            return out;
        }
    }
    const QByteArray elf = read(base, kElfHeader);
    if (elf.size() < kElfHeader || !isElf(elf) || (plain && (head[4] != 2 || head[5] != 1)))
        return out; // no ELF header behind the container's table, or not a 64-bit little-endian ELF
    const quint64 phoff = u64(elf, 32);
    const quint64 phentsize = u16(elf, 54), phnum = u16(elf, 56), tableSize = phnum * phentsize;
    if (!phnum || phentsize < kPhdr)
        return out;
    const Sum tableEnd(phoff, quint64(base) + tableSize);
    if (tableEnd > quint64(size)) {
        cutOff(tableEnd, u"program header table"_s);
        return out;
    }
    if (tableSize > kMaxHeaderTable)
        return out;
    const QByteArray raw = read(base + qint64(phoff), qint64(tableSize));
    if (raw.size() < qint64(tableSize))
        return out;
    std::vector<Phdr> phdrs;
    for (quint64 i = 0; i < phnum; ++i) {
        const qint64 at = qint64(i * phentsize);
        phdrs.push_back({u32(raw, at), u64(raw, at + 8), u64(raw, at + 32)});
    }
    const auto cut = plain ? plainCutOff(phdrs, quint64(size)) : selfCutOff(entries, phdrs, quint64(size), read);
    if (file.error())
        return out;
    if (cut)
        cutOff(cut->need, cut->what);
    if (std::none_of(phdrs.begin(), phdrs.end(), [](const Phdr& p) { return isParam(p.type); })) {
        out.param = u"none"_s;
        return out;
    }
    if (cut)
        return out; // a cut-off file: its blocks are not all there
    for (size_t i = 0; i < phdrs.size(); ++i) {
        const Phdr& p = phdrs[i];
        if (!isParam(p.type))
            continue;
        if (p.filesz < 0x18) {
            out.param = u"bad"_s;
            return out;
        }
        const auto at = fileOffset(plain, i, phdrs, entries);
        if (!at || at->plus(0x18) > quint64(size))
            continue;
        const QByteArray block = read(qint64(at->low), 0x18);
        if (file.error())
            return out;
        if (block.size() < 0x18)
            continue;
        if (u32(block, 0) == 0 && p.type == kModuleParam) {
            out.param = u"none"_s; // an empty module parameter block: the engine passes it over too
            continue;
        }
        if (u32(block, 8) != (p.type == kProcParam ? 0x4942524Fu : 0x3C13F4BFu)) {
            out.param = u"bad"_s;
            return out;
        }
        out.param = u"ok"_s;
        out.sdk = sdkText(u32(block, 0x14));
        return out;
    }
    return out;
}

// ---- names ------------------------------------------------------------------------------

// Paths inside the game folder, as the rules read them: '/' and lower case.
QStringList lowerParts(const QString& rel) { return QString(rel).replace(u'\\', u'/').toLower().split(u'/'); }
bool moduleSuffix(const QString& lowName) { return lowName.endsWith(".prx"_L1) || lowName.endsWith(".sprx"_L1); }

// make_baseline.is_module_place: a file the console loads as code by its name
// or its place: eboot.bin, a .prx / .sprx, or anything in a sce_module /
// sce_sys / fakelib folder at any depth. The engine never leaves such a file
// out as game data: it converts it, or refuses the build and names it.
bool isModulePlace(const QString& rel)
{
    QStringList parts = lowerParts(rel);
    const QString name = parts.takeLast();
    return name == "eboot.bin"_L1 || moduleSuffix(name) || parts.contains("sce_module"_L1) || parts.contains("sce_sys"_L1)
           || parts.contains("fakelib"_L1);
}

// make_baseline.is_suffixless_data: a file the engine may leave out as game
// data when it cannot convert it (GitHub #41): no suffix, and not a module by
// name or place.
bool isSuffixlessData(const QString& rel) { return !isModulePlace(rel) && !lowerParts(rel).last().contains(u'.'); }

// make_baseline._module_named: a name that only a module has: a .prx / .sprx
// anywhere, or any file in a sce_module folder. (sce_sys is not in this: it
// holds icons, trophies and other small files.)
bool moduleNamed(const QString& rel)
{
    QStringList parts = lowerParts(rel);
    const QString name = parts.takeLast();
    return moduleSuffix(name) || parts.contains("sce_module"_L1);
}

// Sony's "about" module: the engine uses its standard copy when it cannot read this one.
bool isAboutModule(const QString& rel) { return rel.toLower().endsWith("sce_sys/about/right.sprx"_L1); }

// The suffix of a lower-case file name with its dot; a name that starts with
// its only dot has none.
QString suffixOf(const QString& name)
{
    qsizetype first = 0;
    while (first < name.size() && name[first] == u'.')
        ++first;
    const qsizetype dot = name.lastIndexOf(u'.');
    return dot > first ? name.mid(dot) : QString();
}

bool isExecutableSuffix(const QString& suffix)
{
    static const QSet<QString> known = {QString(), u".bin"_s, u".prx"_s, u".sprx"_s, u".elf"_s, u".self"_s, u".so"_s};
    return known.contains(suffix);
}

bool isDumpLauncher(const QString& lowName)
{
    static const QRegularExpression re(QRegularExpression::anchoredPattern(u"dump_runner[a-z0-9_.\\-]*\\.elf"_s));
    return re.match(lowName).hasMatch();
}

// ---- texts ------------------------------------------------------------------------------

QString namesText(const QStringList& files)
{
    const QStringList names = sorted(files);
    if (names.size() <= kMaxNamed + 1)
        return names.join(", "_L1);
    return names.first(kMaxNamed).join(", "_L1) + " and "_L1 + QString::number(names.size() - kMaxNamed) + " more"_L1;
}

QLatin1StringView pick(const QStringList& files, QLatin1StringView one = "is"_L1, QLatin1StringView many = "are"_L1)
{
    return files.size() == 1 ? one : many;
}

// "18,442", whatever the interface language is: the report is English.
QString grouped(QString digits)
{
    for (qsizetype i = digits.size() - 3; i > 0; i -= 3)
        digits.insert(i, u',');
    return digits;
}

QString shortText(const QString& code)
{
    static const QHash<QString, QString> texts = {
        {u"NO_EBOOT"_s, u"no eboot.bin"_s},
        {u"EBOOT_DAMAGED"_s, u"eboot.bin is damaged"_s},
        {u"OWN_BACKPORT"_s, u"already backported"_s},
        {u"NESTED_BACKPORT"_s, u"another backport inside it"_s},
        {u"CUT_OFF"_s, u"a file is cut off"_s},
        {u"NOT_READABLE"_s, u"a file is not readable, most likely still encrypted"_s},
        {u"NO_MODULE_INFO"_s, u"a module file is not a PS5 executable"_s},
        {u"MODULES_MISSING"_s, u"game modules are missing"_s},
        {u"MODULE_DAMAGED"_s, u"a module is empty or zero-filled"_s},
        {u"MODULE_EMPTY"_s, u"a module-named file is empty"_s},
        {u"FAKELIB_UNUSABLE"_s, u"the fakelib folder cannot be used"_s},
        {u"ABOUT_MODULE_DAMAGED"_s, u"the \"about\" module is empty or zero-filled"_s},
        {u"MODULE_NOT_EXECUTABLE"_s, u"a file with a module's name is not an executable"_s},
        {u"FAKELIB_NOT_LIBRARY"_s, u"a fakelib file is not a library"_s},
        {u"MARKED_ENCRYPTED"_s, u"a file is marked as encrypted and could not be read"_s},
        {u"HEADER_UNREAD"_s, u"a file's header could not be read"_s},
        {u"UNREADABLE"_s, u"a file or folder could not be opened"_s},
        {u"POSSIBLE_MODULE_LEFT_OUT"_s, u"a file that may be a module is left out"_s},
        {u"SDK_LOWERED"_s, u"may already be backported by another tool"_s},
        {u"OTHER_TOOL"_s, u"already processed by another tool"_s},
        {u"STRAY_COPIES"_s, u"copies kept in the game folder"_s},
        {u"PARAM_JSON"_s, u"param.json is missing or damaged"_s},
    };
    return texts.value(code, code);
}

QString summaryText(const Report& rep)
{
    QStringList stop, open, warn;
    for (const Finding& f : rep.findings) {
        if (f.level == kStop)
            stop << shortText(f.code);
        else if (!f.judged)
            open << shortText(f.code);
        else if (f.level == kWarn)
            warn << shortText(f.code);
    }
    const auto list = [](const QStringList& l) { return l.join("; "_L1); };
    if (!stop.isEmpty())
        return "Dump check: a backport cannot be made from this folder as it is ("_L1 + list(stop) + ")."_L1;
    if (!open.isEmpty())
        return "Dump check: not complete. "_L1 + (open.size() == 1 ? u"One thing"_s : u"%1 things"_s.arg(open.size()))
               + " could not be judged here ("_L1 + list(open)
               + "), so this check cannot say whether a backport can be made from this folder; the build's own checks decide."_L1
               + (warn.isEmpty() ? QString() : QString(" Also to know: "_L1 + list(warn) + "."_L1));
    if (!warn.isEmpty())
        return "Dump check: a build can be made, with "_L1 + (warn.size() == 1 ? u"one thing"_s : u"%1 things"_s.arg(warn.size()))
               + " to know first ("_L1 + list(warn) + ")."_L1;
    return "Dump check: nothing wrong found in "_L1 + QString::number(rep.executables) + " executable file"_L1
           + (rep.executables == 1 ? "."_L1 : "s."_L1);
}

// ---- the folder's walk ------------------------------------------------------------------

struct Walk {
    QHash<QString, QString> rels;       // lower-case relative path -> relative path, every file outside fakelib/
    QHash<QString, fs::path> paths;     // relative path -> the file, for the executables and param.json
    std::map<QString, FileState> states; // relative path -> every executable read, and the damaged ones
    QStringList damaged, esbak, nested, launchers, strays;
    QStringList notExecutable;           // other content under a module's name
    std::map<QString, QString> unreadable; // a file or folder ("name/") that could not be opened -> why
    int suffixlessSeen = 0, suffixlessMore = 0;
    bool hasDecrypted = false;
    std::optional<Entry> fakelib;

    const std::atomic_bool* cancel = nullptr;
    QSet<QString> junctions; // Windows: the targets entered through a junction
};

QString canonicalKey(const fs::path& p)
{
    std::error_code ec;
    const fs::path c = fs::canonical(p, ec);
#ifdef Q_OS_WIN
    return QString::fromStdWString((ec ? p : c).native()).toLower();
#else
    return QFile::decodeName((ec ? p : c).c_str());
#endif
}

// A junction that leads back to a folder above it, or to a target that was
// entered before, would be walked for ever.
bool entersLoop(Walk& w, const fs::path& here, const Entry& e)
{
    if (!e.junction)
        return false;
    const QString target = canonicalKey(e.path), from = canonicalKey(here);
    if (w.junctions.contains(target) || from == target
        || from.startsWith(target.endsWith(u'\\') ? target : target + u'\\'))
        return true;
    w.junctions.insert(target);
    return false;
}

void walkFile(Walk& w, const Entry& e, const QString& relDir)
{
    const QString rel = relDir + e.name, low = rel.toLower(), base = e.name.toLower();
    w.rels.insert(low, rel);
    if (low == "sce_sys/param.json"_L1 || low == "eboot.bin"_L1)
        w.paths.insert(rel, e.path);
    if (base.endsWith(".esbak"_L1)) {
        w.esbak << rel;
        return;
    }
    if (low.startsWith("decrypted/"_L1))
        return; // the dump tool's decrypted copies: the engine uses them where the real place has no file
    if (!isExecutableSuffix(suffixOf(base)) || base.startsWith("._"_L1))
        return;
    QByteArray magic;
    {
        Reader file(e.path);
        magic = file.read(0, 4);
        if (file.error()) { // said in the report: a file that was not read is not a clean file
            w.unreadable[rel] = errnoName(file.error());
            return;
        }
    }
    if (!isElf(magic) && !isSelf(magic)) {
        // A file with a module's name that is no executable: empty or
        // zero-filled is a damaged copy, other content is named too (the
        // engine leaves both as they are and says so).
        if (low != "eboot.bin"_L1 && !moduleNamed(rel))
            return;
        const FileState st = inspect(e.path);
        if (st.kind == "empty"_L1 || st.kind == "zero"_L1) {
            w.damaged << rel;
            w.states[rel] = st;
        } else if (st.kind == "other"_L1 && low != "eboot.bin"_L1) { // eboot.bin has its own finding
            w.notExecutable << rel;
        } else if (st.kind == "unreadable"_L1) {
            w.unreadable[rel] = st.error;
        }
        return;
    }
    if (isDumpLauncher(base)) {
        w.launchers << rel;
        return;
    }
    if (isSuffixlessData(rel)) {
        if (w.suffixlessSeen >= kMaxSuffixless) {
            ++w.suffixlessMore;
            return;
        }
        ++w.suffixlessSeen;
    }
    const FileState st = inspect(e.path);
    if (st.kind == "unreadable"_L1) {
        w.unreadable[rel] = st.error;
        return;
    }
    w.states[rel] = st;
    w.paths.insert(rel, e.path);
    if ((base == "eboot.bin"_L1 && !relDir.isEmpty()) || base.contains(" - copy"_L1))
        w.strays << rel;
}

// `relDir` is empty for the game folder itself, else it ends with '/'.
void walkFolder(Walk& w, const fs::path& here, const QString& relDir)
{
    if (isCancelled(w.cancel))
        return;
    std::vector<Entry> entries;
    if (const QString error = listFolder(here, entries); !error.isEmpty()) {
        std::error_code ec;
        if (error == errnoName(ENOENT) && relDir.isEmpty() && !fs::exists(here, ec))
            return; // no such folder: "no eboot.bin" says it
        w.unreadable[relDir.isEmpty() ? u"./"_s : relDir] = error;
        return;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return before(a.name, b.name); });
    const auto isFakelib = [](const Entry& e) { return e.dir && e.name.toLower() == "fakelib"_L1; };
    const auto fakelib = std::find_if(entries.begin(), entries.end(), isFakelib);
    if (relDir.isEmpty()) {
        if (fakelib != entries.end())
            w.fakelib = *fakelib;
        w.hasDecrypted = std::any_of(entries.begin(), entries.end(),
                                     [](const Entry& e) { return e.dir && e.name.toLower() == "decrypted"_L1; });
    } else if (fakelib != entries.end()) { // worker.nested_backports' rule: any folder below the root
        if (w.nested.size() < 3)
            w.nested << relDir.chopped(1);
        return;
    }
    for (const Entry& e : entries) {
        if (isCancelled(w.cancel))
            return;
        if (!e.dir)
            walkFile(w, e, relDir);
    }
    for (const Entry& e : entries) {
        if (!e.dir || e.link || (relDir.isEmpty() && (isFakelib(e) || e.name.toLower() == "__macosx"_L1)) || entersLoop(w, here, e))
            continue;
        walkFolder(w, e.path, relDir + e.name + u'/');
    }
}

// ---- the game's own fakelib folder --------------------------------------------------------

struct Fakelib {
    std::vector<std::pair<QString, QStringList>> stop, warn; // text, files
};

// The game folder's own fakelib/ read as the engine reads it
// (make_baseline.fakelib_layout_problems, and the part of its final library
// check that a file's own header shows).
//
// STOP, the engine's refusals: a file in a folder inside fakelib/ (the console
// loads libraries from fakelib/ itself only), and a .sprx / .prx smaller than
// an executable header. STOP as well: a signed library other than the three
// every build replaces (AGC, AGCDriver, PSML) whose own header needs more
// bytes than the file has. WARN: such a library whose content is neither a
// plain ELF nor a signed container. Copy tools' metadata files are passed over.
Fakelib checkFakelib(const Entry& folder, Walk& w)
{
    Fakelib out;
    std::vector<Entry> entries;
    if (const QString error = listFolder(folder.path, entries); !error.isEmpty()) {
        w.unreadable[folder.name + u'/'] = error;
        return out;
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const Entry& a, const Entry& b) { return before(a.name.toLower(), b.name.toLower()); });

    // make_baseline.fs_metadata_kind for a file's name: a copy tool's or the
    // dump tool's own file. `error` is set when the file had to be read and
    // could not be.
    const auto metadata = [](const Entry& e, QString& error) {
        const QString low = e.name.toLower();
        if (low == ".ds_store"_L1 || low == "thumbs.db"_L1 || low == "desktop.ini"_L1 || isDumpLauncher(low))
            return true;
        if (!low.startsWith("._"_L1))
            return false;
        Reader file(e.path);
        const bool appleDouble = file.read(0, 4) == QByteArray("\x00\x05\x16\x07", 4);
        if (file.error())
            error = errnoName(file.error());
        return appleDouble;
    };

    QStringList sub, small, cut, other;
    // Every file in a folder inside fakelib/; the error's name, or empty.
    const std::function<QString(const fs::path&, const QString&)> inner = [&](const fs::path& dir, const QString& rel) -> QString {
        std::vector<Entry> files;
        listFolder(dir, files); // a folder that cannot be listed holds nothing the check can name
        std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return before(a.name, b.name); });
        QStringList found;
        QString error;
        for (const Entry& f : files) {
            if (f.dir)
                continue;
            const bool skip = metadata(f, error);
            if (!error.isEmpty())
                return error;
            if (!skip)
                found << rel + u'/' + f.name;
        }
        sub += found;
        for (const Entry& f : files) {
            if (isCancelled(w.cancel))
                return {};
            if (!f.dir || f.link || f.name.toLower() == "__macosx"_L1 || entersLoop(w, dir, f))
                continue;
            error = inner(f.path, rel + u'/' + f.name);
            if (!error.isEmpty())
                return error;
        }
        return {};
    };

    for (const Entry& e : entries) {
        if (isCancelled(w.cancel))
            return out;
        const QString rel = folder.name + u'/' + e.name, low = e.name.toLower();
        QString error;
        if (e.dir) {
            if (low != "__macosx"_L1)
                error = inner(e.path, rel);
        } else if (!metadata(e, error) && error.isEmpty() && moduleSuffix(low)) {
            const FileState st = inspect(e.path);
            if (st.kind == "unreadable"_L1)
                error = st.error;
            else if (st.size < kMinExecutable)
                small << rel;
            else if (low == "libsceagc.sprx"_L1 || low == "libsceagcdriver.sprx"_L1 || low == "libscepsml.sprx"_L1)
                continue; // replaced by this program's set in every build
            else if (st.kind == "self"_L1 && !st.need.isEmpty())
                cut << rel;
            else if (st.kind == "other"_L1 || st.kind == "zero"_L1)
                other << rel;
        }
        if (!error.isEmpty())
            w.unreadable[rel] = error;
    }
    const auto it = [](const QStringList& l) { return pick(l, "it"_L1, "them"_L1); };
    if (!sub.isEmpty())
        out.stop.push_back({"This dump's fakelib folder cannot be used: "_L1 + namesText(sub) + u' ' + pick(sub)
                                + " in a folder inside fakelib (for example a copied folder or an emulator's debug build). The console "
                                  "loads libraries only from fakelib itself, and the build is refused. Move or delete "_L1
                                + it(sub) + "."_L1,
                            sub});
    if (!small.isEmpty())
        out.stop.push_back({"This dump's fakelib folder cannot be used: "_L1 + namesText(small) + u' ' + pick(small)
                                + " too small to be a library (a damaged or incomplete file), and the build is refused. Copy "_L1
                                + it(small) + " from the console again, or remove "_L1 + it(small)
                                + " from the fakelib folder if the game does not need it."_L1,
                            small});
    if (!cut.isEmpty())
        out.stop.push_back({namesText(cut) + u' ' + pick(cut)
                                + " incomplete: the file is shorter than its own header says, and the build's final check refuses such "
                                  "a library. Copy "_L1
                                + it(cut) + " from the console again, or remove "_L1 + it(cut)
                                + " from the fakelib folder if the game does not need it."_L1,
                            cut});
    if (!other.isEmpty())
        out.warn.push_back({namesText(other) + u' ' + pick(other, "has"_L1, "have"_L1) + " a library's name but "_L1 + pick(other)
                                + " not in an executable format. The build's final check is likely to refuse such a file: remove "_L1
                                + it(other) + " from the fakelib folder, or copy the library from the console again."_L1,
                            other});
    return out;
}

// ---- single rules -------------------------------------------------------------------------

// eboot.bin declares a lower SDK than param.json (provenance.sdk_lowered's rule).
bool sdkLowered(const QString& ebootSdk, const QString& paramSdk)
{
    static const QRegularExpression re(QRegularExpression::anchoredPattern(u"\\d{1,2}\\.\\d\\d"_s));
    return re.match(ebootSdk).hasMatch() && re.match(paramSdk).hasMatch() && ebootSdk.toDouble() < paramSdk.toDouble();
}

// Media/Modules/<Name>.prx files a Unity (il2cpp) eboot loads by name that are
// not in the dump (worker.missing_unity_modules). Read from the eboot's own
// bytes: a plain or fake-signed eboot keeps its strings readable. Empty when
// the eboot is too large to search, not readable, or loads no such file.
QStringList missingUnityModules(const Walk& w, const QString& ebootRel, const FileState* eboot)
{
    if (!eboot || (eboot->kind != "elf"_L1 && eboot->kind != "self"_L1) || eboot->encrypted || eboot->compressed
        || eboot->size > kMaxEbootScan)
        return {};
    Reader file(w.paths.value(ebootRel));
    const QByteArray raw = file.read(0, eboot->size);
    if (file.error())
        return {};
    const auto nameByte = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    };
    const QByteArray load("%s/Modules/");
    QHash<QString, QString> want; // lower-case path -> the path as the eboot spells it
    for (qsizetype at = raw.indexOf(load); at >= 0; at = raw.indexOf(load, at)) {
        at += load.size();
        qsizetype end = at;
        while (end < raw.size() && nameByte(raw[end]))
            ++end;
        const qsizetype suffix = QByteArrayView(raw).sliced(at, end - at).lastIndexOf(".prx");
        if (suffix < 1)
            continue;
        const QString name = QString::fromLatin1(raw.constData() + at, suffix + 4);
        want.insert("media/modules/"_L1 + name.toLower(), "Media/Modules/"_L1 + name);
    }
    QStringList missing;
    for (auto it = want.cbegin(); it != want.cend(); ++it)
        if (!w.rels.contains(it.key()) && !w.rels.contains("decrypted/"_L1 + it.key()))
            missing << it.value();
    return sorted(missing);
}

// Empty when sce_sys/param.json is there and reads as JSON, else what is wrong with it.
QString paramJsonProblem(const Walk& w)
{
    const QString rel = w.rels.value(u"sce_sys/param.json"_s);
    if (rel.isEmpty())
        return u"sce_sys/param.json is missing. The console reads the game's title, version and settings from it, so this dump is "
               "incomplete; a build is still made, with the details taken from the folder name and eboot.bin."_s;
    Reader file(w.paths.value(rel));
    QByteArray data = file.read(0, kMaxParamJson);
    if (data.startsWith("\xEF\xBB\xBF"))
        data.remove(0, 3);
    if (file.error() || !QJsonDocument::fromJson(data).isObject())
        return u"sce_sys/param.json cannot be read (it is damaged). A build is still made, with the details taken from the folder name "
               "and eboot.bin; copy the file from the console again if you can."_s;
    return {};
}

// title_recipes.known_source_files: the files among `rels` that are byte for
// byte a known package's own original file, and that package's name. A package
// counts only when every one of its game files is in the folder, and a file
// only when its size and SHA-256 are the original's. The files of the first
// package that knows any of them are returned. The title ID is not asked: the
// files decide, so a copy sold under another title ID is recognised too.
std::pair<QStringList, QString> knownFiles(const fs::path& root, const QStringList& rels, const Walk& w,
                                           const std::vector<KnownPackage>& packages)
{
    std::map<fs::path, std::vector<Entry>> listed;
    bool failed = false; // a folder that could not be listed: nothing is known, the cut-off rule stands
    // exporter.find_on_disk: matched without letter case, folder by folder.
    const auto onDisk = [&](const QString& rel) {
        fs::path cur = root;
        const QStringList parts = rel.split(u'/');
        for (qsizetype i = 0; i < parts.size(); ++i) {
            auto it = listed.find(cur);
            if (it == listed.end()) {
                it = listed.emplace(cur, std::vector<Entry>()).first;
                const QString error = listFolder(cur, it->second);
                if (!error.isEmpty() && error != errnoName(ENOENT) && error != errnoName(ENOTDIR)) {
                    failed = true;
                    return false;
                }
            }
            const Entry* hit = nullptr;
            for (const Entry& e : it->second) {
                if (e.name == parts[i]) {
                    hit = &e;
                    break;
                }
                if (!hit && e.name.compare(parts[i], Qt::CaseInsensitive) == 0)
                    hit = &e;
            }
            if (!hit || hit->dir != (i + 1 < parts.size()))
                return false;
            cur = hit->path;
        }
        return true;
    };
    for (const KnownPackage& package : packages) {
        QHash<QString, const KnownFile*> specs;
        bool whole = true;
        for (const KnownFile& f : package.files) {
            specs.insert(f.rel.toLower(), &f);
            whole = whole && onDisk(f.rel.toLower());
            if (failed)
                return {};
        }
        if (!whole)
            continue;
        QStringList found;
        for (const QString& rel : rels) {
            const KnownFile* spec = specs.value(lowerParts(rel).join(u'/'));
            const auto state = w.states.find(rel);
            if (!spec || state == w.states.end() || state->second.size != spec->size)
                continue;
            Reader file(w.paths.value(rel));
            QCryptographicHash hash(QCryptographicHash::Sha256);
            for (qint64 at = 0;;) {
                if (isCancelled(w.cancel))
                    return {};
                const QByteArray block = file.read(at, 4 << 20);
                if (block.isEmpty())
                    break;
                hash.addData(block);
                at += block.size();
            }
            if (file.error())
                return {};
            if (QString::fromLatin1(hash.result().toHex()) == spec->sha256)
                found << rel;
        }
        if (!found.isEmpty())
            return {found, package.name};
    }
    return {};
}

} // namespace

// ---- the public part ------------------------------------------------------------------------

// The original game files of the proven title packages the engine builds from
// its recipes: beta_gui/app/title_recipes/*/recipe.json of PS5 Backport GUI
// 0.3.6-test9 (commit d3e30c58), in the engine's order (by folder name). The
// recipes are packed inside the engine program, where this app cannot read
// them. Paths, sizes and SHA-256 only; no file content.
//
// To regenerate for a new engine: for each recipe.json, "title" and
// "content_version" give the name; for each key of "game_files" the part
// before "@" is the path (the keys "path", "path@pro" and "path@sdk5" are one
// game file for several variants and hold the same original), "size" the size
// and "container"."original_sha256" the hash. The comment above each package
// names its title IDs ("title_id", "also_title_ids"), for the reader only.
const std::vector<KnownPackage>& knownPackages()
{
    struct File {
        const char* rel;
        qint64 size;
        const char* sha256;
    };
    struct Package {
        const char* name;
        std::vector<File> files;
    };
    static const std::vector<KnownPackage> packages = [] {
        const std::vector<Package> table = {
            // PPSA01547
            {"Grand Theft Auto VI 01.003.001",
             {
                 {"eboot.bin", 194873497, "c6ffaa504ac5e046492fbe6d377453d26c5894fefafe715b6daceeac55a8f910"},
                 {"sce_module/libSceNpCppWebApi.prx", 8349495, "1eac7df2630bd55ee1444a121f39245c2583bddd4d005882c09ec0a1738a951e"},
                 {"sce_module/libc.prx", 1917210, "5c7a9a6e77e35c809555d580d15cff27f8a075168b23948bade33288577f3d7b"},
             }},
            // PPSA01649, PPSA07950
            {"Call of Duty 01.113.000",
             {
                 {"Immerse25API.prx", 932110, "197e9dab4b3422ca48385bd7c14f153df02cfca73b2b145c93ca2b30de5b9d67"},
                 {"Immerse25AudioAPI.prx", 830355, "a1b2ab18cd65bba0e0f6e1ce19057412630056d2f492b0f76885237040e08d72"},
                 {"Immerse25CommerceAPI.prx", 72466, "fdf843eae5d8053b7db7b5b2ae72d110b0f7875cb0c17d220b37093892a46e87"},
                 {"Immerse25Engine.prx", 64713, "93d3f66669d576972bc0c42d649b7784e2c01ad01fa49087d830db8d0a36a875"},
                 {"ImmerseAPI.prx", 917512, "847b48dd23fcee9aeaa3cc9b83673fbbe2e3082446802ea63cdf3f57807983ec"},
                 {"ImmerseAPI26.prx", 618802, "6cbdf16f35ca26b157f1be7b9c42f6585bfc738909eac6f0d54cc7f75c7ff2d4"},
                 {"ImmerseAudioAPI.prx", 209849, "17c5bc80a42bc339b234e61ba52748d4c8148425201c1f73fc9b7e03f5384d90"},
                 {"ImmerseAudioAPI26.prx", 1154035, "3a3943321fd0b56b8e8649427ad30db7f5d9e4017651f2f9b2bcb0ebcc071a3e"},
                 {"ImmerseCommerceAPI.prx", 63128, "a14001644c3ae72d99261a567e4b56a8bec52d294e9f74899d5c14c5f05ee2ef"},
                 {"ImmerseCommerceAPI26.prx", 72558, "b24a7039fc8ee2ce563ebb9211ba7b2a63166757dd0f0c3e14b0c8db2f8d00c2"},
                 {"ImmerseEngine.prx", 65027, "73496335761563383d7a767f2b4d08f800caed17a87166adaef855d8f8532260"},
                 {"ImmerseEngine26.prx", 87997, "5e419303fa4ba834bca395d56945bb051f6614817de0cb5cd2d974ddfe7cbd73"},
                 {"cod25/Immerse25API.prx", 932110, "197e9dab4b3422ca48385bd7c14f153df02cfca73b2b145c93ca2b30de5b9d67"},
                 {"cod25/Immerse25AudioAPI.prx", 830355, "a1b2ab18cd65bba0e0f6e1ce19057412630056d2f492b0f76885237040e08d72"},
                 {"cod25/Immerse25CommerceAPI.prx", 72466, "fdf843eae5d8053b7db7b5b2ae72d110b0f7875cb0c17d220b37093892a46e87"},
                 {"cod25/Immerse25Engine.prx", 64713, "93d3f66669d576972bc0c42d649b7784e2c01ad01fa49087d830db8d0a36a875"},
                 {"cod25/cod25-cod.elf", 80731107, "483fc7a95aa672501169dd3d9519853984932362e39de75242e3d2db4527972e"},
                 {"eboot.bin", 82296819, "515ff707de9c5b2bd02e96c95705bc02cbb4fa3d3ebb3251d544e8419f153c5f"},
                 {"libdiscord_partner_sdk.prx", 2610240, "9f3383021f02a572aaa525df4312c40b323b0102c103955ca941510eb9620a32"},
                 {"sce_module/libSceNpCppWebApi.prx", 8792711, "62beef327680e699c15685fc6d6f573df5eb1e48d950517ceb1f9d0271d17b21"},
                 {"sce_module/libc.prx", 1872354, "9caad98c6bc6299ae63af2657de1fdc9729d11620156f0408ba08e5145c2b404"},
                 {"sp26/ImmerseAPI26.prx", 618802, "6cbdf16f35ca26b157f1be7b9c42f6585bfc738909eac6f0d54cc7f75c7ff2d4"},
                 {"sp26/ImmerseAudioAPI26.prx", 1154035, "3a3943321fd0b56b8e8649427ad30db7f5d9e4017651f2f9b2bcb0ebcc071a3e"},
                 {"sp26/ImmerseCommerceAPI26.prx", 72558, "b24a7039fc8ee2ce563ebb9211ba7b2a63166757dd0f0c3e14b0c8db2f8d00c2"},
                 {"sp26/ImmerseEngine26.prx", 87997, "5e419303fa4ba834bca395d56945bb051f6614817de0cb5cd2d974ddfe7cbd73"},
                 {"sp26/sp26-cod.elf", 82296819, "1810398880fa21ecc652f2e610945c3cb1ce1d58042a6c414cfd89dec7ea36fb"},
                 {"telescope25.prx", 31048669, "8df9d6adaa1c830704cd19c747f5ebd138a5bfa386b7a7a081b3da0c4ce5102e"},
             }},
            // PPSA28502
            {"Pure Pool Pro 01.011.000",
             {
                 {"eboot.bin", 10662318, "8161b4fdea6525959d5b07945e5e5ce05a43340528dc5390ab7b1333ac2a61ab"},
                 {"sce_module/libSceFontGsm.prx", 248599, "e456b9c8b75ae35dd6173a9e6f0e79979afa393535b9c25ec1575606e359017e"},
                 {"sce_module/libSceJobManager.prx", 73046, "eeafb6aaa0d235b978dfff8e9b9ad9d9eec2ded92eb70f97142cf612e810d390"},
                 {"sce_module/libSceNpCppWebApi.prx", 8349799, "943606bfacb79c1c08087574c114e5fb6c9f06e15addc7eeea69956888ba7082"},
                 {"sce_module/libScePfs.prx", 1341503, "559a684ee180a823e5e1d25fd71f8d4c62689b9637641b9c154383f71bbdb6b8"},
                 {"sce_module/libc.prx", 1917506, "96898077db1f2f8ebdfb9eca9ff9f0ebfe462edfb96f952df5e9a6e70dde8398"},
                 {"sce_sys/about/right.sprx", 12768, "1ef39d22018e28fa0ca6cbf340e661f98af9a2e77361111140f7a337988d3b9d"},
             }},
            // PPSA34579
            {"Phantom Blade Zero 01.304.642",
             {
                 {"eboot.bin", 248826983, "aaaf0a5985c34975ef06bb8eaf9c8f9066bafe749f1a8ee456e46bea1309443c"},
                 {"prx/ak3daudiobedmixer.prx", 12269, "07f37b4c1001389cb5f9635e8378677e788bc43716d9ff9814c312dc6c2fff09"},
                 {"prx/akaudioinput.prx", 10717, "5898fd0896abb5093835313525ab06ef727f230ce72fe08a0f47158c2e998d3f"},
                 {"prx/akchannelrouter.prx", 10061, "da333f2dec7bb38a58972c0fa4c3f61c573b2a4a2566209ad5cc7ae3264009c8"},
                 {"prx/akcompressor.prx", 22909, "e1ee3d879c1040be2333bb4f28baa19f6db5d2ab38ee50ecc4be2aa04d1d8c75"},
                 {"prx/akdelay.prx", 10605, "551241e148e0ae276357ece879f7857e6bc8b3c69ea283acd18a148e4bdfea2e"},
                 {"prx/akexpander.prx", 22893, "e21e782516886a930f435c2a55a9b4df82ac313e71465fde938c6a9092124ca7"},
                 {"prx/akflanger.prx", 30557, "2d0535d97e283a556c87aa2a9b283b288c8fe110acdbc9390c1131cd489276fb"},
                 {"prx/akgain.prx", 11853, "b80af7abda4d3e04653785f9cb9a83454340763c92e482ea281089e2c6a22e2c"},
                 {"prx/akguitardistortion.prx", 34893, "7b49303a2d98e4c07051d0088191b21d854c303e3a3bb8883a1059c5bb69e18d"},
                 {"prx/akharmonizer.prx", 116845, "6da9854f0ce3b56103f7b0af4558a84cc4d5dd32d47dfc72b984314d6128a176"},
                 {"prx/akimpacter.prx", 51101, "fe74246eed4b2c6d6b0dfae7f8842d54e55f22e14d7e72fa178e26b8388b339b"},
                 {"prx/akmatrixreverb.prx", 52653, "838aa56f147943e06fd7ccea9b6f40118df5b5bc3775e5126d08076633b10ecc"},
                 {"prx/akmotion.prx", 17935, "48424fba67c03eed45d7632e68095e23ab23b83d0b423aa6f7b7debfd34cb0f5"},
                 {"prx/akparametriceq.prx", 17629, "c54d5d401b419adccf2d6b476782f3bf6805a42a1003bdeddc9d4abd040e2995"},
                 {"prx/akpeaklimiter.prx", 16109, "c6dd93db4254423ddb603e3ee65372bbe97dceba1857b3a39bac1f11067bfd5d"},
                 {"prx/akpitchshifter.prx", 24749, "3ea1f152a913b2afeb618cc5da308bac28e662e5b49f5790db768603bde1484b"},
                 {"prx/akrecorder.prx", 34477, "33e88d8485ead720f8290ced2bff98bce666738df84393df618935b5009cb02d"},
                 {"prx/akroomverb.prx", 104477, "ab734946edf7c52fbac4b596d91d4df10460233186875de209c39b4dd095c7dc"},
                 {"prx/aksilencegenerator.prx", 9085, "8e374b519a53fbd207f61e1601064875e7e8ce12f72a4462fad9a9e7c2767d8e"},
                 {"prx/aksinetone.prx", 9997, "d7fe581e3c5db4938b2ae9c63bfe04181188d2c0f356ce1865327a3fd60ede95"},
                 {"prx/akstereodelay.prx", 31901, "699d8905eef4ea79e795d08b9f45f59fb7a50036b30bcea3c1d9626e7df4bc54"},
                 {"prx/aksynthone.prx", 34189, "ca9c3136d9d41b779aa330751628b3e211042b245a6e7c32854a732e3d103659"},
                 {"prx/aktimestretch.prx", 129725, "a555503e9045e70b5f6c3ee0dd7e022d32f078c69b9dc0ac02331ee9875bc467"},
                 {"prx/aktonegen.prx", 30685, "5768de5f5be379e525f52edf25240f2cf8bce677f16a5318553ca86a9e8fdeba"},
                 {"prx/aktremolo.prx", 17213, "cbb44a6be44860aeaf9468b15718452bdbeb2e262aea860ea8502e654d4ba1e5"},
                 {"prx/akvorbishwaccelerator.prx", 6329, "abc84efe38231631edc110f9f31ea3c47c8cd64b16a9a27d77c7fdcf0336e81b"},
                 {"prx/masteringsuite.prx", 109628, "346e054e55d9f5f52d76cf19190f48f75c29bfe906771cd75e13ad3a6165d8a0"},
                 {"sce_module/libSceFontGsm.prx", 248835, "17c5e246202e5fdf6db99f55e2cd5af5f7580c30e8b6225833bf6e891842c380"},
                 {"sce_module/libSceJobManager.prx", 72982, "e99493226bbda5259e81436275a8e941c7f7dea3bbec82b9b7436928bb17d9d0"},
                 {"sce_module/libSceNpCppWebApi.prx", 8792375, "58014c83b7aa903b0b174acc75c96f152de69d10478c18d2d961e3ae9e635fca"},
                 {"sce_module/libScePfs.prx", 1377711, "67403850f8c604d97a28c7a4b6bba0b8540dfca2cd68f6710c5d408430b0fbf7"},
                 {"sce_module/libc.prx", 1872026, "d10d7d2e1b25edfa0b7a93239bbf333448ebb5a96821354a5984bc22d6cebc03"},
             }},
            // PPSA38500
            {"Grand Theft Auto VI 01.002.001",
             {
                 {"eboot.bin", 195555354, "4a8b2d1dc72d7f8320b98a61293cd9a0aad3a99d61b375e4a99e436afc13f3b1"},
                 {"sce_module/libc.prx", 1877882, "430e152a06d41aa60d87a24aca478e5194f508da6928cef3ffef4e2b71539a5d"},
                 {"sce_module/libSceNpCppWebApi.prx", 7936055, "ec0619f08c446ed018b20f36c5aaa0a63a977ccbad88956e7744fb33168252b4"},
             }},
        };
        std::vector<KnownPackage> out;
        for (const Package& p : table) {
            KnownPackage k{QString::fromLatin1(p.name), {}};
            for (const File& f : p.files)
                k.files.push_back({QString::fromLatin1(f.rel), f.size, QString::fromLatin1(f.sha256)});
            out.push_back(std::move(k));
        }
        return out;
    }();
    return packages;
}

FileState inspectFile(const QString& path) { return inspect(nativePath(path)); }

Report check(const QString& folder, const QString& paramSdk, bool ownBackport, const std::atomic_bool* cancel)
{
    return check(folder, paramSdk, ownBackport, cancel, knownPackages());
}

Report check(const QString& folder, const QString& paramSdk, bool ownBackport, const std::atomic_bool* cancel,
             const std::vector<KnownPackage>& known)
{
    Report rep;
    const fs::path root = nativePath(folder);
    Walk w;
    w.cancel = cancel;
    walkFolder(w, root, QString());

    const auto stopped = [&] {
        if (!isCancelled(cancel))
            return false;
        rep = Report();
        rep.cancelled = true;
        return true;
    };
    if (stopped())
        return rep;

    const auto add = [&](const QString& level, QLatin1StringView code, const QString& text, const QStringList& files = {},
                         bool judged = true) { rep.findings.push_back({level, code, text, sorted(files), judged}); };
    using Files = QStringList;
    const auto it = [](const Files& l) { return pick(l, "it"_L1, "them"_L1); };
    const auto itIs = [](const Files& l) { return pick(l, "it is"_L1, "they are"_L1); };
    const auto has = [](const Files& l) { return pick(l, "has"_L1, "have"_L1); };
    const auto firstOf = [](const Files& l) { return pick(l, "this file"_L1, "the first of them"_L1); };

    const QString ebootRel = w.rels.value(u"eboot.bin"_s);
    const auto ebootAt = w.states.find(ebootRel);
    const FileState* eboot = ebootRel.isEmpty() || ebootAt == w.states.end() ? nullptr : &ebootAt->second;
    const auto isExec = [](const FileState& s) { return s.kind == "elf"_L1 || s.kind == "self"_L1; };
    rep.ebootSdk = eboot ? eboot->sdk : QString();
    for (const auto& [rel, s] : w.states)
        rep.executables += isExec(s) ? 1 : 0;

    // The engine builds the decrypted copy at the file's real place.
    const auto hasDecryptedCopy = [&](const QString& rel) { return w.rels.contains("decrypted/"_L1 + rel.toLower()); };

    // ---- STOP: the build would be refused, or its result cannot start
    const bool ebootShort = eboot && isExec(*eboot) && eboot->size < kMinExecutable;
    if (ebootRel.isEmpty() && w.unreadable.contains(u"./"_s)) {
        // the folder itself could not be listed: not known, so not called a folder without eboot.bin
    } else if (ebootRel.isEmpty()) {
        add(kStop, "NO_EBOOT"_L1,
            u"There is no eboot.bin in this folder, so it is not a game folder. Choose the folder that holds eboot.bin."_s);
    } else if (w.unreadable.contains(ebootRel)) {
        // named with the files that could not be opened: not known, so not called damaged
    } else if (!eboot || !isExec(*eboot) || ebootShort) {
        QString what = u"is not a PS5 executable"_s;
        if (ebootShort)
            what = u"is only %1 bytes, shorter than any executable's header"_s.arg(eboot->size);
        else if (eboot && eboot->kind == "empty"_L1)
            what = u"is empty (0 bytes)"_s;
        else if (eboot && eboot->kind == "zero"_L1)
            what = u"holds only zero bytes"_s;
        add(kStop, "EBOOT_DAMAGED"_L1, "eboot.bin "_L1 + what + ": a damaged copy. Copy the game from the console again."_L1, {ebootRel});
    }
    if (ownBackport)
        add(kStop, "OWN_BACKPORT"_L1,
            u"This game folder is already backported: its fakelib folder holds the backport libraries this program installs. Use an "
            "unmodified game folder, or restore its originals first (Backups & support)."_s);
    if (!w.nested.isEmpty())
        add(kStop, "NESTED_BACKPORT"_L1,
            "This game folder contains another backport inside it: '"_L1 + w.nested.join("', '"_L1) + "' "_L1
                + pick(w.nested, "has its"_L1, "have their"_L1)
                + " own fakelib folder (an earlier output copied into the game folder?). Move it out of the game folder."_L1,
            w.nested);

    // Every executable is in one of these: `data` (no suffix: the engine leaves
    // it out when it cannot convert it), what the engine never converts (a
    // file that is not a module by name or place and carries no PS5 module
    // information, or is shorter than an executable header and not named like
    // a module), or `judged`.
    std::map<QString, FileState> judged;
    Files data, possible, left;
    for (const auto& [rel, s] : w.states) {
        if (!isExec(s) || isAboutModule(rel))
            continue;
        const bool tiny = s.size < kMinExecutable;
        const bool leftOut = !isModulePlace(rel) && s.moduleInfo == false;
        const bool skipped = leftOut || (tiny && !moduleNamed(rel)) || (ebootShort && rel == ebootRel);
        const bool suffixless = isSuffixlessData(rel);
        const bool notConverted = !s.need.isEmpty() || s.param == "bad"_L1;
        // A file the engine leaves out because it has no suffix and cannot be
        // converted, although its own header carries PS5 module information:
        // the engine says of such a build that it "is not known to be complete".
        if (suffixless && !skipped && s.moduleInfo == true && notConverted)
            possible << rel;
        else if ((suffixless && (s.param == "none"_L1 || notConverted)) || (leftOut && !tiny))
            left << rel;
        if (!suffixless && !skipped && !(tiny && hasDecryptedCopy(rel)))
            judged.emplace(rel, s);
    }
    const auto filter = [&](const std::function<bool(const FileState&)>& wanted) {
        Files out;
        for (const auto& [rel, s] : judged)
            if (wanted(s))
                out << rel;
        return sorted(out);
    };

    Files cut = filter([](const FileState& s) { return !s.need.isEmpty(); });
    if (!cut.isEmpty()) {
        const auto [same, package] = knownFiles(root, cut, w, known);
        if (stopped())
            return rep;
        if (!same.isEmpty()) {
            add(kInfo, "KNOWN_PACKAGE_FILES"_L1,
                namesText(same) + u' ' + pick(same) + " shorter than "_L1 + pick(same, "its"_L1, "their"_L1)
                    + " own header says, exactly as in the known "_L1 + package
                    + " package. The proven package for this game is made from "_L1 + pick(same, "this file"_L1, "these files"_L1)
                    + " as "_L1 + itIs(same) + ", so nothing has to be copied again."_L1,
                same);
            cut.removeIf([&](const QString& rel) { return same.contains(rel); });
        }
    }
    if (!cut.isEmpty()) {
        const FileState& first = judged.at(cut.first());
        add(kStop, "CUT_OFF"_L1,
            namesText(cut) + u' ' + pick(cut) + " incomplete: "_L1
                + (cut.size() == 1 ? QString("the file is "_L1 + grouped(QString::number(first.size))
                                             + " bytes, but its own header needs at least "_L1 + grouped(first.need) + " ("_L1
                                             + first.what + "). "_L1)
                                   : u"each file is shorter than its own header says. "_s)
                + "The copy was cut off: copy "_L1 + pick(cut, "this file"_L1, "these files"_L1) + " from the console again."_L1,
            cut);
    }
    const Files garbled = filter([](const FileState& s) { return s.param == "bad"_L1; });
    if (!garbled.isEmpty())
        add(kStop, "NOT_READABLE"_L1,
            namesText(garbled) + u' ' + has(garbled)
                + " a PS5 file header, but the content behind it is not what the header describes. "_L1
                + pick(garbled, "It is"_L1, "They are"_L1) + " most likely still encrypted (or damaged), and the build stops at "_L1
                + firstOf(garbled) + ": use a fully decrypted dump."_L1,
            garbled);
    const Files noInfo = filter([](const FileState& s) { return s.moduleInfo == false && s.need.isEmpty(); });
    if (!noInfo.isEmpty())
        add(kStop, "NO_MODULE_INFO"_L1,
            namesText(noInfo) + u' ' + pick(noInfo) + " in an executable format but "_L1 + has(noInfo)
                + " no PS5 module information, although the name or the folder says the console loads "_L1 + it(noInfo)
                + " as code. The build stops at "_L1 + firstOf(noInfo) + ". If "_L1 + itIs(noInfo)
                + " not part of the game, move "_L1 + it(noInfo)
                + " out of the game folder; otherwise copy the game from the console again."_L1,
            noInfo);
    const Files missing = missingUnityModules(w, ebootRel, eboot);
    if (!missing.isEmpty())
        add(kStop, "MODULES_MISSING"_L1,
            "This dump is incomplete: "_L1 + namesText(missing) + u' ' + pick(missing)
                + " missing from the game folder. The game loads "_L1 + it(missing)
                + " when it starts, so a backport made without "_L1 + it(missing)
                + " cannot start on an older firmware. Copy the whole game folder from the console again."_L1,
            missing);
    // A module's name on an empty or zero-filled file: the engine builds and
    // leaves the file, and the game cannot load it on any firmware. It stops
    // the build only where the game's code is known to be loaded from:
    // sce_module (the libraries the game starts with) and Media/Modules (the
    // modules a Unity eboot loads by name). Anywhere else games ship empty
    // placeholder files, so that stays a warning. Sony's "about" module is not
    // the game's code, and a file whose decrypted copy the build uses in its
    // place is not lost.
    Files about, mods, elsewhere;
    for (const QString& rel : std::as_const(w.damaged)) {
        const QString low = rel.toLower();
        if (isAboutModule(rel))
            about << rel;
        else if (low != "eboot.bin"_L1 && !hasDecryptedCopy(rel))
            (low.startsWith("sce_module/"_L1) || low.startsWith("media/modules/"_L1) ? mods : elsewhere) << rel;
    }
    if (!mods.isEmpty())
        add(kStop, "MODULE_DAMAGED"_L1,
            namesText(mods) + u' ' + pick(mods) + " empty or zero-filled (a damaged copy). The build would leave "_L1 + it(mods)
                + " as "_L1 + itIs(mods) + ", and the game cannot load "_L1 + pick(mods, "such a file"_L1, "such files"_L1)
                + " on any firmware. Copy "_L1 + pick(mods, "this file"_L1, "these files"_L1) + " from the console again."_L1,
            mods);
    const Fakelib fakelib = w.fakelib ? checkFakelib(*w.fakelib, w) : Fakelib();
    for (const auto& [text, files] : fakelib.stop)
        add(kStop, "FAKELIB_UNUSABLE"_L1, text, files);

    // ---- WARN: a build is made, but the dump is not as the console had it
    if (!elsewhere.isEmpty())
        add(kWarn, "MODULE_EMPTY"_L1,
            namesText(elsewhere) + u' ' + has(elsewhere) + " a module's name but "_L1 + pick(elsewhere)
                + " empty or zero-filled. The build leaves "_L1 + it(elsewhere) + " as "_L1 + itIs(elsewhere)
                + ". If the game loads "_L1 + pick(elsewhere, "it"_L1, "one of them"_L1)
                + " as a module, that fails on every firmware: it is then a damaged copy, and the file has to be copied from the console "
                  "again. A game's own empty placeholder file is harmless."_L1,
            elsewhere);
    if (!about.isEmpty())
        add(kWarn, "ABOUT_MODULE_DAMAGED"_L1,
            namesText(about)
                + " is empty or zero-filled (a damaged copy of Sony's \"about\" module, which is not the game's code). The build leaves "
                  "it as it is."_L1,
            about);
    if (!w.notExecutable.isEmpty())
        add(kWarn, "MODULE_NOT_EXECUTABLE"_L1,
            namesText(w.notExecutable) + u' ' + has(w.notExecutable) + " a module's name but "_L1 + pick(w.notExecutable)
                + " not in an executable format (other content). The build leaves "_L1 + it(w.notExecutable) + " as "_L1
                + itIs(w.notExecutable) + "; if the game loads "_L1 + it(w.notExecutable)
                + " as a module, that fails on every firmware. If "_L1 + pick(w.notExecutable, "it"_L1, "one"_L1)
                + " should be a module, copy it from the console again."_L1,
            w.notExecutable);
    for (const auto& [text, files] : fakelib.warn)
        add(kWarn, "FAKELIB_NOT_LIBRARY"_L1, text, files);
    const auto isMarked = [](const FileState& s) { return s.encrypted || s.compressed; };
    const Files marked =
        filter([&](const FileState& s) { return isMarked(s) && s.param == "unknown"_L1 && s.need.isEmpty(); });
    if (!marked.isEmpty())
        add(kWarn, "MARKED_ENCRYPTED"_L1,
            namesText(marked) + u' ' + pick(marked) + " marked as encrypted or compressed, and "_L1
                + pick(marked, "its"_L1, "their"_L1) + " content could not be read here. If "_L1
                + pick(marked, "it"_L1, "they"_L1) + " really "_L1 + pick(marked) + ", the build stops at "_L1 + firstOf(marked)
                + " (\"could not be converted\"): use a fully decrypted dump."_L1,
            marked, false);
    if (!possible.isEmpty())
        add(kWarn, "POSSIBLE_MODULE_LEFT_OUT"_L1,
            namesText(possible) + u' ' + has(possible)
                + " no file suffix and cannot be converted (cut off, or not readable), so the build leaves "_L1 + it(possible)
                + " out as game data. "_L1 + pick(possible, "Its"_L1, "Their"_L1) + " own header says "_L1
                + pick(possible, "it is a PS5 executable or module"_L1, "they are PS5 executables or modules"_L1)
                + ", so a build made without "_L1 + it(possible) + " is not known to be complete."_L1,
            possible, false);
    const Files unread =
        filter([&](const FileState& s) { return !isMarked(s) && s.param == "unknown"_L1 && s.need.isEmpty(); });
    if (!unread.isEmpty())
        add(kWarn, "HEADER_UNREAD"_L1,
            namesText(unread) + u' ' + pick(unread, "starts"_L1, "start"_L1) + " like a PS5 executable, but "_L1
                + pick(unread, "its"_L1, "their"_L1) + " header is not in a form this check reads, so "_L1
                + pick(unread, "it was"_L1, "they were"_L1) + " not judged here. The build's own checks decide."_L1,
            unread, false);
    if (!w.unreadable.empty()) {
        Files why;
        for (const auto& [rel, error] : w.unreadable) {
            rep.unreadable << rel;
            why << error;
        }
        rep.unreadable = sorted(rep.unreadable);
        why.removeDuplicates();
        add(kWarn, "UNREADABLE"_L1,
            namesText(rep.unreadable) + " could not be opened ("_L1 + sorted(why).join(", "_L1) + "), so "_L1
                + pick(rep.unreadable, "it was"_L1, "they were"_L1)
                + " not checked. A build reads every file of the game folder: close other programs that use the folder, check the drive, "
                  "then check again."_L1,
            rep.unreadable, false);
    }
    if (sdkLowered(rep.ebootSdk, paramSdk))
        add(kWarn, "SDK_LOWERED"_L1,
            "eboot.bin is built for SDK "_L1 + rep.ebootSdk + ", but param.json says SDK "_L1 + paramSdk
                + ": this dump may already be backported by another tool. A build is still made. If the result does not start, use an "
                  "unmodified dump (a crash in code another tool changed cannot be undone here, GitHub #30)."_L1);
    if (!w.esbak.isEmpty())
        add(kWarn, "OTHER_TOOL"_L1,
            "This dump was already processed by another backport tool: it holds that tool's .esbak backups ("_L1 + namesText(w.esbak)
                + "). The build reads the game's files as they are now. If the result does not start, use an unmodified dump."_L1,
            w.esbak);
    if (!w.strays.isEmpty())
        add(kWarn, "STRAY_COPIES"_L1,
            namesText(w.strays) + u' ' + pick(w.strays, "looks like a copy"_L1, "look like copies"_L1)
                + " kept in the game folder. The build converts "_L1 + it(w.strays) + " like the game's own files; if "_L1
                + itIs(w.strays) + " not part of the game, move "_L1 + it(w.strays) + " out first."_L1,
            w.strays);
    if (const QString problem = paramJsonProblem(w); !problem.isEmpty())
        add(kWarn, "PARAM_JSON"_L1, problem);

    // ---- INFO: the build deals with these by itself
    if (w.hasDecrypted)
        add(kInfo, "DECRYPTED_FOLDER"_L1,
            u"This dump has a 'decrypted' folder. Where the game folder has no copy of a file at its real place, the build uses the "
            "decrypted copy."_s);
    if (!w.launchers.isEmpty())
        add(kInfo, "DUMP_LAUNCHER"_L1, namesText(w.launchers) + ": the dump tool's own launcher, left out of the build."_L1, w.launchers);
    if (!left.isEmpty())
        add(kInfo, "DATA_FILES"_L1,
            QString::number(left.size()) + " file(s) in an executable format are not PS5 modules"_L1
                + (w.suffixlessMore ? u" (and maybe some of %1 more files without a suffix that were not read)"_s.arg(w.suffixlessMore)
                                    : QString())
                + ": the build leaves them out as game data ("_L1 + namesText(left) + ")."_L1,
            left);

    if (stopped())
        return rep;
    const auto any = [&](const std::function<bool(const Finding&)>& is) {
        return std::any_of(rep.findings.begin(), rep.findings.end(), is);
    };
    rep.verdict = any([](const Finding& f) { return f.level == kStop; })   ? kStop
                  : any([](const Finding& f) { return !f.judged; })        ? kIncomplete
                  : any([](const Finding& f) { return f.level == kWarn; }) ? kWarn
                                                                           : kOk;
    rep.summary = summaryText(rep);
    return rep;
}

bool stops(const Report& report) { return report.verdict == kStop; }

QString pill(const Report& report)
{
    for (const Finding& f : report.findings) {
        if (f.level != kStop)
            continue;
        if (f.code == "CUT_OFF"_L1 || f.code == "MODULES_MISSING"_L1)
            return FW_TR_NOOP("Incomplete dump");
        if (f.code == "NOT_READABLE"_L1 || f.code == "NO_MODULE_INFO"_L1)
            return FW_TR_NOOP("Unreadable dump");
        if (f.code == "NESTED_BACKPORT"_L1)
            return FW_TR_NOOP("Backport inside");
        if (f.code == "OWN_BACKPORT"_L1)
            return FW_TR_NOOP("Already backported");
        return FW_TR_NOOP("Damaged dump"); // eboot.bin, a module or the fakelib folder
    }
    return {};
}

QString stopText(const Report& report)
{
    QStringList out;
    for (const Finding& f : report.findings)
        if (f.level == kStop)
            out << f.text;
    return out.join(u' ');
}

QStringList reportLines(const Report& report, const QString& title)
{
    QStringList out = {title.isEmpty() ? u"Dump check"_s : u"Dump check: "_s + title, report.summary};
    if (!report.ebootSdk.isEmpty())
        out << "eboot.bin is built for SDK "_L1 + report.ebootSdk + ". Executable files read: "_L1
                   + QString::number(report.executables) + "."_L1;
    const auto part = [&](const QString& head, const std::function<bool(const Finding&)>& in) {
        QStringList lines;
        for (const Finding& f : report.findings)
            if (in(f))
                lines << u"  \u2022 "_s + f.text;
        if (!lines.isEmpty())
            out << QString() << head << lines;
    };
    part(u"CANNOT BE BUILT:"_s, [](const Finding& f) { return f.level == kStop; });
    part(u"COULD NOT BE JUDGED:"_s, [](const Finding& f) { return f.level != kStop && !f.judged; });
    part(u"TO KNOW FIRST:"_s, [](const Finding& f) { return f.level == kWarn && f.judged; });
    part(u"FOR INFORMATION:"_s, [](const Finding& f) { return f.level == kInfo && f.judged; });
    if (report.verdict != kStop)
        out << QString()
            << u"This check reads file headers only. It cannot see a file that is complete but has wrong content, or code another tool "
               "changed inside an executable; the build's own checks name those."_s;
    return out;
}

} // namespace fw::bp::dumpcheck
