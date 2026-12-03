// The Wine a Mac downloads once (engines/fpkg/WineDownload.h): the pin, the
// downloaded copy in the Wine search (only when complete), the offer where the
// platform hook says macOS, and tools.wine.download against a local HTTP
// server serving a small 7z made here (a fake wine/bin/wine, a library and
// their symbolic links): success with links and execute bits kept (Linux and
// macOS), a wrong checksum refused with nothing left behind, a cancel, a good
// copy never replaced, an incomplete one replaced, and FW_OFFLINE refusing it.
// The link rules of core/ArchiveReader's extractProgramArchive() too.
//
// MOCK: nothing here reaches GitHub or runs the real Wine. HARDWARE REQUIRED:
// the real download on a Mac, Gatekeeper and Rosetta 2.
//
// FW_WINE_ASSET=<the real .7z> (by hand only) also unpacks the release file
// and checks its tree (realAssetUnpacks).

#include "FpkgTestUtil.h"

#include "connect/update/Module.h"
#include "core/ArchiveReader.h"
#include "core/FileUtil.h"
#include "core/Paths.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/fpkg/WineDownload.h"
#include "engines/fpkg/WineHost.h"
#include "engines/general/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>

#include <memory>
#include <optional>

using namespace fw;
using namespace fw::fpkg;

namespace {

#ifdef Q_OS_WIN
constexpr bool kPosix = false;
#else
constexpr bool kPosix = true;
#endif

// Minimal HTTP/1.1 server: GET <path> → fixed responses (as tst_update).
// A `stall` response sends its headers and half its body, then waits.
class MiniHttp : public QObject {
public:
    struct Response {
        int status = 200;
        QByteArray body;
        bool stall = false;
    };
    QMap<QString, Response> routes;
    int requests = 0;

    bool listen() { return m_server.listen(QHostAddress::LocalHost, 0); }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort()); }

    MiniHttp()
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* s = m_server.nextPendingConnection()) {
                connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    QByteArray& buf = m_buf[s];
                    buf += s->readAll();
                    if (!buf.contains("\r\n\r\n"))
                        return;
                    const QList<QByteArray> parts = buf.split(' ');
                    const QString path = parts.size() > 1 ? QString::fromLatin1(parts[1]) : QString();
                    buf.clear();
                    ++requests;
                    const Response r = routes.value(path, Response{404, "not found"});
                    const QByteArray head = "HTTP/1.1 " + QByteArray::number(r.status) + " X\r\nContent-Length: "
                        + QByteArray::number(r.body.size()) + "\r\nConnection: close\r\n\r\n";
                    if (r.stall) {
                        s->write(head + r.body.left(r.body.size() / 2));
                        s->flush();
                        return; // the rest never comes
                    }
                    s->write(head + r.body);
                    s->flush();
                    s->disconnectFromHost();
                });
                connect(s, &QTcpSocket::disconnected, this, [this, s] {
                    m_buf.remove(s);
                    s->deleteLater();
                });
            }
        });
    }

private:
    QTcpServer m_server;
    QHash<QTcpSocket*, QByteArray> m_buf;
};

struct Item {
    enum Kind { File, Folder, SymLink };
    QString name;
    QByteArray data;
    Kind kind = File;
    QString target;
    int perm = 0644;
};
Item file(const QString& name, const QByteArray& data, int perm = 0644) { return {name, data, Item::File, {}, perm}; }
Item folder(const QString& name) { return {name, {}, Item::Folder, {}, 0755}; }
Item symLink(const QString& name, const QString& target) { return {name, {}, Item::SymLink, target, 0777}; }

la_ssize_t appendToFile(struct archive*, void* client, const void* buffer, size_t length)
{
    QFile* f = static_cast<QFile*>(client);
    return f->write(static_cast<const char*>(buffer), qint64(length)) == qint64(length) ? la_ssize_t(length) : -1;
}

// A 7z with libarchive's writer (LZMA2, one solid block, POSIX modes kept).
bool write7z(const QString& path, const QList<Item>& items)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    struct archive* a = archive_write_new();
    bool ok = archive_write_set_format_7zip(a) == ARCHIVE_OK;
    ok = ok && archive_write_set_options(a, "7zip:compression=lzma2,7zip:compression-level=1") == ARCHIVE_OK;
    archive_write_set_bytes_in_last_block(a, 1);
    ok = ok && archive_write_open(a, &out, nullptr, appendToFile, nullptr) == ARCHIVE_OK;
    for (const Item& item : items) {
        if (!ok)
            break;
        struct archive_entry* e = archive_entry_new();
        archive_entry_copy_pathname_w(e, item.name.toStdWString().c_str());
        archive_entry_set_mtime(e, time_t(1764000000), 0);
        if (item.kind == Item::Folder) {
            archive_entry_set_filetype(e, AE_IFDIR);
        } else if (item.kind == Item::SymLink) {
            archive_entry_set_filetype(e, AE_IFLNK);
            archive_entry_copy_symlink_w(e, item.target.toStdWString().c_str());
        } else {
            archive_entry_set_filetype(e, AE_IFREG);
            archive_entry_set_size(e, item.data.size());
        }
        archive_entry_set_perm(e, static_cast<__LA_MODE_T>(item.perm));
        ok = archive_write_header(a, e) == ARCHIVE_OK;
        if (ok && item.kind == Item::File && !item.data.isEmpty())
            ok = archive_write_data(a, item.data.constData(), size_t(item.data.size())) == la_ssize_t(item.data.size());
        archive_entry_free(e);
    }
    ok = archive_write_close(a) == ARCHIVE_OK && ok;
    archive_write_free(a);
    return ok && out.flush();
}

QByteArray noise(int size, quint32 seed)
{
    QByteArray b(size, Qt::Uninitialized);
    quint32 x = seed;
    for (int i = 0; i < size; ++i) {
        x = x * 1103515245u + 12345u;
        b[i] = char(x >> 11);
    }
    return b;
}

// A small stand-in for the release file: what the app needs of Wine's tree.
QList<Item> fakeWineTree()
{
    return {folder(QStringLiteral("wine")),
            folder(QStringLiteral("wine/bin")),
            file(QStringLiteral("wine/bin/wine"), "#!/bin/sh\necho wine-11.17-test\n", 0755),
            file(QStringLiteral("wine/bin/wineserver"), "#!/bin/sh\nexit 0\n", 0755),
            symLink(QStringLiteral("wine/bin/wineboot"), QStringLiteral("wine")),
            folder(QStringLiteral("wine/lib")),
            file(QStringLiteral("wine/lib/libz.1.3.1.dylib"), noise(64 * 1024, 7)),
            symLink(QStringLiteral("wine/lib/libz.dylib"), QStringLiteral("libz.1.3.1.dylib")),
            file(QStringLiteral("wine/README-PSVIETHOA.txt"), "Wine for macOS, LGPL-2.1\n")};
}

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QString sha256(const QByteArray& b) { return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex()); }

const QString kAssetPath = QStringLiteral("/kerrdec97/ps5-exfat-builder/releases/download/wine-macos-test/wine-test.7z");

// Every name under `dir` (relative, sorted), links included.
QStringList treeOf(const QString& dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext())
        out << QDir(dir).relativeFilePath(it.next());
    out.sort();
    return out;
}

} // namespace

class TstWineDownload : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    QByteArray m_archive; // the synthetic release file

    struct Env {
        std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
        DependencyRegistry deps;
        JobFactory jobs;
        std::unique_ptr<SettingsStore> store;
        std::unique_ptr<JobQueue> queue;
        std::optional<Error> refused;
        explicit Env(const QString& dir)
        {
            ModuleContext ctx{*schema, deps, jobs};
            general::registerModule(ctx);
            fpkg::registerModule(ctx);
            store = std::make_unique<SettingsStore>(schema, dir + QStringLiteral("/settings.json"));
            (void)store->load();
            (void)store->setValue(general::keys::kAutoRetryCount, 0);
            queue = std::make_unique<JobQueue>(*store, jobs);
        }
        Result<QString> start()
        {
            refused.reset();
            auto id = queue->enqueue(kWineDownloadJob, {});
            if (!id.ok())
                refused = id.error();
            return id;
        }
        std::optional<JobRecord> wait(const QString& id)
        {
            (void)QTest::qWaitFor([&] { auto r = queue->record(id); return r && isTerminal(r->state); }, 120000);
            return queue->record(id);
        }
        std::optional<JobRecord> run()
        {
            auto id = start();
            if (!id.ok())
                return std::nullopt;
            return wait(id.value());
        }
    };

    WinePin testPin(const MiniHttp& http, const QByteArray& body, const QString& sha = {}) const
    {
        WinePin p;
        p.version = QStringLiteral("0.0-test");
        p.fileName = QStringLiteral("wine-test.7z");
        p.url = http.base() + kAssetPath;
        p.size = body.size();
        p.sha256 = sha.isEmpty() ? sha256(body) : sha;
        p.unpackedBytes = 1024 * 1024;
        return p;
    }

    static void clearWineRoot() { QDir(downloadedWineRoot()).removeRecursively(); }

    // A complete copy as the job leaves it, made by hand.
    static QString plantCopy(const QString& root, const WinePin& pin, bool withMarker, const QString& markerSha = {})
    {
        const QString dir = QDir(root).filePath(pin.version);
        const QString wine = QDir(dir).filePath(QStringLiteral("wine/bin/wine"));
        QDir().mkpath(QFileInfo(wine).absolutePath());
        (void)fwtest::writeTextFile(wine, "#!/bin/sh\necho planted\n");
        QFile::setPermissions(wine, QFile::permissions(wine) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        if (withMarker) {
            const QJsonObject m{{QStringLiteral("version"), pin.version},
                                {QStringLiteral("sha256"), markerSha.isEmpty() ? pin.sha256 : markerSha}};
            (void)fwtest::writeTextFile(QDir(dir).filePath(kWineMarkerName), QJsonDocument(m).toJson());
        }
        return QFileInfo(wine).absoluteFilePath();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        const QString path = m_root.filePath(QStringLiteral("asset/wine-test.7z"));
        QVERIFY(write7z(path, fakeWineTree()));
        m_archive = readAll(path);
        QVERIFY(m_archive.size() > 100);
    }
    void init()
    {
        update::setLoopbackAllowedForTests(true);
        setWinePolicyForTests(WinePolicy::Download);
        qputenv("FW_OFFLINE", "0");
        clearWineRoot();
    }
    void cleanup()
    {
        update::setLoopbackAllowedForTests(false);
        setWinePolicyForTests(std::nullopt);
        setWinePinForTests(std::nullopt);
        setSystemWineCandidatesForTests(std::nullopt);
        qputenv("FW_OFFLINE", "1");
    }

    // One pinned file on this project's own releases, under a tag the release
    // workflow and the update check ignore, and only on a Mac.
    void pinAndPolicy()
    {
        setWinePolicyForTests(std::nullopt);
        const WinePin p = wineDownloadPin();
        QCOMPARE(p.version, QStringLiteral("11.17"));
        QCOMPARE(p.url, QStringLiteral("https://github.com/kerrdec97/ps5-exfat-builder/releases/download/wine-macos-11.17/"
                                       "wine-11.17-macos-x86_64.7z"));
        QVERIFY(p.url.endsWith(p.fileName));
        QCOMPARE(p.size, qint64(64272284));
        QCOMPARE(p.sha256.size(), 64);
        QCOMPARE(p.sha256, p.sha256.toLower());
        QVERIFY(p.unpackedBytes > p.size);
        QCOMPARE(wineDownloadMegabytes(), 64);
#if defined(Q_OS_WIN)
        QCOMPARE(winePolicy(), WinePolicy::NotNeeded);
#elif defined(Q_OS_MACOS)
        QCOMPARE(winePolicy(), WinePolicy::Download);
#else
        QCOMPARE(winePolicy(), WinePolicy::System);
#endif
        QCOMPARE(downloadedWineRoot(), QDir(Paths::localDir()).filePath(QStringLiteral("wine")));
        QCOMPARE(downloadedWineDir(), QDir(Paths::localDir()).filePath(QStringLiteral("wine/11.17")));
    }

    // Only a copy whose marker names the pin counts.
    void downloadedCopyCountsOnlyWhenComplete()
    {
        const WinePin pin = wineDownloadPin();
        const QString root = m_root.filePath(QStringLiteral("dl-only-complete"));
        QDir(root).removeRecursively();
        QCOMPARE(downloadedWineProgram(root), QString());
        const QString wine = plantCopy(root, pin, false);
        QCOMPARE(downloadedWineProgram(root), QString()); // no marker: unpacked, never finished
        plantCopy(root, pin, true, QString(64, u'0'));
        QCOMPARE(downloadedWineProgram(root), QString()); // a marker for another file
        plantCopy(root, pin, true);
        QCOMPARE(downloadedWineProgram(root), wine);
        QFile::remove(wine);
        QCOMPARE(downloadedWineProgram(root), QString()); // marker without the program
    }

    // setting > FW_WINE > bundled > downloaded > system > PATH; an incomplete
    // download is passed over. Needs programs with execute bits (not Windows).
    void searchOrderTakesTheDownloadAfterTheBundledCopy()
    {
        if constexpr (!kPosix)
            QSKIP("Wine is looked for by execute bits, which Windows files do not have");
        const QString base = m_root.filePath(QStringLiteral("order"));
        QDir(base).removeRecursively();
        const auto program = [&](const QString& rel) {
            const QString p = QDir(base).filePath(rel);
            QDir().mkpath(QFileInfo(p).absolutePath());
            (void)fwtest::writeTextFile(p, "#!/bin/sh\n");
            QFile::setPermissions(p, QFile::permissions(p) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
            return QFileInfo(p).absoluteFilePath();
        };
        const QString bundled = program(QStringLiteral("bundled/wine/bin/wine"));
        const QString downloaded = program(QStringLiteral("downloaded/wine/bin/wine"));
        const QString system = program(QStringLiteral("system/wine"));
        const QString empty = QDir(base).filePath(QStringLiteral("empty"));
        QDir().mkpath(empty);
        WineSearch s;
        s.bundled = {bundled};
        s.downloaded = {downloaded};
        s.system = {system};
        s.pathDirs = {empty};
        WineHost h = locateWine(s, m_root.filePath(QStringLiteral("prefix")));
        QCOMPARE(h.foundBy, QStringLiteral("bundled"));
        s.bundled = {QDir(base).filePath(QStringLiteral("nothing/wine"))};
        h = locateWine(s, m_root.filePath(QStringLiteral("prefix")));
        QCOMPARE(h.foundBy, QStringLiteral("downloaded"));
        QCOMPARE(h.wine, downloaded);
        s.configured = system;
        QCOMPARE(locateWine(s).foundBy, QStringLiteral("setting"));
        s.configured.clear();
        s.downloaded.clear();
        QCOMPARE(locateWine(s).foundBy, QStringLiteral("system"));

        // The real search: the app's downloaded copy, only once complete.
        const WinePin pin = wineDownloadPin();
        plantCopy(downloadedWineRoot(), pin, false);
        WineHost real = locateWineFor({}, {});
        QVERIFY2(real.foundBy != QLatin1String("downloaded"), qPrintable(real.wine));
        const QString wine = plantCopy(downloadedWineRoot(), pin, true);
        real = locateWineFor({}, {});
        QCOMPARE(real.foundBy, QStringLiteral("downloaded"));
        QCOMPARE(real.wine, wine);
        // Linux keeps the distribution's wine: the download is not searched there.
        setWinePolicyForTests(WinePolicy::System);
        QVERIFY(locateWineFor({}, {}).foundBy != QLatin1String("downloaded"));
    }

    // No Wine: the download is offered where the policy downloads, an install elsewhere.
    void missingWineOffersTheDownloadOnlyOnAMac()
    {
        const QString empty = m_root.filePath(QStringLiteral("no-wine"));
        QDir().mkpath(empty);
        WineSearch s;
        s.pathDirs = {empty};
        s.downloadOffered = true;
        WineHost h = locateWine(s);
        QVERIFY(h.wine.isEmpty());
        QVERIFY(h.downloadOffered);
        QVERIFY2(h.problems.join(u' ').contains(QStringLiteral("download Wine once")), qPrintable(h.problems.join(u' ')));
        s.downloadOffered = false;
        h = locateWine(s);
        QVERIFY(!h.downloadOffered);
        QVERIFY(h.problems.join(u' ').contains(QStringLiteral("install Wine")));

        // The probe (registered off Windows in the app; run here everywhere).
        setSystemWineCandidatesForTests(QStringList{}); // as on a Mac without Wine, whatever this computer has
        fpkgtest::EnvVar path("PATH", empty.toUtf8());
        fpkgtest::EnvVar fwWine("FW_WINE", QByteArray());
        fpkgtest::Env env;
        DependencyInfo info = probeWine(env.values());
        QCOMPARE(info.status, DependencyStatus::Missing);
        QCOMPARE(info.fixJob, kWineDownloadJob);
        QVERIFY2(info.fixJobLabel.contains(QStringLiteral("Download Wine (about 64 MB)")), qPrintable(info.fixJobLabel));
        QVERIFY(info.howToFix.contains(QStringLiteral("GitHub release")));
        QCOMPARE(info.toJson().value(QStringLiteral("fixJob")).toString(), kWineDownloadJob);
        setWinePolicyForTests(WinePolicy::System);
        info = probeWine(env.values());
        QCOMPARE(info.status, DependencyStatus::Missing);
        QVERIFY(info.fixJob.isEmpty());
        QVERIFY(info.fixJobLabel.isEmpty());
        setWinePolicyForTests(WinePolicy::NotNeeded);
        info = probeWine(env.values());
        QCOMPARE(info.status, DependencyStatus::NotApplicable);
        QVERIFY(info.fixJob.isEmpty());
        // A configured wine that is not there is the setting's error, not an offer.
        setWinePolicyForTests(WinePolicy::Download);
        info = probeWine(env.values({{keys::kWineExecutable, QDir(empty).filePath(QStringLiteral("gone/wine"))}}));
        QVERIFY(info.fixJob.isEmpty());
    }

    void downloadUnpacksChecksAndMarks()
    {
        MiniHttp http;
        QVERIFY(http.listen());
        http.routes[kAssetPath] = {200, m_archive};
        const WinePin pin = testPin(http, m_archive);
        setWinePinForTests(pin);
        Env env(m_root.filePath(QStringLiteral("e-ok")));
        auto rec = env.run();
        QVERIFY(rec);
        QVERIFY2(rec->state == JobState::Succeeded, rec->error ? qPrintable(rec->error->toLogString()) : "");
        QCOMPARE(rec->outcome->verification, Verification::Passed);
        const QString dir = QDir(downloadedWineRoot()).filePath(pin.version);
        QCOMPARE(QDir::cleanPath(rec->outcome->outputs.value(0)), QDir::cleanPath(dir));
        const QString wine = downloadedWineProgram();
        QCOMPARE(wine, QFileInfo(QDir(dir).filePath(QStringLiteral("wine/bin/wine"))).absoluteFilePath());
        QCOMPARE(readAll(wine), QByteArray("#!/bin/sh\necho wine-11.17-test\n"));
        QCOMPARE(readAll(QDir(dir).filePath(QStringLiteral("wine/lib/libz.1.3.1.dylib"))), noise(64 * 1024, 7));
        const QJsonObject marker = QJsonDocument::fromJson(readAll(QDir(dir).filePath(kWineMarkerName))).object();
        QCOMPARE(marker.value(QStringLiteral("sha256")).toString(), pin.sha256);
        QCOMPARE(marker.value(QStringLiteral("version")).toString(), pin.version);
        // Nothing beside the copy: no unpack folder, no part file.
        QCOMPARE(QDir(downloadedWineRoot()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{pin.version});
        if constexpr (kPosix) {
            QVERIFY(QFileInfo(wine).isExecutable());
            QVERIFY(QFileInfo(QDir(dir).filePath(QStringLiteral("wine/bin/wineserver"))).isExecutable());
            QVERIFY(!QFileInfo(QDir(dir).filePath(QStringLiteral("wine/lib/libz.1.3.1.dylib"))).isExecutable());
            const QFileInfo boot(QDir(dir).filePath(QStringLiteral("wine/bin/wineboot")));
            QVERIFY(boot.isSymLink());
            QCOMPARE(QFile::symLinkTarget(boot.filePath()), wine);
            const QFileInfo lib(QDir(dir).filePath(QStringLiteral("wine/lib/libz.dylib")));
            QVERIFY(lib.isSymLink());
            QCOMPARE(readAll(lib.filePath()), noise(64 * 1024, 7));
            QCOMPARE(rec->outcome->details.value(QStringLiteral("linksSkipped")).toInt(), 0);
        } else {
            QCOMPARE(rec->outcome->details.value(QStringLiteral("linksSkipped")).toInt(), 2);
        }
        QCOMPARE(http.requests, 1);

        // Downloaded once: a second run finds the good copy and leaves it alone.
        const QString sentinel = QDir(dir).filePath(QStringLiteral("sentinel.txt"));
        QVERIFY(fwtest::writeTextFile(sentinel, "kept"));
        auto again = env.run();
        QVERIFY(again && again->state == JobState::Succeeded);
        QVERIFY2(again->outcome->summary.contains(QStringLiteral("already downloaded")), qPrintable(again->outcome->summary));
        QCOMPARE(http.requests, 1);
        QCOMPARE(readAll(sentinel), QByteArray("kept"));
    }

    void wrongChecksumLeavesNothing()
    {
        MiniHttp http;
        QVERIFY(http.listen());
        http.routes[kAssetPath] = {200, m_archive};
        setWinePinForTests(testPin(http, m_archive, QString(64, u'a')));
        Env env(m_root.filePath(QStringLiteral("e-sha")));
        auto rec = env.run();
        QVERIFY(rec);
        QCOMPARE(rec->state, JobState::Failed);
        QCOMPARE(rec->error->code, ErrorCode::VerificationFailed);
        QVERIFY(rec->error->message.contains(QStringLiteral("checksum")));
        QCOMPARE(downloadedWineProgram(), QString());
        QCOMPARE(QDir(downloadedWineRoot()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList());
        QVERIFY(!QDir(Paths::tempRoot()).exists() || !treeOf(Paths::tempRoot()).join(u'\n').contains(QStringLiteral("wine-test.7z")));

        // A longer answer than the pin says is cut off and refused the same way.
        http.routes[kAssetPath] = {200, m_archive + "more"};
        setWinePinForTests(testPin(http, m_archive));
        rec = env.run();
        QVERIFY(rec && rec->state == JobState::Failed);
        QCOMPARE(rec->error->code, ErrorCode::VerificationFailed);
        QCOMPARE(QDir(downloadedWineRoot()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList());
    }

    void cancelLeavesNothing()
    {
        MiniHttp http;
        QVERIFY(http.listen());
        http.routes[kAssetPath] = {200, m_archive, true};
        setWinePinForTests(testPin(http, m_archive));
        Env env(m_root.filePath(QStringLiteral("e-cancel")));
        auto id = env.start();
        QVERIFY(id.ok());
        QVERIFY(QTest::qWaitFor([&] { return http.requests == 1; }, 20000));
        QTest::qWait(200);
        env.queue->cancel(id.value());
        auto rec = env.wait(id.value());
        QVERIFY(rec);
        QCOMPARE(rec->state, JobState::Cancelled);
        QCOMPARE(downloadedWineProgram(), QString());
        QCOMPARE(QDir(downloadedWineRoot()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList());
    }

    // A good copy planted before: no request, nothing touched.
    void existingGoodCopyIsNeverReplaced()
    {
        MiniHttp http;
        QVERIFY(http.listen());
        http.routes[kAssetPath] = {200, m_archive};
        const WinePin pin = testPin(http, m_archive);
        setWinePinForTests(pin);
        const QString wine = plantCopy(downloadedWineRoot(), pin, true);
        Env env(m_root.filePath(QStringLiteral("e-keep")));
        auto rec = env.run();
        QVERIFY(rec && rec->state == JobState::Succeeded);
        QCOMPARE(http.requests, 0);
        QCOMPARE(readAll(wine), QByteArray("#!/bin/sh\necho planted\n"));
    }

    // An incomplete copy (no marker) is the app's own leftover: replaced.
    void incompleteCopyIsReplaced()
    {
        MiniHttp http;
        QVERIFY(http.listen());
        http.routes[kAssetPath] = {200, m_archive};
        const WinePin pin = testPin(http, m_archive);
        setWinePinForTests(pin);
        plantCopy(downloadedWineRoot(), pin, false);
        const QString stale = QDir(downloadedWineRoot()).filePath(QStringLiteral(".fw-unpack-") + pin.version);
        QVERIFY(fwtest::writeTextFile(QDir(stale).filePath(QStringLiteral("half.txt")), "interrupted"));
        Env env(m_root.filePath(QStringLiteral("e-incomplete")));
        auto rec = env.run();
        QVERIFY(rec);
        QVERIFY2(rec->state == JobState::Succeeded, rec->error ? qPrintable(rec->error->toLogString()) : "");
        QCOMPARE(readAll(downloadedWineProgram()), QByteArray("#!/bin/sh\necho wine-11.17-test\n"));
        QCOMPARE(QDir(downloadedWineRoot()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{pin.version});
    }

    void offlineAndOtherSystemsAreRefused()
    {
        MiniHttp http;
        QVERIFY(http.listen());
        http.routes[kAssetPath] = {200, m_archive};
        setWinePinForTests(testPin(http, m_archive));
        Env env(m_root.filePath(QStringLiteral("e-offline")));
        qputenv("FW_OFFLINE", "1");
        QVERIFY(!env.start().ok());
        QVERIFY(env.refused);
        QVERIFY2(env.refused->message.contains(QStringLiteral("offline")), qPrintable(env.refused->message));
        qputenv("FW_OFFLINE", "0");
        setWinePolicyForTests(WinePolicy::System);
        QVERIFY(!env.start().ok());
        QVERIFY(env.refused->message.contains(QStringLiteral("only on a Mac")));
        setWinePolicyForTests(WinePolicy::NotNeeded);
        QVERIFY(!env.start().ok());
        QCOMPARE(http.requests, 0);
        QCOMPARE(QDir(downloadedWineRoot()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList());
        // Only GitHub (or the tests' loopback) is ever asked.
        update::setLoopbackAllowedForTests(false);
        const Status st = update::downloadPinnedAsset({http.base() + kAssetPath, m_archive.size(), sha256(m_archive)},
                                                      m_root.filePath(QStringLiteral("e-offline/x.7z")), CancellationSource().token());
        QVERIFY(!st.ok());
        QCOMPARE(st.error().code, ErrorCode::InvalidArgument);
        QCOMPARE(http.requests, 0);
    }

    // extractProgramArchive(): links only below their own folder, nothing
    // written through a link, no hard links.
    void programArchiveRefusesLinksThatLeave()
    {
        const auto refuses = [&](const QString& name, const QList<Item>& items) {
            const QString a = m_root.filePath(QStringLiteral("links/%1.7z").arg(name));
            if (!write7z(a, items))
                return QStringLiteral("could not write %1").arg(a);
            const QString dest = m_root.filePath(QStringLiteral("links/%1-out").arg(name));
            auto r = fw::archive::extractProgramArchive(a, dest, CancellationSource().token());
            return r.ok() ? QStringLiteral("%1 was unpacked").arg(name) : QString();
        };
        QCOMPARE(refuses(QStringLiteral("up"), {folder(QStringLiteral("wine")), symLink(QStringLiteral("wine/up"), QStringLiteral("../outside"))}), QString());
        QCOMPARE(refuses(QStringLiteral("abs"), {symLink(QStringLiteral("wine/abs"), QStringLiteral("/etc/passwd"))}), QString());
        QCOMPARE(refuses(QStringLiteral("dot"), {symLink(QStringLiteral("wine/here"), QStringLiteral("."))}), QString());
        QCOMPARE(refuses(QStringLiteral("through"), {folder(QStringLiteral("wine/lib")), symLink(QStringLiteral("wine/l"), QStringLiteral("lib")),
                                                     file(QStringLiteral("wine/l/x"), "x")}),
                 QString());
        QCOMPARE(refuses(QStringLiteral("escape"), {file(QStringLiteral("../escape.txt"), "x")}), QString());
        // A folder that is not empty is not unpacked into.
        const QString a = m_root.filePath(QStringLiteral("links/fine.7z"));
        QVERIFY(write7z(a, fakeWineTree()));
        const QString dest = m_root.filePath(QStringLiteral("links/busy"));
        QVERIFY(fwtest::writeTextFile(QDir(dest).filePath(QStringLiteral("mine.txt")), "user"));
        auto r = fw::archive::extractProgramArchive(a, dest, CancellationSource().token());
        QVERIFY(!r.ok());
        QCOMPARE(readAll(QDir(dest).filePath(QStringLiteral("mine.txt"))), QByteArray("user"));
        QVERIFY(!QFileInfo::exists(QDir(dest).filePath(QStringLiteral("wine"))));
    }

    // By hand: FW_WINE_ASSET=<wine-11.17-macos-x86_64.7z>.
    void realAssetUnpacks()
    {
        const QString asset = qEnvironmentVariable("FW_WINE_ASSET");
        if (asset.isEmpty())
            QSKIP("FW_WINE_ASSET is not set (the real release file is checked by hand)");
        setWinePinForTests(std::nullopt);
        setSystemWineCandidatesForTests(std::nullopt);
        const WinePin pin = wineDownloadPin();
        QCOMPARE(QFileInfo(asset).size(), pin.size);
        auto hash = sha256File(asset, CancellationSource().token());
        QVERIFY(hash.ok());
        QCOMPARE(hash->toLower(), pin.sha256);
        auto listing = fw::archive::listArchive(asset);
        qInfo("listArchive: %s", listing.ok() ? qPrintable(QStringLiteral("%1 entries").arg(listing->entries.size()))
                                              : qPrintable(listing.error().toLogString()));
        const QString dest = m_root.filePath(QStringLiteral("real"));
        auto r = fw::archive::extractProgramArchive(asset, dest, CancellationSource().token());
        QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
        qInfo("unpacked %lld files and links, %lld bytes, %lld links skipped", r->files, r->bytes, r->linksSkipped);
        int links = 0, files = 0;
        QDirIterator it(dest, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QFileInfo fi(it.next());
            if (fi.isSymLink())
                ++links;
            else if (fi.isFile())
                ++files;
        }
        qInfo("on disk: %d files, %d links", files, links);
        if constexpr (kPosix) {
            QCOMPARE(files + links, 1822 + 58);
            QCOMPARE(links, 58);
            QVERIFY(QFileInfo(QDir(dest).filePath(QStringLiteral("wine/bin/wine"))).isExecutable());
            QCOMPARE(QFile::symLinkTarget(QDir(dest).filePath(QStringLiteral("wine/bin/wineboot"))),
                     QFileInfo(QDir(dest).filePath(QStringLiteral("wine/bin/wine"))).absoluteFilePath());
        }
        QVERIFY(readAll(QDir(dest).filePath(QStringLiteral("wine/README-PSVIETHOA.txt"))).contains("LGPL"));
        removeTreeNoFollow(dest);
    }
};

QTEST_GUILESS_MAIN(TstWineDownload)
#include "tst_wine_download.moc"
