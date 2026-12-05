// Edge cases of the three image writers (exFAT, FFPKG/UFS2, PFS) through the
// real job classes: files exactly on, one byte under and one byte over every
// cluster, fragment and block size the formats use, the sizes where UFS2
// goes from direct to indirect and to double-indirect blocks, names and
// paths at the formats' limits, thousands of entries in one folder, and a
// sweep that damages single bytes all over a finished image and requires the
// full verification to notice.
//
// Every row builds with full verification on, verifies again with the
// verify job, extracts with the format's own extractor and compares names,
// sizes and SHA-256 with the source folder, which must be unchanged.
//
// All data is synthetic. Results are MOCK as far as a console is concerned:
// they show that the app reads back what it wrote, not that a PS5 mounts it.

#include "core/FileUtil.h"
#include "core/Settings.h"
#include "core/Zip.h"
#include "connect/ps5/Module.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/SparseFile.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QMap>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>

#include <functional>

#ifdef Q_OS_LINUX
#include <csignal>
#include <sys/resource.h>
#endif

using namespace fw;

namespace {

constexpr qint64 kKiB = 1024;
constexpr qint64 kMiB = 1024 * 1024;

struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    explicit Env(const QString& dir)
    {
        ModuleContext ctx{*schema, deps, jobs};
        general::registerModule(ctx);
        exfat::registerModule(ctx);
        ufs2::registerModule(ctx);
        pfs::registerModule(ctx);
        fpkg::registerModule(ctx);
        ampr::registerModule(ctx);
        ps5::registerModule(ctx);
        integration::registerModule(ctx);
        store = std::make_unique<SettingsStore>(schema, dir + QStringLiteral("/settings.json"));
        (void)store->load();
        (void)store->setValue(general::keys::kFreeSpaceMarginMiB, 0);
        (void)store->setValue(general::keys::kAutoRetryCount, 0);
        (void)store->setValue(general::keys::kVerifyAfterBuild, true);
        (void)store->setValue(general::keys::kVerifyMode, QStringLiteral("full"));
    }
    Result<JobOutcome> run(const QString& kind, const QJsonObject& params, const QVariantMap& overrides = {},
                           const std::function<void(const ProgressSnapshot&)>& watch = {})
    {
        FW_TRY_ASSIGN(auto job, jobs.create(kind, params));
        QTemporaryDir temp;
        ProgressReporter reporter([&watch](const ProgressSnapshot& s) {
            if (watch)
                watch(s);
        }, 0);
        const SettingsValues settings = store->snapshot().withOverrides(overrides);
        CancellationToken token;
        JobContext ctx{QStringLiteral("edges"), token, &reporter, Log(QStringLiteral("edges")), settings, temp.path()};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
        FW_TRY(job->validate(ctx.settings));
        return job->run(ctx);
    }
};

QString describe(const Result<JobOutcome>& r)
{
    if (!r.ok())
        return QStringLiteral("error ") + errorCodeName(r.error().code) + QStringLiteral(" ") + r.error().toLogString();
    return QStringLiteral("outcome ") + verificationName(r->verification) + QStringLiteral(" ") + r->summary + QStringLiteral(" | ")
         + r->verificationDetail + QStringLiteral(" | warnings: ") + r->warnings.join(QStringLiteral(" / "));
}

bool passed(const Result<JobOutcome>& r)
{
    return r.ok() && r->verification == Verification::Passed;
}

// A verification that says the image is bad: a failed check or a refusal to
// read it. Anything else lets a damaged image through.
bool caught(const Result<JobOutcome>& r)
{
    return !r.ok() || r->verification == Verification::Failed;
}

QByteArray noise(qint64 n, quint32 seed)
{
    QByteArray b(qsizetype(n), Qt::Uninitialized);
    quint32 x = seed * 2654435761u + 1;
    for (qint64 i = 0; i < n; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        b[qsizetype(i)] = char(x >> 11);
    }
    return b;
}

// Text that zlib shrinks well, different for every seed.
QByteArray compressible(qint64 n, quint32 seed)
{
    QByteArray b(qsizetype(n), '\0');
    for (qint64 i = 0; i < n; ++i)
        b[qsizetype(i)] = char('a' + ((i / 61 + seed + (i % 7 == 0 ? i / 7 : 0)) % 19));
    return b;
}

bool put(const QString& root, const QString& rel, const QByteArray& data)
{
    const QString path = QDir(root).filePath(rel);
    if (!QDir().mkpath(toLongPath(QFileInfo(path).absolutePath())))
        return false;
    QFile f(toLongPath(path));
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size();
}

QByteArray sha256Of(const QString& path)
{
    QFile f(toLongPath(path));
    if (!f.open(QIODevice::ReadOnly))
        return QByteArrayLiteral("<unreadable>");
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (!h.addData(&f))
        return QByteArrayLiteral("<unreadable>");
    return h.result().toHex();
}

struct Entry {
    bool dir = false;
    qint64 size = 0;
    QByteArray sha;
};
using Manifest = QMap<QString, Entry>;

Manifest manifestOf(const QString& root)
{
    Manifest m;
    QDirIterator it(toLongPath(root), QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    const QDir base(toLongPath(root));
    while (it.hasNext()) {
        const QString p = it.next();
        const QFileInfo fi = it.fileInfo();
        Entry e;
        e.dir = fi.isDir();
        if (!e.dir) {
            e.size = fi.size();
            e.sha = sha256Of(p);
        }
        m.insert(base.relativeFilePath(p), e);
    }
    return m;
}

QString diffManifests(const Manifest& expected, const Manifest& actual)
{
    QStringList out;
    for (auto it = expected.begin(); it != expected.end(); ++it) {
        const auto a = actual.constFind(it.key());
        if (a == actual.cend()) {
            out << QStringLiteral("missing: ") + it.key();
            continue;
        }
        if (a->dir != it->dir)
            out << QStringLiteral("kind differs: ") + it.key();
        else if (!it->dir && (a->size != it->size || a->sha != it->sha))
            out << QStringLiteral("content differs: %1 (%2 bytes expected, %3 found)").arg(it.key()).arg(it->size).arg(a->size);
    }
    for (auto it = actual.begin(); it != actual.end(); ++it)
        if (!expected.contains(it.key()))
            out << QStringLiteral("not expected: %1%2").arg(it.key(), it->dir ? QStringLiteral("/") : QStringLiteral(" (%1 bytes)").arg(it->size));
    if (out.size() > 12) {
        const qsizetype n = out.size();
        out = out.mid(0, 12);
        out << QStringLiteral("... %1 differences in all").arg(n);
    }
    return out.join(u'\n');
}

const QString kParam = QStringLiteral(
    "{\"titleId\":\"PPSA04243\",\"contentId\":\"UP0000-PPSA04243_00-EDGESTEST0000000\",\"contentVersion\":\"01.000.000\","
    "\"applicationCategoryType\":0,\"applicationDrmType\":\"free\",\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
    "\"en-US\":{\"titleName\":\"Edges Test\"}}}");

// What every fixture starts with: enough of a game for the build jobs.
const QByteArray kEbootMagic("\x54\x14\xF5\xEE", 4);

bool putGameBase(const QString& d)
{
    return put(d, QStringLiteral("eboot.bin"), kEbootMagic + noise(60000, 1))
        && put(d, QStringLiteral("sce_sys/param.json"), kParam.toUtf8());
}

// A solid 7z (LZMA2) of `entries` (absolute paths below `root`), each under `prefix`.
la_ssize_t appendToFile(struct archive*, void* client, const void* buffer, size_t length)
{
    QFile* f = static_cast<QFile*>(client);
    return f->write(static_cast<const char*>(buffer), qint64(length)) == qint64(length) ? la_ssize_t(length) : -1;
}

bool write7z(const QString& path, const QString& prefix, const QString& root, const QStringList& entries)
{
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    struct archive* a = archive_write_new();
    bool ok = archive_write_set_format_7zip(a) == ARCHIVE_OK;
    ok = ok && archive_write_set_options(a, "7zip:compression=lzma2,7zip:compression-level=1") == ARCHIVE_OK;
    archive_write_set_bytes_in_last_block(a, 1);
    ok = ok && archive_write_open(a, &out, nullptr, appendToFile, nullptr) == ARCHIVE_OK;
    for (const QString& p : entries) {
        if (!ok)
            break;
        const QFileInfo fi(p);
        struct archive_entry* e = archive_entry_new();
        archive_entry_copy_pathname_w(e, (prefix + QDir(root).relativeFilePath(p)).toStdWString().c_str());
        archive_entry_set_mtime(e, time_t(1700000000), 0);
        QByteArray data;
        if (fi.isDir()) {
            archive_entry_set_filetype(e, AE_IFDIR);
            archive_entry_set_perm(e, 0755);
        } else {
            QFile in(p);
            ok = in.open(QIODevice::ReadOnly);
            data = in.readAll();
            archive_entry_set_filetype(e, AE_IFREG);
            archive_entry_set_perm(e, 0644);
            archive_entry_set_size(e, data.size());
        }
        ok = ok && archive_write_header(a, e) == ARCHIVE_OK;
        if (ok && !data.isEmpty())
            ok = archive_write_data(a, data.constData(), size_t(data.size())) == la_ssize_t(data.size());
        archive_entry_free(e);
    }
    ok = archive_write_close(a) == ARCHIVE_OK && ok;
    archive_write_free(a);
    return ok && out.flush();
}

// ---- formats ----------------------------------------------------------------------

struct Fmt {
    QString id;
    QString buildKind, verifyKind, extractKind;
    QString ext;
    QVariantMap overrides;
    bool pfs() const { return buildKind == pfs::kinds::kBuild; }
    bool compressed() const { return ext == u".ffpfsc"; }
};

const QList<Fmt>& formats()
{
    static const QList<Fmt> f = {
        {QStringLiteral("exfat"), exfat::kJobBuild, exfat::kJobVerify, exfat::kJobExtract, QStringLiteral(".exfat"), {}},
        {QStringLiteral("exfat-4k"), exfat::kJobBuild, exfat::kJobVerify, exfat::kJobExtract, QStringLiteral(".exfat"),
         {{exfat::keys::kClusterSize, QStringLiteral("4096")}}},
        {QStringLiteral("ffpkg"), ufs2::kinds::kBuild, ufs2::kinds::kVerify, ufs2::kinds::kExtract, QStringLiteral(".ffpkg"), {}},
        {QStringLiteral("ffpkg-32k"), ufs2::kinds::kBuild, ufs2::kinds::kVerify, ufs2::kinds::kExtract, QStringLiteral(".ffpkg"),
         {{ufs2::keys::kBlockSize, QStringLiteral("32768")}, {ufs2::keys::kFragmentSize, QStringLiteral("32768")}}},
        {QStringLiteral("ffpfs"), pfs::kinds::kBuild, pfs::kinds::kVerify, pfs::kinds::kExtract, QStringLiteral(".ffpfs"), {}},
        {QStringLiteral("ffpfs-4k"), pfs::kinds::kBuild, pfs::kinds::kVerify, pfs::kinds::kExtract, QStringLiteral(".ffpfs"),
         {{pfs::keys::kBlockSize, QStringLiteral("4096")}}},
        {QStringLiteral("ffpfsc"), pfs::kinds::kBuild, pfs::kinds::kVerify, pfs::kinds::kExtract, QStringLiteral(".ffpfsc"), {}},
    };
    return f;
}

const Fmt& fmt(const QString& id)
{
    for (const Fmt& f : formats())
        if (f.id == id)
            return f;
    qFatal("unknown format %s", qPrintable(id));
    return formats().front();
}

QJsonObject buildParams(const Fmt& f, const QString& source, const QString& output)
{
    QJsonObject p{{QStringLiteral("source"), source}, {QStringLiteral("output"), output}};
    if (f.pfs())
        p.insert(QStringLiteral("format"), f.ext.mid(1));
    return p;
}

QJsonObject extractParams(const Fmt& f, const QString& image, const QString& output)
{
    QJsonObject p{{QStringLiteral("image"), image}, {QStringLiteral("output"), output}};
    if (f.pfs())
        p.insert(QStringLiteral("deep"), true);
    return p;
}

// The sizes that sit on a boundary of some format: sectors, exFAT clusters,
// UFS2 fragments and blocks, PFS blocks, the PFSC block, and the twelve
// direct blocks of a UFS2 inode at both block sizes.
QList<qint64> boundarySizes()
{
    QList<qint64> out = {0, 1, 2};
    for (qint64 unit : {512LL, 4096LL, 8192LL, 16384LL, 32768LL, 65536LL, 131072LL, 12 * 32768LL, 12 * 65536LL, 13 * 65536LL, 1 * kMiB})
        for (qint64 d : {-1LL, 0LL, 1LL})
            out << unit + d;
    return out;
}

} // namespace

class TestWriterEdges : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_tmp;
    std::unique_ptr<Env> m_env;

    QString path(const QString& rel) const { return m_tmp.filePath(rel); }

    QString freshDir(const QString& rel)
    {
        const QString p = path(rel);
        (void)removeTreeSafely(p);
        QDir().mkpath(p);
        return p;
    }

    // Build, verify, extract and compare. `expected` is the source's manifest
    // taken before the build (PFS adds its .pfskeep markers to it here).
    void roundTrip(const Fmt& f, const QString& game, const QString& tag)
    {
        const Manifest before = manifestOf(game);
        QVERIFY(!before.isEmpty());
        const QString dir = freshDir(QStringLiteral("rt-") + tag);
        const QString image = QDir(dir).filePath(QStringLiteral("game") + f.ext);

        const auto built = m_env->run(f.buildKind, buildParams(f, game, image), f.overrides);
        QVERIFY2(passed(built), qPrintable(QStringLiteral("build: ") + describe(built)));
        QVERIFY2(QFileInfo(image).isFile(), "the image is not there");
        QVERIFY2(!QFileInfo::exists(image + QStringLiteral(".fw.part")), "a .fw.part was left");
        const QString changed = diffManifests(before, manifestOf(game));
        QVERIFY2(changed.isEmpty(), qPrintable(QStringLiteral("the source folder changed:\n") + changed));

        const auto verified = m_env->run(f.verifyKind, {{QStringLiteral("image"), image}, {QStringLiteral("source"), game}}, f.overrides);
        QVERIFY2(passed(verified), qPrintable(QStringLiteral("verify: ") + describe(verified)));

        const QString out = QDir(dir).filePath(QStringLiteral("x/game"));
        const auto extracted = m_env->run(f.extractKind, extractParams(f, image, out), f.overrides);
        QVERIFY2(extracted.ok() && extracted->verification != Verification::Failed,
                 qPrintable(QStringLiteral("extract: ") + describe(extracted)));
        Manifest expected = before;
        if (f.pfs()) {
            // An empty folder is kept by an empty .pfskeep file (pfs.keepEmptyFolders).
            const QByteArray none = QByteArrayLiteral("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
            for (auto it = before.begin(); it != before.end(); ++it) {
                if (!it->dir)
                    continue;
                const QString prefix = it.key() + u'/';
                const auto j = before.lowerBound(prefix);
                if (j == before.end() || !j.key().startsWith(prefix))
                    expected.insert(prefix + QStringLiteral(".pfskeep"), Entry{false, 0, none});
            }
        }
        const QString diff = diffManifests(expected, manifestOf(out));
        QVERIFY2(diff.isEmpty(), qPrintable(QStringLiteral("extracted files differ:\n") + diff));
        (void)removeTreeSafely(dir);
    }

    static void addFormatRows(bool everyVariant = true)
    {
        QTest::addColumn<QString>("format");
        for (const Fmt& f : formats())
            if (everyVariant || !f.id.contains(u'-'))
                QTest::newRow(qPrintable(f.id)) << f.id;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_tmp.isValid());
        fwtest::isolateAppData(m_tmp);
        m_env = std::make_unique<Env>(m_tmp.path());
    }

    // ---- sizes on every boundary -----------------------------------------------------

    void boundarySizes_data() { addFormatRows(); }

    void boundarySizes()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        const QString game = path(QStringLiteral("boundary-game"));
        if (!QFileInfo(game).isDir()) {
            QVERIFY(putGameBase(game));
            quint32 seed = 100;
            for (qint64 size : ::boundarySizes()) {
                // Random and compressible data by turns, so that the compressed
                // container meets both kinds at every size.
                const QByteArray data = (seed % 2) ? noise(size, seed) : compressible(size, seed);
                QVERIFY(put(game, QStringLiteral("edge/s%1.bin").arg(size, 8, 10, QLatin1Char('0')), data));
                ++seed;
            }
            // The same sizes again as the only file of a folder, and all zeros
            // (a writer that leaves holes must still give the right length).
            for (qint64 size : {65535LL, 65536LL, 65537LL})
                QVERIFY(put(game, QStringLiteral("alone/%1/only.bin").arg(size), QByteArray(qsizetype(size), '\0')));
        }
        roundTrip(f, game, QStringLiteral("boundary-") + format);
    }

    // The file that needs the first double-indirect block of a UFS2 inode:
    // twelve direct blocks and one indirect block of bsize/8 pointers end at
    // (12 + 4096) * 32 KiB = 128.4 MiB with 32 KiB blocks. One byte under, on
    // and over that size; the data sits at both ends and around the boundary,
    // the rest is a hole in the source.
    void ufs2DoubleIndirectBoundary_data()
    {
        QTest::addColumn<qint64>("delta");
        QTest::newRow("last byte of single indirect") << qint64(0);
        QTest::newRow("first byte of double indirect") << qint64(1);
        QTest::newRow("one block into double indirect") << qint64(32768 + 1);
    }

    void ufs2DoubleIndirectBoundary()
    {
        QFETCH(qint64, delta);
        const Fmt& f = fmt(QStringLiteral("ffpkg-32k"));
        const qint64 boundary = (12 + 32768 / 8) * 32768LL;
        const qint64 size = boundary + delta;
        if (QStorageInfo(m_tmp.path()).bytesAvailable() < 4 * size)
            QSKIP("not enough room in the temporary folder for a 128 MiB image and its extraction");
        const QString game = freshDir(QStringLiteral("dind-game"));
        QVERIFY(putGameBase(game));
        QList<QPair<qint64, QByteArray>> marks = {{0, noise(70000, 7)},
                                                  {12 * 32768LL - 100, noise(200, 8)},
                                                  {boundary - 40000, noise(40000 + std::min<qint64>(delta, 40000), 9)}};
        const qint64 allocated = fwtest::makeSparseFile(game + QStringLiteral("/data.bin"), size, marks);
        QVERIFY(allocated >= 0);
        roundTrip(f, game, QStringLiteral("dind"));
        (void)removeTreeSafely(game);
    }

    // ---- names and paths at the limits -----------------------------------------------

    void nameAndPathLimits_data() { addFormatRows(false); }

    void nameAndPathLimits()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        const QString game = path(QStringLiteral("limits-game"));
        if (!QFileInfo(game).isDir()) {
            QVERIFY(putGameBase(game));
            // 255 characters: the longest name exFAT, UFS2 and PFS all hold.
            QVERIFY(put(game, QString(251, u'n') + QStringLiteral(".bin"), noise(3000, 20)));
            QVERIFY(put(game, QString(255, u'd') + QStringLiteral("/inside.bin"), noise(3001, 21)));
            // Names one character apart at the 15-character steps of exFAT's
            // name entries and the 4- and 8-byte padding of UFS2 and PFS entries.
            for (int n : {1, 2, 3, 4, 7, 8, 9, 14, 15, 16, 29, 30, 31, 44, 45, 46, 254})
                QVERIFY(put(game, QStringLiteral("names/") + QString(n, QChar(u'a' + n % 26)), noise(n, 30 + quint32(n))));
            // 40 folders deep, and a path of more than 1,000 characters (700 on
            // macOS, whose whole paths end at 1,024 with the temporary folder in front).
            QString deep;
            for (int i = 0; i < 40; ++i)
                deep += QStringLiteral("level-%1/").arg(i, 2, 10, QLatin1Char('0'));
            QVERIFY(put(game, deep + QStringLiteral("leaf.bin"), noise(5000, 22)));
#ifdef Q_OS_MACOS
            const int lengthyFolders = 6;
#else
            const int lengthyFolders = 9;
#endif
            QString lengthy;
            for (int i = 0; i < lengthyFolders; ++i)
                lengthy += QString(120, QChar(u'A' + i)) + u'/';
            QVERIFY(lengthy.size() > (lengthyFolders == 9 ? 1000 : 700));
            QVERIFY(put(game, lengthy + QStringLiteral("at-the-end.bin"), noise(5001, 23)));
            // Names that sort around each other in upper and lower case, with
            // dots, spaces and the characters every format allows.
            for (const char* name : {"a", "B", "c.d", "C.e", ".hidden", "..two", "with space.txt", "trailing.dot.x", "#$%&'()+,-;=@[]^_`{}~"})
                QVERIFY(put(game, QStringLiteral("sort/") + QLatin1String(name), QByteArray(name)));
        }
        roundTrip(f, game, QStringLiteral("limits-") + format);
    }

    // Unicode names where each format's own limit differs: exFAT counts
    // UTF-16 units, UFS2 counts UTF-8 bytes. (PFS names are ASCII only.)
    void unicodeNameLimits()
    {
        const QString game = freshDir(QStringLiteral("unicode-game"));
        QVERIFY(putGameBase(game));
        // 85 three-byte characters are 255 bytes: the longest UFS2 name.
        QVERIFY(put(game, QString(85, QChar(0x6587)), noise(900, 40)));
        // A surrogate pair at the very end of a name and of a name entry.
        QVERIFY(put(game, QString(13, u'p') + QString::fromUtf8("\xF0\x9F\x8E\xAE"), noise(901, 41)));
        QVERIFY(put(game, QString::fromUtf8("\xF0\x9F\x8E\xAE") + QStringLiteral("/") + QString::fromUtf8("\xF0\x9F\x98\x80.bin"), noise(902, 42)));
        // Composed and decomposed forms of one letter are two names.
        QVERIFY(put(game, QString::fromUtf8("forms/\xC3\xA9.txt"), "composed"));
#ifndef Q_OS_MACOS // APFS holds one of the two forms only
        QVERIFY(put(game, QString::fromUtf8("forms/e\xCC\x81.txt"), "decomposed"));
#endif
        roundTrip(fmt(QStringLiteral("exfat")), game, QStringLiteral("unicode-exfat"));
        roundTrip(fmt(QStringLiteral("ffpkg")), game, QStringLiteral("unicode-ffpkg"));

        // 86 of them are 258 bytes: exFAT takes the name (86 units), UFS2
        // cannot, and must say so instead of cutting the name.
        const QString tooLong = QString(86, QChar(0x6587));
        if (!put(game, tooLong, noise(903, 43))) {
#ifdef Q_OS_WIN
            QFAIL("could not write a name of 86 units");
#else
            // ext4 and APFS stop at 255 bytes themselves: no folder there can hold the name.
            QSKIP("this system's drives hold no name above 255 bytes; UFS2's refusal of one is checked on Windows");
#endif
        }
        roundTrip(fmt(QStringLiteral("exfat")), game, QStringLiteral("unicode-exfat-86"));
        const QString dir = freshDir(QStringLiteral("unicode-refused"));
        const Fmt& u = fmt(QStringLiteral("ffpkg"));
        const auto r = m_env->run(u.buildKind, buildParams(u, game, dir + QStringLiteral("/game.ffpkg")));
        QVERIFY2(!r.ok(), qPrintable(describe(r)));
        QVERIFY2(r.error().message.contains(QStringLiteral("255")) || r.error().toLogString().contains(tooLong.left(10)),
                 qPrintable(r.error().toLogString()));
        QVERIFY2(QDir(dir).isEmpty(), qPrintable(QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(u", ")));
    }

    // ---- many entries in one folder ----------------------------------------------------

    void manyEntriesInOneFolder_data() { addFormatRows(false); }

    void manyEntriesInOneFolder()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        const QString game = path(QStringLiteral("many-game"));
        if (!QFileInfo(game).isDir()) {
            QVERIFY(putGameBase(game));
            // 3,000 files in one folder (a directory of several clusters and
            // blocks in every format), every seventh one empty, and 400
            // sub-folders in another, half of them empty.
            for (int i = 0; i < 3000; ++i)
                QVERIFY(put(game, QStringLiteral("flat/file_%1_%2.dat").arg(i, 5, 10, QLatin1Char('0')).arg(QString(i % 23, u'x')),
                            i % 7 == 0 ? QByteArray() : noise(1 + (i * 37) % 900, 1000 + quint32(i))));
            for (int i = 0; i < 400; ++i) {
                const QString d = QStringLiteral("dirs/sub_%1").arg(i, 4, 10, QLatin1Char('0'));
                if (i % 2)
                    QVERIFY(QDir().mkpath(QDir(game).filePath(d)));
                else
                    QVERIFY(put(game, d + QStringLiteral("/f.bin"), noise(10 + i, 5000 + quint32(i))));
            }
        }
        roundTrip(f, game, QStringLiteral("many-") + format);
    }

    // ---- an archive gives the same files ------------------------------------------------

    void boundarySizesFromArchive_data()
    {
        QTest::addColumn<QString>("format");
        QTest::addColumn<QString>("archive");
        for (const Fmt& f : formats())
            if (!f.id.contains(u'-'))
                for (const char* kind : {"zip", "7z"})
                    QTest::newRow(qPrintable(f.id + u'-' + QLatin1String(kind))) << f.id << QString::fromLatin1(kind);
    }

    // The boundary game again, straight from an archive with a wrapper
    // folder: a ZIP (stored and deflated entries by turns) and a solid 7z.
    void boundarySizesFromArchive()
    {
        QFETCH(QString, format);
        QFETCH(QString, archive);
        const Fmt& f = fmt(format);
        const QString game = path(QStringLiteral("boundary-game"));
        if (!QFileInfo(game).isDir())
            QSKIP("runs after boundarySizes, which makes the fixture");
        const QString zipPath = path(QStringLiteral("boundary-game.") + archive);
        if (!QFileInfo::exists(zipPath)) {
            QDirIterator it(game, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
            QStringList entries;
            while (it.hasNext())
                entries << it.next();
            entries.sort();
            if (archive == u"7z") {
                QVERIFY(write7z(zipPath, QStringLiteral("PPSA04243/"), game, entries));
            } else {
                zip::Writer w;
                QVERIFY(w.open(zipPath, true).ok());
                int i = 0;
                for (const QString& p : entries) {
                    const QString rel = QStringLiteral("PPSA04243/") + QDir(game).relativeFilePath(p);
                    // Stored and deflated entries by turns.
                    const Status st = QFileInfo(p).isDir() ? w.addDirectory(rel)
                                                           : w.addFile(rel, p, (i++ % 2) ? zip::Method::Deflate : zip::Method::Store, {});
                    QVERIFY2(st.ok(), qPrintable(st.ok() ? QString() : st.error().toLogString()));
                }
                QVERIFY(w.finish(true).ok());
            }
        }
        const QByteArray zipHash = sha256Of(zipPath);
        const QString dir = freshDir(archive + u'-' + format);
        const QString image = QDir(dir).filePath(QStringLiteral("game") + f.ext);
        const auto built = m_env->run(f.buildKind, buildParams(f, zipPath, image), f.overrides);
        QVERIFY2(passed(built), qPrintable(QStringLiteral("build from the archive: ") + describe(built)));
        QCOMPARE(sha256Of(zipPath), zipHash);
        // The image built from the archive holds what the folder holds.
        const auto verified = m_env->run(f.verifyKind, {{QStringLiteral("image"), image}, {QStringLiteral("source"), game}}, f.overrides);
        QVERIFY2(passed(verified), qPrintable(QStringLiteral("verify against the folder: ") + describe(verified)));
        (void)removeTreeSafely(dir);
    }

    // ---- verification must notice damage -----------------------------------------------

    void damageIsCaught_data() { addFormatRows(false); }

    // The standalone Verify job against the game folder. One byte is changed
    // at a time: at the start, in the middle and at the end of every file's
    // data, and at a few hundred places spread over the rest of the image. A
    // change inside a file's data must always fail the full verification.
    // Elsewhere an image holds fields that neither a reader nor the console
    // uses (times, reserved bytes, unused block pointers), and a Verify job
    // has nothing to compare them with: those are counted and reported, with a
    // ceiling per format so that a verifier that stops checking a whole
    // structure fails the test. A *build* has the bytes it wrote to compare
    // with: damagedWhileBuildingIsNeverSaved().
    void damageIsCaught()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        Damage d;
        prepareDamage(f, d);
        if (QTest::currentTestFailed())
            return;
        const QJsonObject verifyParams{{QStringLiteral("image"), d.image}, {QStringLiteral("source"), d.game}};
        QVERIFY2(passed(m_env->run(f.verifyKind, verifyParams, f.overrides)), "the undamaged image does not verify");

        const auto writeAt = [&](qint64 off, char c) {
            QFile img(d.image);
            return img.open(QIODevice::ReadWrite) && img.seek(off) && img.write(&c, 1) == 1;
        };
        const auto damageCaughtAt = [&](qint64 off) {
            if (!writeAt(off, char(d.bytes[qsizetype(off)] ^ 0x5A)))
                return false;
            const bool c = caught(m_env->run(f.verifyKind, verifyParams, f.overrides));
            return writeAt(off, d.bytes[qsizetype(off)]) && c;
        };

        for (qint64 off : d.dataPlaces)
            QVERIFY2(damageCaughtAt(off), qPrintable(QStringLiteral("a changed byte of a file's data (image offset %1) passed full "
                                                                    "verification").arg(off)));
        QList<qint64> missed, missedZero;
        for (qint64 off : d.metaPlaces)
            if (!damageCaughtAt(off))
                missed << off;
        for (qint64 off : d.zeroPlaces)
            if (!damageCaughtAt(off))
                missedZero << off;
        qInfo().noquote() << QStringLiteral("%1, Verify job: %2 places in file data all caught; other bytes: %3 of %4 not caught [%5]; "
                                            "zeros beside them: %6 of %7 not caught [%8]")
                                 .arg(format).arg(d.dataPlaces.size()).arg(missed.size()).arg(d.metaPlaces.size())
                                 .arg(hexList(missed)).arg(missedZero.size()).arg(d.zeroPlaces.size()).arg(hexList(missedZero));
        // The image is as it was.
        QFile img(d.image);
        QVERIFY(img.open(QIODevice::ReadOnly));
        QVERIFY(img.readAll() == d.bytes);
        QVERIFY2(missed.size() <= d.metaPlaces.size() * maxMissedShare(f),
                 qPrintable(QStringLiteral("%1 of %2 damaged places passed full verification: %3")
                                .arg(missed.size()).arg(d.metaPlaces.size()).arg(hexList(missed))));
    }

    void damagedWhileBuildingIsNeverSaved_data() { addFormatRows(false); }

    // The same damage, done to the image between its last write and the
    // build's verification (what a failing drive, cable or memory does). The
    // build must end as a failed verification with nothing saved: for FFPKG
    // and PFS every byte that is not a file's data is read back and compared
    // with what the writer wrote, so no place may get through (but for
    // padding inside the compressed container, see below). exFAT has no
    // such read-back; its own checks (checksums of the boot region, the
    // up-case table and every entry set) leave the volume label.
    void damagedWhileBuildingIsNeverSaved()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        Damage d;
        prepareDamage(f, d);
        if (QTest::currentTestFailed())
            return;
        const QString out = QDir(QFileInfo(d.image).absolutePath()).filePath(QStringLiteral("again") + f.ext);
        const QString part = PartFile::partPathFor(out);

        // The times in an image are the build's, so two builds differ in a
        // few bytes: the byte is changed from what this build wrote.
        const auto savedWithDamageAt = [&](qint64 off) {
            bool tampered = false;
            const auto r = m_env->run(f.buildKind, buildParams(f, d.game, out), f.overrides, [&](const ProgressSnapshot& s) {
                if (s.phaseIndex != 2 || tampered)
                    return;
                QFile img(part);
                char c = 0;
                tampered = img.open(QIODevice::ReadWrite) && img.seek(off) && img.read(&c, 1) == 1;
                c = char(c ^ 0x5A);
                tampered = tampered && img.seek(off) && img.write(&c, 1) == 1;
            });
            const bool saved = !tampered || !caught(r) || QFileInfo::exists(out) || QFileInfo::exists(part);
            QFile::remove(out);
            QFile::remove(part);
            return saved;
        };

        // First that the seam works: an untouched build is saved.
        {
            const auto r = m_env->run(f.buildKind, buildParams(f, d.game, out), f.overrides);
            QVERIFY2(passed(r) && QFileInfo(out).size() == d.bytes.size(), qPrintable(describe(r)));
            QFile::remove(out);
        }
        for (qint64 off : d.dataPlaces)
            QVERIFY2(!savedWithDamageAt(off), qPrintable(QStringLiteral("an image with a changed byte of a file's data (offset %1) "
                                                                        "was saved").arg(off)));
        QList<qint64> missed, missedZero;
        const qsizetype metaCount = std::min<qsizetype>(d.metaPlaces.size(), 250);
        for (qsizetype i = 0; i < metaCount; ++i)
            if (savedWithDamageAt(d.metaPlaces[i]))
                missed << d.metaPlaces[i];
        const qsizetype zeroCount = std::min<qsizetype>(d.zeroPlaces.size(), 80);
        for (qsizetype i = 0; i < zeroCount; ++i)
            if (savedWithDamageAt(d.zeroPlaces[i]))
                missedZero << d.zeroPlaces[i];
        qInfo().noquote() << QStringLiteral("%1, build: %2 places in file data all caught; other bytes: %3 of %4 saved damaged [%5]; "
                                            "zeros beside them: %6 of %7 saved damaged [%8]")
                                 .arg(format).arg(d.dataPlaces.size()).arg(missed.size()).arg(metaCount).arg(hexList(missed))
                                 .arg(missedZero.size()).arg(zeroCount).arg(hexList(missedZero));
        const bool readBack = f.buildKind != exfat::kJobBuild;
        QVERIFY2(missed.size() <= (readBack ? 0 : metaCount / 50),
                 qPrintable(QStringLiteral("%1 of %2 damaged images were saved: %3").arg(missed.size()).arg(metaCount).arg(hexList(missed))));
        // In the compressed container a byte of a compressed block may only
        // decode to padding behind a file's end inside the nested image, which
        // nothing reads: a few of those get through (seen: 1 of 80).
        if (readBack)
            QVERIFY2(missedZero.size() <= (f.compressed() ? zeroCount / 20 : 0),
                     qPrintable(QStringLiteral("%1 of %2 images with a changed zero byte were saved: %3")
                                    .arg(missedZero.size()).arg(zeroCount).arg(hexList(missedZero))));
    }

    // ---- a write that fails part-way --------------------------------------------------

    void aWriteThatFailsPartWayLeavesNothing_data() { addFormatRows(false); }

    // What a drive that fills up while the image is written does, although
    // the space check before the build said there was room (another program
    // took it, a quota, a drive that lies about its size). Linux can make
    // every write behind a given file size fail (RLIMIT_FSIZE), which stands
    // in for that here: the build must end as an error, with no image and no
    // unfinished file left, and the game as it was. Limits are chosen so that
    // the failure falls into different stages of each writer.
    void aWriteThatFailsPartWayLeavesNothing()
    {
#ifndef Q_OS_LINUX
        QSKIP("needs a per-process file size limit (Linux)");
#else
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        const QString game = freshDir(QStringLiteral("full-game-") + f.id);
        QVERIFY(putGameBase(game));
        // Six files of noise (nothing a compressed container could shrink), about 6 MiB.
        for (int i = 0; i < 6; ++i)
            QVERIFY(put(game, QStringLiteral("data/part%1.bin").arg(i), noise(kMiB + i * 4099, quint32(50 + i))));
        const auto before = manifestOf(game);
        const QString dir = freshDir(QStringLiteral("full-out-") + f.id);
        const QString out = QDir(dir).filePath(QStringLiteral("game") + f.ext);

        struct rlimit old{};
        QCOMPARE(getrlimit(RLIMIT_FSIZE, &old), 0);
        // A write behind the limit raises SIGXFSZ first, which ends the process unless ignored.
        const auto oldHandler = std::signal(SIGXFSZ, SIG_IGN);
        for (qint64 limit : {1 * kMiB, 5 * kMiB / 2, 9 * kMiB / 2}) {
            struct rlimit low = old;
            low.rlim_cur = rlim_t(limit);
            QCOMPARE(setrlimit(RLIMIT_FSIZE, &low), 0);
            const auto r = m_env->run(f.buildKind, buildParams(f, game, out), f.overrides);
            QCOMPARE(setrlimit(RLIMIT_FSIZE, &old), 0);
            const QString what = QStringLiteral("limit %1: ").arg(limit) + describe(r);
            QVERIFY2(!r.ok(), qPrintable(what));
            QVERIFY2(r.error().code == ErrorCode::IoError || r.error().code == ErrorCode::InsufficientSpace, qPrintable(what));
            QVERIFY2(!r.error().message.isEmpty(), qPrintable(what));
            QVERIFY2(QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty(),
                     qPrintable(what + QStringLiteral(" | left behind: ")
                                + QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).join(u' ')));
            qInfo().noquote() << format << what;
        }
        std::signal(SIGXFSZ, oldHandler);
        const QString diff = diffManifests(before, manifestOf(game));
        QVERIFY2(diff.isEmpty(), qPrintable(QStringLiteral("the game changed:\n") + diff));
        // With the limit gone the same build is saved and verified.
        const auto r = m_env->run(f.buildKind, buildParams(f, game, out), f.overrides);
        QVERIFY2(passed(r), qPrintable(describe(r)));
        (void)removeTreeSafely(dir);
        (void)removeTreeSafely(game);
#endif
    }

private:
    struct Damage {
        QString game, image;
        QByteArray bytes;          // the undamaged image
        QList<qint64> dataPlaces;  // in files' data (none for the compressed container)
        QList<qint64> metaPlaces;  // non-zero bytes that are not files' data
        QList<qint64> zeroPlaces;  // zero bytes right behind those
    };

    static QString hexList(QList<qint64> l)
    {
        std::sort(l.begin(), l.end());
        l.erase(std::unique(l.begin(), l.end()), l.end());
        QStringList out;
        for (qint64 off : l.mid(0, 16))
            out << QStringLiteral("0x%1").arg(off, 0, 16);
        if (l.size() > 16)
            out << QStringLiteral("and more (%1 places)").arg(l.size());
        return out.join(u' ');
    }

    // A small game, its image, and the places to damage: the same for every
    // run (a fixed pseudo-random sequence).
    void prepareDamage(const Fmt& f, Damage& d)
    {
        d.game = freshDir(QStringLiteral("damage-game-") + f.id);
        QVERIFY(putGameBase(d.game));
        QMap<QString, QByteArray> files;
        files.insert(QStringLiteral("data/a.bin"), noise(70001, 51));
        files.insert(QStringLiteral("data/b.bin"), noise(65536, 52));
        files.insert(QStringLiteral("data/deep/c.bin"), noise(200000, 53));
        files.insert(QStringLiteral("data/small.bin"), noise(17, 54));
        files.insert(QStringLiteral("text/d.txt"), compressible(300000, 55));
        for (auto it = files.begin(); it != files.end(); ++it)
            QVERIFY(put(d.game, it.key(), it.value()));
        QVERIFY(QDir().mkpath(d.game + QStringLiteral("/empty")));

        const QString dir = freshDir(QStringLiteral("damage-") + f.id);
        d.image = QDir(dir).filePath(QStringLiteral("game") + f.ext);
        const auto built = m_env->run(f.buildKind, buildParams(f, d.game, d.image), f.overrides);
        QVERIFY2(passed(built), qPrintable(describe(built)));
        {
            QFile img(d.image);
            QVERIFY(img.open(QIODevice::ReadOnly));
            d.bytes = img.readAll();
        }
        const QByteArray& bytes = d.bytes;

        // File data. In the uncompressed formats a file's bytes are in the
        // image as they are.
        files.insert(QStringLiteral("eboot.bin"), kEbootMagic + noise(60000, 1));
        files.insert(QStringLiteral("sce_sys/param.json"), kParam.toUtf8());
        std::vector<bool> isData(size_t(bytes.size()), false);
        if (!f.compressed()) {
            for (auto it = files.begin(); it != files.end(); ++it) {
                const qsizetype at = bytes.indexOf(it.value());
                QVERIFY2(at >= 0, qPrintable(QStringLiteral("%1 is not in the image as it is").arg(it.key())));
                std::fill(isData.begin() + at, isData.begin() + at + it.value().size(), true);
                d.dataPlaces << qint64(at) << qint64(at) + it.value().size() / 2 << qint64(at) + it.value().size() - 1;
            }
        }

        // Everything else that is not zero: boot sectors, tables, directories,
        // inodes (and, in the compressed container, the compressed data).
        QList<qint64> meta;
        for (qsizetype i = 0; i < bytes.size(); ++i)
            if (bytes[i] != 0 && !isData[size_t(i)])
                meta << i;
        QVERIFY(meta.size() > 200);
        quint32 x = 0x9E3779B9u;
        const auto next = [&x] {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            return x;
        };
        const int samples = int(std::min<qsizetype>(meta.size(), 500));
        for (int i = 0; i < samples; ++i)
            d.metaPlaces << (meta.size() <= 500 ? meta[i] : meta[qsizetype(next() % quint32(meta.size()))]);
        // And zeros right behind them: unused entries, padding, free slots.
        for (int i = 0; i < 150; ++i) {
            qint64 off = meta[qsizetype(next() % quint32(meta.size()))];
            const qint64 end = std::min<qint64>(bytes.size(), off + 512);
            while (off < end && (bytes[qsizetype(off)] != 0 || isData[size_t(off)]))
                ++off;
            if (off < end)
                d.zeroPlaces << off;
        }
    }

    // The share of sampled non-zero bytes outside file data that a Verify job
    // may let through (measured 5 December 2026: exFAT 1 of 500, the volume
    // label; FFPKG 269 of 500; FFPFS 374 of 500; FFPFSC 1 of 500).
    static double maxMissedShare(const Fmt& f)
    {
        if (f.buildKind == ufs2::kinds::kBuild)
            return 0.60;
        if (f.pfs() && !f.compressed())
            return 0.80;
        return 0.02;
    }
};

QTEST_MAIN(TestWriterEdges)
#include "tst_writer_edges.moc"
