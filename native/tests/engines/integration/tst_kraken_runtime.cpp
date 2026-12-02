// Kraken Mount's ampr runtime slot (/data/krakenmount/ampr/libSceAmpr.sprx):
// what is there compared with the bundled ampr-emu-ng, and Install putting
// the bundled one there with the old file kept on this PC. Against the
// in-process FakeFtpServer: MOCK, never a real console.

#include "connect/ps5/FakePs5.h"

#include "connect/ps5/FtpClient.h"
#include "connect/ps5/KrakenMount.h"
#include "engines/ampr/Runtime.h"
#include "engines/integration/MounterRuntime.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;
using integration::SlotRuntime;
using V = integration::SlotRuntime::Verdict;

namespace {

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

bool writeBytes(const QString& path, const QByteArray& bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size();
}

// A stand-in library carrying the text a runtime build has inside.
QByteArray library(const char* text)
{
    return QByteArray("\x7f" "ELF", 4) + QByteArray(64, '\0') + QByteArray(text) + QByteArray(64, '\0');
}

ps5::FtpOptions quick()
{
    ps5::FtpOptions o;
    o.connectTimeoutMs = 3000;
    o.replyTimeoutMs = 3000;
    o.idleTimeoutMs = 3000;
    return o;
}

} // namespace

class TstKrakenRuntime : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    int m_n = 0;

    QString fresh(const QString& name)
    {
        const QString p = m_tmp.filePath(QStringLiteral("%1-%2").arg(++m_n).arg(name));
        QDir().mkpath(p);
        return p;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_tmp.isValid());
        fwtest::isolateAppData(m_tmp);
    }

    void verdicts()
    {
        const QString bundled = QString::fromLatin1(ampr::kBundledRuntimeVersion);
        QCOMPARE(integration::assessSlotRuntime(std::nullopt).verdict, V::Missing);
        QCOMPARE(integration::assessSlotRuntime(QByteArray()).verdict, V::Missing);
        QCOMPARE(integration::assessSlotRuntime(library("ampr-emu-ng 0.3.3")).verdict, V::Older);
        QCOMPARE(integration::assessSlotRuntime(library("ampr-emu-ng: v99.0.0 (zstd) running")).verdict, V::Newer);
        const QByteArray same = library(qPrintable(QStringLiteral("ampr-emu-ng: v%1 (zstd) running").arg(bundled)));
        QCOMPARE(integration::assessSlotRuntime(same).verdict, V::SameVersion); // not byte for byte the bundled one
        QCOMPARE(integration::assessSlotRuntime(library("built from ampr-emu-ng sources")).verdict, V::UnknownVersion);
        QCOMPARE(integration::assessSlotRuntime(library("[AMPR_EMU] 0.4.2.1 (c) Drakmor")).verdict, V::NotAmprEmuNg);
        QCOMPARE(integration::assessSlotRuntime(library("something else")).verdict, V::NotAmprEmuNg);

        // Install is advised where packs would not read.
        for (V v : {V::Missing, V::Older, V::NotAmprEmuNg}) {
            SlotRuntime s;
            s.verdict = v;
            QVERIFY(s.installAdvised());
            QVERIFY(!s.describe().isEmpty());
        }
        for (V v : {V::Bundled, V::SameVersion, V::Newer, V::UnknownVersion}) {
            SlotRuntime s;
            s.verdict = v;
            QVERIFY(!s.installAdvised());
        }
        const SlotRuntime older = integration::assessSlotRuntime(library("ampr-emu-ng 0.3.3"));
        QVERIFY2(older.describe().contains(QStringLiteral("0.3.3")) && older.describe().contains(bundled), qPrintable(older.describe()));
    }

    void checkAndInstallOverFtp()
    {
        const auto runtime = ampr::loadBundledRuntime();
        if (!runtime.ok())
            QSKIP("No bundled ampr-emu-ng runtime in this build (FW_AMPR_RUNTIME).");
        QCOMPARE(integration::assessSlotRuntime(runtime.value()).verdict, V::Bundled);

        const QString root = fresh(QStringLiteral("console"));
        const QString slot = root + QStringLiteral("/data/krakenmount/ampr/libSceAmpr.sprx");
        const QByteArray old = library("ampr-emu-ng 0.3.3");
        QVERIFY(writeBytes(slot, old));
        // Another file in the slot is Kraken Mount's business: left as it is.
        QVERIFY(writeBytes(root + QStringLiteral("/data/krakenmount/ampr/libScePlayGo.sprx"), library("playgo")));
        fake::FakeFtpServer::Options o;
        o.root = root;
        fake::FakeFtpServer srv(o);
        ps5::FtpClient c(quick());
        QVERIFY(c.open(QStringLiteral("127.0.0.1"), srv.port()).ok());

        auto checked = integration::checkKrakenRuntime(c);
        QVERIFY2(checked.ok(), checked.ok() ? "" : qPrintable(checked.error().toLogString()));
        QCOMPARE(checked->verdict, V::Older);
        QCOMPARE(checked->size, qint64(old.size()));

        const QString backups = fresh(QStringLiteral("backups"));
        auto installed = integration::installKrakenRuntime(c, backups);
        QVERIFY2(installed.ok(), installed.ok() ? "" : qPrintable(installed.error().toLogString()));
        QCOMPARE(installed->before.verdict, V::Older);
        QCOMPARE(installed->after.verdict, V::Bundled);
        QCOMPARE(readAll(slot), runtime.value());
        QCOMPARE(readAll(installed->backupPath), old);
        QCOMPARE(readAll(root + QStringLiteral("/data/krakenmount/ampr/libScePlayGo.sprx")), library("playgo"));

        auto again = integration::checkKrakenRuntime(c);
        QVERIFY(again.ok());
        QCOMPARE(again->verdict, V::Bundled);
    }

    void installIntoAnEmptyConsole()
    {
        const auto runtime = ampr::loadBundledRuntime();
        if (!runtime.ok())
            QSKIP("No bundled ampr-emu-ng runtime in this build (FW_AMPR_RUNTIME).");
        const QString root = fresh(QStringLiteral("empty"));
        fake::FakeFtpServer::Options o;
        o.root = root;
        fake::FakeFtpServer srv(o);
        ps5::FtpClient c(quick());
        QVERIFY(c.open(QStringLiteral("127.0.0.1"), srv.port()).ok());
        auto checked = integration::checkKrakenRuntime(c);
        QVERIFY(checked.ok());
        QCOMPARE(checked->verdict, V::Missing);
        auto installed = integration::installKrakenRuntime(c, fresh(QStringLiteral("backups")));
        QVERIFY2(installed.ok(), installed.ok() ? "" : qPrintable(installed.error().toLogString()));
        QVERIFY(installed->backupPath.isEmpty());
        QCOMPARE(readAll(root + QStringLiteral("/data/krakenmount/ampr/libSceAmpr.sprx")), runtime.value());
    }
};

QTEST_GUILESS_MAIN(TstKrakenRuntime)
#include "tst_kraken_runtime.moc"
