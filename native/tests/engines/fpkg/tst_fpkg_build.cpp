// FPKG jobs end to end against the stand-in prospero-pub-cmd
// (tests/engines/fpkg/fake_pubcmd.cpp). Nothing here runs Sony's tools or a
// console: these tests prove what the engine does with a tool that behaves as
// described in native/docs/FPKG_PARITY.md section 4.

#include "FpkgTestUtil.h"

#include "core/Log.h"
#include "engines/fpkg/AsciiAliases.h"
#include "engines/fpkg/DlcInclude.h"
#include "engines/fpkg/FpkgBuilder.h"
#include "engines/fpkg/Gp5.h"
#include "engines/fpkg/Jobs.h"
#include "engines/fpkg/PackageHeader.h"
#include "engines/fpkg/PubCmd.h"
#include "engines/fpkg/SourceStager.h"
#include "engines/fpkg/Toolchain.h"

#include "core/ProcessRunner.h"
#include "support/ProgressAudit.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QScopeGuard>
#include <QSet>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <mutex>
#include <thread>

using namespace fw;
using namespace fw::fpkg;
using namespace fpkgtest;

namespace {

const QString kAddonCid = QStringLiteral("UP0000-PPSA01234_00-DLCPACK000000001");
const QString kKey = QStringLiteral("0123456789ABCDEF0123456789abcdef");

QByteArray fullPackageBytes()
{
    QByteArray d(0x2000, '\0');
    d.replace(0, 4, QByteArray("\x7F" "FIH", 4));
    putLe64(d, 0x20, 0x1000);
    putLe16(d, 0x1000 + 0x1C, 13);
    d.replace(0x1000 + 0x370, 16, "PPRPLAIN-NOAUTH!");
    return d;
}

bool processAlive(qint64 pid)
{
#ifdef Q_OS_LINUX
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray stat = f.readAll();
    const qsizetype close = stat.lastIndexOf(')');
    return close > 0 && close + 2 < stat.size() && stat[close + 2] != 'Z';
#else
    return processIsRunning(pid);
#endif
}

// The request of a job, or an empty one (which the job refuses) with a
// warning: a parameter object that is not accepted must not end the program.
template <typename Request>
Request requestFrom(const QJsonObject& parameters)
{
    auto r = Request::fromJson(parameters);
    if (r.ok())
        return r.value();
    qWarning("The job parameters were not accepted: %s", qPrintable(r.error().toLogString()));
    return Request{};
}

QStringList argvOf(const QJsonObject& invocation)
{
    QStringList out;
    for (const auto& a : invocation.value(QStringLiteral("argv")).toArray())
        out << a.toString();
    return out;
}

// Copies a prepared tree into the destination (stands in for an image reader).
class FolderStager : public SourceStager {
public:
    explicit FolderStager(QString tree) : m_tree(std::move(tree)) {}
    QString displayName() const override { return QStringLiteral("test image"); }
    QStringList extensions() const override { return {QStringLiteral("exfat")}; }
    Status stage(const QString& image, const QString& destination, const CancellationToken& token,
                 ProgressReporter* progress) override
    {
        Q_UNUSED(image);
        ++calls;
        QDirIterator it(m_tree, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            if (!token.checkpoint())
                return Error::cancelled();
            const QString rel = QDir(m_tree).relativeFilePath(it.filePath());
            QDir().mkpath(QFileInfo(QDir(destination).filePath(rel)).absolutePath());
            if (!QFile::copy(it.filePath(), QDir(destination).filePath(rel)))
                return Error(ErrorCode::IoError, QStringLiteral("copy failed"));
            if (progress)
                progress->advance(it.fileInfo().size());
        }
        return success();
    }
    int calls = 0;

private:
    QString m_tree;
};

} // namespace

class TstFpkgBuild : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    QString m_tools;
    QString m_fakeLog;
    Env m_env;
    std::mutex m_logMutex;
    QStringList m_logLines;
    std::shared_ptr<CallbackSink> m_sink;
    std::atomic<int> m_counter{0};

    QString dir(const QString& name)
    {
        const QString p = m_root.filePath(name);
        QDir(p).removeRecursively();
        QDir().mkpath(p);
        return p;
    }

    QVariantMap baseSettings() const
    {
        return {{keys::kPubToolsPath, m_tools},
                {keys::kPlayGoChunkCount, 4},
                {general::keys::kFreeSpaceMarginMiB, 0}};
    }

    struct RunResult {
        Result<JobOutcome> result = Error(ErrorCode::Internal, QStringLiteral("not run"));
        std::vector<ProgressSnapshot> snapshots;
    };

    // `audit` watches the progress and gets the last state at the end;
    // `watch` sees every report on the job's thread (to act at a chosen moment).
    RunResult run(Job& job, const QVariantMap& extra = {}, const CancellationToken& token = {},
                  const QString& jobId = QString(), fwtest::ProgressAudit* audit = nullptr,
                  const std::function<void(const ProgressSnapshot&)>& watch = {})
    {
        RunResult rr;
        QVariantMap settings = baseSettings();
        for (auto it = extra.begin(); it != extra.end(); ++it)
            settings.insert(it.key(), it.value());
        const SettingsValues values = m_env.values(settings);
        const Status valid = job.validate(values);
        if (!valid.ok()) {
            rr.result = valid.error();
            return rr;
        }
        std::mutex m;
        ProgressReporter reporter(
            [&](const ProgressSnapshot& s) {
                if (audit)
                    audit->report(s);
                if (watch)
                    watch(s);
                std::lock_guard lock(m);
                rr.snapshots.push_back(s);
            },
            0);
        if (audit)
            audit->watch(&reporter);
        reporter.setPhases(job.phases(), job.phaseWeights(values));
        const int n = ++m_counter;
        const QString temp = dir(QStringLiteral("jobtemp-%1").arg(n));
        JobContext ctx;
        ctx.jobId = jobId.isEmpty() ? QStringLiteral("J%1").arg(n) : jobId;
        ctx.token = token;
        ctx.progress = &reporter;
        ctx.log = Log(job.kind(), ctx.jobId);
        ctx.settings = values;
        ctx.tempDir = temp;
        rr.result = job.run(ctx);
        if (audit) {
            reporter.finish();
            audit->finish(reporter.snapshot(), rr.result.ok() && rr.result->verification != Verification::Failed);
            audit->watch(nullptr);
        }
        QDir(temp).removeRecursively(); // what the queue does
        return rr;
    }

    QList<QJsonObject> invocations()
    {
        QList<QJsonObject> out;
        for (const QByteArray& line : readAll(m_fakeLog).split('\n'))
            if (!line.trimmed().isEmpty())
                out << QJsonDocument::fromJson(line).object();
        return out;
    }

    QStringList filesIn(const QString& d)
    {
        QStringList out;
        QDirIterator it(d, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext())
            out << QDir(d).relativeFilePath(it.next());
        out.sort();
        return out;
    }

    bool logged(const QString& needle)
    {
        std::lock_guard lock(m_logMutex);
        return std::any_of(m_logLines.begin(), m_logLines.end(), [&](const QString& l) { return l.contains(needle); });
    }

    FpkgBuildJob buildJob(const QString& source, const QString& output, const QJsonObject& extra = {})
    {
        QJsonObject p = extra;
        p.insert(QStringLiteral("source"), source);
        if (!output.isEmpty())
            p.insert(QStringLiteral("output"), output);
        return FpkgBuildJob(requestFrom<BuildRequest>(p));
    }

    // The ASCII links of this process that still exist, in every folder the
    // engine may put them (the redirected temporary folder and %ProgramData%,
    // and the drive's root as the last resort).
    QStringList aliasLinksLeft() const
    {
        const QString mine = QStringLiteral("a%1-").arg(QCoreApplication::applicationPid(), 0, 16);
        QStringList left;
        for (const QString& base : {QDir::tempPath(),
                                    QDir(qEnvironmentVariable("ProgramData")).filePath(QStringLiteral("fw-fpkg")),
                                    QDir(m_root.path()).rootPath()}) {
            const QDir aliases(QDir(base).filePath(AsciiAliases::aliasFolderName()));
            for (const QString& n : aliases.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System | QDir::Hidden))
                if (n.startsWith(mine))
                    left << aliases.filePath(n);
        }
        return left;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        QVERIFY(confineEngineTo(m_root.path()));
        m_tools = dir(QStringLiteral("tools"));
        const QString exe = QDir(m_tools).filePath(QStringLiteral("toolchain/prospero-pub-cmd.exe"));
        QDir().mkpath(QDir(m_tools).filePath(QStringLiteral("toolchain/ext")));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), exe));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), QDir(m_tools).filePath(QStringLiteral("prospero-dds2png.exe"))));
        QVERIFY(put(m_tools, QStringLiteral("toolchain/libScePubTools.dll"), ""));
        m_fakeLog = m_root.filePath(QStringLiteral("fake.log"));
        setEnv("FAKE_PUBCMD_LOG", m_fakeLog);
        m_sink = std::make_shared<CallbackSink>([this](const LogRecord& r) {
            std::lock_guard lock(m_logMutex);
            m_logLines << r.message;
        });
        Logger::instance().addSink(m_sink);
    }

    void init()
    {
        QFile::remove(m_fakeLog);
        std::lock_guard lock(m_logMutex);
        m_logLines.clear();
    }

    void cleanupTestCase() { Logger::instance().removeSink(m_sink); }

    void fullBuild()
    {
        const QString game = dir(QStringLiteral("full/PPSA01234-app"));
        const QString out = m_root.filePath(QStringLiteral("full/out"));
        QVERIFY(makeSimpleDump(game));
        put(game, QStringLiteral("Thumbs.db"), "junk");
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        const JobOutcome& o = rr.result.value();
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        QCOMPARE(o.outputs, QStringList{pkg});
        QVERIFY(checkPackageHeader(pkg).ok);
        QCOMPARE(o.verification, Verification::Passed);
        QVERIFY(o.verificationDetail.contains(QStringLiteral("img_verify passed")));
        // Only the package and the logs are left; partials, the project and the metric are gone.
        QCOMPARE(filesIn(out), (QStringList{kStem + QStringLiteral("-build-logs/01-create-gp5.log"),
                                            kStem + QStringLiteral("-build-logs/02-img-create.log"),
                                            kStem + QStringLiteral(".pkg")}));
        const QByteArray log02 = readAll(QDir(out).filePath(kStem + QStringLiteral("-build-logs/02-img-create.log")));
        QVERIFY(log02.startsWith("command="));
        QVERIFY(log02.contains("\nexit_code=0\n"));
        QVERIFY(log02.contains("\nelapsed=00:00:"));
        const QByteArray log01 = readAll(QDir(out).filePath(kStem + QStringLiteral("-build-logs/01-create-gp5.log")));
        QVERIFY(log01.contains("excluded: sce_sys/param.sfo (generated by the SDK)"));
        QVERIFY(log01.contains("excluded: Thumbs.db (OS metadata file)"));
        QVERIFY(log01.contains("empty_dir: addcont0"));
        QVERIFY(log01.contains("size: estimated"));

        const auto inv = invocations();
        QCOMPARE(inv.size(), 2); // img_create, img_verify
        const QJsonArray argv = inv[0].value(QStringLiteral("argv")).toArray();
        QCOMPARE(argv.at(0).toString(), QStringLiteral("img_create"));
        QCOMPARE(argv.at(1).toString(), QStringLiteral("--oformat"));
        QCOMPARE(argv.at(2).toString(), QStringLiteral("nwonly"));
        QCOMPARE(argv.size(), 5); // tool default: no --compression_level
        QVERIFY(argv.at(4).toString().endsWith(kStem + QStringLiteral(".partial.pkg")));
        const QString temp = inv[0].value(QStringLiteral("TEMP")).toString();
        QCOMPARE(inv[0].value(QStringLiteral("TMP")).toString(), temp);
        // (A long temporary path is given to the tool in its 8.3 spelling.)
        const QString tempName = QFileInfo(QDir::fromNativeSeparators(temp)).fileName();
        QVERIFY2(tempName.startsWith(QStringLiteral("sdk-tmp-")) || tempName.startsWith(QStringLiteral("SDK-TM~"), Qt::CaseInsensitive),
                 qPrintable(temp));
        QVERIFY(!QFileInfo::exists(temp)); // removed after the run
        QCOMPARE(QDir::cleanPath(inv[0].value(QStringLiteral("cwd")).toString()),
                 QDir::cleanPath(QFileInfo(QDir(m_tools).filePath(QStringLiteral("toolchain"))).canonicalFilePath()));
        QCOMPARE(inv[1].value(QStringLiteral("argv")).toArray().at(0).toString(), QStringLiteral("img_verify"));
        QVERIFY(inv[1].value(QStringLiteral("argv")).toArray().contains(QStringLiteral("on")));

        // Progress: the pack phase reached the end of the bar; the pre-scan saw every game file.
        bool packed = false, prescanned = false;
        for (const auto& s : rr.snapshots) {
            if (s.phaseIndex == 4 && s.done == 1000)
                packed = true;
            if (s.phaseIndex == 3 && s.filesTotal == 5)
                prescanned = true;
        }
        QVERIFY(packed);
        QVERIFY(prescanned);
    }

    void projectContentsAndCompression()
    {
        const QString game = dir(QStringLiteral("proj/game"));
        const QString out = m_root.filePath(QStringLiteral("proj/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        auto rr = run(job, {{keys::kKeepIntermediate, true}, {keys::kCompressionLevel, QStringLiteral("9")},
                            {keys::kPostVerify, QStringLiteral("toolFormat")}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        const QString gp5 = QDir(out).filePath(kStem + QStringLiteral(".gp5"));
        auto project = readGp5(gp5);
        QVERIFY(project.ok());
        QCOMPARE(project->files.front().dst, QStringLiteral("sce_sys/playgo-scenario.json"));
        QCOMPARE(QDir::cleanPath(project->files.front().src), QDir::cleanPath(QDir(out).filePath(kStem + QStringLiteral(".playgo-scenario.json"))));
        QString paramSrc;
        int payloads = 0;
        for (const auto& f : project->files) {
            if (f.dst == u"sce_sys/param.json")
                paramSrc = f.src;
            if (f.noCompression) {
                ++payloads;
                QCOMPARE(QFileInfo(f.src).size(), kPayloadBytes);
            }
            QVERIFY(f.dst != u"sce_sys/param.sfo");
        }
        QCOMPARE(payloads, 3); // the game data in chunk 0, the en-US payload in chunk 1, fillers for chunks 2-3
        QVERIFY(paramSrc.contains(QStringLiteral(".gp5-assets")));
        QVERIFY(readAll(paramSrc).contains("\"applicationDrmType\": \"standard\""));
        QCOMPARE(project->emptyDirs, QStringList{QStringLiteral("addcont0")});
        QVERIFY(QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".playgo-scenario.json"))));
        const auto inv = invocations();
        QCOMPARE(inv.size(), 2);
        const QJsonArray argv = inv[0].value(QStringLiteral("argv")).toArray();
        QCOMPARE(argv.at(3).toString(), QStringLiteral("--compression_level"));
        QCOMPARE(argv.at(4).toString(), QStringLiteral("9"));
        QVERIFY(inv[1].value(QStringLiteral("argv")).toArray().contains(QStringLiteral("off"))); // format only
        // Header only: no img_verify at all.
        QFile::remove(m_fakeLog);
        auto again = run(job, {{keys::kPostVerify, QStringLiteral("headerOnly")}, {keys::kOutputConflict, QStringLiteral("overwrite")}});
        QVERIFY(again.result.ok());
        QCOMPARE(invocations().size(), 1);
        QVERIFY(again.result->verificationDetail.contains(QStringLiteral("Header")));
    }

    void toolFailuresAreFailures_data()
    {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<int>("code");
        QTest::addColumn<QString>("needle");
        QTest::newRow("stock") << QByteArray("stock") << int(ErrorCode::VerificationFailed) << QStringLiteral("marker");
        QTest::newRow("error-exit-0") << QByteArray("error") << int(ErrorCode::ExternalToolFailed) << QStringLiteral("8-bit RGBA");
        QTest::newRow("crash") << QByteArray("crash") << int(ErrorCode::ExternalToolFailed) << QStringLiteral("exit code 3");
        QTest::newRow("nooutput") << QByteArray("nooutput") << int(ErrorCode::ExternalToolFailed) << QStringLiteral("wrote no package");
#ifdef Q_OS_WIN
        QTest::newRow("ntstatus") << QByteArray("ntstatus") << int(ErrorCode::DependencyMissing) << QStringLiteral("Visual C++");
        QTest::newRow("badimage") << QByteArray("badimage") << int(ErrorCode::DependencyMissing) << QStringLiteral("architecture");
#endif
    }

    void toolFailuresAreFailures()
    {
        QFETCH(QByteArray, mode);
        QFETCH(int, code);
        QFETCH(QString, needle);
        EnvVar env("FAKE_PUBCMD_MODE", mode);
        const QString game = dir(QStringLiteral("fail/game"));
        const QString out = m_root.filePath(QStringLiteral("fail/out-") + QString::fromLatin1(mode));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY(!rr.result.ok());
        QCOMPARE(int(rr.result.error().code), code);
        QVERIFY2(errorOf(rr.result).message.contains(needle), qPrintable(errorOf(rr.result).message));
        // No package, no partials; the project and the logs are kept for diagnosis.
        for (const QString& f : filesIn(out)) {
            QVERIFY2(!f.endsWith(QStringLiteral(".pkg")) && !f.contains(QStringLiteral(".partial")), qPrintable(f));
        }
        QVERIFY(QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".gp5"))));
        QVERIFY(QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral("-build-logs/02-img-create.log"))));
    }

    void barVariantsAndMissingKeystoneMessage()
    {
        const QString game = dir(QStringLiteral("bars/game"));
        QVERIFY(makeSimpleDump(game));
        for (const QByteArray& mode : {QByteArray("split"), QByteArray("cr"), QByteArray("nobar")}) {
            EnvVar env("FAKE_PUBCMD_MODE", mode);
            const QString out = m_root.filePath(QStringLiteral("bars/out-") + QString::fromLatin1(mode));
            auto job = buildJob(game, out);
            auto rr = run(job);
            QVERIFY2(rr.result.ok(), mode.constData());
            bool full = false, partWay = false;
            for (const auto& s : rr.snapshots) {
                full = full || (s.phaseIndex == 4 && s.done == 1000);
                partWay = partWay || (s.phaseIndex == 4 && s.done > 0 && s.done < 1000);
            }
            // Without a bar there is nothing to count: no steps are invented.
            if (mode == "nobar")
                QVERIFY2(!partWay, "bar steps were reported for a tool that printed no bar");
            else
                QVERIFY2(full, mode.constData());
        }
        // The tool's own keystone error is explained (a .gp5 project without a keystone entry
        // never reaches it, so drive the parser directly).
        QVERIFY(explainToolErrors({QStringLiteral("The keystone file is missing (sce_sys/keystone)")}).join(u' ').contains(QStringLiteral("96-byte")));
    }

    void verifyFailureKeepsPackage()
    {
        EnvVar env("FAKE_PUBCMD_VERIFY", "fail");
        const QString game = dir(QStringLiteral("vfail/game"));
        const QString out = m_root.filePath(QStringLiteral("vfail/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY(rr.result.ok());
        QCOMPARE(rr.result->verification, Verification::Inconclusive);
        QVERIFY(QFileInfo::exists(rr.result->outputs.first()));
        QVERIFY(std::any_of(rr.result->warnings.begin(), rr.result->warnings.end(),
                            [](const QString& w) { return w.contains(QStringLiteral("img_verify")); }));
    }

    // What img_verify says about a package built from a dump: the SDK version
    // messages are the usual ones when the toolkit wrote SDK version 0 (with a
    // warning about that), and real problems when the package carries a real
    // SDK version (fix15). The SDK line has no [Info] prefix.
    void verifyVerdictFollowsPackagedSdk()
    {
        EnvVar mode("FAKE_PUBCMD_VERIFY", "dump");
        const QString game = dir(QStringLiteral("vsdk/game"));
        QVERIFY(makeSimpleDump(game));
        const auto hasWarning = [](const JobOutcome& o, const QString& text) {
            return std::any_of(o.warnings.begin(), o.warnings.end(), [&](const QString& w) { return w.contains(text); });
        };
        {
            auto job = buildJob(game, m_root.filePath(QStringLiteral("vsdk/out0")));
            auto rr = run(job);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->verification, Verification::Passed);
            QVERIFY(rr.result->verificationDetail.contains(QStringLiteral("SDK version fields")));
            QVERIFY(hasWarning(*rr.result, QStringLiteral("SDK version 0")));
        }
        {
            EnvVar sdk("FAKE_PUBCMD_VERIFY_SDK", "6.00.00.00-00.00.00.0.0.");
            auto job = buildJob(game, m_root.filePath(QStringLiteral("vsdk/out6")));
            auto rr = run(job);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->verification, Verification::Inconclusive);
            QVERIFY(rr.result->verificationDetail.contains(QStringLiteral("SDK version must be")));
            QVERIFY(!hasWarning(*rr.result, QStringLiteral("SDK version 0")));
            QVERIFY(hasWarning(*rr.result, QStringLiteral("Required System Software version")));
        }
    }

    // A backported dump that kept its VRR flag: img_verify adds a rule for
    // store submissions ("Required System Software version < 05.00 (VRR flag
    // requirement)") to the usual messages. That is not a problem with the
    // package: the build is verified, says what the message means and warns
    // about nothing. A real problem beside it is still one.
    void verifyVrrFirmwareRuleIsExplained()
    {
        const QString game = dir(QStringLiteral("vvrr/game"));
        QVERIFY(makeSimpleDump(game));
        const auto hasWarning = [](const JobOutcome& o, const QString& text) {
            return std::any_of(o.warnings.begin(), o.warnings.end(), [&](const QString& w) { return w.contains(text); });
        };
        {
            EnvVar mode("FAKE_PUBCMD_VERIFY", "dumpvrr");
            auto job = buildJob(game, m_root.filePath(QStringLiteral("vvrr/out")));
            auto rr = run(job);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->verification, Verification::Passed);
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("found nothing beyond the 2 messages")),
                     qPrintable(rr.result->verificationDetail));
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("VRR")), qPrintable(rr.result->verificationDetail));
            QVERIFY2(!hasWarning(*rr.result, QStringLiteral("img_verify")), qPrintable(rr.result->warnings.join(QLatin1Char('|'))));
            QVERIFY2(!hasWarning(*rr.result, QStringLiteral("VRR")), qPrintable(rr.result->warnings.join(QLatin1Char('|'))));
            // The result says in plain words what the message means.
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("rule for store submissions")),
                     qPrintable(rr.result->verificationDetail));
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("firmware 5.00")), qPrintable(rr.result->verificationDetail));
        }
        {
            EnvVar mode("FAKE_PUBCMD_VERIFY", "dumpvrrbad");
            auto job = buildJob(game, m_root.filePath(QStringLiteral("vvrr/outbad")));
            auto rr = run(job);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->verification, Verification::Inconclusive);
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("pic1.png")), qPrintable(rr.result->verificationDetail));
            QVERIFY2(!rr.result->verificationDetail.contains(QStringLiteral("problem: Required System Software version < 05.00")),
                     qPrintable(rr.result->verificationDetail));
            QVERIFY(hasWarning(*rr.result, QStringLiteral("pic1.png")));
            QVERIFY2(!hasWarning(*rr.result, QStringLiteral("VRR flag requirement")), qPrintable(rr.result->warnings.join(QLatin1Char('|'))));
        }
    }

    // "Overwrite" deletes the old package only after img_verify passed; when it
    // does not, the old one is back under its name and the new one is kept.
    void overwriteKeepsTheOldPackageUntilVerified()
    {
        const QString game = dir(QStringLiteral("overwrite/game"));
        const QString out = m_root.filePath(QStringLiteral("overwrite/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        const QVariantMap overwrite{{keys::kOutputConflict, QStringLiteral("overwrite")}};
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        const QString kept = QDir(out).filePath(kStem + QStringLiteral(" (1).pkg"));
        const auto asideLeft = [&] {
            const QStringList files = filesIn(out);
            return std::any_of(files.begin(), files.end(), [](const QString& f) { return f.contains(QStringLiteral(".fw-replaced")); });
        };
        put(out, kStem + QStringLiteral(".pkg"), "previous good");
        {
            EnvVar env("FAKE_PUBCMD_VERIFY", "fail");
            auto rr = run(job, overwrite);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->verification, Verification::Inconclusive);
            QCOMPARE(readAll(pkg), QByteArray("previous good"));
            QCOMPARE(rr.result->outputs, QStringList{kept});
            QVERIFY(checkPackageHeader(kept).ok);
            QVERIFY(!asideLeft());
            QVERIFY(std::any_of(rr.result->warnings.begin(), rr.result->warnings.end(),
                                [](const QString& w) { return w.contains(QStringLiteral("was put back")); }));
        }
        auto rr = run(job, overwrite);
        QVERIFY(rr.result.ok());
        QCOMPARE(rr.result->verification, Verification::Passed);
        QCOMPARE(rr.result->outputs, QStringList{pkg});
        QVERIFY(checkPackageHeader(pkg).ok);
        QVERIFY(!asideLeft());
        QVERIFY(std::any_of(rr.result->warnings.begin(), rr.result->warnings.end(),
                            [](const QString& w) { return w.contains(QStringLiteral("was replaced")); }));
    }

    // GitHub #97: Cancel while img_verify checks the finished package keeps
    // it: the job does not fail, and it says the package is not verified.
    // Under "Overwrite" the new package has not passed the check the old one
    // waits for, so the old one gets its name back and the new one is kept as
    // "name (1).pkg". A problem img_verify reported before the cancel still
    // counts. No SHA-256 is computed after the cancel.
    void cancelDuringImgVerifyKeepsThePackage_data()
    {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<int>("verdict");
        QTest::newRow("nothing reported yet") << QByteArray("slow") << int(Verification::Skipped);
        QTest::newRow("a problem reported first") << QByteArray("slowfail") << int(Verification::Inconclusive);
    }
    void cancelDuringImgVerifyKeepsThePackage()
    {
        QFETCH(QByteArray, mode);
        QFETCH(int, verdict);
        const QString game = dir(QStringLiteral("vcancel/game"));
        const QString out = dir(QStringLiteral("vcancel/out"));
        QVERIFY(makeSimpleDump(game));
        put(out, kStem + QStringLiteral(".pkg"), "previous good");
        const QString started = m_root.filePath(QStringLiteral("vcancel/verify.started"));
        QFile::remove(started);
        EnvVar slow("FAKE_PUBCMD_VERIFY", mode);
        EnvVar marker("FAKE_PUBCMD_VERIFY_STARTED", started.toUtf8());
        auto job = buildJob(game, out);
        CancellationSource cancel;
        std::atomic<bool> finished{false};
        std::thread canceller([&] {
            while (!finished && !QFileInfo::exists(started))
                QThread::msleep(25);
            QThread::msleep(300); // the line printed before the marker has been read
            cancel.cancel(QStringLiteral("test"));
        });
        QElapsedTimer timer;
        timer.start();
        auto rr = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}, {keys::kComputeSha256, true}}, cancel.token());
        finished = true;
        canceller.join();
        QVERIFY2(QFileInfo::exists(started), "img_verify never ran");
        QVERIFY2(timer.elapsed() < 9000, "img_verify was not stopped"); // it idles for 10 s
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(int(rr.result->verification), verdict);
        if (verdict == int(Verification::Skipped)) {
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("cancelled")), qPrintable(rr.result->verificationDetail));
            QVERIFY(rr.result->details.value(QStringLiteral("verificationCancelled")).toBool());
        } else {
            QVERIFY2(rr.result->verificationDetail.contains(QStringLiteral("Integrity check failed")),
                     qPrintable(rr.result->verificationDetail));
        }
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        const QString kept = QDir(out).filePath(kStem + QStringLiteral(" (1).pkg"));
        QCOMPARE(readAll(pkg), QByteArray("previous good"));
        QCOMPARE(rr.result->outputs, QStringList{kept});
        QVERIFY(checkPackageHeader(kept).ok); // the new package
        QVERIFY(std::any_of(rr.result->warnings.begin(), rr.result->warnings.end(),
                            [](const QString& w) { return w.contains(QStringLiteral("was put back")); }));
        QVERIFY(!rr.result->details.contains(QStringLiteral("sha256")));
        for (const QString& f : filesIn(out))
            QVERIFY2(!f.contains(QStringLiteral(".fw-replaced")) && !f.contains(QStringLiteral(".partial")), qPrintable(f));
    }

    // A cancel while the placed package is hashed leaves out the hash only:
    // the package is finished and checked (an old one it replaced is gone), so
    // the job ends with its outcome, and the project files are cleaned up as
    // after any finished build.
    void cancelDuringSha256KeepsTheOutcome()
    {
        const QString game = dir(QStringLiteral("shacancel/game"));
        const QString out = dir(QStringLiteral("shacancel/out"));
        QVERIFY(makeSimpleDump(game));
        put(out, kStem + QStringLiteral(".pkg"), "previous good");
        auto job = buildJob(game, out);
        CancellationSource cancel;
        bool cancelled = false;
        auto rr = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}, {keys::kComputeSha256, true}, {keys::kKeepIntermediate, false}},
                      cancel.token(), QString(), nullptr, [&](const ProgressSnapshot& s) {
                          if (s.phase == QLatin1String("Computing SHA-256") && !cancelled) {
                              cancelled = true;
                              cancel.cancel(QStringLiteral("test"));
                          }
                      });
        QVERIFY(cancelled);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(rr.result->verification, Verification::Passed);
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        QCOMPARE(rr.result->outputs, QStringList{pkg});
        QVERIFY(checkPackageHeader(pkg).ok);
        QVERIFY(!rr.result->details.contains(QStringLiteral("sha256")));
        QVERIFY(rr.result->summary.contains(kStem));
        QVERIFY(logged(QStringLiteral("The SHA-256 was not computed because the job was cancelled.")));
        QVERIFY2(!QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".gp5"))), "the project was not cleaned up");
    }

    // A "<stem>.partial.pkg" already in the output folder may be a finished
    // package an earlier build had to keep there: the next build leaves it
    // alone and packs under another name.
    void anEarlierPartialPackageIsLeftAlone()
    {
        const QString game = dir(QStringLiteral("oldpartial/game"));
        const QString out = dir(QStringLiteral("oldpartial/out"));
        QVERIFY(makeSimpleDump(game));
        const QString earlier = QDir(out).filePath(kStem + QStringLiteral(".partial.pkg"));
        QVERIFY(put(out, QFileInfo(earlier).fileName(), "kept by an earlier build"));
        QVERIFY(put(out, kStem + QStringLiteral(".partial-2.pkg.naps_metric.json"), "{}"));
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        QCOMPARE(rr.result->outputs, QStringList{pkg});
        QVERIFY(checkPackageHeader(pkg).ok);
        QCOMPARE(readAll(earlier), QByteArray("kept by an earlier build"));
        QCOMPARE(readAll(QDir(out).filePath(kStem + QStringLiteral(".partial-2.pkg.naps_metric.json"))), QByteArray("{}"));
        QVERIFY(!QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".partial-3.pkg"))));
        QVERIFY(logged(QStringLiteral("is left as it is")));
        const QStringList argv = argvOf(invocations().value(0));
        QVERIFY2(argv.value(argv.size() - 1).endsWith(kStem + QStringLiteral(".partial-3.pkg")), qPrintable(argv.join(u' ')));
    }

    // With only the header checked, img_verify does not read the SDK version
    // back: a toolkit known by its files to be an older SDK Fix release (they
    // write SDK version 0) gets the same warning.
    void headerOnlyBuildWarnsAboutAnOlderToolkit()
    {
        const QString game = dir(QStringLiteral("sdk0/game"));
        QVERIFY(makeSimpleDump(game));
        const QString bin = QDir(m_tools).filePath(QStringLiteral("toolchain"));
        for (const QString& e : sdkFixExtFiles())
            QVERIFY(put(bin, QStringLiteral("ext/") + e, "helper"));
        const auto warnsSdkZero = [](const JobOutcome& o) {
            return std::any_of(o.warnings.begin(), o.warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("SDK version 0")); });
        };
        const QVariantMap headerOnly{{keys::kPostVerify, QStringLiteral("headerOnly")}};
        {
            auto job = buildJob(game, m_root.filePath(QStringLiteral("sdk0/out-unknown")));
            auto rr = run(job, headerOnly);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QVERIFY(!warnsSdkZero(*rr.result)); // not a release this app knows: nothing said
        }
        const auto sha256 = [](const QString& path) {
            return QString::fromLatin1(QCryptographicHash::hash(readAll(path), QCryptographicHash::Sha256).toHex()).toUpper();
        };
        auto& table = const_cast<QList<SdkFixRelease>&>(sdkFixReleases());
        table.append(SdkFixRelease{QStringLiteral("older stand-in"), sha256(QDir(bin).filePath(QStringLiteral("prospero-pub-cmd.exe"))),
                                   sha256(QDir(bin).filePath(QStringLiteral("libScePubTools.dll"))), false});
        const auto restore = qScopeGuard([&] { table.removeLast(); });
        auto job = buildJob(game, m_root.filePath(QStringLiteral("sdk0/out-older")));
        auto rr = run(job, headerOnly);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QVERIFY(warnsSdkZero(*rr.result));
        table.last().recommended = true;
        QVariantMap again = headerOnly;
        again.insert(keys::kOutputConflict, QStringLiteral("overwrite"));
        auto fine = run(job, again);
        QVERIFY2(fine.result.ok(), qPrintable(fine.result.ok() ? QString() : fine.result.error().toLogString()));
        QVERIFY(!warnsSdkZero(*fine.result));
    }

    // An "Overwrite" cut short after the old package was set aside (a power
    // cut) left it as "<name>.fw-replaced" with nothing under its name: the
    // next build of that package gives it its name back first.
    void aPackageLeftSetAsideIsPutBackFirst()
    {
        const QString game = dir(QStringLiteral("aside/game"));
        const QString out = m_root.filePath(QStringLiteral("aside/out"));
        QVERIFY(makeSimpleDump(game));
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        const QString aside = pkg + QStringLiteral(".fw-replaced");
        auto job = buildJob(game, out);
        const auto warned = [](const JobOutcome& o, const QString& text) {
            return std::any_of(o.warnings.begin(), o.warnings.end(), [&](const QString& w) { return w.contains(text); });
        };
        {
            // "Overwrite" and img_verify does not pass: the old package is back
            // under its name, the new one is kept beside it.
            put(out, kStem + QStringLiteral(".pkg.fw-replaced"), "previous good");
            EnvVar fail("FAKE_PUBCMD_VERIFY", "fail");
            auto rr = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->verification, Verification::Inconclusive);
            QCOMPARE(readAll(pkg), QByteArray("previous good"));
            QVERIFY(!QFileInfo::exists(aside));
            QCOMPARE(rr.result->outputs, QStringList{QDir(out).filePath(kStem + QStringLiteral(" (1).pkg"))});
            QVERIFY(warned(*rr.result, QStringLiteral("was put back")));
        }
        {
            // "Fail": the old package has its name again, so the new one does not
            // take it, and the build is refused before anything is packed.
            QVERIFY(QDir(out).removeRecursively());
            put(out, kStem + QStringLiteral(".pkg.fw-replaced"), "previous good");
            const auto packs = [&] {
                const QList<QJsonObject> runs = invocations();
                return std::count_if(runs.begin(), runs.end(),
                                     [](const QJsonObject& o) { return argvOf(o).value(0) == QStringLiteral("img_create"); });
            };
            const auto packsBefore = packs();
            auto rr = run(job, {{keys::kOutputConflict, QStringLiteral("fail")}});
            QCOMPARE(errorOf(rr.result).code, ErrorCode::AlreadyExists);
            QVERIFY2(errorOf(rr.result).message.contains(QStringLiteral("already exists in the output folder")),
                     qPrintable(errorOf(rr.result).message));
            QVERIFY2(errorOf(rr.result).detail.contains(QStringLiteral("was put back")), qPrintable(errorOf(rr.result).detail));
            QCOMPARE(packs(), packsBefore);
            QCOMPARE(readAll(pkg), QByteArray("previous good"));
            QVERIFY(!QFileInfo::exists(aside));
            QCOMPARE(filesIn(out), QStringList{kStem + QStringLiteral(".pkg")});
        }
        {
            // A ".fw-replaced" next to a package that is there is not touched.
            QVERIFY(QDir(out).removeRecursively());
            put(out, kStem + QStringLiteral(".pkg"), "current");
            put(out, kStem + QStringLiteral(".pkg.fw-replaced"), "older");
            auto rr = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QVERIFY(checkPackageHeader(pkg).ok);
            QCOMPARE(readAll(aside), QByteArray("older"));
            QVERIFY(!warned(*rr.result, QStringLiteral("was put back")));
        }
    }

    // The required integrity pass of the backport flow fails on an [Error]
    // line even when the tool exits with 0.
    void publisherVerifyFailsOnErrorLines()
    {
        const QString d = dir(QStringLiteral("pubverify"));
        put(d, QStringLiteral("base.pkg"), fullPackageBytes());
        const SettingsValues values = m_env.values(baseSettings());
        const FpkgSettings s = FpkgSettings::from(values);
        const PubToolchain tc = locatePubTools(s.pubToolsPath);
        QVERIFY(tc.ok());
        ProgressReporter reporter([](const ProgressSnapshot&) {}, 0);
        JobContext ctx;
        ctx.jobId = QStringLiteral("Jverify");
        ctx.progress = &reporter;
        ctx.log = Log(QStringLiteral("fpkg.backport"), ctx.jobId);
        ctx.settings = values;
        ctx.tempDir = dir(QStringLiteral("pubverify/temp"));
        const QString pkg = QDir(d).filePath(QStringLiteral("base.pkg"));
        auto good = verifyPublisherPackage(pkg, tc, s, ctx);
        QVERIFY2(good.ok(), qPrintable(good.ok() ? QString() : good.error().toLogString()));
        QVERIFY(good->integrityPassed && good->formatPassed);
        EnvVar soft("FAKE_PUBCMD_VERIFY", "softfail");
        auto bad = verifyPublisherPackage(pkg, tc, s, ctx);
        QVERIFY(!bad.ok());
        QCOMPARE(errorOf(bad).code, ErrorCode::VerificationFailed);
    }

    // A build that fails before it wrote anything does not leave its new,
    // empty output folder next to the game.
    void failedBuildLeavesNoEmptyOutputFolder()
    {
        const QString game = dir(QStringLiteral("emptyout/game"));
        const QString out = m_root.filePath(QStringLiteral("emptyout/out"));
        QVERIFY(makeSimpleDump(game));
        QFile::remove(QDir(game).filePath(QStringLiteral("sce_sys/keystone")));
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY(!rr.result.ok());
        QCOMPARE(errorOf(rr.result).code, ErrorCode::CorruptData);
        QVERIFY(!QFileInfo::exists(out));
        // A folder that was there before stays, empty or not.
        QDir().mkpath(out);
        QVERIFY(!run(job).result.ok());
        QVERIFY(QFileInfo(out).isDir());
    }

    // The queue must not run another job on the files these jobs read or write.
    void busyPathsCoverBaseAndOutput()
    {
        const QString d = dir(QStringLiteral("busy"));
        const auto abs = [&](const char* rel) { return QDir::cleanPath(QDir(d).filePath(QString::fromLatin1(rel))); };
        QDir().mkpath(abs("patch"));
        auto update = buildJob(abs("patch"), QString(),
                               {{QStringLiteral("basePackage"), abs("base.pkg")}, {QStringLiteral("baseFolder"), abs("base-game")}});
        const QStringList busy = update.busyPaths();
        for (const char* rel : {"patch", "patch-pkg", "base.pkg", "base-game"})
            QVERIFY2(busy.contains(abs(rel)), rel);
        AddonRequest ar;
        ar.payloadFolder = abs("addon");
        ar.output = abs("addon-out");
        ar.entitlementKey = kKey;
        const QStringList addonBusy = FpkgAddonJob(ar).busyPaths();
        QVERIFY(addonBusy.contains(abs("addon")));
        QVERIFY(addonBusy.contains(abs("addon-out")));
    }

    void outputConflictPolicies()
    {
        const QString game = dir(QStringLiteral("conflict/game"));
        const QString out = m_root.filePath(QStringLiteral("conflict/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        QVERIFY(run(job).result.ok());
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        put(out, kStem + QStringLiteral(".pkg"), "previous");
        auto keep = run(job);
        QVERIFY(keep.result.ok());
        QCOMPARE(readAll(QDir(out).filePath(kStem + QStringLiteral(" (1).pkg"))), QByteArray("previous"));
        QVERIFY(checkPackageHeader(pkg).ok);
        QVERIFY(std::any_of(keep.result->warnings.begin(), keep.result->warnings.end(),
                            [](const QString& w) { return w.contains(QStringLiteral("(1).pkg")); }));

        put(out, kStem + QStringLiteral(".pkg"), "replace me");
        auto over = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
        QVERIFY(over.result.ok());
        QVERIFY(checkPackageHeader(pkg).ok);
        QVERIFY(!QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(" (2).pkg"))));

        put(out, kStem + QStringLiteral(".pkg"), "keep me");
        QFile::remove(m_fakeLog);
        auto stop = run(job, {{keys::kOutputConflict, QStringLiteral("fail")}});
        QCOMPARE(errorOf(stop.result).code, ErrorCode::AlreadyExists);
        QCOMPARE(readAll(pkg), QByteArray("keep me"));
        QVERIFY(invocations().isEmpty()); // refused before packing
    }

    // The update is built against the package given as its base: the stand-in
    // writes the base's content digest into the update, as the real tool does.
    void updateCarriesTheDigestOfItsBase()
    {
        const QString game = dir(QStringLiteral("digest/PPSA01234-app"));
        const QString baseOut = m_root.filePath(QStringLiteral("digest/base-out"));
        QVERIFY(makeSimpleDump(game));
        auto baseJob = buildJob(game, baseOut);
        auto built = run(baseJob);
        QVERIFY2(built.result.ok(), qPrintable(built.result.ok() ? QString() : built.result.error().toLogString()));
        const QString basePkg = built.result->outputs.value(0);
        const QByteArray digest = readAll(basePkg).mid(0x30, 32);
        QVERIFY(digest.size() == 32 && digest != QByteArray(32, '\0'));

        const QString update = dir(QStringLiteral("digest/patch"));
        QVERIFY(put(update, QStringLiteral("sce_sys/param.json"),
                    QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.001.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8()));
        QVERIFY(put(update, QStringLiteral("Data/A.pak"), QByteArray(10, 'u')));
        QFile::remove(m_fakeLog);
        auto job = buildJob(update, m_root.filePath(QStringLiteral("digest/out")),
                            QJsonObject{{QStringLiteral("basePackage"), basePkg}, {QStringLiteral("baseFolder"), game}});
        auto rr = run(job);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(rr.result->outputs.size(), 2);
        const QByteArray delta = readAll(rr.result->outputs[0]);
        QVERIFY(delta.startsWith(QByteArray("\x7F" "LIH", 4)));
        QVERIFY(delta.contains(digest));
        const auto inv = invocations();
        QVERIFY(!inv.isEmpty());
        const QStringList argv = argvOf(inv.first());
        const qsizetype at = argv.indexOf(QStringLiteral("--ref_pkg_path"));
        QVERIFY(at > 0 && at + 1 < argv.size());
        QCOMPARE(QDir::cleanPath(QDir::fromNativeSeparators(argv.at(at + 1))), QDir::cleanPath(basePkg));

        // A base the tool did not build: its own message is explained to the user.
        EnvVar mode("FAKE_PUBCMD_MODE", "nonaps");
        auto refused = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
        QCOMPARE(errorOf(refused.result).code, ErrorCode::ExternalToolFailed);
        QVERIFY2(errorOf(refused.result).message.contains(QStringLiteral("not built by the Publishing Tools")),
                 qPrintable(errorOf(refused.result).message));
    }

    // The finished package cannot always take its name (on Windows the old one
    // may be open in another program). It is then kept under a free numbered
    // name, or as its .partial.pkg, and the error says where: it is never
    // deleted. An update and its .remastered.pkg move together, so the old
    // pair is never left half replaced.
    void placementFailureKeepsNewPackages()
    {
        // With every "name (n).pkg" taken, "Keep both" cannot move the existing
        // file aside: a failure every platform can reproduce.
        const auto takeNumberedNames = [](const QString& finalPath) {
            const QFileInfo fi(finalPath);
            for (int n = 1; n < 10000; ++n) {
                QFile f(fi.dir().filePath(numberedName(fi.fileName(), n)));
                if (!f.open(QIODevice::WriteOnly))
                    return false;
            }
            return true;
        };

        // A full package: the existing one stays, the new one is kept as its partial file.
        const QString game = dir(QStringLiteral("place/game"));
        const QString out = dir(QStringLiteral("place/out"));
        QVERIFY(makeSimpleDump(game));
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        QVERIFY(put(out, QFileInfo(pkg).fileName(), "previous"));
        QVERIFY(takeNumberedNames(pkg));
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY(!rr.result.ok());
        QCOMPARE(errorOf(rr.result).code, ErrorCode::AlreadyExists);
        const QString keptPkg = QDir(out).filePath(kStem + QStringLiteral(".partial.pkg"));
        QVERIFY2(errorOf(rr.result).message.contains(QDir::toNativeSeparators(keptPkg)),
                 qPrintable(errorOf(rr.result).toLogString()));
        QVERIFY(checkPackageHeader(keptPkg).ok);
        QCOMPARE(readAll(pkg), QByteArray("previous"));
        QVERIFY(logged(QStringLiteral("The finished package was kept as")));

        // An update: the old UPDATE_ package could be moved aside, the old
        // .remastered.pkg could not. Neither is replaced; the new update is
        // kept under the first free number, its .remastered.pkg as a partial.
        const QString base = dir(QStringLiteral("place/base-game"));
        QVERIFY(makeSimpleDump(base));
        QVERIFY(put(m_root.filePath(QStringLiteral("place/base")), QStringLiteral("base.pkg"), fullPackageBytes()));
        const QString update = dir(QStringLiteral("place/patch"));
        put(update, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.001.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8());
        put(update, QStringLiteral("Data/A.pak"), QByteArray(10, 'u'));
        const QString out2 = dir(QStringLiteral("place/out-update"));
        const QString stem = kCid + QStringLiteral("-A0101-V0101");
        const QString updPkg = QDir(out2).filePath(QStringLiteral("UPDATE_") + stem + QStringLiteral(".pkg"));
        const QString fullPkg = QDir(out2).filePath(stem + QStringLiteral(".remastered.pkg"));
        QVERIFY(put(out2, QFileInfo(updPkg).fileName(), "old update"));
        QVERIFY(put(out2, QFileInfo(fullPkg).fileName(), "old full"));
        QVERIFY(takeNumberedNames(fullPkg));
        auto ujob = buildJob(update, out2,
                             QJsonObject{{QStringLiteral("basePackage"), m_root.filePath(QStringLiteral("place/base/base.pkg"))},
                                         {QStringLiteral("baseFolder"), base}});
        auto ur = run(ujob);
        QVERIFY(!ur.result.ok());
        const QString msg = ur.result.error().message;
        QCOMPARE(readAll(updPkg), QByteArray("old update"));
        QCOMPARE(readAll(fullPkg), QByteArray("old full"));
        const QString keptUpd = QDir(out2).filePath(QStringLiteral("UPDATE_") + stem + QStringLiteral(" (1).pkg"));
        const QString keptFull = QDir(out2).filePath(stem + QStringLiteral(".partial.pkg.remastered.pkg"));
        QVERIFY2(msg.contains(QDir::toNativeSeparators(keptUpd)), qPrintable(msg));
        QVERIFY2(msg.contains(QDir::toNativeSeparators(keptFull)), qPrintable(msg));
        QVERIFY(QFileInfo(keptUpd).size() > 0);
        QVERIFY(!checkPackageHeader(keptUpd).hasFih); // the delta
        QVERIFY(checkPackageHeader(keptFull).ok);
        QVERIFY(!QFileInfo::exists(QDir(out2).filePath(stem + QStringLiteral(".partial.pkg"))));
    }

    void cancelKillsTreeAndCleansUp()
    {
        EnvVar mode("FAKE_PUBCMD_MODE", "slow");
        const QString pidFile = m_root.filePath(QStringLiteral("child.pid"));
        const QString ticks = m_root.filePath(QStringLiteral("cancel.ticks"));
        QFile::remove(pidFile);
        QFile::remove(ticks);
        EnvVar child("FAKE_PUBCMD_CHILD_PIDFILE", pidFile.toUtf8());
        EnvVar tick("FAKE_PUBCMD_TICKFILE", ticks.toUtf8());
        const QString game = dir(QStringLiteral("cancel/game"));
        const QString out = m_root.filePath(QStringLiteral("cancel/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        CancellationSource cancel;
        std::thread canceller([&] {
            for (int i = 0; i < 200 && !QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".partial.pkg"))); ++i)
                QThread::msleep(50);
            QThread::msleep(300);
            cancel.cancel(QStringLiteral("test"));
        });
        auto rr = run(job, {}, cancel.token());
        canceller.join();
        QVERIFY(!rr.result.ok());
        QVERIFY(errorOf(rr.result).isCancelled());
        // The tool counts its bar steps into the tick file: it was stopped before the last one.
        const qint64 steps = QFileInfo(ticks).size();
        QVERIFY2(steps > 10 && steps < kBarSteps, qPrintable(QStringLiteral("img_create was not stopped (%1 steps)").arg(steps)));
        for (const QString& f : filesIn(out))
            QVERIFY2(!f.contains(QStringLiteral(".partial")) && !f.endsWith(QStringLiteral(".part")) && !f.endsWith(QStringLiteral(".pkg")),
                     qPrintable(f));
        QVERIFY(readAll(QDir(out).filePath(kStem + QStringLiteral("-build-logs/02-img-create.log"))).contains("exit_code=cancelled"));
        QVERIFY(QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".gp5"))));
        bool ok = false;
        const qint64 pid = readAll(pidFile).trimmed().toLongLong(&ok);
        QVERIFY2(ok, "the stand-in did not start its child");
        bool gone = false;
        for (int i = 0; i < 100 && !gone; ++i) {
            gone = !processAlive(pid);
            if (!gone)
                QThread::msleep(50);
        }
        QVERIFY2(gone, "the child of the tool survived the cancel");
    }

    void cpuLimitAppliedAndLive()
    {
        if (QThread::idealThreadCount() < 3)
            QSKIP("needs at least 3 logical processors");
        std::mutex m;
        QList<int> calls;
        setCpuLimitApplier([&](qint64 pid, int cores) {
            {
                std::lock_guard lock(m);
                calls << cores;
            }
            return setProcessCpuLimit(pid, cores);
        });
        EnvVar delay("FAKE_PUBCMD_DELAY_MS", "60");
        const QString game = dir(QStringLiteral("cpu/game"));
        const QString out = m_root.filePath(QStringLiteral("cpu/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        const QString id = QStringLiteral("Jcpu");
        std::thread changer([&] {
            for (int i = 0; i < 200 && !QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(".partial.pkg"))); ++i)
                QThread::msleep(25);
            setLiveCpuLimit(id, 2);
        });
        auto rr = run(job, {{general::keys::kWorkerThreads, 1}}, {}, id);
        changer.join();
        setCpuLimitApplier({});
        QVERIFY(rr.result.ok());
        {
            std::lock_guard lock(m);
            QVERIFY2(calls.size() >= 2, qPrintable(QStringLiteral("%1 calls").arg(calls.size())));
            QCOMPARE(calls.first(), 1);
            QCOMPARE(calls.last(), 2);
        }
        QVERIFY(!liveCpuLimit(id)); // cleared when the job ends
        QVERIFY(!invocations().isEmpty());
        const QJsonArray samples = invocations().first().value(QStringLiteral("cpuSamples")).toArray();
        QVERIFY(samples.size() >= 3);
#ifdef Q_OS_MACOS
        // macOS cannot bind a process to cores: the limit is asked for (the
        // calls above) and reported as not applied, and the tool keeps every core.
        QVERIFY(!setProcessCpuLimit(qint64(QCoreApplication::applicationPid()), 1));
#else
        QVERIFY(std::any_of(samples.begin(), samples.end(), [](const QJsonValue& v) { return v.toInt() == 1; }));
        QCOMPARE(samples.last().toInt(), 2);
#endif
    }

    // Performance mode, the core limit, a live limit and the private TEMP
    // apply to every publisher run of a job, not only to img_create.
    void limitsApplyToEveryPublisherRun()
    {
        if (QThread::idealThreadCount() < 3)
            QSKIP("needs at least 3 logical processors");
        const QString game = dir(QStringLiteral("limits/game"));
        const QString out = m_root.filePath(QStringLiteral("limits/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        const QVariantMap low{{general::keys::kWorkerThreads, 1},
                              {general::keys::kPerformanceMode, QStringLiteral("lowImpact")}};
        const QString ownTemp = QDir::toNativeSeparators(qEnvironmentVariable("TEMP"));
        const auto checkRun = [&](const QJsonObject& r, const QString& command, int cpus) {
            QCOMPARE(r.value(QStringLiteral("argv")).toArray().first().toString(), command);
#ifdef Q_OS_MACOS
            Q_UNUSED(cpus); // macOS cannot bind a process to cores
#else
            QCOMPARE(r.value(QStringLiteral("cpus")).toInt(), cpus);
#endif
#ifndef Q_OS_WIN
            QCOMPARE(r.value(QStringLiteral("priority")).toInt(), 19); // nice 19: the idle of Linux and macOS
#endif
#ifdef Q_OS_WIN
            QCOMPARE(r.value(QStringLiteral("priority")).toInt(), 0x40); // idle
            const QString temp = r.value(QStringLiteral("TEMP")).toString();
            QVERIFY(!temp.isEmpty());
            QCOMPARE(r.value(QStringLiteral("TMP")).toString(), temp);
            QVERIFY2(temp.compare(ownTemp, Qt::CaseInsensitive) != 0, qPrintable(temp));
#endif
        };

        QVERIFY(run(job, low).result.ok());
        QList<QJsonObject> runs = invocations();
        QCOMPARE(runs.size(), 2);
        checkRun(runs[0], QStringLiteral("img_create"), 1);
        checkRun(runs[1], QStringLiteral("img_verify"), 1);
        QCOMPARE(runs[1].value(QStringLiteral("TEMP")), runs[0].value(QStringLiteral("TEMP")));

        // A live limit set for the job reaches its later runs too, and is forgotten when the job ends.
        QFile::remove(m_fakeLog);
        const QString id = QStringLiteral("Jlive");
        setLiveCpuLimit(id, 2);
        QVERIFY(run(job, low, {}, id).result.ok());
        runs = invocations();
        QCOMPARE(runs.size(), 2);
        checkRun(runs[0], QStringLiteral("img_create"), 2);
        checkRun(runs[1], QStringLiteral("img_verify"), 2);
        QVERIFY(!liveCpuLimit(id));

        // The verify and extract jobs.
        QFile::remove(m_fakeLog);
        VerifyRequest vr;
        vr.package = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        FpkgVerifyJob verify(vr);
        QVERIFY(run(verify, low).result.ok());
        ExtractRequest er;
        er.package = vr.package;
        er.destination = m_root.filePath(QStringLiteral("limits/extracted"));
        FpkgExtractJob extract(er);
        QVERIFY(run(extract, low).result.ok());
        runs = invocations();
        QCOMPARE(runs.size(), 2);
        checkRun(runs[0], QStringLiteral("img_verify"), 1);
        checkRun(runs[1], QStringLiteral("img_extract"), 1);
    }

    // Pause suspends the tool and the processes it started: nothing moves until Resume.
    void pauseSuspendsTheToolTree()
    {
        EnvVar delay("FAKE_PUBCMD_DELAY_MS", "60");
        const QString ticks = m_root.filePath(QStringLiteral("pause.ticks"));
        const QString pidFile = m_root.filePath(QStringLiteral("pause-child.pid"));
        const QString childTicks = pidFile + QStringLiteral(".ticks");
        for (const QString& f : {ticks, pidFile, childTicks})
            QFile::remove(f);
        EnvVar tick("FAKE_PUBCMD_TICKFILE", ticks.toUtf8());
        EnvVar child("FAKE_PUBCMD_CHILD_PIDFILE", pidFile.toUtf8());
        const QString game = dir(QStringLiteral("pause/game"));
        const QString out = m_root.filePath(QStringLiteral("pause/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        CancellationSource source;
        qint64 before = -1, after = -1, childBefore = -1, childAfter = -1;
        std::thread pauser([&] {
            for (int i = 0; i < 400 && QFileInfo(ticks).size() < 5; ++i)
                QThread::msleep(25);
            source.pause();
            // The tool is suspended within 250 ms on an idle machine; wait
            // until neither counter has moved for half a second (a tool that
            // is never suspended runs to its last step, which fails below).
            qint64 seen = -1, childSeen = -1;
            for (int i = 0; i < 40; ++i) {
                QThread::msleep(500);
                const qint64 now = QFileInfo(ticks).size(), childNow = QFileInfo(childTicks).size();
                const bool still = now == seen && childNow == childSeen;
                seen = now;
                childSeen = childNow;
                if (still)
                    break;
            }
            before = QFileInfo(ticks).size();
            childBefore = QFileInfo(childTicks).size();
            QThread::msleep(1000);
            after = QFileInfo(ticks).size();
            childAfter = QFileInfo(childTicks).size();
            source.resume();
        });
        auto rr = run(job, {}, source.token());
        pauser.join();
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QVERIFY(before >= 5);
        QVERIFY2(before < kBarSteps, "the tool finished before it was paused");
        QCOMPARE(after, before);
#ifdef Q_OS_WIN
        QVERIFY2(childBefore > 0, "the stand-in did not start its child");
        QCOMPARE(childAfter, childBefore);
#endif
        QVERIFY(logged(QStringLiteral("Paused prospero-pub-cmd.exe.")));
        QVERIFY(logged(QStringLiteral("Resumed prospero-pub-cmd.exe.")));
        QVERIFY(checkPackageHeader(rr.result->outputs.value(0)).ok);
    }

    // Between the tool runs a paused job waits at the next phase boundary.
    void pausedJobWaitsBeforeTheNextPhase()
    {
        const QString game = dir(QStringLiteral("pausewait/game"));
        const QString out = m_root.filePath(QStringLiteral("pausewait/out"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        CancellationSource source;
        source.pause();
        bool ranWhilePaused = true;
        std::thread resumer([&] {
            QThread::msleep(700);
            ranWhilePaused = !invocations().isEmpty();
            source.resume();
        });
        auto rr = run(job, {}, source.token());
        resumer.join();
        QVERIFY(rr.result.ok());
        QVERIFY2(!ranWhilePaused, "img_create started while the job was paused");
    }

    // The bar of a build runs once to the end of the work: the pre-scan is
    // counted file by file, the SHA-256 of an update and its .remastered.pkg is
    // one stage (entered once per file, the second file found it full), no
    // stage is entered and left at once, and a stage the build skips (img_verify
    // off, no SHA-256) takes no share, so the bar does not stop short of the end.
    void progressRunsOnceThroughTheStages()
    {
        const QString base = dir(QStringLiteral("prog/base-game"));
        QVERIFY(makeSimpleDump(base));
        const QString basePkg = m_root.filePath(QStringLiteral("prog/base/base.pkg"));
        QVERIFY(put(m_root.filePath(QStringLiteral("prog/base")), QStringLiteral("base.pkg"), fullPackageBytes()));
        const QString update = dir(QStringLiteral("prog/patch"));
        put(update, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.001.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8());
        put(update, QStringLiteral("Data/A.pak"), QByteArray(10, 'u'));
        const QJsonObject p{{QStringLiteral("basePackage"), basePkg}, {QStringLiteral("baseFolder"), base}};

        struct Case {
            const char* what;
            QVariantMap settings;
        };
        const Case cases[] = {
            {"img_verify and SHA-256", {{keys::kComputeSha256, true}}},
            {"header check only", {{keys::kPostVerify, QStringLiteral("headerOnly")}}},
        };
        int n = 0;
        for (const Case& c : cases) {
            auto job = buildJob(update, m_root.filePath(QStringLiteral("prog/out%1").arg(++n)), p);
            fwtest::ProgressAudit audit;
            auto rr = run(job, c.settings, {}, {}, &audit);
            QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
            QCOMPARE(rr.result->outputs.size(), 2);
            QVERIFY2(audit.problems().isEmpty(), qPrintable(QLatin1String(c.what) + QStringLiteral(": ") + audit.problems().join(u'\n')));
            const auto seen = audit.seen();
            QCOMPARE(seen.back().phaseNames, buildPhases());
            QVERIFY(!buildPhases().contains(QStringLiteral("Finishing")));
            // (The header check is a stage without a size, the audit's end check leaves it out.)
            QVERIFY2(seen.back().overallFraction >= 0.97, qPrintable(QString::number(seen.back().overallFraction)));
            bool prescanCounted = false;
            QSet<qint64> hashTotals;
            for (const ProgressSnapshot& s : seen) {
                prescanCounted = prescanCounted || (s.phaseIndex == 3 && s.total > 0 && s.done == s.total && s.filesDone == s.total);
                if (s.phaseIndex == 7)
                    hashTotals.insert(s.total);
            }
            QVERIFY2(prescanCounted, c.what);
            if (c.settings.contains(keys::kComputeSha256)) {
                const qint64 both = QFileInfo(rr.result->outputs[0]).size() + QFileInfo(rr.result->outputs[1]).size();
                QCOMPARE(hashTotals, QSet<qint64>{both});
            } else {
                QVERIFY(hashTotals.isEmpty());
            }
        }
    }

    void updateBuildWithBaseFolder()
    {
        const QString base = dir(QStringLiteral("upd/base-game"));
        QVERIFY(makeSimpleDump(base));
        put(base, QStringLiteral("Data/base_only.pak"), QByteArray(300, 'B'));
        const QString basePkg = m_root.filePath(QStringLiteral("upd/base/base.pkg"));
        QVERIFY(put(m_root.filePath(QStringLiteral("upd/base")), QStringLiteral("base.pkg"), fullPackageBytes()));
        const QString update = dir(QStringLiteral("upd/patch"));
        put(update, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.001.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8());
        put(update, QStringLiteral("Data/A.pak"), QByteArray(10, 'u'));
        const QString out = m_root.filePath(QStringLiteral("upd/out"));
        const QString stem = kCid + QStringLiteral("-A0101-V0101");
        QJsonObject p{{QStringLiteral("basePackage"), basePkg}, {QStringLiteral("baseFolder"), base}};
        auto job = buildJob(update, out, p);
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(rr.result->outputs, (QStringList{QDir(out).filePath(QStringLiteral("UPDATE_") + stem + QStringLiteral(".pkg")),
                                                  QDir(out).filePath(stem + QStringLiteral(".remastered.pkg"))}));
        QVERIFY(!checkPackageHeader(rr.result->outputs[0]).hasFih); // the delta
        QVERIFY(checkPackageHeader(rr.result->outputs[1]).ok);
        QVERIFY(!invocations().isEmpty());
        const QJsonArray argv = invocations().first().value(QStringLiteral("argv")).toArray();
        QVERIFY(argv.contains(QStringLiteral("--ref_pkg_path")));
        // The project merges both trees: update data wins, missing files come from the base.
        auto project = readGp5(QDir(out).filePath(stem + QStringLiteral(".gp5")));
        QVERIFY(project.ok());
        QHash<QString, QString> src;
        for (const auto& f : project->files)
            src.insert(f.dst, QDir::cleanPath(f.src));
        QCOMPARE(src.value(QStringLiteral("Data/A.pak")), QDir::cleanPath(QDir(update).filePath(QStringLiteral("Data/A.pak"))));
        QCOMPARE(src.value(QStringLiteral("Data/base_only.pak")), QDir::cleanPath(QDir(base).filePath(QStringLiteral("Data/base_only.pak"))));
        QCOMPARE(src.value(QStringLiteral("eboot.bin")), QDir::cleanPath(QDir(base).filePath(QStringLiteral("eboot.bin"))));
        QVERIFY(src.contains(QStringLiteral("sce_sys/keystone")));
        // Updates keep their size class.
        QVERIFY(!readAll(src.value(QStringLiteral("sce_sys/param.json"))).contains("attributePub"));

        // Output selection.
        auto overwritten = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
        QVERIFY(overwritten.result.ok());
        QJsonObject pu = p;
        pu.insert(QStringLiteral("updateOutput"), QStringLiteral("update"));
        auto jobU = buildJob(update, m_root.filePath(QStringLiteral("upd/out-u")), pu);
        auto ru = run(jobU);
        QVERIFY(ru.result.ok());
        QCOMPARE(filesIn(m_root.filePath(QStringLiteral("upd/out-u"))).filter(QStringLiteral(".pkg")),
                 QStringList{QStringLiteral("UPDATE_") + stem + QStringLiteral(".pkg")});
        pu.insert(QStringLiteral("updateOutput"), QStringLiteral("full"));
        auto jobF = buildJob(update, m_root.filePath(QStringLiteral("upd/out-f")), pu);
        auto rf = run(jobF);
        QVERIFY(rf.result.ok());
        QCOMPARE(filesIn(m_root.filePath(QStringLiteral("upd/out-f"))).filter(QStringLiteral(".pkg")),
                 QStringList{stem + QStringLiteral(".remastered.pkg")});

        // Version not higher, other Content ID, nothing to update, bad base packages.
        put(update, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8());
        auto lower = run(job);
        QCOMPARE(errorOf(lower.result).code, ErrorCode::InvalidArgument);
        QVERIFY(errorOf(lower.result).message.contains(QStringLiteral("01.001.000"))); // suggested version
        put(update, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"UP0000-PPSA01234_00-OTHERGAME0000000\",\"contentVersion\":\"01.001.000\",\"applicationCategoryType\":0}").toUtf8());
        QCOMPARE(errorOf(run(job).result).code, ErrorCode::InvalidArgument);
        const QString empty = dir(QStringLiteral("upd/empty"));
        auto nothing = buildJob(empty, m_root.filePath(QStringLiteral("upd/out-n")), p);
        auto rn = run(nothing);
        QCOMPARE(errorOf(rn.result).code, ErrorCode::InvalidArgument);
        QVERIFY(errorOf(rn.result).message.contains(QStringLiteral("nothing")));
        put(m_root.filePath(QStringLiteral("upd/base")), QStringLiteral("x.remastered.pkg"), fullPackageBytes());
        QJsonObject pr{{QStringLiteral("basePackage"), m_root.filePath(QStringLiteral("upd/base/x.remastered.pkg"))}};
        auto remastered = buildJob(update, out, pr);
        QCOMPARE(errorOf(run(remastered).result).code, ErrorCode::InvalidArgument);
        put(m_root.filePath(QStringLiteral("upd/base")), QStringLiteral("delta.pkg"), QByteArray(5000, 'D'));
        QJsonObject pd{{QStringLiteral("basePackage"), m_root.filePath(QStringLiteral("upd/base/delta.pkg"))},
                       {QStringLiteral("baseFolder"), base}};
        auto delta = buildJob(update, out, pd);
        QVERIFY(errorOf(run(delta).result).message.contains(QStringLiteral("not a full PS5 package")));
    }

    void updateExtractsBaseOrUsesExactSource()
    {
        EnvVar param("FAKE_PUBCMD_EXTRACT_PARAM",
                     QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8());
        const QString basePkg = m_root.filePath(QStringLiteral("updx/base.pkg"));
        put(m_root.filePath(QStringLiteral("updx")), QStringLiteral("base.pkg"), fullPackageBytes());
        const QString update = dir(QStringLiteral("updx/patch"));
        put(update, QStringLiteral("Data/shared.pak"), QByteArray(10, 'u'));
        const QString out = m_root.filePath(QStringLiteral("updx/out"));
        QJsonObject p{{QStringLiteral("basePackage"), basePkg}, {QStringLiteral("contentVersion"), QStringLiteral("01.002.000")}};
        auto job = buildJob(update, out, p);
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        const auto inv = invocations();
        QVERIFY(!inv.isEmpty());
        // The base package itself is what the tool is asked to extract, with the settings' passcode.
        const QStringList extractArgs = argvOf(inv.first());
        QCOMPARE(extractArgs.size(), 6);
        QCOMPARE(extractArgs.mid(0, 5), (QStringList{QStringLiteral("img_extract"), QStringLiteral("--passcode"), kDefaultPasscode,
                                                     QStringLiteral("--no_progress_bar"), QDir::toNativeSeparators(basePkg)}));
        const QString stem = kCid + QStringLiteral("-A0102-V0102");
        const QByteArray gp5 = readAll(QDir(out).filePath(stem + QStringLiteral(".gp5")));
        QVERIFY(gp5.contains("dst_path=\"Data/base_only.pak\""));
        QVERIFY(gp5.contains("patch-base"));
        QVERIFY(!gp5.contains("patch-base/playgo-chunks") && !gp5.contains("patch-base\\playgo-chunks"));
        QVERIFY(gp5.contains("dst_path=\"sce_sys/param.json\""));
        // No temporary folder is set: the base was extracted next to the output, in a work
        // folder that is gone when the build ends.
        const QString extractedTo = extractArgs.last();
        QVERIFY2(extractedTo.contains(QStringLiteral(".fw-stage-")), qPrintable(extractedTo));
        QVERIFY(QDir(out).entryList({QStringLiteral(".fw-stage-*")}, QDir::AllEntries | QDir::Hidden).isEmpty());
        QVERIFY(readAll(QDir(out).filePath(stem + QStringLiteral("-build-logs/01-create-gp5.log"))).contains("temporary paths"));

        // Exact source: no extraction, the base is not checked (warning).
        QFile::remove(m_fakeLog);
        put(update, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.003.000\",\"applicationCategoryType\":0}").arg(kCid).toUtf8());
        put(update, QStringLiteral("sce_sys/keystone"), QByteArray(96, 'K'));
        QJsonObject pe{{QStringLiteral("basePackage"), basePkg}, {QStringLiteral("exactSource"), true}};
        auto exact = buildJob(update, out, pe);
        auto re = run(exact);
        QVERIFY2(re.result.ok(), qPrintable(re.result.ok() ? QString() : re.result.error().toLogString()));
        QVERIFY(!invocations().isEmpty());
        for (const auto& i : invocations())
            QVERIFY(i.value(QStringLiteral("argv")).toArray().at(0).toString() != u"img_extract");
        QVERIFY(std::any_of(re.result->warnings.begin(), re.result->warnings.end(),
                            [](const QString& w) { return w.contains(QStringLiteral("not checked")); }));
    }

    void addonBuild()
    {
        const QString addon = dir(QStringLiteral("addon/addcont0"));
        put(addon, QStringLiteral("sce_sys/param.json"),
            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\"}").arg(kAddonCid).toUtf8());
        put(addon, QStringLiteral("data.bin"), QByteArray(300, 'd'));
        const QString out = m_root.filePath(QStringLiteral("addon/out"));
        auto make = [&](const QString& key, const QString& volume, const QString& folder) {
            return FpkgAddonJob(requestFrom<AddonRequest>({{QStringLiteral("payloadFolder"), folder},
                                                           {QStringLiteral("output"), out},
                                                           {QStringLiteral("entitlementKey"), key},
                                                           {QStringLiteral("volumeType"), volume}}));
        };
        auto job = make(kKey, QStringLiteral("prospero_ac"), addon);
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(QFileInfo(rr.result->outputs.first()).fileName(), kAddonCid + QStringLiteral("-A0100-V0100.pkg"));
        QVERIFY(checkPackageHeader(rr.result->outputs.first()).ok);
        auto project = readGp5(QDir(out).filePath(kAddonCid + QStringLiteral("-A0100-V0100.gp5")));
        QVERIFY(project.ok());
        QCOMPARE(project->volumeType, QStringLiteral("prospero_ac"));
        QCOMPARE(project->entitlementKey, kKey.toLower());
        QVERIFY(!project->hasChunkInfo);
        // "Keep both": the first package is moved aside under the next free name.
        QVERIFY(run(job, {}).result.ok());
        QVERIFY(checkPackageHeader(QDir(out).filePath(kAddonCid + QStringLiteral("-A0100-V0100.pkg"))).ok);
        QVERIFY(checkPackageHeader(QDir(out).filePath(kAddonCid + QStringLiteral("-A0100-V0100 (1).pkg"))).ok);
        auto al = make(kKey, QStringLiteral("prospero_al"), addon);
        QCOMPARE(errorOf(run(al).result).code, ErrorCode::Unsupported);
        auto badKey = make(QStringLiteral("xyz"), QStringLiteral("prospero_ac"), addon);
        QCOMPARE(errorOf(run(badKey).result).code, ErrorCode::InvalidArgument);
        const QString noParam = dir(QStringLiteral("addon/addcont1"));
        put(noParam, QStringLiteral("data.bin"), "x");
        auto np = make(kKey, QStringLiteral("prospero_ac"), noParam);
        QVERIFY(errorOf(run(np).result).message.contains(QStringLiteral("param.json")));
        // dlc_emu.ini candidates for the add-on dialog.
        const QString gameDir = m_root.filePath(QStringLiteral("addon"));
        put(gameDir, QStringLiteral("dlc_emu.ini"),
            QStringLiteral("[PSAC]\ncontent_id=%1\nmount_point=/app0/addcont0\nentitlement_key=%2\n[PSAL]\ncontent_id=%3\n"
                           "[PSAC]\ncontent_id=UP0000-PPSA01234_00-DLCPACK000000009\nmount_point=/app0/addcont9\n")
                .arg(kAddonCid, kKey, QStringLiteral("UP0000-PPSA01234_00-DLCPACK000000002")).toUtf8());
        const auto cands = addonsFromDlcEmu(gameDir);
        QCOMPARE(int(cands.size()), 3);
        QVERIFY(cands[0].supported);
        QCOMPARE(cands[0].entitlementKey, kKey);
        QVERIFY(!cands[1].supported && cands[1].reason.contains(QStringLiteral("installer")));
        QVERIFY(!cands[2].supported);
    }

    // The Verify job judges img_verify's messages as a build does: the ones
    // every package built from a dump gets (and the VRR rule for store
    // submissions) are no failure, anything else is, and the result names
    // that problem, not the first fake-signed executables.
    void verifyJobSortsImgVerifyMessages()
    {
        const QString game = dir(QStringLiteral("vjs/game"));
        const QString out = m_root.filePath(QStringLiteral("vjs/out"));
        QVERIFY(makeSimpleDump(game));
        auto build = buildJob(game, out);
        QVERIFY(run(build).result.ok());
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        FpkgVerifyJob verify(requestFrom<VerifyRequest>({{QStringLiteral("package"), pkg}}));
        const auto hasWarning = [](const JobOutcome& o, const QString& text) {
            return std::any_of(o.warnings.begin(), o.warnings.end(), [&](const QString& w) { return w.contains(text); });
        };
        {
            // SDK version 0 in the package: the three usual messages, and the warning a build gives.
            EnvVar mode("FAKE_PUBCMD_VERIFY", "dump");
            auto v = run(verify);
            QVERIFY(v.result.ok());
            QCOMPARE(v.result->verification, Verification::Passed);
            QVERIFY2(v.result->verificationDetail.contains(QStringLiteral("found nothing beyond the 3 messages")),
                     qPrintable(v.result->verificationDetail));
            QVERIFY(v.result->summary.endsWith(QStringLiteral(" verified")));
            QVERIFY(hasWarning(*v.result, QStringLiteral("SDK version 0")));
        }
        {
            // A real SDK version: the two SDK messages are the problem, and the detail says so.
            EnvVar mode("FAKE_PUBCMD_VERIFY", "dump");
            EnvVar sdk("FAKE_PUBCMD_VERIFY_SDK", "6.00.00.00-00.00.00.0.0.");
            auto v = run(verify);
            QVERIFY(v.result.ok());
            QCOMPARE(v.result->verification, Verification::Failed);
            QVERIFY2(v.result->verificationDetail.contains(QStringLiteral("SDK version must be")), qPrintable(v.result->verificationDetail));
            QVERIFY2(!v.result->verificationDetail.contains(QStringLiteral("Format of the SELF file")),
                     qPrintable(v.result->verificationDetail));
            QVERIFY2(v.result->verificationDetail.contains(QStringLiteral("It also reported the 1 message")),
                     qPrintable(v.result->verificationDetail));
            QVERIFY(!hasWarning(*v.result, QStringLiteral("SDK version 0")));
        }
        {
            EnvVar mode("FAKE_PUBCMD_VERIFY", "dumpvrr");
            auto v = run(verify);
            QVERIFY(v.result.ok());
            QCOMPARE(v.result->verification, Verification::Passed);
            QVERIFY2(v.result->verificationDetail.contains(QStringLiteral("rule for store submissions")),
                     qPrintable(v.result->verificationDetail));
            QVERIFY(v.result->warnings.isEmpty());
        }
        {
            EnvVar mode("FAKE_PUBCMD_VERIFY", "dumpvrrbad");
            auto v = run(verify);
            QVERIFY(v.result.ok());
            QCOMPARE(v.result->verification, Verification::Failed);
            QVERIFY2(v.result->verificationDetail.contains(QStringLiteral("pic1.png")), qPrintable(v.result->verificationDetail));
            QVERIFY2(!v.result->verificationDetail.contains(QStringLiteral("eboot.bin")), qPrintable(v.result->verificationDetail));
            QVERIFY(v.result->summary.endsWith(QStringLiteral(" failed verification")));
        }
        {
            EnvVar mode("FAKE_PUBCMD_VERIFY", "softfail");
            auto v = run(verify);
            QVERIFY(v.result.ok());
            QCOMPARE(v.result->verification, Verification::Failed);
            QVERIFY2(v.result->verificationDetail.contains(QStringLiteral("Integrity check failed")),
                     qPrintable(v.result->verificationDetail));
        }
    }

    void verifyAndExtractJobs()
    {
        const QString game = dir(QStringLiteral("vx/game"));
        const QString out = m_root.filePath(QStringLiteral("vx/out"));
        QVERIFY(makeSimpleDump(game));
        auto build = buildJob(game, out);
        QVERIFY(run(build).result.ok());
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));

        FpkgVerifyJob verify(requestFrom<VerifyRequest>({{QStringLiteral("package"), pkg}}));
        QFile::remove(m_fakeLog);
        auto v = run(verify);
        QVERIFY(v.result.ok());
        QCOMPARE(v.result->verification, Verification::Passed);
        {
            const auto inv = invocations();
            QCOMPARE(inv.size(), 1);
            QCOMPARE(argvOf(inv[0]), (QStringList{QStringLiteral("img_verify"), QStringLiteral("--passcode"), kDefaultPasscode,
                                                  QStringLiteral("--format_check"), QStringLiteral("on"),
                                                  QStringLiteral("--integrity_check"), QStringLiteral("on"),
                                                  QStringLiteral("--no_progress_bar"), QDir::toNativeSeparators(pkg)}));
        }
        // The package was built with the settings' passcode: another one does not open it.
        const QString otherPasscode = QStringLiteral("0123456789abcdef0123456789abcdef");
        {
            FpkgVerifyJob wrong(requestFrom<VerifyRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("passcode"), otherPasscode}}));
            auto vw = run(wrong);
            QVERIFY(vw.result.ok());
            QCOMPARE(vw.result->verification, Verification::Failed);
        }
        {
            EnvVar fail("FAKE_PUBCMD_VERIFY", "fail");
            auto vf = run(verify);
            QVERIFY(vf.result.ok());
            QCOMPARE(vf.result->verification, Verification::Failed); // the queue reports it as failed
        }
        // An update delta is verified through its .remastered.pkg.
        put(out, QStringLiteral("UPDATE_X-A0100-V0100.pkg"), QByteArray(5000, 'D'));
        put(out, QStringLiteral("X-A0100-V0100.remastered.pkg"), fullPackageBytes());
        FpkgVerifyJob verifyDelta(requestFrom<VerifyRequest>({{QStringLiteral("package"), QDir(out).filePath(QStringLiteral("UPDATE_X-A0100-V0100.pkg"))}}));
        auto vd = run(verifyDelta);
        QVERIFY(vd.result.ok());
        QCOMPARE(vd.result->verification, Verification::Passed);
        QVERIFY(vd.result->outputs.first().endsWith(QStringLiteral(".remastered.pkg")));

        const QString dest = m_root.filePath(QStringLiteral("vx/extracted"));
        FpkgExtractJob extract(requestFrom<ExtractRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("destination"), dest}}));
        QFile::remove(m_fakeLog);
        auto x = run(extract);
        QVERIFY(x.result.ok());
        {
            const auto inv = invocations();
            QCOMPARE(inv.size(), 1);
            // Into "<destination>.part", which takes the destination's name once the tool has finished.
            QCOMPARE(argvOf(inv[0]), (QStringList{QStringLiteral("img_extract"), QStringLiteral("--passcode"), kDefaultPasscode,
                                                  QStringLiteral("--no_progress_bar"), QDir::toNativeSeparators(pkg),
                                                  QDir::toNativeSeparators(dest + QStringLiteral(".part"))}));
        }
        QCOMPARE(x.result->outputs, QStringList{dest});
        QVERIFY(QFileInfo::exists(QDir(dest).filePath(QStringLiteral("eboot.bin"))));
        QVERIFY(!QFileInfo::exists(dest + QStringLiteral(".part")));
        QVERIFY(!QFileInfo::exists(dest + QStringLiteral(".part.extracting")));
        // The tool was given this package: its own param.json came out.
        QVERIFY(readAll(QDir(dest).filePath(QStringLiteral("sce_sys/param.json"))).contains(kCid.toUtf8()));
        QVERIFY(x.result->summary.contains(QStringLiteral("files")));
        QCOMPARE(errorOf(run(extract).result).code, ErrorCode::AlreadyExists); // never into a non-empty folder
        {
            // A wrong passcode: the tool refuses, and the folder made for it is removed.
            const QString destW = m_root.filePath(QStringLiteral("vx/extracted-wrong"));
            FpkgExtractJob xw(requestFrom<ExtractRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("destination"), destW},
                                                           {QStringLiteral("passcode"), otherPasscode}}));
            QCOMPARE(errorOf(run(xw).result).code, ErrorCode::ExternalToolFailed);
            QVERIFY(!QFileInfo::exists(destW));
        }
        {
            // The tool fails after it wrote its first file.
            EnvVar fail("FAKE_PUBCMD_EXTRACT", "fail");
            const QString dest2 = m_root.filePath(QStringLiteral("vx/extracted2"));
            FpkgExtractJob x2(requestFrom<ExtractRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("destination"), dest2}}));
            QCOMPARE(errorOf(run(x2).result).code, ErrorCode::ExternalToolFailed);
            QVERIFY(!QFileInfo::exists(dest2)); // never made: the half extraction went to its .part, removed again
            QVERIFY(!QFileInfo::exists(dest2 + QStringLiteral(".part")));
            QVERIFY(!QFileInfo::exists(dest2 + QStringLiteral(".part.extracting")));
        }
        {
            EnvVar slow("FAKE_PUBCMD_EXTRACT", "slow");
            const QString dest3 = dir(QStringLiteral("vx/extracted3")); // exists and is empty
            FpkgExtractJob x3(requestFrom<ExtractRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("destination"), dest3}}));
            CancellationSource cancel;
            // Cancel once the tool has written its files (it then idles for 10 s).
            // Meanwhile the destination holds none of them, and a file the user
            // puts there is not the job's.
            std::atomic<bool> sawOutput{false}, finished{false}, halfUnderTheName{false};
            std::thread t([&] {
                const QString last = dest3 + QStringLiteral(".part/playgo-chunks/001.bin");
                while (!sawOutput && !finished) {
                    if (QFileInfo::exists(last))
                        sawOutput = true;
                    else
                        QThread::msleep(25);
                }
                halfUnderTheName = !QDir(dest3).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
                put(dest3, QStringLiteral("mine.txt"), "the user's");
                cancel.cancel();
            });
            auto r3 = run(x3, {}, cancel.token());
            finished = true;
            t.join();
            QVERIFY2(sawOutput, "the tool had written nothing when the job ended");
            QVERIFY(!halfUnderTheName);
            QVERIFY(errorOf(r3.result).isCancelled());
            QCOMPARE(filesIn(dest3), QStringList{QStringLiteral("mine.txt")});
            QVERIFY(!QFileInfo::exists(dest3 + QStringLiteral(".part"))); // partial output removed
            QVERIFY(!QFileInfo::exists(dest3 + QStringLiteral(".part.extracting")));
        }
        {
            // What a crash leaves: "<destination>.part" with the job's marker is
            // this app's and is replaced; one without it is not touched.
            const QString dest4 = m_root.filePath(QStringLiteral("vx/extracted4"));
            QVERIFY(put(dest4 + QStringLiteral(".part"), QStringLiteral("half.bin"), "an earlier run"));
            QVERIFY(put(QFileInfo(dest4).absolutePath(), QStringLiteral("extracted4.part.extracting"), ""));
            FpkgExtractJob x4(requestFrom<ExtractRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("destination"), dest4}}));
            auto r4 = run(x4);
            QVERIFY2(r4.result.ok(), qPrintable(errorOf(r4.result).toLogString()));
            QVERIFY(!QFileInfo::exists(QDir(dest4).filePath(QStringLiteral("half.bin"))));
            QVERIFY(QFileInfo::exists(QDir(dest4).filePath(QStringLiteral("eboot.bin"))));
            const QString dest5 = m_root.filePath(QStringLiteral("vx/extracted5"));
            QVERIFY(put(dest5 + QStringLiteral(".part"), QStringLiteral("theirs.txt"), "theirs"));
            FpkgExtractJob x5(requestFrom<ExtractRequest>({{QStringLiteral("package"), pkg}, {QStringLiteral("destination"), dest5}}));
            QCOMPARE(errorOf(run(x5).result).code, ErrorCode::AlreadyExists);
            QCOMPARE(readAll(dest5 + QStringLiteral(".part/theirs.txt")), QByteArray("theirs"));
            QVERIFY(!QFileInfo::exists(dest5));
        }
    }

    void nonAsciiFoldersGoThroughLinks()
    {
        if (!isAsciiPath(m_root.path()))
            QSKIP("The temporary folder itself has a non-ASCII path: the links would be made outside it.");
        const QString game = dir(QStringLiteral("Yōtei ゲーム"));
        const QString out = m_root.filePath(QStringLiteral("Ausgabe é"));
        QVERIFY(makeSimpleDump(game));
        auto job = buildJob(game, out);
        auto rr = run(job);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(QFileInfo(rr.result->outputs.first()).absolutePath(), QFileInfo(out).absoluteFilePath());
        QVERIFY(checkPackageHeader(rr.result->outputs.first()).ok);
        QCOMPARE(invocations().size(), 2);
        for (const auto& inv : invocations()) {
            for (const auto& a : inv.value(QStringLiteral("argv")).toArray())
                QVERIFY2(isAsciiPath(a.toString()), qPrintable(a.toString()));
            QVERIFY(isAsciiPath(inv.value(QStringLiteral("TEMP")).toString()));
        }
        // The links were made in the folder for them under this test's temporary folder ...
        const QString linkFolder = QDir::toNativeSeparators(QDir(QDir::tempPath()).filePath(AsciiAliases::aliasFolderName()));
        QVERIFY(QFileInfo(linkFolder).isDir());
        QVERIFY2(logged(QStringLiteral("Using the ASCII link ") + linkFolder), qPrintable(linkFolder));
        // ... and every one was removed; the real folders are untouched.
        QCOMPARE(aliasLinksLeft(), QStringList());
        QVERIFY(QFileInfo::exists(QDir(game).filePath(QStringLiteral("eboot.bin"))));
        // A name inside the game that the tools reject stops the build before packing.
        put(game, QStringLiteral("Data/café.pak"), "x");
        QFile::remove(m_fakeLog);
        auto bad = run(job);
        QCOMPARE(errorOf(bad.result).code, ErrorCode::Unsupported);
        QVERIFY(errorOf(bad.result).message.contains(QStringLiteral("non-ASCII")));
        QVERIFY(invocations().isEmpty());
    }

    void gp5ProjectSource()
    {
        const QString game = dir(QStringLiteral("gp5src/game"));
        QVERIFY(makeSimpleDump(game));
        Gp5Project g;
        g.passcode = kDefaultPasscode;
        g.contentId = kCid;
        g.chunkInfo = Gp5ChunkInfo{{{QStringLiteral("chunk_count"), QStringLiteral("1")}, {QStringLiteral("scenario_count"), QStringLiteral("1")}},
                                   {},
                                   {{{{QStringLiteral("id"), QStringLiteral("0")}, {QStringLiteral("label"), QStringLiteral("Chunk #0")}}}},
                                   {{QStringLiteral("default_id"), QStringLiteral("0")}},
                                   {{{{QStringLiteral("id"), QStringLiteral("0")}, {QStringLiteral("type"), QStringLiteral("playmode")},
                                      {QStringLiteral("initial_chunk_count"), QStringLiteral("1")}, {QStringLiteral("label"), QStringLiteral("S")}},
                                     QStringLiteral("0")}}};
        for (const char* rel : {"eboot.bin", "sce_sys/param.json", "sce_sys/keystone", "Data/A.pak"})
            g.files.push_back({QString::fromLatin1(rel), QString::fromLatin1(rel), std::nullopt, false});
        // Relative paths: the tool runs in the project's folder.
        const QString project = QDir(game).filePath(QStringLiteral("my.gp5"));
        QVERIFY(put(game, QStringLiteral("my.gp5"), writeGp5(g)));
        const QString out = m_root.filePath(QStringLiteral("gp5src/out"));
        auto job = buildJob(project, out);
        auto rr = run(job);
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(QFileInfo(rr.result->outputs.first()).fileName(), kStem + QStringLiteral(".pkg"));
        QVERIFY(QFileInfo::exists(project)); // the user's project is never removed
        QVERIFY(!invocations().isEmpty());
        QCOMPARE(QDir::cleanPath(invocations().first().value(QStringLiteral("cwd")).toString()), QDir::cleanPath(QFileInfo(game).canonicalFilePath()));
        // img_verify gets the project's own passcode, not the one from the settings.
        QFile::remove(m_fakeLog);
        g.passcode = QStringLiteral("0123456789abcdef0123456789abcdef");
        put(game, QStringLiteral("my.gp5"), writeGp5(g));
        QVERIFY(run(job).result.ok());
        {
            const auto inv = invocations();
            QCOMPARE(inv.size(), 2);
            const QJsonArray argv = inv[1].value(QStringLiteral("argv")).toArray();
            QCOMPARE(argv.at(0).toString(), QStringLiteral("img_verify"));
            QCOMPARE(argv.at(2).toString(), g.passcode);
        }
        g.passcode = kDefaultPasscode;
        put(game, QStringLiteral("my.gp5"), writeGp5(g));
        // "Stop with an error" refuses an existing package before packing, as for a folder.
        QFile::remove(m_fakeLog);
        QCOMPARE(errorOf(run(job, {{keys::kOutputConflict, QStringLiteral("fail")}}).result).code, ErrorCode::AlreadyExists);
        QVERIFY(invocations().isEmpty());
        // Missing files and non-ASCII source paths are refused before packing.
        g.files.push_back({QStringLiteral("Data/missing.pak"), QStringLiteral("Data/missing.pak"), std::nullopt, false});
        put(game, QStringLiteral("my.gp5"), writeGp5(g));
        QCOMPARE(errorOf(run(job).result).code, ErrorCode::NotFound);
        g.files.pop_back();
        put(game, QStringLiteral("Data/ü.pak"), "x");
        g.files.push_back({QStringLiteral("Data/u.pak"), QStringLiteral("Data/ü.pak"), std::nullopt, false});
        put(game, QStringLiteral("my.gp5"), writeGp5(g));
        QCOMPARE(errorOf(run(job).result).code, ErrorCode::Unsupported);
        // Version or title changes cannot apply to a user's project.
        auto changed = buildJob(project, out, {{QStringLiteral("contentVersion"), QStringLiteral("01.001.000")}});
        QCOMPARE(errorOf(run(changed).result).code, ErrorCode::InvalidArgument);
    }

    void imageSourceThroughStager()
    {
        const QString tree = dir(QStringLiteral("img/tree"));
        QVERIFY(makeSimpleDump(QDir(tree).filePath(QStringLiteral("PPSA01234-app"))));
        const QString image = m_root.filePath(QStringLiteral("img/game.exfat"));
        put(m_root.filePath(QStringLiteral("img")), QStringLiteral("game.exfat"), "not really an image");
        unregisterSourceStagers();
        auto job = buildJob(image, m_root.filePath(QStringLiteral("img/out")));
        QCOMPARE(errorOf(run(job).result).code, ErrorCode::Unsupported);
        auto stager = std::make_shared<FolderStager>(tree);
        registerSourceStager(stager);
        auto rr = run(job);
        unregisterSourceStagers();
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        QCOMPARE(stager->calls, 1);
        QCOMPARE(QFileInfo(rr.result->outputs.first()).fileName(), kStem + QStringLiteral(".pkg"));
        QCOMPARE(QDir::cleanPath(QFileInfo(rr.result->outputs.first()).absolutePath()), QDir::cleanPath(m_root.filePath(QStringLiteral("img/out"))));
    }

    void imagesAndSelfRepairsInTheProject()
    {
        const QString game = dir(QStringLiteral("rep/game"));
        QVERIFY(makeSimpleDump(game));
        put(game, QStringLiteral("sce_sys/pic2.dds"), "DDS ");
        put(game, QStringLiteral("eboot.bin"), QByteArray("\x4F\x15\x3D\x1D", 4) + QByteArray(100, '\0'));
        const QString out = m_root.filePath(QStringLiteral("rep/out"));
        auto job = buildJob(game, out);
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        auto project = readGp5(QDir(out).filePath(kStem + QStringLiteral(".gp5")));
        QVERIFY(project.ok());
        QCOMPARE(project->files[1].dst, QStringLiteral("sce_sys/pic2.png")); // right after the scenario sidecar
        QCOMPARE(readPngInfo(project->files[1].src).colorType, 6);
        QString ebootSrc;
        for (const auto& f : project->files)
            if (f.dst == u"eboot.bin")
                ebootSrc = f.src;
        QVERIFY(ebootSrc.contains(QStringLiteral("normalized-self")));
        QCOMPARE(readAll(ebootSrc).left(4), QByteArray("\x54\x14\xF5\xEE", 4));
        QCOMPARE(readAll(QDir(game).filePath(QStringLiteral("eboot.bin"))).left(4), QByteArray("\x4F\x15\x3D\x1D", 4));

        EnvVar wrong("FAKE_DDS2PNG_MODE", "wrong");
        auto bad = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
        QCOMPARE(errorOf(bad.result).code, ErrorCode::ExternalToolFailed);
        QVERIFY(errorOf(bad.result).message.contains(QStringLiteral("pic2.png")));
    }

    void sameContentIdNeverOverlaps()
    {
        EnvVar delay("FAKE_PUBCMD_DELAY_MS", "15");
        const QString game = dir(QStringLiteral("same/game"));
        const QString out = m_root.filePath(QStringLiteral("same/out"));
        QVERIFY(makeSimpleDump(game));
        auto a = buildJob(game, out);
        auto b = buildJob(game, out);
        RunResult ra, rb;
        std::thread ta([&] { ra = run(a, {{keys::kPostVerify, QStringLiteral("headerOnly")}}); });
        std::thread tb([&] { rb = run(b, {{keys::kPostVerify, QStringLiteral("headerOnly")}}); });
        ta.join();
        tb.join();
        QVERIFY(ra.result.ok());
        QVERIFY(rb.result.ok());
        const auto inv = invocations();
        QCOMPARE(inv.size(), 2);
        const qint64 a0 = qint64(inv[0].value(QStringLiteral("t0")).toDouble()), a1 = qint64(inv[0].value(QStringLiteral("t1")).toDouble());
        const qint64 b0 = qint64(inv[1].value(QStringLiteral("t0")).toDouble());
        QVERIFY2(b0 >= a1, qPrintable(QStringLiteral("%1-%2 then %3").arg(a0).arg(a1).arg(b0)));
        QVERIFY(QFileInfo::exists(QDir(out).filePath(kStem + QStringLiteral(" (1).pkg"))));
    }

    // ---- DLC folders packed with the game (GitHub #95) -------------------------------------
    // MOCK: the stand-in publisher. Whether a console's game sees the DLC
    // through dlc_emu is HARDWARE REQUIRED.

private:
    // One DLC's extracted content: sce_sys/param.json naming `cid`, and data.
    bool makeDlcFolder(const QString& d, const QString& cid, const QByteArray& data)
    {
        return put(d, QStringLiteral("sce_sys/param.json"),
                   QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\","
                                  "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"DLC\"}}}")
                       .arg(cid).toUtf8())
            && put(d, QStringLiteral("data/content.pak"), data) && put(d, QStringLiteral("readme.txt"), "dlc");
    }

    // Every file below `d` with its SHA-256 (to prove a folder was not changed).
    QMap<QString, QByteArray> treeDigest(const QString& d)
    {
        QMap<QString, QByteArray> out;
        QDirIterator it(d, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            out.insert(QDir(d).relativeFilePath(f), QCryptographicHash::hash(readAll(f), QCryptographicHash::Sha256));
        }
        QDirIterator dirs(d, QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
        while (dirs.hasNext())
            out.insert(QDir(d).relativeFilePath(dirs.next()) + u'/', QByteArray());
        return out;
    }

    // A game with the DLC emulator's module and its own dlc_emu.ini entry, no addcont folder.
    bool makeDlcGame(const QString& game)
    {
        return makeSimpleDump(game) && QDir(QDir(game).filePath(QStringLiteral("addcont0"))).removeRecursively()
            && put(game, QStringLiteral("fakelib/libSceAppContent.sprx"), "appcontent")
            && put(game, QStringLiteral("dlc_emu.ini"),
                   "[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-GAMEOWNENTRY0001\r\ndownload_status=NO_EXTRA_DATA\r\n");
    }

private slots:
    // A dump that has run from an image on the console carries the image
    // runtime's files (the AMPR index and its fake modules) and the PlayGo
    // fake module. None of them goes into a package, whatever their letter
    // case; a backport's own library in fakelib does; the dump keeps them all.
    void imageRuntimeFilesNeverReachThePackage()
    {
        const QString game = dir(QStringLiteral("leftovers/game"));
        QVERIFY(makeSimpleDump(game));
        QVERIFY(put(game, QStringLiteral("ampr_emu.index"), "the index at the app root"));
        QVERIFY(put(game, QStringLiteral("fakelib/ampr_emu.index"), "an index in fakelib"));
        QVERIFY(put(game, QStringLiteral("fakelib/libSceAmpr.sprx"), "ampr runtime"));
        QVERIFY(put(game, QStringLiteral("fakelib/LIBSCEPLAYGO.SPRX"), "playgo module"));
        QVERIFY(put(game, QStringLiteral("fakelib/libkernel_sys.sprx"), "a backport's library"));
        QVERIFY(put(game, QStringLiteral("Data/ampr_emu.index"), "a game file that only shares the name"));
        const auto before = treeDigest(game);

        const auto packaged = [&](const QString& out, const QVariantMap& overrides) -> QStringList {
            auto job = buildJob(game, out);
            QVariantMap o = overrides;
            o.insert(keys::kKeepIntermediate, true);
            auto rr = run(job, o);
            if (!rr.result.ok())
                return {QStringLiteral("<%1>").arg(rr.result.error().toLogString())};
            auto project = readGp5(QDir(out).filePath(kStem + QStringLiteral(".gp5")));
            if (!project.ok())
                return {QStringLiteral("<%1>").arg(project.error().toLogString())};
            QStringList dsts;
            for (const auto& f : project->files)
                dsts << f.dst.toLower();
            dsts.sort();
            return dsts;
        };

        const QStringList byDefault = packaged(m_root.filePath(QStringLiteral("leftovers/out")), {});
        QVERIFY2(byDefault.contains(QStringLiteral("eboot.bin")), qPrintable(byDefault.join(u", ")));
        for (const char* gone : {"ampr_emu.index", "fakelib/ampr_emu.index", "fakelib/libsceampr.sprx", "fakelib/libsceplaygo.sprx"})
            QVERIFY2(!byDefault.contains(QString::fromLatin1(gone)), gone);
        QVERIFY(byDefault.contains(QStringLiteral("fakelib/libkernel_sys.sprx")));
        QVERIFY(byDefault.contains(QStringLiteral("data/ampr_emu.index"))); // only the two places the runtime uses

        // "Clean up AMPR leftovers" off brings back fakelib/ampr_emu.index and nothing else.
        const QStringList kept = packaged(m_root.filePath(QStringLiteral("leftovers/out-keep")), {{keys::kRemoveAmprLeftovers, false}});
        QVERIFY2(kept.contains(QStringLiteral("fakelib/ampr_emu.index")), qPrintable(kept.join(u", ")));
        for (const char* gone : {"ampr_emu.index", "fakelib/libsceampr.sprx", "fakelib/libsceplaygo.sprx"})
            QVERIFY2(!kept.contains(QString::fromLatin1(gone)), gone);

        // The dump is byte for byte as it was, the runtime's files included.
        QCOMPARE(treeDigest(game), before);
    }

    void dlcFoldersArePackedAsAddcont()
    {
        const QString game = dir(QStringLiteral("dlcpack/game"));
        const QString dlcA = dir(QStringLiteral("dlcpack/DLC Alpha"));
        const QString dlcB = dir(QStringLiteral("dlcpack/dlc-beta"));
        const QString out = m_root.filePath(QStringLiteral("dlcpack/out"));
        QVERIFY(makeDlcGame(game));
        QVERIFY(makeDlcFolder(dlcA, QStringLiteral("UP0000-PPSA01234_00-DLCALPHA00000001"), QByteArray(500, 'A')));
        QVERIFY(makeDlcFolder(dlcB, QStringLiteral("UP0000-PPSA01234_00-DLCBETA000000002"), QByteArray(700, 'B')));
        const auto gameBefore = treeDigest(game), aBefore = treeDigest(dlcA), bBefore = treeDigest(dlcB);

        auto job = buildJob(game, out, {{QStringLiteral("dlcFolders"), QJsonArray{dlcA, dlcB}}});
        // The list is part of the job's parameters (re-created from them).
        QCOMPARE(job.parameters().value(QStringLiteral("dlcFolders")).toArray(), (QJsonArray{dlcA, dlcB}));
        QVERIFY(job.busyPaths().contains(QDir::cleanPath(dlcA)));
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));

        auto project = readGp5(QDir(out).filePath(kStem + QStringLiteral(".gp5")));
        QVERIFY(project.ok());
        QHash<QString, QString> srcOf;
        for (const auto& f : project->files)
            srcOf.insert(f.dst, QDir::cleanPath(QDir::fromNativeSeparators(f.src)));
        // Each DLC folder is addcont<N>, read in place from the DLC folder.
        QCOMPARE(srcOf.value(QStringLiteral("addcont0/data/content.pak")), QDir::cleanPath(QDir(dlcA).filePath(QStringLiteral("data/content.pak"))));
        QCOMPARE(srcOf.value(QStringLiteral("addcont0/sce_sys/param.json")), QDir::cleanPath(QDir(dlcA).filePath(QStringLiteral("sce_sys/param.json"))));
        QCOMPARE(srcOf.value(QStringLiteral("addcont0/readme.txt")), QDir::cleanPath(QDir(dlcA).filePath(QStringLiteral("readme.txt"))));
        QCOMPARE(srcOf.value(QStringLiteral("addcont1/data/content.pak")), QDir::cleanPath(QDir(dlcB).filePath(QStringLiteral("data/content.pak"))));
        QCOMPARE(srcOf.value(QStringLiteral("addcont1/sce_sys/param.json")), QDir::cleanPath(QDir(dlcB).filePath(QStringLiteral("sce_sys/param.json"))));
        QVERIFY(srcOf.contains(QStringLiteral("fakelib/libSceAppContent.sprx")));
        QVERIFY(!project->emptyDirs.contains(QStringLiteral("addcont0")));

        // The packaged dlc_emu.ini: the game's own entry, then one per DLC, as the DLC emulator editor writes them.
        const QString iniSrc = srcOf.value(QStringLiteral("dlc_emu.ini"));
        QVERIFY(iniSrc.contains(QStringLiteral(".gp5-assets")));
        QCOMPARE(readAll(iniSrc),
                 QByteArray("[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-GAMEOWNENTRY0001\r\ndownload_status=NO_EXTRA_DATA\r\n"
                            "\r\n"
                            "[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-DLCALPHA00000001\r\ndownload_status=INSTALLED\r\nmount_point=/app0/addcont0\r\n"
                            "\r\n"
                            "[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-DLCBETA000000002\r\ndownload_status=INSTALLED\r\nmount_point=/app0/addcont1\r\n"));

        // The logs name each DLC folder packed.
        const QByteArray log01 = readAll(QDir(out).filePath(kStem + QStringLiteral("-build-logs/01-create-gp5.log")));
        QVERIFY2(log01.contains("dlc_emu.ini: UP0000-PPSA01234_00-DLCALPHA00000001 mounts addcont0 (3 file(s)"), log01.constData());
        QVERIFY(log01.contains("dlc_emu.ini: UP0000-PPSA01234_00-DLCBETA000000002 mounts addcont1 (3 file(s)"));
        QVERIFY(log01.contains(QDir::toNativeSeparators(dlcA).toUtf8() + " (UP0000-PPSA01234_00-DLCALPHA00000001) packed as addcont0"));
        QVERIFY(logged(QStringLiteral("is packed as addcont1")));
        QCOMPARE(rr.result->details.value(QStringLiteral("dlc")).toArray().size(), 2);

        // The user's folders are byte for byte as they were.
        QCOMPARE(treeDigest(game), gameBefore);
        QCOMPARE(treeDigest(dlcA), aBefore);
        QCOMPARE(treeDigest(dlcB), bBefore);
    }

    void dlcFoldersFollowTheGamesAddcont()
    {
        // A game that already has addcont0 (and a dlc_emu.ini entry for addcont2) gets the next numbers.
        const QString game = dir(QStringLiteral("dlcnext/game"));
        const QString dlc = dir(QStringLiteral("dlcnext/dlc"));
        const QString out = m_root.filePath(QStringLiteral("dlcnext/out"));
        QVERIFY(makeSimpleDump(game)); // has an empty addcont0
        put(game, QStringLiteral("fakelib/libSceAppContent.sprx"), "appcontent");
        QVERIFY(makeDlcFolder(dlc, QStringLiteral("UP0000-PPSA01234_00-DLCNEXT000000001"), "n"));
        auto job = buildJob(game, out, {{QStringLiteral("dlcFolders"), QJsonArray{dlc}}});
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        auto project = readGp5(QDir(out).filePath(kStem + QStringLiteral(".gp5")));
        QVERIFY(project.ok());
        QStringList dsts;
        QString iniSrc;
        for (const auto& f : project->files) {
            dsts << f.dst;
            if (f.dst == u"dlc_emu.ini")
                iniSrc = f.src;
        }
        QVERIFY(dsts.contains(QStringLiteral("addcont1/data/content.pak")));
        QVERIFY(!dsts.contains(QStringLiteral("addcont0/data/content.pak")));
        QVERIFY(project->emptyDirs.contains(QStringLiteral("addcont0"))); // the game's own, still declared
        // A game without dlc_emu.ini gets one with just the new entry.
        QCOMPARE(readAll(iniSrc), QByteArray("[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-DLCNEXT000000001\r\n"
                                             "download_status=INSTALLED\r\nmount_point=/app0/addcont1\r\n"));
        QVERIFY(!QFileInfo::exists(QDir(game).filePath(QStringLiteral("dlc_emu.ini"))));

        // An entry of the game's dlc_emu.ini that names addcont2 moves the DLC on to addcont3.
        put(game, QStringLiteral("dlc_emu.ini"), "[PSAC]\ncontent_id=UP0000-PPSA01234_00-GAMEOWNENTRY0001\nmount_point=/app0/addcont2\n");
        auto plan = planDlcMounts(game, kCid, readDlcFolders({dlc}).value(), true);
        QVERIFY(plan.ok());
        QCOMPARE(plan->mounts.front().mountFolder, QStringLiteral("addcont3"));
        // (The game's LF line endings are kept for the new lines.)
        QCOMPARE(plan->dlcEmuIni, QByteArray("[PSAC]\ncontent_id=UP0000-PPSA01234_00-GAMEOWNENTRY0001\nmount_point=/app0/addcont2\n\n"
                                             "[PSAC]\ncontent_id=UP0000-PPSA01234_00-DLCNEXT000000001\ndownload_status=INSTALLED\n"
                                             "mount_point=/app0/addcont3\n"));
    }

    void dlcFoldersRefusedBeforeTheBuild()
    {
        const QString game = dir(QStringLiteral("dlcbad/game"));
        const QString out = m_root.filePath(QStringLiteral("dlcbad/out"));
        QVERIFY(makeDlcGame(game));
        const QString good = dir(QStringLiteral("dlcbad/good"));
        QVERIFY(makeDlcFolder(good, QStringLiteral("UP0000-PPSA01234_00-DLCGOOD000000001"), "g"));
        const auto validate = [&](const QJsonArray& folders, const QVariantMap& extra = {}) {
            auto job = buildJob(game, out, {{QStringLiteral("dlcFolders"), folders}});
            QVariantMap settings = baseSettings();
            for (auto it = extra.begin(); it != extra.end(); ++it)
                settings.insert(it.key(), it.value());
            return job.validate(m_env.values(settings));
        };
        QVERIFY(validate({good}).ok());

        // No Content ID: no param.json, or one without contentId, or a game's.
        const QString noParam = dir(QStringLiteral("dlcbad/noparam"));
        put(noParam, QStringLiteral("data/x.pak"), "x");
        Status st = validate({good, noParam});
        QCOMPARE(errorOf(st).code, ErrorCode::NotFound);
        QVERIFY2(errorOf(st).message.contains(QStringLiteral("no sce_sys/param.json")), qPrintable(errorOf(st).message));
        const QString noCid = dir(QStringLiteral("dlcbad/nocid"));
        put(noCid, QStringLiteral("sce_sys/param.json"), "{\"contentVersion\":\"01.000.000\"}");
        st = validate({noCid});
        QCOMPARE(errorOf(st).code, ErrorCode::CorruptData);
        QVERIFY(errorOf(st).message.contains(QStringLiteral("names no Content ID")));
        const QString badCid = dir(QStringLiteral("dlcbad/badcid"));
        put(badCid, QStringLiteral("sce_sys/param.json"), "{\"contentId\":\"PPSA01234-DLC\"}");
        QCOMPARE(errorOf(validate({badCid})).code, ErrorCode::CorruptData);
        const QString theGame = dir(QStringLiteral("dlcbad/gamecopy"));
        QVERIFY(makeDlcFolder(theGame, kCid, "g"));
        st = validate({theGame});
        QCOMPARE(errorOf(st).code, ErrorCode::InvalidArgument);
        QVERIFY(errorOf(st).message.contains(QStringLiteral("is the game itself")));

        // Two folders with one Content ID; one folder twice.
        const QString twin = dir(QStringLiteral("dlcbad/twin"));
        QVERIFY(makeDlcFolder(twin, QStringLiteral("UP0000-PPSA01234_00-DLCGOOD000000001"), "t"));
        st = validate({good, twin});
        QCOMPARE(errorOf(st).code, ErrorCode::AlreadyExists);
        QVERIFY(errorOf(st).message.contains(QStringLiteral("are the same DLC")));
        QCOMPARE(errorOf(validate({good, good})).code, ErrorCode::InvalidArgument);
        // A Content ID the game's dlc_emu.ini already lists.
        const QString listed = dir(QStringLiteral("dlcbad/listed"));
        QVERIFY(makeDlcFolder(listed, QStringLiteral("UP0000-PPSA01234_00-GAMEOWNENTRY0001"), "l"));
        st = validate({listed});
        QCOMPARE(errorOf(st).code, ErrorCode::AlreadyExists);
        QVERIFY(errorOf(st).message.contains(QStringLiteral("already lists")));
        // A DLC folder inside the game folder is packed with the game already.
        QVERIFY(makeDlcFolder(QDir(game).filePath(QStringLiteral("dlcinside")), QStringLiteral("UP0000-PPSA01234_00-DLCINSIDE0000001"), "i"));
        QCOMPARE(errorOf(validate({QDir(game).filePath(QStringLiteral("dlcinside"))})).code, ErrorCode::InvalidArgument);
        QDir(QDir(game).filePath(QStringLiteral("dlcinside"))).removeRecursively();

        // "Keep the DLC emulator" off for the job: a conflict, reported, not overridden.
        st = validate({good}, {{keys::kKeepDlcEmulator, false}});
        QCOMPARE(errorOf(st).code, ErrorCode::InvalidArgument);
        QVERIFY(errorOf(st).message.contains(QStringLiteral("Keep the DLC emulator")));

        // No DLC emulator modules in fakelib: refused, with the way out.
        QVERIFY(QFile::remove(QDir(game).filePath(QStringLiteral("fakelib/libSceAppContent.sprx"))));
        st = validate({good});
        QCOMPARE(errorOf(st).code, ErrorCode::DependencyMissing);
        QVERIFY(errorOf(st).message.contains(QStringLiteral("Add DLC")));
        put(game, QStringLiteral("FAKELIB2/LibSceAppContent.PRX"), "appcontent"); // any letter case, fakelib2 too
        QVERIFY(validate({good}).ok());

        // Only App builds: an update or a .gp5 project refuses DLC folders.
        auto update = buildJob(game, out, {{QStringLiteral("dlcFolders"), QJsonArray{good}},
                                           {QStringLiteral("basePackage"), m_root.filePath(QStringLiteral("dlcbad/base.pkg"))}});
        put(m_root.filePath(QStringLiteral("dlcbad")), QStringLiteral("base.pkg"), "x");
        QVERIFY(errorOf(update.validate(m_env.values(baseSettings()))).message.contains(QStringLiteral("App build only")));
        put(game, QStringLiteral("my.gp5"), "<psproject/>");
        auto gp5 = buildJob(QDir(game).filePath(QStringLiteral("my.gp5")), out, {{QStringLiteral("dlcFolders"), QJsonArray{good}}});
        QVERIFY(errorOf(gp5.validate(m_env.values(baseSettings()))).message.contains(QStringLiteral(".gp5")));
        QFile::remove(QDir(game).filePath(QStringLiteral("my.gp5")));
        // A malformed list in saved parameters is refused when the job is made.
        QVERIFY(!BuildRequest::fromJson({{QStringLiteral("source"), game}, {QStringLiteral("dlcFolders"), QStringLiteral("x")}}).ok());
        // Nothing was run.
        QVERIFY(invocations().isEmpty());
    }

    void dlcFoldersWithAnImageSource()
    {
        // An image is checked once it is staged: the staged game lacks the emulator module.
        const QString tree = dir(QStringLiteral("dlcimg/tree"));
        QVERIFY(makeDlcGame(QDir(tree).filePath(QStringLiteral("PPSA01234-app"))));
        put(m_root.filePath(QStringLiteral("dlcimg")), QStringLiteral("game.exfat"), "not really an image");
        const QString dlc = dir(QStringLiteral("dlcimg/dlc"));
        QVERIFY(makeDlcFolder(dlc, QStringLiteral("UP0000-PPSA01234_00-DLCIMAGE00000001"), "i"));
        auto stager = std::make_shared<FolderStager>(tree);
        registerSourceStager(stager);
        const auto cleanup = qScopeGuard([] { unregisterSourceStagers(); });
        auto job = buildJob(m_root.filePath(QStringLiteral("dlcimg/game.exfat")), m_root.filePath(QStringLiteral("dlcimg/out")),
                            {{QStringLiteral("dlcFolders"), QJsonArray{dlc}}});
        auto rr = run(job, {{keys::kKeepIntermediate, true}});
        QVERIFY2(rr.result.ok(), qPrintable(rr.result.ok() ? QString() : rr.result.error().toLogString()));
        auto project = readGp5(QDir(m_root.filePath(QStringLiteral("dlcimg/out"))).filePath(kStem + QStringLiteral(".gp5")));
        QVERIFY(project.ok());
        bool found = false;
        for (const auto& f : project->files)
            found = found || f.dst == u"addcont0/data/content.pak";
        QVERIFY(found);
        QFile::remove(QDir(tree).filePath(QStringLiteral("PPSA01234-app/fakelib/libSceAppContent.sprx")));
        QFile::remove(m_fakeLog);
        auto missing = run(job, {{keys::kOutputConflict, QStringLiteral("overwrite")}});
        QCOMPARE(errorOf(missing.result).code, ErrorCode::DependencyMissing);
        QVERIFY(invocations().isEmpty());
    }

    void jobFactoryRoundTripAndValidation()
    {
        const QString game = dir(QStringLiteral("factory/game"));
        QVERIFY(makeSimpleDump(game));
        const QJsonObject params{{QStringLiteral("source"), game},
                                 {QStringLiteral("output"), m_root.filePath(QStringLiteral("factory/out"))},
                                 {QStringLiteral("contentVersion"), QStringLiteral("01.000.000")}};
        auto job = m_env.jobs.create(QStringLiteral("fpkg.build"), params);
        QVERIFY(job.ok());
        QCOMPARE(job.value()->parameters(), params);
        QCOMPARE(job.value()->title(), QStringLiteral("Test Game (PPSA01234)"));
        QCOMPARE(job.value()->phases().size(), 8);
        QVERIFY(!m_env.jobs.create(QStringLiteral("fpkg.build"), {}).ok());
        QVERIFY(!m_env.jobs.create(QStringLiteral("fpkg.build"), {{QStringLiteral("source"), game}, {QStringLiteral("updateOutput"), QStringLiteral("x")}}).ok());
        QVERIFY(m_env.jobs.create(QStringLiteral("fpkg.verify"), {{QStringLiteral("package"), QStringLiteral("x.pkg")}}).ok());
        // validate(): no tools, missing source, output inside the source, bad override.
        QCOMPARE(errorOf(job.value()->validate(m_env.values())).code, ErrorCode::DependencyMissing);
        auto missing = buildJob(m_root.filePath(QStringLiteral("nope")), QString());
        QCOMPARE(errorOf(missing.validate(m_env.values(baseSettings()))).code, ErrorCode::NotFound);
        auto inside = buildJob(game, QDir(game).filePath(QStringLiteral("out")));
        QCOMPARE(errorOf(inside.validate(m_env.values(baseSettings()))).code, ErrorCode::InvalidArgument);
        auto badVer = buildJob(game, QString(), {{QStringLiteral("contentVersion"), QStringLiteral("1.0")}});
        QCOMPARE(errorOf(badVer.validate(m_env.values(baseSettings()))).code, ErrorCode::InvalidArgument);
        auto noSceSys = buildJob(dir(QStringLiteral("factory/plain")), QString());
        QCOMPARE(errorOf(noSceSys.validate(m_env.values(baseSettings()))).code, ErrorCode::NotFound);
    }
};

QTEST_GUILESS_MAIN(TstFpkgBuild)
#include "tst_fpkg_build.moc"
