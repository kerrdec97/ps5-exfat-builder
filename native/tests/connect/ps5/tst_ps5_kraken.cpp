// Kraken Mount as a console target: telling it from ShadowMount+ by its API
// reply, the fallback probe on its web port, its free space from /api/state,
// the config.toml format and its FTP load/save, and the ampr runtime slot.
// All against in-process fakes (FakePs5.h): MOCK, never a real console.

#include "FakePs5.h"
#include "Ps5TestUtil.h"

#include "connect/ps5/ConsoleGames.h"
#include "connect/ps5/ConsoleServices.h"
#include "connect/ps5/Endpoint.h"
#include "connect/ps5/FtpClient.h"
#include "connect/ps5/KrakenMount.h"
#include "connect/ps5/Module.h"
#include "connect/ps5/SmpApi.h"
#include "support/ClosedPort.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;
using namespace fw::ps5;
using ps5test::endpoint;
using ps5test::Module;
using ps5test::quick;
using ps5test::readAll;

namespace {

bool writeBytes(const QString& path, const QByteArray& bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size();
}

QJsonArray oneDrive(const QString& mount, qint64 total, qint64 free)
{
    return QJsonArray{QJsonObject{{QStringLiteral("mount"), mount}, {QStringLiteral("label"), QStringLiteral("SSD")},
                                  {QStringLiteral("kind"), QStringLiteral("internal")}, {QStringLiteral("total"), double(total)},
                                  {QStringLiteral("free"), double(free)}, {QStringLiteral("ejectable"), false}}};
}

int countErrors(const kraken::ParsedConfig& p)
{
    return int(p.problems.size()) - p.warningCount();
}

} // namespace

class TstPs5Kraken : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    int m_n = 0;
    fwtest::ClosedPort m_closed;

    QString fresh(const QString& name)
    {
        const QString p = m_tmp.filePath(QStringLiteral("%1-%2").arg(++m_n).arg(name));
        QDir().mkpath(p);
        return p;
    }
    quint16 closedPort() const { return m_closed.port(); }

private slots:
    void initTestCase()
    {
        QVERIFY(m_tmp.isValid());
        fwtest::isolateAppData(m_tmp);
        QVERIFY(m_closed.isValid());
    }

    // ---- API --------------------------------------------------------------------------------------

    void versionReplyNamesTheMounter()
    {
        auto smp = smp::parseVersionReply({{QStringLiteral("status"), 0}, {QStringLiteral("shadowmount_version"), QStringLiteral("1.7beta11")}});
        QVERIFY(smp.ok());
        QCOMPARE(smp->mounter, smp::Mounter::ShadowMountPlus);
        QCOMPARE(smp->label(), QStringLiteral("ShadowMount+ 1.7beta11"));
        auto kr = smp::parseVersionReply({{QStringLiteral("status"), 0}, {QStringLiteral("api_version"), 1},
                                          {QStringLiteral("kraken_mount_version"), QStringLiteral("v0.4.3")},
                                          {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("list_games"), QStringLiteral("fakelib")}}});
        QVERIFY(kr.ok());
        QCOMPARE(kr->mounter, smp::Mounter::KrakenMount);
        QCOMPARE(kr->version, QStringLiteral("0.4.3")); // the "v" is dropped
        QCOMPARE(kr->apiVersion, 1);
        QVERIFY(kr->has(QStringLiteral("fakelib")));
        QCOMPARE(kr->label(), QStringLiteral("Kraken Mount 0.4.3"));
        COMPARE_ERROR_CODE(smp::parseVersionReply({{QStringLiteral("status"), 0}}), ErrorCode::CorruptData);
    }

    // Nothing on the API port: Kraken Mount's web port is asked, and answers.
    void probeFallsBackToKrakenPort()
    {
        fake::FakeHttpApi kraken(fake::FakeHttpApi::krakenHandler(QStringLiteral("0.4.3")));
        ConsoleEndpoint ep = endpoint(closedPort());
        ep.klogPort = ep.dpiPort = ep.smpApiPort = closedPort();
        ep.krakenApiPort = kraken.port();
        const ConsoleServices s = probeConsoleServices(ep);
        QVERIFY(s.shadowMount.reachable);
        QVERIFY(s.smpVersion);
        QCOMPARE(s.mounter(), smp::Mounter::KrakenMount);
        QCOMPARE(s.smpVersion->version, QStringLiteral("0.4.3"));
        QCOMPARE(s.mounterApiPort, kraken.port());
        QCOMPARE(kraken.paths(), QStringList{QStringLiteral("/api/v1/version")});
        QCOMPARE(kraken.methods(), QStringList{QStringLiteral("POST")});

        // No Kraken port in the endpoint (a port set by hand): nothing more is asked.
        ep.krakenApiPort = 0;
        const ConsoleServices none = probeConsoleServices(ep);
        QVERIFY(none.shadowMount.checked && !none.shadowMount.reachable);
        QCOMPARE(none.mounter(), smp::Mounter::None);
        QCOMPARE(kraken.paths().size(), 1);
        // Or switched off in the options.
        ep.krakenApiPort = kraken.port();
        ServiceProbeOptions noKraken;
        noKraken.kraken = false;
        QVERIFY(!probeConsoleServices(ep, noKraken).shadowMount.reachable);
        QCOMPARE(kraken.paths().size(), 1);
    }

    // ShadowMount+ answering first wins; the Kraken port is not asked.
    void shadowMountAnswersFirst()
    {
        fake::FakeHttpApi smp([](const QString& path, const QJsonObject&) -> fake::FakeHttpApi::Reply {
            if (path == u"/api/v1/version")
                return {200, {{QStringLiteral("status"), 0}, {QStringLiteral("shadowmount_version"), QStringLiteral("1.7beta11")}}};
            return {404, {{QStringLiteral("status"), 2}}};
        });
        fake::FakeHttpApi kraken(fake::FakeHttpApi::krakenHandler());
        ConsoleEndpoint ep = endpoint(closedPort());
        ep.klogPort = ep.dpiPort = closedPort();
        ep.smpApiPort = smp.port();
        ep.krakenApiPort = kraken.port();
        const ConsoleServices s = probeConsoleServices(ep);
        QCOMPARE(s.mounter(), smp::Mounter::ShadowMountPlus);
        QCOMPARE(s.mounterApiPort, smp.port());
        QVERIFY(kraken.paths().isEmpty());
    }

    // The API port set to Kraken Mount's by hand: its reply alone tells which it is.
    void krakenOnTheApiPort()
    {
        fake::FakeHttpApi kraken(fake::FakeHttpApi::krakenHandler(QStringLiteral("0.4.1")));
        ConsoleEndpoint ep = endpoint(closedPort());
        ep.klogPort = ep.dpiPort = closedPort();
        ep.smpApiPort = kraken.port();
        const auto m = probeMounter(ep);
        QVERIFY(m);
        QCOMPARE(m->version.mounter, smp::Mounter::KrakenMount);
        QCOMPARE(m->version.version, QStringLiteral("0.4.1"));
        QCOMPARE(m->port, kraken.port());
    }

    // A Kraken Mount without the /api/v1 routes (before 0.3.2): its /api/state says who it is.
    void olderKrakenFoundByItsState()
    {
        fake::FakeHttpApi kraken(fake::FakeHttpApi::krakenHandler(QStringLiteral("0.3.1"), false));
        ConsoleEndpoint ep = endpoint(closedPort());
        ep.smpApiPort = closedPort();
        ep.krakenApiPort = kraken.port();
        const auto m = probeMounter(ep);
        QVERIFY(m);
        QCOMPARE(m->version.mounter, smp::Mounter::KrakenMount);
        QCOMPARE(m->version.version, QStringLiteral("0.3.1"));
        QCOMPARE(kraken.paths(), (QStringList{QStringLiteral("/api/v1/version"), QStringLiteral("/api/state")}));
        QCOMPARE(kraken.methods(), (QStringList{QStringLiteral("POST"), QStringLiteral("GET")}));

        // Another web server on that port (no version, no game list) is not taken for it.
        fake::FakeHttpApi other([](const QString&, const QJsonObject&) -> fake::FakeHttpApi::Reply {
            return {200, {{QStringLiteral("hello"), QStringLiteral("world")}}};
        });
        ep.krakenApiPort = other.port();
        QVERIFY(!probeMounter(ep));
    }

    void krakenStateGivesTheDrives()
    {
        fake::FakeHttpApi kraken(fake::FakeHttpApi::krakenHandler(QStringLiteral("0.4.3"), true,
                                                                  oneDrive(QStringLiteral("/data"), 825LL << 30, 612LL << 30)));
        auto st = smp::krakenState(QStringLiteral("127.0.0.1"), kraken.port());
        QVERIFY2(st.ok(), st.ok() ? "" : qPrintable(st.error().toLogString()));
        QCOMPARE(st->version, QStringLiteral("0.4.3"));
        QCOMPARE(int(st->drives.size()), 1);
        QCOMPARE(st->drives.front().mountPoint, QStringLiteral("/data"));
        QCOMPARE(st->drives.front().availableBytes, 612LL << 30);
        QCOMPARE(st->drives.front().totalBytes, 825LL << 30);
        QCOMPARE(kraken.methods(), QStringList{QStringLiteral("GET")});
        auto items = smp::mounterStorage(QStringLiteral("127.0.0.1"), kraken.port(), smp::Mounter::KrakenMount);
        QVERIFY(items.ok());
        QCOMPARE(smp::storageFor(items.value(), QStringLiteral("/data/etaHEN/games"))->availableBytes, 612LL << 30);
        // A GET reply with a non-zero "status" is an error, as for POST.
        fake::FakeHttpApi refusing([](const QString&, const QJsonObject&) -> fake::FakeHttpApi::Reply {
            return {200, {{QStringLiteral("status"), 5}, {QStringLiteral("error"), QStringLiteral("busy")}}};
        });
        COMPARE_ERROR_CODE(smp::get(QStringLiteral("127.0.0.1"), refusing.port(), QStringLiteral("/api/state")), ErrorCode::ExternalToolFailed);
    }

    // Games on the console: free space from Kraken Mount when ShadowMount+ has no API.
    void gameListFreeSpaceFromKraken()
    {
        const QString root = fresh(QStringLiteral("games"));
        QVERIFY(writeBytes(root + QStringLiteral("/data/etaHEN/games/PPSA01234.exfat"), QByteArray(4096, 'x')));
        fake::FakeFtpServer::Options o;
        o.root = root;
        fake::FakeFtpServer srv(o);
        fake::FakeHttpApi kraken(fake::FakeHttpApi::krakenHandler(QStringLiteral("0.4.3"), true,
                                                                  oneDrive(QStringLiteral("/data"), 825LL << 30, 100LL << 30)));
        FtpClient c(quick());
        QVERIFY(c.open(QStringLiteral("127.0.0.1"), srv.port()).ok());
        auto list = listConsoleGames(c, {QStringLiteral("/data/etaHEN/games")}, {}, closedPort(), kraken.port());
        QVERIFY2(list.ok(), list.ok() ? "" : qPrintable(list.error().toLogString()));
        QCOMPARE(int(list->games.size()), 1);
        QVERIFY(list->freeBytes);
        QCOMPARE(*list->freeBytes, 100LL << 30);
        QVERIFY(list->freeFromMounter);
        QVERIFY2(list->freeText.contains(QStringLiteral("Kraken Mount")), qPrintable(list->freeText));
        // Without the Kraken port: no free space from an API.
        auto plain = listConsoleGames(c, {QStringLiteral("/data/etaHEN/games")}, {}, closedPort());
        QVERIFY(plain.ok());
        QVERIFY(!plain->freeFromMounter);
    }

    // The settings decide whether the Kraken port is tried: only next to the default API port.
    void endpointTriesKrakenOnlyWithTheDefaultPort()
    {
        Module mod;
        const SettingsValues def(mod.schema, {{keys::kConsoleIp, QStringLiteral("192.0.2.1")}}, {});
        QCOMPARE(endpointFromSettings(def).smpApiPort, quint16(10101));
        QCOMPARE(endpointFromSettings(def).krakenApiPort, quint16(8097));
        const SettingsValues custom(mod.schema, {{keys::kConsoleIp, QStringLiteral("192.0.2.1")}, {keys::kSmpApiPort, 8097}}, {});
        QCOMPARE(endpointFromSettings(custom).smpApiPort, quint16(8097));
        QCOMPARE(endpointFromSettings(custom).krakenApiPort, quint16(0));
        QCOMPARE(ConsoleEndpoint{}.krakenApiPort, quint16(0)); // a hand-made endpoint asks nothing extra
    }

    // ---- config.toml ------------------------------------------------------------------------------

    void configParsesTheDocumentedFormat()
    {
        const QString text = QStringLiteral(
            "# Kraken Mount settings\n"
            "scanpath = [\"/data/homebrew\", \"/mnt/ext0/homebrew\"]  # where it looks\n"
            "exclude = [\n"
            "  \"/data/homebrew/old\",  # a comment inside the list\n"
            "  '/mnt/usb0/#notes',\n"
            "]\n"
            "inject_ampr = true\n"
            "scan_interval_seconds = 10\n"
            "ui_theme = \"dark # not a comment\"\n"
            "\r\n"
            "low_space_gb = -5\n");
        const kraken::ParsedConfig p = kraken::parseConfig(text);
        QVERIFY2(p.problems.empty(), p.problems.empty() ? "" : qPrintable(p.problems.front().message));
        QCOMPARE(int(p.entries.size()), 6);
        QCOMPARE(p.find(QStringLiteral("scanpath"))->items, (QStringList{QStringLiteral("/data/homebrew"), QStringLiteral("/mnt/ext0/homebrew")}));
        QCOMPARE(p.find(QStringLiteral("exclude"))->items, (QStringList{QStringLiteral("/data/homebrew/old"), QStringLiteral("/mnt/usb0/#notes")}));
        QCOMPARE(p.find(QStringLiteral("exclude"))->line, 3);
        QCOMPARE(p.find(QStringLiteral("inject_ampr"))->type, kraken::ValueType::Bool);
        QCOMPARE(p.find(QStringLiteral("scan_interval_seconds"))->type, kraken::ValueType::Integer);
        QCOMPARE(p.find(QStringLiteral("ui_theme"))->text, QStringLiteral("dark # not a comment"));
        QCOMPARE(p.find(QStringLiteral("low_space_gb"))->line, 11);
        QVERIFY(kraken::knownConfigKeys().contains(QStringLiteral("fan_games")));
    }

    void configErrorsAndWarnings()
    {
        struct Case {
            const char* text;
            int errors;
            int warnings;
            int line;
        };
        const Case cases[] = {
            {"scanpath\n", 1, 0, 1},                                  // not key = value
            {"[general]\ninject_ampr = true\n", 1, 0, 1},             // a section
            {"ui_theme = \"dark\n", 1, 0, 1},                         // unclosed text
            {"scanpath = [\"/a\",\n\"/b\"\n", 1, 0, 1},              // unclosed list
            {"ui_theme = dark\n", 1, 0, 1},                           // a bare word
            {"scanpath = [1, 2]\n", 1, 0, 1},                         // a list of numbers
            {"ui_theme = \"a\" \"b\"\n", 1, 0, 1},                    // something after the text
            {"debug = true\ndebug = false\n", 1, 0, 2},               // set twice
            {"my key = 1\n", 1, 0, 1},                                // not a key name
            {"future_option = 1\n", 0, 1, 1},                         // unknown: a warning
            {"scan_interval_seconds = \"10\"\n", 0, 1, 1},            // documented number given as text
            {"inject_ampr = 1\n", 0, 1, 1},                           // documented true/false given a number
            {"scanpath = \"/data/homebrew\"\n", 0, 1, 1},             // documented list given as text
        };
        for (const Case& c : cases) {
            const kraken::ParsedConfig p = kraken::parseConfig(QString::fromUtf8(c.text));
            const QString what = QString::fromUtf8(c.text).simplified();
            QVERIFY2(countErrors(p) == c.errors, qPrintable(what));
            QVERIFY2(p.warningCount() == c.warnings, qPrintable(what));
            QVERIFY2(!p.problems.empty() && p.problems.front().line == c.line, qPrintable(what));
            QCOMPARE(p.hasErrors(), c.errors > 0);
        }
    }

    void configLoadAndSaveOverFtp()
    {
        const QString root = fresh(QStringLiteral("config"));
        fake::FakeFtpServer::Options o;
        o.root = root;
        fake::FakeFtpServer srv(o);
        FtpClient c(quick());
        QVERIFY(c.open(QStringLiteral("127.0.0.1"), srv.port()).ok());
        const QString file = root + QStringLiteral("/data/krakenmount/config.toml");

        // Missing (Kraken Mount never started): not an error.
        auto none = kraken::loadConfig(c);
        QVERIFY(none.ok());
        QVERIFY(!none->exists);

        // Saved, read back; no backup when there was no file.
        const QString backups = fresh(QStringLiteral("config-backups"));
        auto saved = kraken::saveConfig(c, QStringLiteral("inject_ampr = true\n"), backups, QString());
        QVERIFY2(saved.ok(), saved.ok() ? "" : qPrintable(saved.error().toLogString()));
        QVERIFY(saved->isEmpty());
        QCOMPARE(readAll(file), QByteArray("inject_ampr = true\n"));

        // Kraken Mount's web page wrote it meanwhile: refused, the console's file stays.
        QVERIFY(writeBytes(file, "inject_ampr = false\n"));
        COMPARE_ERROR_CODE(kraken::saveConfig(c, QStringLiteral("debug = true\n"), backups, QStringLiteral("inject_ampr = true\n")),
                           ErrorCode::AlreadyExists);
        QCOMPARE(readAll(file), QByteArray("inject_ampr = false\n"));

        // A file with errors is never sent.
        COMPARE_ERROR_CODE(kraken::saveConfig(c, QStringLiteral("debug = \n"), backups), ErrorCode::InvalidArgument);
        QCOMPARE(readAll(file), QByteArray("inject_ampr = false\n"));

        // Loaded again, changed, saved: the old file is kept on this PC.
        auto loaded = kraken::loadConfig(c);
        QVERIFY(loaded.ok() && loaded->exists);
        QCOMPARE(loaded->text, QStringLiteral("inject_ampr = false\n"));
        auto second = kraken::saveConfig(c, QStringLiteral("inject_ampr = false\ndebug = true\n"), backups, loaded->text);
        QVERIFY2(second.ok(), second.ok() ? "" : qPrintable(second.error().toLogString()));
        QVERIFY(!second->isEmpty());
        QCOMPARE(readAll(second.value()), QByteArray("inject_ampr = false\n"));
        QCOMPARE(readAll(file), QByteArray("inject_ampr = false\ndebug = true\n"));
        QVERIFY(!QFileInfo::exists(file + QStringLiteral(".new"))); // no temporary left behind
    }

    // ---- runtime slot and data folders ------------------------------------------------------------

    void runtimeSlotReadAndWrite()
    {
        const QString root = fresh(QStringLiteral("slot"));
        fake::FakeFtpServer::Options o;
        o.root = root;
        fake::FakeFtpServer srv(o);
        FtpClient c(quick());
        QVERIFY(c.open(QStringLiteral("127.0.0.1"), srv.port()).ok());
        const QString slot = root + QStringLiteral("/data/krakenmount/ampr/libSceAmpr.sprx");

        auto empty = kraken::readSlotRuntime(c);
        QVERIFY(empty.ok());
        QVERIFY(!empty->has_value());

        const QString backups = fresh(QStringLiteral("slot-backups"));
        const QByteArray first = QByteArray("\x7f" "ELF first runtime", 17);
        auto w1 = kraken::writeSlotRuntime(c, first, backups);
        QVERIFY2(w1.ok(), w1.ok() ? "" : qPrintable(w1.error().toLogString()));
        QVERIFY(w1->isEmpty()); // nothing was there
        QCOMPARE(readAll(slot), first);

        const QByteArray second = QByteArray("\x7f" "ELF second runtime", 18);
        auto w2 = kraken::writeSlotRuntime(c, second, backups);
        QVERIFY(w2.ok());
        QCOMPARE(readAll(w2.value()), first); // the old one is on this PC
        QCOMPARE(readAll(slot), second);
        auto back = kraken::readSlotRuntime(c);
        QVERIFY(back.ok() && back->has_value());
        QCOMPARE(**back, second);
        QCOMPARE(QDir(root + QStringLiteral("/data/krakenmount/ampr")).entryList(QDir::Files), QStringList{QStringLiteral("libSceAmpr.sprx")});
        COMPARE_ERROR_CODE(kraken::writeSlotRuntime(c, {}, backups), ErrorCode::InvalidArgument);
    }

    void installedMountersFromTheDataFolders()
    {
        const QString root = fresh(QStringLiteral("mounters"));
        QVERIFY(QDir().mkpath(root + QStringLiteral("/data")));
        fake::FakeFtpServer::Options o;
        o.root = root;
        fake::FakeFtpServer srv(o);
        FtpClient c(quick());
        QVERIFY(c.open(QStringLiteral("127.0.0.1"), srv.port()).ok());
        auto m = kraken::findInstalledMounters(c);
        QVERIFY(!m.kraken && !m.shadowMount);
        QVERIFY(QDir().mkpath(root + QStringLiteral("/data/krakenmount")));
        m = kraken::findInstalledMounters(c);
        QVERIFY(m.kraken && !m.shadowMount);
        QVERIFY(QDir().mkpath(root + QStringLiteral("/data/shadowmount")));
        m = kraken::findInstalledMounters(c);
        QVERIFY(m.kraken && m.shadowMount);
    }
};

QTEST_GUILESS_MAIN(TstPs5Kraken)
#include "tst_ps5_kraken.moc"
