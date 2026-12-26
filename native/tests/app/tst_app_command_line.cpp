// The app program itself, started as a script starts it (its output read
// through a pipe): --version, --help, a wrong option and --self-test answer
// in the output and end. None of them may show a window that waits for a
// click: a script would wait for ever.

#include "core/BuildInfo.h"
#include "support/TestSupport.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>

namespace {

struct Run {
    bool ended = false;
    int exitCode = -1;
    QString out, err;
};

} // namespace

class TstAppCommandLine : public QObject {
    Q_OBJECT

    QTemporaryDir m_temp;

    Run run(const QStringList& arguments, int seconds = 60)
    {
        QProcess p;
        // The data folders of this test (isolateAppData set them for this
        // process, and the child inherits them); no window on any screen.
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("FW_OFFLINE"), QStringLiteral("1"));
        env.insert(QStringLiteral("FW_NO_POWER_ACTIONS"), QStringLiteral("1"));
        env.insert(QStringLiteral("FW_LANG"), QStringLiteral("en"));
        p.setProcessEnvironment(env);
        p.start(QStringLiteral(FW_APP_EXE), arguments);
        Run r;
        if (!p.waitForStarted(20000))
            return r;
        r.ended = p.waitForFinished(seconds * 1000);
        if (!r.ended) {
            p.kill();
            p.waitForFinished(10000);
        } else if (p.exitStatus() == QProcess::NormalExit) {
            r.exitCode = p.exitCode();
        }
        r.out = QString::fromUtf8(p.readAllStandardOutput());
        r.err = QString::fromUtf8(p.readAllStandardError());
        return r;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_temp.isValid());
        fwtest::isolateAppData(m_temp);
        QVERIFY2(QFileInfo(QStringLiteral(FW_APP_EXE)).isFile(), FW_APP_EXE);
    }

    void versionIsPrintedAndTheProgramEnds()
    {
        const Run r = run({QStringLiteral("--version")});
        QVERIFY2(r.ended, "--version did not end: it waits for a click on a message");
        QCOMPARE(r.exitCode, 0);
        QCOMPARE(r.out.trimmed(), QStringLiteral("exFAT Image Builder %1").arg(QLatin1String(fw::build::kVersion)));
    }

    void helpIsPrintedAndTheProgramEnds()
    {
        const Run r = run({QStringLiteral("--help")});
        QVERIFY2(r.ended, "--help did not end: it waits for a click on a message");
        QCOMPARE(r.exitCode, 0);
        for (const char* option : {"--self-test", "--screenshot-pages", "--quit-after", "--version"})
            QVERIFY2(r.out.contains(QLatin1String(option)), qPrintable(r.out));
        // The help names --help-all: it is answered too, and does not start the app.
        const Run all = run({QStringLiteral("--help-all")});
        QVERIFY2(all.ended, "--help-all did not end: the app was started");
        QCOMPARE(all.exitCode, 0);
        QVERIFY2(all.out.contains(QLatin1String("--self-test")), qPrintable(all.out));
    }

    void aWrongOptionIsSaidAndTheProgramEnds()
    {
        const Run r = run({QStringLiteral("--no-such-option")});
        QVERIFY2(r.ended, "A wrong option did not end the program: it waits for a click on a message");
        QVERIFY(r.exitCode != 0);
        QVERIFY2(r.err.contains(QStringLiteral("no-such-option")), qPrintable(r.err));
        QVERIFY(r.out.isEmpty());
    }

    void selfTestPrintsItsReport()
    {
        const Run r = run({QStringLiteral("--self-test")}, 120);
        QVERIFY2(r.ended, "--self-test did not end");
        QCOMPARE(r.exitCode, 0);
        const QJsonObject report = QJsonDocument::fromJson(r.out.toUtf8()).object();
        QCOMPARE(report.value(QStringLiteral("version")).toString(), QString::fromLatin1(fw::build::kVersion));
        QVERIFY(!report.value(QStringLiteral("jobKinds")).toArray().isEmpty());
        QVERIFY(!report.value(QStringLiteral("dependencies")).toArray().isEmpty());
        QVERIFY(report.value(QStringLiteral("settingsCount")).toInt() > 50);
    }
};

QTEST_GUILESS_MAIN(TstAppCommandLine)
#include "tst_app_command_line.moc"
