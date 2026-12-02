// Downloading Wine on a Mac, in the interface (engines/fpkg/WineDownload.h):
//
//  * a tool row (Settings › Tools) shows "Download Wine (about N MB)" only
//    when its probe offers the job: where the platform hook says macOS and no
//    Wine is found; never on Linux or Windows, never once Wine is ready;
//  * the button queues tools.wine.download (one at a time) and, when the job
//    ends, the tools are checked again: on Linux and macOS the Wine row turns
//    ready without a restart (a local HTTP server stands in for GitHub);
//  * the Build page's FPKG row offers the same download when the toolkit is
//    there and Wine is not, and says why it did not start (FW_OFFLINE).
//
// MOCK: a fake wine script, never the real download. HARDWARE REQUIRED: a
// real Mac (Gatekeeper, Rosetta 2, the first FPKG build).

#include "app/AppContext.h"
#include "app/MainWindow.h"
#include "app/pages/BuildImagePage.h"
#include "app/pages/SettingsPage.h"
#include "app/services/JobSubmit.h"
#include "app/ui/DependencyRow.h"
#include "app/ui/Widgets.h"
#include "connect/update/Module.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/fpkg/WineDownload.h"
#include "support/TestSupport.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>

#include <memory>

using namespace fw;

namespace {

#ifdef Q_OS_WIN
constexpr bool kPosix = false;
#else
constexpr bool kPosix = true;
#endif

// GET <path> → a fixed answer (as tst_update).
class MiniHttp : public QObject {
public:
    QMap<QString, QByteArray> routes;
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
                    const bool known = routes.contains(path);
                    const QByteArray body = known ? routes.value(path) : QByteArray("not found");
                    s->write("HTTP/1.1 " + QByteArray(known ? "200" : "404") + " X\r\nContent-Length: " + QByteArray::number(body.size())
                             + "\r\nConnection: close\r\n\r\n" + body);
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

la_ssize_t appendToFile(struct archive*, void* client, const void* buffer, size_t length)
{
    QFile* f = static_cast<QFile*>(client);
    return f->write(static_cast<const char*>(buffer), qint64(length)) == qint64(length) ? la_ssize_t(length) : -1;
}

// wine/bin/wine (a script that answers --version), wine/bin/wineboot -> wine.
QByteArray fakeWineArchive(const QString& path)
{
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return {};
    struct archive* a = archive_write_new();
    bool ok = archive_write_set_format_7zip(a) == ARCHIVE_OK;
    ok = ok && archive_write_set_options(a, "7zip:compression=lzma2,7zip:compression-level=1") == ARCHIVE_OK;
    archive_write_set_bytes_in_last_block(a, 1);
    ok = ok && archive_write_open(a, &out, nullptr, appendToFile, nullptr) == ARCHIVE_OK;
    struct Entry {
        const char* name;
        QByteArray data;
        bool link;
        int perm;
    };
    const Entry entries[] = {{"wine/bin/wine", "#!/bin/sh\necho wine-11.17-ui-test\n", false, 0755},
                             {"wine/bin/wineserver", "#!/bin/sh\nexit 0\n", false, 0755},
                             {"wine/bin/wineboot", "wine", true, 0777}};
    for (const Entry& item : entries) {
        struct archive_entry* e = archive_entry_new();
        archive_entry_copy_pathname(e, item.name);
        archive_entry_set_mtime(e, time_t(1764000000), 0);
        archive_entry_set_perm(e, static_cast<__LA_MODE_T>(item.perm));
        if (item.link) {
            archive_entry_set_filetype(e, AE_IFLNK);
            archive_entry_copy_symlink(e, item.data.constData());
        } else {
            archive_entry_set_filetype(e, AE_IFREG);
            archive_entry_set_size(e, item.data.size());
        }
        ok = ok && archive_write_header(a, e) == ARCHIVE_OK;
        if (ok && !item.link)
            ok = archive_write_data(a, item.data.constData(), size_t(item.data.size())) == la_ssize_t(item.data.size());
        archive_entry_free(e);
    }
    ok = archive_write_close(a) == ARCHIVE_OK && ok;
    archive_write_free(a);
    out.close();
    QFile in(path);
    return ok && in.open(QIODevice::ReadOnly) ? in.readAll() : QByteArray();
}

DependencyInfo offering(DependencyStatus status)
{
    DependencyInfo i;
    i.id = QStringLiteral("sony.wine");
    i.name = QStringLiteral("Wine");
    i.status = status;
    i.settingKey = QStringLiteral("fpkg.wineExecutable");
    i.howToFix = QStringLiteral("Download Wine once.");
    i.fixJob = fpkg::kWineDownloadJob;
    i.fixJobLabel = QStringLiteral("Download Wine (about 64 MB)");
    return i;
}

bool waitTerminal(JobQueue& q, const QString& id, int ms = 120000)
{
    return QTest::qWaitFor([&] {
        auto r = q.record(id);
        return r && isTerminal(r->state);
    }, ms);
}

// Sets an environment variable for a scope ("" removes it).
class EnvVar {
public:
    EnvVar(const char* name, const QByteArray& value) : m_name(name), m_was(qEnvironmentVariableIsSet(name)), m_before(qgetenv(name))
    {
        if (value.isEmpty())
            qunsetenv(name);
        else
            qputenv(name, value);
    }
    ~EnvVar()
    {
        if (m_was)
            qputenv(m_name, m_before);
        else
            qunsetenv(m_name);
    }

private:
    const char* m_name;
    bool m_was;
    QByteArray m_before;
};

bool systemWineHere()
{
    for (const QString& c : fpkg::defaultSystemWineCandidates())
        if (QFileInfo(c).isFile())
            return true;
    return false;
}

} // namespace

class TstWineDownloadUi : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<AppContext> m_ctx;
    std::unique_ptr<MainWindow> m_window;

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        m_ctx = std::make_unique<AppContext>();
        QVERIFY(m_ctx->initialize().ok());
        m_window = std::make_unique<MainWindow>(*m_ctx);
        m_window->resize(1280, 860);
        m_window->show();
        QVERIFY(jobs::isAvailable(*m_ctx, fpkg::kWineDownloadJob));
    }
    void cleanup()
    {
        fpkg::setWinePolicyForTests(std::nullopt);
        fpkg::setWinePinForTests(std::nullopt);
        update::setLoopbackAllowedForTests(false);
        qputenv("FW_OFFLINE", "1");
    }
    void cleanupTestCase()
    {
        m_window.reset();
        m_ctx.reset();
    }

    void rowShowsTheButtonOnlyWhenOffered()
    {
        ui::DependencyRow row(QStringLiteral("sony.wine"), QStringLiteral("Wine"));
        row.resize(900, 60);
        row.setInfo(offering(DependencyStatus::Missing));
        QVERIFY(row.fixJobButton()->isVisibleTo(&row));
        QCOMPARE(row.fixJobButton()->text(), QStringLiteral("Download Wine (about 64 MB)"));
        QSignalSpy asked(&row, &ui::DependencyRow::fixJobRequested);
        QTest::mouseClick(row.fixJobButton(), Qt::LeftButton);
        QCOMPARE(asked.count(), 1);
        QCOMPARE(asked.first().value(1).toString(), fpkg::kWineDownloadJob);
        row.setInfo(offering(DependencyStatus::Ready));
        QVERIFY(!row.fixJobButton()->isVisibleTo(&row));
        DependencyInfo plain = offering(DependencyStatus::Missing);
        plain.fixJob.clear();
        plain.fixJobLabel.clear();
        row.setInfo(plain);
        QVERIFY(!row.fixJobButton()->isVisibleTo(&row));
    }

    // The probe decides: a Mac without Wine offers it, Linux and Windows never.
    void probeOffersTheDownloadOnlyOnAMac()
    {
        if (systemWineHere())
            QSKIP("This computer has a system Wine, which the probe would find");
        const QString empty = m_root.filePath(QStringLiteral("no-path"));
        QDir().mkpath(empty);
        EnvVar path("PATH", empty.toUtf8());
        EnvVar fwWine("FW_WINE", {});
        ui::DependencyRow row(QStringLiteral("sony.wine"), QStringLiteral("Wine"));
        fpkg::setWinePolicyForTests(fpkg::WinePolicy::Download);
        row.setInfo(fpkg::probeWine(m_ctx->settings().snapshot()));
        QVERIFY(row.fixJobButton()->isVisibleTo(&row));
        QVERIFY(row.fixJobButton()->text().startsWith(QStringLiteral("Download Wine (about ")));
        fpkg::setWinePolicyForTests(fpkg::WinePolicy::System);
        row.setInfo(fpkg::probeWine(m_ctx->settings().snapshot()));
        QVERIFY(!row.fixJobButton()->isVisibleTo(&row));
        fpkg::setWinePolicyForTests(fpkg::WinePolicy::NotNeeded);
        row.setInfo(fpkg::probeWine(m_ctx->settings().snapshot()));
        QVERIFY(!row.fixJobButton()->isVisibleTo(&row));
    }

    // Settings › Tools: the button queues the download, once; when it ends the
    // tools are checked again and (Linux, macOS) the row turns ready.
    void settingsButtonDownloadsAndTheRowTurnsReady()
    {
        if (systemWineHere())
            QSKIP("This computer has a system Wine, which the probe would find");
        const QString empty = m_root.filePath(QStringLiteral("no-path"));
        QDir().mkpath(empty);
        EnvVar path("PATH", empty.toUtf8());
        EnvVar fwWine("FW_WINE", {});
        qputenv("FW_OFFLINE", "0");
        update::setLoopbackAllowedForTests(true);
        fpkg::setWinePolicyForTests(fpkg::WinePolicy::Download);
        MiniHttp http;
        QVERIFY(http.listen());
        const QByteArray body = fakeWineArchive(m_root.filePath(QStringLiteral("wine-ui.7z")));
        QVERIFY(!body.isEmpty());
        const QString route = QStringLiteral("/kerrdec97/ps5-exfat-builder/releases/download/wine-macos-ui/wine-ui.7z");
        http.routes[route] = body;
        fpkg::WinePin pin;
        pin.version = QStringLiteral("0.0-ui");
        pin.fileName = QStringLiteral("wine-ui.7z");
        pin.url = http.base() + route;
        pin.size = body.size();
        pin.sha256 = QString::fromLatin1(QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex());
        pin.unpackedBytes = 4096;
        fpkg::setWinePinForTests(pin);

        // The app registers the Wine row off Windows; here on every system.
        m_ctx->dependencies().add(QStringLiteral("sony.wine"), QStringLiteral("Wine"),
                                  QStringLiteral("Runs Sony's Windows Publishing Tools on Linux and macOS."), fpkg::probeWine);
        QSignalSpy checked(m_ctx.get(), &AppContext::dependenciesChecked);
        m_ctx->checkDependenciesAsync();
        // A check the window started before the row was added may end first.
        QVERIFY(QTest::qWaitFor([&] { return m_ctx->dependencies().last(QStringLiteral("sony.wine")).fixJob == fpkg::kWineDownloadJob; },
                                60000));

        auto* settings = qobject_cast<pages::SettingsPage*>(m_window->page(QStringLiteral("settings")));
        QVERIFY(settings);
        m_window->navigate(QStringLiteral("settings"));
        settings->showSection(QStringLiteral("Tools"));
        ui::DependencyRow* row = nullptr;
        QVERIFY(QTest::qWaitFor([&] {
            for (auto* r : settings->findChildren<ui::DependencyRow*>())
                if (r->id() == QLatin1String("sony.wine") && r->isVisible())
                    row = r;
            return row && row->fixJobButton()->isVisible();
        }, 10000));

        // Held queue: the job waits, and a second click does not add another.
        m_ctx->queue().holdQueue(true);
        QList<ui::Tone> toasts;
        const auto c = connect(settings, &pages::Page::toastRequested, this, [&](ui::Tone tone, const QString&, const QString&) { toasts << tone; });
        const auto dc = qScopeGuard([c] { QObject::disconnect(c); });
        QTest::mouseClick(row->fixJobButton(), Qt::LeftButton);
        QCOMPARE(toasts.size(), 1);
        QVERIFY(toasts.first() == ui::Tone::Info);
        QStringList ids;
        for (const JobRecord& r : m_ctx->queue().records())
            if (r.kind == fpkg::kWineDownloadJob && !isTerminal(r.state))
                ids << r.id;
        QCOMPARE(ids.size(), 1);
        auto again = jobs::submitWineDownload(*m_ctx);
        QVERIFY(again.ok());
        QCOMPARE(again.value(), ids.first());

        const int before = int(checked.count());
        m_ctx->queue().holdQueue(false);
        m_ctx->queue().startNow(ids.first());
        QVERIFY(waitTerminal(m_ctx->queue(), ids.first()));
        auto rec = m_ctx->queue().record(ids.first());
        QVERIFY2(rec->state == JobState::Succeeded, rec->error ? qPrintable(rec->error->toLogString()) : "");
        QCOMPARE(http.requests, 1);
        // Checked again by itself, without a restart.
        QVERIFY(QTest::qWaitFor([&] { return checked.count() > before; }, 60000));
        const DependencyInfo after = m_ctx->dependencies().last(QStringLiteral("sony.wine"));
        if constexpr (kPosix) {
            QCOMPARE(after.status, DependencyStatus::Ready);
            QVERIFY2(after.path.endsWith(QStringLiteral("0.0-ui/wine/bin/wine")), qPrintable(after.path));
            QVERIFY(QTest::qWaitFor([&] {
                for (auto* r : settings->findChildren<ui::DependencyRow*>())
                    if (r->id() == QLatin1String("sony.wine") && r->isVisible())
                        return !r->fixJobButton()->isVisible();
                return false;
            }, 10000));
        } else {
            // Windows cannot run the fake wine: still offered, but checked again.
            QVERIFY(!fpkg::downloadedWineProgram().isEmpty());
        }
    }

    // Build › FPKG: the toolkit is there, Wine is not; the row's link downloads it.
    void buildPageOffersTheDownload()
    {
        auto* build = qobject_cast<pages::BuildImagePage*>(m_window->page(QStringLiteral("build")));
        QVERIFY(build);
        fpkg::setWinePolicyForTests(fpkg::WinePolicy::Download);
        m_ctx->dependencies().add(QStringLiteral("sony.pubcmd"), QStringLiteral("Sony Publishing Tools (prospero-pub-cmd)"),
                                  QStringLiteral("Builds, verifies and extracts PS5 FPKG packages."), [](const SettingsValues&) {
                                      DependencyInfo i;
                                      i.status = DependencyStatus::Error;
                                      i.path = QStringLiteral("/Applications/tools/prospero-pub-cmd.exe");
                                      i.detail = QStringLiteral("Wine is not downloaded yet.");
                                      i.fixJob = fpkg::kWineDownloadJob;
                                      i.fixJobLabel = QStringLiteral("Download Wine (about 64 MB)");
                                      return i;
                                  });
        const auto restore = qScopeGuard([&] {
            m_ctx->dependencies().add(QStringLiteral("sony.pubcmd"), QStringLiteral("Sony Publishing Tools (prospero-pub-cmd)"),
                                      QStringLiteral("Builds, verifies and extracts PS5 FPKG packages."), fpkg::probePubCmd);
        });
        (void)m_ctx->dependencies().probe(QStringLiteral("sony.pubcmd"), m_ctx->settings().snapshot());
        emit m_ctx->dependenciesChecked();
        ui::Link* link = nullptr;
        for (auto* l : build->findChildren<ui::Link*>())
            if (l->text().contains(QStringLiteral("Download Wine (about 64 MB)")))
                link = l;
        QVERIFY(link);
        bool explained = false;
        for (auto* l : build->findChildren<QLabel*>())
            explained = explained || l->text().contains(QStringLiteral("downloads it once from this project's GitHub release"));
        QVERIFY(explained);
        // FW_OFFLINE: refused, and the page says so.
        QList<ui::Tone> tones;
        QStringList bodies;
        const auto c = connect(build, &pages::Page::toastRequested, this, [&](ui::Tone tone, const QString&, const QString& body) {
            tones << tone;
            bodies << body;
        });
        const auto dc = qScopeGuard([c] { QObject::disconnect(c); });
        emit link->activated();
        QCOMPARE(tones.size(), 1);
        QVERIFY(tones.first() == ui::Tone::Err);
        QVERIFY2(bodies.value(0).contains(QStringLiteral("offline")), qPrintable(bodies.value(0)));
        for (const JobRecord& r : m_ctx->queue().records())
            QVERIFY(!(r.kind == fpkg::kWineDownloadJob && !isTerminal(r.state)));
    }
};

QTEST_MAIN(TstWineDownloadUi)
#include "tst_wine_download_ui.moc"
