// A real game folder through every image format and back (opt-in).
//
// The other round-trip tests use small synthetic games. This one takes a game
// folder of the owner's and checks, for each format, what a user relies on:
// the build ends "Verified", a stand-alone Verify passes, Compare with the
// game finds no difference, and the extracted files are the game's files,
// name for name and SHA-256 for SHA-256. A chain of conversions through all
// four image formats must give the same files again, and the game folder
// must be untouched at the end.
//
//   FW_REAL_GAME       the game folder. It is only read: nothing is written,
//                      renamed or deleted there, and the test fails when a
//                      file in it has changed by the end.
//   FW_REAL_GAME_WORK  folder for the images and extractions. It needs about
//                      three times the game's size. Unset: the system's
//                      temporary folder.
//   FW_REAL_GAME_KEEP=1  keeps the images (default: each goes when its row is done).
//   FW_REAL_GAME_FORMATS  "exfat,ffpkg,ffpfs,ffpfsc,packed" (default: all).
//
// Unset, every function is skipped, so the program costs nothing in CTest.

#include "core/FileUtil.h"
#include "core/Settings.h"
#include "connect/ps5/Module.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QFile>
#include <QJsonObject>
#include <QMap>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <thread>
#include <vector>

using namespace fw;

namespace {

struct Entry {
    bool dir = false;
    qint64 size = 0;
    QByteArray sha; // empty: any content
};
using Manifest = QMap<QString, Entry>;

QByteArray sha256Of(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArrayLiteral("unreadable");
    QCryptographicHash h(QCryptographicHash::Sha256);
    QByteArray buf(4 * 1024 * 1024, Qt::Uninitialized);
    for (;;) {
        const qint64 n = f.read(buf.data(), buf.size());
        if (n < 0)
            return QByteArrayLiteral("unreadable");
        if (n == 0)
            break;
        h.addData(QByteArrayView(buf.constData(), n));
    }
    return h.result().toHex();
}

// Every folder and file under `root`, the files with their SHA-256 (Qt's own
// implementation, not the app's, several files at a time).
Manifest manifestOf(const QString& root)
{
    Manifest m;
    QStringList files;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        const QFileInfo fi = it.fileInfo();
        Entry e;
        e.dir = fi.isDir();
        e.size = e.dir ? 0 : fi.size();
        m.insert(QDir(root).relativeFilePath(p), e);
        if (!e.dir)
            files << p;
    }
    std::vector<QByteArray> hashes(size_t(files.size()));
    std::atomic<qsizetype> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::clamp(std::thread::hardware_concurrency(), 1u, 8u); ++t)
        pool.emplace_back([&] {
            for (qsizetype i; (i = next++) < files.size();)
                hashes[size_t(i)] = sha256Of(files[i]);
        });
    for (std::thread& t : pool)
        t.join();
    for (qsizetype i = 0; i < files.size(); ++i)
        m[QDir(root).relativeFilePath(files[i])].sha = hashes[size_t(i)];
    return m;
}

QString diffManifests(const Manifest& expected, const Manifest& actual)
{
    QStringList out;
    for (auto it = expected.begin(); it != expected.end(); ++it) {
        const auto a = actual.constFind(it.key());
        if (a == actual.cend())
            out << QStringLiteral("missing: ") + it.key();
        else if (a->dir != it->dir)
            out << QStringLiteral("kind differs: ") + it.key();
        else if (!it->dir && !it->sha.isEmpty() && (a->size != it->size || a->sha != it->sha))
            out << QStringLiteral("content differs: %1 (%2 bytes expected, %3 found)").arg(it.key()).arg(it->size).arg(a->size);
    }
    for (auto it = actual.begin(); it != actual.end(); ++it)
        if (!expected.contains(it.key()))
            out << QStringLiteral("not expected: %1%2").arg(it.key(), it->dir ? QStringLiteral("/") : QStringLiteral(" (%1 bytes)").arg(it->size));
    const qsizetype n = out.size();
    if (n > 15)
        out = out.mid(0, 15) << QStringLiteral("... %1 differences in all").arg(n);
    return out.join(u'\n');
}

QStringList emptyFolders(const Manifest& m)
{
    QStringList out;
    for (auto it = m.begin(); it != m.end(); ++it) {
        if (!it->dir)
            continue;
        const QString prefix = it.key() + u'/';
        const auto j = m.lowerBound(prefix);
        if (j == m.end() || !j.key().startsWith(prefix))
            out << it.key();
    }
    return out;
}

QString freshDir(const QString& path)
{
    if (QFileInfo::exists(path))
        (void)removeTreeSafely(path);
    QDir().mkpath(path);
    return path;
}

struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    std::unique_ptr<JobQueue> queue;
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
        (void)store->load(); // every setting at its default, as a new user has it
        queue = std::make_unique<JobQueue>(*store, jobs);
    }
    std::optional<JobRecord> run(const QString& kind, const QJsonObject& params)
    {
        auto id = queue->enqueue(kind, params, {});
        if (!id.ok()) {
            JobRecord r;
            r.kind = kind;
            r.state = JobState::Failed;
            r.error = id.error();
            return r;
        }
        (void)QTest::qWaitFor([&] { auto r = queue->record(id.value()); return r && isTerminal(r->state); }, 4 * 3600 * 1000);
        return queue->record(id.value());
    }
};

QString describe(const std::optional<JobRecord>& r)
{
    if (!r)
        return QStringLiteral("no record");
    QString s = jobStateName(r->state) + QStringLiteral(": ");
    if (r->error)
        s += errorCodeName(r->error->code) + QStringLiteral(" ") + r->error->toLogString();
    else if (r->outcome)
        s += verificationName(r->outcome->verification) + QStringLiteral(" ") + r->outcome->summary + QStringLiteral(" | ")
           + r->outcome->verificationDetail + QStringLiteral(" | warnings: ") + r->outcome->warnings.join(QStringLiteral(" / "));
    return s;
}

bool succeeded(const std::optional<JobRecord>& r)
{
    return r && r->state == JobState::Succeeded && r->outcome && r->outcome->verification != Verification::Failed;
}

struct Fmt {
    QString id, buildKind, ext, verifyKind, extractKind;
    bool pfs() const { return ext == u".ffpfs" || ext == u".ffpfsc"; }
};

const QList<Fmt>& formats()
{
    static const QList<Fmt> f = {
        {QStringLiteral("exfat"), exfat::kJobBuild, QStringLiteral(".exfat"), exfat::kJobVerify, exfat::kJobExtract},
        {QStringLiteral("ffpkg"), ufs2::kinds::kBuild, QStringLiteral(".ffpkg"), ufs2::kinds::kVerify, ufs2::kinds::kExtract},
        {QStringLiteral("ffpfs"), pfs::kinds::kBuild, QStringLiteral(".ffpfs"), pfs::kinds::kVerify, pfs::kinds::kExtract},
        {QStringLiteral("ffpfsc"), pfs::kinds::kBuild, QStringLiteral(".ffpfsc"), pfs::kinds::kVerify, pfs::kinds::kExtract},
        {QStringLiteral("packed"), ampr::kPackJob, QString(), QString(), ampr::kUnpackJob},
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

QJsonObject extractParams(const Fmt& f, const QString& image, const QString& output)
{
    if (f.extractKind == ampr::kUnpackJob)
        return {{QStringLiteral("source"), image}, {QStringLiteral("output"), output}};
    QJsonObject p{{QStringLiteral("image"), image}, {QStringLiteral("output"), output}};
    if (f.pfs())
        p.insert(QStringLiteral("deep"), true);
    return p;
}

} // namespace

class TestRealGame : public QObject {
    Q_OBJECT

    QString m_game, m_work;
    QTemporaryDir m_temp;
    std::unique_ptr<Env> m_env;
    Manifest m_source;
    bool m_keep = false;
    QStringList m_formats;

    QString path(const QString& rel) const { return QDir(m_work).filePath(rel); }

    // The game runs on the AMPR emulator and brings its own ampr_emu.index.
    // The exFAT and FFPKG builds write a current one into the image when the
    // game's no longer lists its files (exfat.amprIndex, ufs2.amprIndex:
    // "auto"); the PFS build keeps the game's (pfs.amprIndex: "missing").
    bool hasOwnAmprIndex() const
    {
        bool library = false, index = false;
        for (auto it = m_source.cbegin(); it != m_source.cend(); ++it) {
            library = library || it.key().compare(QLatin1String("fakelib/libSceAmpr.sprx"), Qt::CaseInsensitive) == 0;
            index = index || it.key().compare(QLatin1String("ampr_emu.index"), Qt::CaseInsensitive) == 0;
        }
        return library && index;
    }
    static void anyIndex(Manifest& m)
    {
        for (auto it = m.begin(); it != m.end(); ++it)
            if (it.key().compare(QLatin1String("ampr_emu.index"), Qt::CaseInsensitive) == 0)
                it->sha.clear();
    }

    // What an extraction of `f` holds for a game with the files of `source`:
    // PFS keeps an empty folder with a .pfskeep file; packing writes the
    // runtime and a fresh index (docs/ZSTD_PACKS.md).
    Manifest expectedAfter(const Fmt& f) const
    {
        Manifest m = m_source;
        if (!f.pfs() && hasOwnAmprIndex())
            anyIndex(m);
        if (f.pfs())
            for (const QString& d : emptyFolders(m_source))
                m.insert(d + QStringLiteral("/.pfskeep"), Entry{false, 0, {}});
        if (f.id == u"packed") {
            m.insert(QStringLiteral("fakelib"), Entry{true, 0, {}});
            m.insert(QStringLiteral("fakelib/libSceAmpr.sprx"), Entry{false, 0, {}});
            m.insert(QStringLiteral("ampr_emu.index"), Entry{false, 0, {}});
        }
        return m;
    }

    bool wanted() const { return !m_game.isEmpty(); }

private slots:
    void initTestCase()
    {
        m_game = QDir::fromNativeSeparators(qEnvironmentVariable("FW_REAL_GAME"));
        if (m_game.isEmpty())
            return;
        QVERIFY2(QFileInfo(m_game).isDir(), "FW_REAL_GAME names no folder.");
        QVERIFY(m_temp.isValid());
        fwtest::isolateAppData(m_temp);
        m_work = QDir::fromNativeSeparators(qEnvironmentVariable("FW_REAL_GAME_WORK"));
        if (m_work.isEmpty())
            m_work = m_temp.filePath(QStringLiteral("work"));
        QVERIFY(QDir().mkpath(m_work));
        // Nothing of this test may land in the game folder.
        QVERIFY2(!QDir(m_work).canonicalPath().startsWith(QDir(m_game).canonicalPath() + u'/', Qt::CaseInsensitive)
                     && QDir(m_work).canonicalPath().compare(QDir(m_game).canonicalPath(), Qt::CaseInsensitive) != 0,
                 "FW_REAL_GAME_WORK is inside the game folder.");
        m_keep = qEnvironmentVariable("FW_REAL_GAME_KEEP") == u"1";
        m_formats = qEnvironmentVariable("FW_REAL_GAME_FORMATS").split(u',', Qt::SkipEmptyParts);
        m_env = std::make_unique<Env>(m_temp.filePath(QStringLiteral("env")));
        QElapsedTimer t;
        t.start();
        m_source = manifestOf(m_game);
        qint64 bytes = 0, files = 0;
        for (const Entry& e : std::as_const(m_source))
            if (!e.dir) {
                bytes += e.size;
                ++files;
            }
        QVERIFY2(files > 0, "The game folder holds no files.");
        for (auto it = m_source.cbegin(); it != m_source.cend(); ++it)
            QVERIFY2(it->sha != "unreadable", qPrintable(QStringLiteral("cannot read ") + it.key()));
        qInfo("game: %lld files, %.2f GiB, hashed in %.1f s", files, double(bytes) / (1024.0 * 1024.0 * 1024.0), double(t.elapsed()) / 1000.0);
    }

    void cleanupTestCase() { m_env.reset(); }

    void roundTrip_data()
    {
        QTest::addColumn<QString>("format");
        for (const Fmt& f : formats())
            QTest::newRow(qPrintable(f.id)) << f.id;
    }

    void roundTrip()
    {
        QFETCH(QString, format);
        if (!wanted())
            QSKIP("FW_REAL_GAME names no game folder.");
        if (!m_formats.isEmpty() && !m_formats.contains(format))
            QSKIP("Not in FW_REAL_GAME_FORMATS.");
        const Fmt& f = fmt(format);
        const QString dir = freshDir(path(QStringLiteral("rt-") + format));
        const QString out = QDir(dir).filePath(QStringLiteral("game") + f.ext);
        QJsonObject build{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}};
        if (f.pfs())
            build.insert(QStringLiteral("format"), f.ext.mid(1));

        QElapsedTimer t;
        t.start();
        auto built = m_env->run(f.buildKind, build);
        QVERIFY2(succeeded(built) && built->outcome->verification == Verification::Passed, qPrintable(describe(built)));
        const qint64 buildMs = t.restart();
        QCOMPARE(QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden), QStringList{QFileInfo(out).fileName()});
        if (!built->outcome->warnings.isEmpty())
            qInfo().noquote() << format << "build warnings:" << built->outcome->warnings.join(QStringLiteral(" / "));

        qint64 verifyMs = 0, compareMs = 0;
        if (!f.verifyKind.isEmpty()) {
            auto verified = m_env->run(f.verifyKind, {{QStringLiteral("image"), out}});
            QVERIFY2(succeeded(verified) && verified->outcome->verification == Verification::Passed, qPrintable(describe(verified)));
            verifyMs = t.restart();
            auto compared = m_env->run(integration::kCompareJob, {{QStringLiteral("a"), out}, {QStringLiteral("b"), m_game}});
            QVERIFY2(compared && compared->state == JobState::Succeeded && compared->outcome, qPrintable(describe(compared)));
            const QJsonObject d = compared->outcome->details;
            const QJsonObject counts = d.value(QStringLiteral("counts")).toObject();
            const auto count = [&counts](const char* name) { return counts.value(QLatin1String(name)).toInt(); };
            // PFS adds a .pfskeep to each empty folder, which the game does not have.
            const bool onlyKeepFiles = f.pfs() && !emptyFolders(m_source).isEmpty() && count("contentDifferent") == 0
                                       && count("sizeDifferent") == 0 && count("extra") == 0 && count("unreadable") == 0;
            // exFAT and FFPKG: the one file that may differ is the index the build wrote anew.
            bool onlyTheIndex = false;
            if (!f.pfs() && hasOwnAmprIndex() && count("differences") == 1 && count("contentDifferent") + count("sizeDifferent") == 1) {
                const QString key = count("sizeDifferent") == 1 ? QStringLiteral("sizeDifferent") : QStringLiteral("contentDifferent");
                const QString path = d.value(key).toArray().first().toObject().value(QStringLiteral("path")).toString();
                onlyTheIndex = path.compare(QLatin1String("ampr_emu.index"), Qt::CaseInsensitive) == 0;
                if (!onlyTheIndex)
                    qWarning().noquote() << "the one difference is" << path;
            }
            const bool same = d.value(QStringLiteral("identical")).toBool() || onlyKeepFiles || onlyTheIndex;
            QVERIFY2(same, qPrintable(compared->outcome->summary));
            if (onlyTheIndex)
                qInfo("%s: the image's ampr_emu.index was written anew (the game's own is out of date)", qPrintable(format));
            compareMs = t.restart();
        }

        const QString x = freshDir(path(QStringLiteral("x-") + format));
        auto ex = m_env->run(f.extractKind, extractParams(f, out, x + QStringLiteral("/game")));
        QVERIFY2(succeeded(ex), qPrintable(describe(ex)));
        const qint64 extractMs = t.restart();
        const QString diff = diffManifests(expectedAfter(f), manifestOf(x + QStringLiteral("/game")));
        QVERIFY2(diff.isEmpty(), qPrintable(diff));
        qInfo("%s: build %.1f s, verify %.1f s, compare %.1f s, extract %.1f s, image %.2f GiB", qPrintable(format), double(buildMs) / 1000.0,
              double(verifyMs) / 1000.0, double(compareMs) / 1000.0, double(extractMs) / 1000.0,
              double(f.ext.isEmpty() ? 0 : QFileInfo(out).size()) / (1024.0 * 1024.0 * 1024.0));
        (void)removeTreeSafely(x);
        if (!m_keep)
            (void)removeTreeSafely(dir);
    }

    // exFAT -> FFPFSC -> FFPKG -> FFPFS -> exFAT, each step from the image
    // before it: what comes out at the end is still the game.
    void conversionChain()
    {
        if (!wanted())
            QSKIP("FW_REAL_GAME names no game folder.");
        if (!m_formats.isEmpty() && !m_formats.contains(QStringLiteral("chain")))
            QSKIP("Not in FW_REAL_GAME_FORMATS.");
        const QString dir = freshDir(path(QStringLiteral("chain")));
        QString image = QDir(dir).filePath(QStringLiteral("0.exfat"));
        auto built = m_env->run(exfat::kJobBuild, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}});
        QVERIFY2(succeeded(built), qPrintable(describe(built)));
        int step = 0;
        for (const QString& to : {QStringLiteral("ffpfsc"), QStringLiteral("ffpkg"), QStringLiteral("ffpfs"), QStringLiteral("exfat")}) {
            const QString next = QDir(dir).filePath(QStringLiteral("%1.%2").arg(++step).arg(to));
            QElapsedTimer t;
            t.start();
            auto r = m_env->run(integration::kConvertJob, {{QStringLiteral("image"), image},
                                                          {QStringLiteral("format"), to},
                                                          {QStringLiteral("output"), next},
                                                          {QStringLiteral("method"), QStringLiteral("repack")}});
            QVERIFY2(succeeded(r) && r->outcome->verification == Verification::Passed, qPrintable(describe(r)));
            qInfo("%s -> %s: %.1f s", qPrintable(QFileInfo(image).suffix()), qPrintable(to), double(t.elapsed()) / 1000.0);
            QVERIFY2(QFileInfo::exists(image), "the conversion removed its source image");
            if (!m_keep)
                QVERIFY(QFile::remove(image));
            image = next;
        }
        const QString x = freshDir(path(QStringLiteral("x-chain")));
        auto ex = m_env->run(exfat::kJobExtract, {{QStringLiteral("image"), image}, {QStringLiteral("output"), x + QStringLiteral("/game")}});
        QVERIFY2(succeeded(ex), qPrintable(describe(ex)));
        // The chain went through PFS: its .pfskeep files are files of the image now.
        Manifest expected = m_source;
        for (const QString& d : emptyFolders(m_source))
            expected.insert(d + QStringLiteral("/.pfskeep"), Entry{false, 0, {}});
        if (hasOwnAmprIndex())
            anyIndex(expected); // the first step, the exFAT build, may write it anew
        const QString diff = diffManifests(expected, manifestOf(x + QStringLiteral("/game")));
        QVERIFY2(diff.isEmpty(), qPrintable(diff));
        (void)removeTreeSafely(x);
        if (!m_keep)
            (void)removeTreeSafely(dir);
    }

    // Last: nothing above changed the game folder.
    void theGameFolderIsUntouched()
    {
        if (!wanted())
            QSKIP("FW_REAL_GAME names no game folder.");
        const QString diff = diffManifests(m_source, manifestOf(m_game));
        QVERIFY2(diff.isEmpty(), qPrintable(diff));
    }
};

QTEST_GUILESS_MAIN(TestRealGame)
#include "tst_real_game.moc"
