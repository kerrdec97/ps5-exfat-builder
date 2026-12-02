// Sony's publisher through Wine (Linux and macOS), against stand-ins: the fake
// wine (tests/engines/fpkg/fake_wine.cpp) checks it gets Z: paths and the
// prefix environment, then runs the fake publisher (fake_pubcmd.cpp), which
// maps Z: paths the way Wine does for a Windows program. MOCK: nothing here
// says whether Sony's real tool works under a real Wine.
//
// Everywhere: the Z: conversion, Windows-program detection, the wrapped
// command line, the candidate lists, wine failure lines, the prefix created
// once (also with several callers at the same time), a failed and a
// cancelled prefix creation, and "wineserver -k" only when the prefix is idle.
// Linux and macOS only: the search order of Wine, the settings and probes,
// and whole FPKG build and cancel jobs through the fake wine (a source folder
// with spaces and non-ASCII characters reached through a symbolic link).

#include "FpkgTestUtil.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "engines/fpkg/FpkgBuilder.h"
#include "engines/fpkg/Jobs.h"
#include "engines/fpkg/PackageHeader.h"
#include "engines/fpkg/PubCmd.h"
#include "engines/fpkg/Toolchain.h"
#include "engines/fpkg/WineHost.h"

#include <QDirIterator>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

using namespace fw;
using namespace fw::fpkg;
using namespace fpkgtest;

namespace {

#ifdef Q_OS_WIN
const QString kExe = QStringLiteral(".exe");
#else
const QString kExe;
#endif

bool makeExecutable(const QString& path)
{
    return QFile::setPermissions(path, QFile::permissions(path) | QFileDevice::ExeOwner | QFileDevice::ExeUser
                                           | QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

// A copy of the fake wine as <dir>/wine and <dir>/wineserver.
bool makeFakeWine(const QString& dir)
{
    QDir().mkpath(dir);
    for (const QString& name : {QStringLiteral("wine"), QStringLiteral("wineserver")}) {
        const QString p = QDir(dir).filePath(name + kExe);
        QFile::remove(p);
        if (!QFile::copy(QStringLiteral(FW_FAKE_WINE), p) || !makeExecutable(p))
            return false;
    }
    return true;
}

QStringList lines(const QString& file)
{
    QStringList out;
    for (const QByteArray& l : readAll(file).split('\n'))
        if (!l.trimmed().isEmpty())
            out << QString::fromUtf8(l);
    return out;
}

int count(const QStringList& list, const QString& prefix)
{
    return int(std::count_if(list.begin(), list.end(), [&](const QString& l) { return l.startsWith(prefix); }));
}

WineHost hostIn(const QString& wineDir, const QString& prefix)
{
    WineHost h;
    h.wine = QDir(wineDir).filePath(QStringLiteral("wine") + kExe);
    h.wineserver = QDir(wineDir).filePath(QStringLiteral("wineserver") + kExe);
    h.prefix = prefix;
    h.foundBy = QStringLiteral("setting");
    return h;
}

template <typename Request>
Request requestFrom(const QJsonObject& parameters)
{
    auto r = Request::fromJson(parameters);
    if (r.ok())
        return r.value();
    qWarning("The job parameters were not accepted: %s", qPrintable(r.error().toLogString()));
    return Request{};
}

} // namespace

class TstFpkgWine : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    Env m_env;
    QString m_wineLog;
    QString m_pubLog;
    std::atomic<int> m_counter{0};

    QString dir(const QString& name)
    {
        const QString p = m_root.filePath(name);
        QDir(p).removeRecursively();
        QDir().mkpath(p);
        return p;
    }

    bool hasDependency(const QString& id) const
    {
        const auto ids = m_env.deps.ids();
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    }

    QList<QJsonObject> publisherRuns()
    {
        QList<QJsonObject> out;
        for (const QByteArray& line : readAll(m_pubLog).split('\n'))
            if (!line.trimmed().isEmpty())
                out << QJsonDocument::fromJson(line).object();
        return out;
    }

    // Toolkit whose prospero-pub-cmd.exe is a Windows program (it starts with
    // "MZ"); the fake wine runs prospero-pub-cmd.exe.native, the fake
    // publisher, in its place.
    QString makeWindowsToolkit(const QString& name)
    {
        const QString tools = dir(name);
        const QString bin = QDir(tools).filePath(QStringLiteral("toolchain"));
        QDir().mkpath(QDir(bin).filePath(QStringLiteral("ext")));
        const QString exe = QDir(bin).filePath(kPubCmdExeName);
        if (!fwtest::writeTextFile(exe, QByteArray("MZ") + QByteArray(254, '\0')) || !makeExecutable(exe))
            return {};
        if (!QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), exe + QStringLiteral(".native")) || !makeExecutable(exe + QStringLiteral(".native")))
            return {};
        if (!put(bin, QStringLiteral("libScePubTools.dll"), ""))
            return {};
        return tools;
    }

    Result<JobOutcome> runJob(Job& job, const QVariantMap& settings, const CancellationToken& token = {},
                              std::function<void(const ProgressSnapshot&)> onProgress = {})
    {
        const SettingsValues values = m_env.values(settings);
        if (const Status valid = job.validate(values); !valid.ok())
            return valid.error();
        ProgressReporter reporter([onProgress](const ProgressSnapshot& s) {
            if (onProgress)
                onProgress(s);
        }, 0);
        reporter.setPhases(job.phases(), job.phaseWeights(values));
        const int n = ++m_counter;
        const QString temp = dir(QStringLiteral("jobtemp-%1").arg(n));
        JobContext ctx;
        ctx.jobId = QStringLiteral("W%1").arg(n);
        ctx.token = token;
        ctx.progress = &reporter;
        ctx.log = Log(job.kind(), ctx.jobId);
        ctx.settings = values;
        ctx.tempDir = temp;
        auto r = job.run(ctx);
        QDir(temp).removeRecursively();
        return r;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        QVERIFY(confineEngineTo(m_root.path()));
        m_wineLog = m_root.filePath(QStringLiteral("fake-wine.log"));
        m_pubLog = m_root.filePath(QStringLiteral("fake-pubcmd.log"));
        setEnv("FAKE_WINE_LOG", m_wineLog);
        setEnv("FAKE_PUBCMD_LOG", m_pubLog);
        qunsetenv("FW_WINE");
    }

    void init()
    {
        QFile::remove(m_wineLog);
        QFile::remove(m_pubLog);
    }

    // ---- every system -----------------------------------------------------------------------

    void zPaths()
    {
        QCOMPARE(toWinePath(QStringLiteral("/home/user/My Games/x.gp5")), QStringLiteral("Z:\\home\\user\\My Games\\x.gp5"));
        QCOMPARE(toWinePath(QStringLiteral("/home/jürgen/ゲーム/a.pkg")), QStringLiteral("Z:\\home\\jürgen\\ゲーム\\a.pkg"));
        QCOMPARE(toWinePath(QStringLiteral("/a/../b//c/./d/")), QStringLiteral("Z:\\b\\c\\d"));
        QCOMPARE(toWinePath(QStringLiteral("/")), QStringLiteral("Z:\\"));
        // Not an absolute POSIX path: an option, a passcode, a relative path.
        for (const QString& s : {QStringLiteral("img_create"), QStringLiteral("--oformat"), QString(32, u'0'),
                                 QStringLiteral("rel/path"), QStringLiteral("C:\\x"), QString()})
            QCOMPARE(toWinePath(s), s);
        QCOMPARE(fromWinePath(QStringLiteral("Z:\\home\\user\\My Games\\x.gp5")), QStringLiteral("/home/user/My Games/x.gp5"));
        QCOMPARE(fromWinePath(QStringLiteral("z:/a/b")), QStringLiteral("/a/b"));
        QCOMPARE(fromWinePath(QStringLiteral("Z:")), QStringLiteral("/"));
        QCOMPARE(fromWinePath(QStringLiteral("C:\\x")), QStringLiteral("C:\\x"));
        const QString round = QStringLiteral("/tmp/a b/ü/c.pkg");
        QCOMPARE(fromWinePath(toWinePath(round)), round);
    }

    void windowsProgramDetection()
    {
        const QString d = dir(QStringLiteral("detect"));
        const QString pe = QDir(d).filePath(QStringLiteral("tool.exe"));
        const QString elf = QDir(d).filePath(QStringLiteral("tool"));
        QVERIFY(fwtest::writeTextFile(pe, QByteArray("MZ\x90\0", 4)));
        QVERIFY(fwtest::writeTextFile(elf, QByteArray("\x7F" "ELF", 4)));
        QVERIFY(isWindowsProgram(pe));
        QVERIFY(!isWindowsProgram(elf));
        QVERIFY(!isWindowsProgram(QDir(d).filePath(QStringLiteral("missing.exe"))));
#ifdef Q_OS_WIN
        QVERIFY(!needsWine(pe)); // Windows runs Windows programs itself
#else
        QVERIFY(needsWine(pe));
        QVERIFY(!needsWine(elf)); // a native build (or the tests' stand-in) runs directly
#endif
        QVERIFY(!needsWine(QString()));
    }

    void wrappedCommandLine()
    {
        ProcessSpec spec;
        spec.program = QStringLiteral("/opt/sdk/toolchain/prospero-pub-cmd.exe");
        spec.arguments = {QStringLiteral("img_create"), QStringLiteral("--oformat"), QStringLiteral("nwonly"),
                          QStringLiteral("/work/My Game/x.gp5"), QStringLiteral("/out/x.partial.pkg")};
        QProcessEnvironment env;
        env.insert(QStringLiteral("TEMP"), QStringLiteral("/tmp/sdk-tmp-1"));
        env.insert(QStringLiteral("TMP"), QStringLiteral("/tmp/sdk-tmp-1"));
        env.insert(QStringLiteral("HOME"), QStringLiteral("/home/user"));
        spec.environment = env;
        WineHost h;
        h.wine = QStringLiteral("/usr/bin/wine");
        h.prefix = QStringLiteral("/data/wine-prefix");
        wrapForWine(spec, h);
        QCOMPARE(spec.program, QStringLiteral("/usr/bin/wine"));
        QCOMPARE(spec.arguments, (QStringList{QStringLiteral("/opt/sdk/toolchain/prospero-pub-cmd.exe"), QStringLiteral("img_create"),
                                              QStringLiteral("--oformat"), QStringLiteral("nwonly"),
                                              QStringLiteral("Z:\\work\\My Game\\x.gp5"), QStringLiteral("Z:\\out\\x.partial.pkg")}));
        QCOMPARE(spec.environment.value(QStringLiteral("WINEPREFIX")), QDir::toNativeSeparators(h.prefix));
        QCOMPARE(spec.environment.value(QStringLiteral("WINEDEBUG")), QStringLiteral("-all"));
        QCOMPARE(spec.environment.value(QStringLiteral("WINEDLLOVERRIDES")), QStringLiteral("mscoree,mshtml=;winemenubuilder.exe=d"));
        QCOMPARE(spec.environment.value(QStringLiteral("TEMP")), QStringLiteral("Z:\\tmp\\sdk-tmp-1"));
        QCOMPARE(spec.environment.value(QStringLiteral("TMP")), QStringLiteral("Z:\\tmp\\sdk-tmp-1"));
        QCOMPARE(spec.environment.value(QStringLiteral("HOME")), QStringLiteral("/home/user")); // others unchanged
    }

    void candidateLists()
    {
        const QString root = dir(QStringLiteral("cands"));
        const QString app = dir(QStringLiteral("cands/PSVIETHOA FPKG Builder.app/Contents/Resources/sony-sdk/toolchain"));
        // Bundled: the toolkit folder and four above it, then this app's resources.
        const QStringList b = bundledWineCandidates(app);
        QVERIFY(b.size() >= 5);
        QCOMPARE(b.at(0), QDir(app).filePath(QStringLiteral("wine/bin/wine")));
        const QString resources = QFileInfo(QDir(app).filePath(QStringLiteral("../.."))).absoluteFilePath();
        QVERIFY2(b.contains(QDir(QDir::cleanPath(resources)).filePath(QStringLiteral("wine/bin/wine"))), qPrintable(b.join(u'\n')));
        QCOMPARE(b.last(), QDir(Paths::resourceDir()).filePath(QStringLiteral("wine/bin/wine")));
        // A configured folder: wine in it, bin/wine, wine/bin/wine, a Wine .app.
        const QStringList c = wineCandidatesFor(root);
        QCOMPARE(c.at(0), QDir(root).filePath(QStringLiteral("wine")));
        QVERIFY(c.contains(QDir(root).filePath(QStringLiteral("bin/wine"))));
        QVERIFY(c.contains(QDir(root).filePath(QStringLiteral("Contents/Resources/wine/bin/wine"))));
        QVERIFY(wineCandidatesFor(QString()).isEmpty());
#ifdef Q_OS_WIN
        QVERIFY(defaultSystemWineCandidates().isEmpty());
#elif defined(Q_OS_MACOS)
        QCOMPARE(defaultSystemWineCandidates().first(), QStringLiteral("/Applications/Wine Stable.app/Contents/Resources/wine/bin/wine"));
#else
        QCOMPARE(defaultSystemWineCandidates().first(), QStringLiteral("/usr/bin/wine"));
        QVERIFY(defaultSystemWineCandidates().contains(QStringLiteral("/opt/wine-staging/bin/wine")));
#endif
        QCOMPARE(defaultWinePrefix(), QDir(Paths::localDir()).filePath(QStringLiteral("wine-prefix")));
    }

    void wineFailureLines()
    {
        QVERIFY(isWineFailureLine(QStringLiteral("wine: could not load kernel32.dll, status c0000135")));
        QVERIFY(isWineFailureLine(QStringLiteral("  wine: Unhandled page fault on read access")));
        QVERIFY(!isWineFailureLine(QStringLiteral("wine: created the configuration directory '/p'")));
        QVERIFY(!isWineFailureLine(QStringLiteral("wine: configuration in L\"/p\" has been updated.")));
        QVERIFY(!isWineFailureLine(QStringLiteral("[Error] something")));
        QVERIFY(!isWineFailureLine(QStringLiteral("0024:err:module:foo")));
    }

    // The prefix is made once: several callers at the same time start one
    // wineboot; later calls start none.
    void prefixCreatedOnce()
    {
        const QString wineDir = dir(QStringLiteral("once/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const WineHost h = hostIn(wineDir, m_root.filePath(QStringLiteral("once/prefix")));
        QVERIFY(h.ok());
        QVERIFY(!winePrefixReady(h.prefix));
        EnvVar slow("FAKE_WINE_BOOT_MS", "600");
        std::vector<std::thread> threads;
        std::atomic<int> failures{0};
        for (int i = 0; i < 4; ++i)
            threads.emplace_back([&] {
                if (!ensureWinePrefix(h, CancellationToken{}, Log(QStringLiteral("test"))).ok())
                    ++failures;
            });
        for (auto& t : threads)
            t.join();
        QCOMPARE(failures.load(), 0);
        QVERIFY(winePrefixReady(h.prefix));
        QVERIFY(ensureWinePrefix(h, CancellationToken{}, Log(QStringLiteral("test"))).ok());
        const QStringList log = lines(m_wineLog);
        QCOMPARE(count(log, QStringLiteral("boot ")), 1);
        QCOMPARE(count(log, QStringLiteral("wait ")), 1); // wineserver -w: the registry is written
    }

    void prefixFailureAndCancel()
    {
        const QString wineDir = dir(QStringLiteral("pfail/wine"));
        QVERIFY(makeFakeWine(wineDir));
        {
            EnvVar fail("FAKE_WINE_BOOT", "fail");
            const WineHost h = hostIn(wineDir, m_root.filePath(QStringLiteral("pfail/prefix")));
            const Status st = ensureWinePrefix(h, CancellationToken{}, Log(QStringLiteral("test")), 3000);
            QVERIFY(!st.ok());
            QCOMPARE(st.error().code, ErrorCode::ExternalToolFailed);
            QVERIFY2(st.error().message.contains(QStringLiteral("could not be created")), qPrintable(st.error().message));
        }
        {
            EnvVar slow("FAKE_WINE_BOOT_MS", "8000");
            const WineHost h = hostIn(wineDir, m_root.filePath(QStringLiteral("pfail/prefix2")));
            CancellationSource cancel;
            std::thread t([&] {
                QThread::msleep(400);
                cancel.cancel();
            });
            QElapsedTimer clock;
            clock.start();
            const Status st = ensureWinePrefix(h, cancel.token(), Log(QStringLiteral("test")));
            t.join();
            QVERIFY(!st.ok());
            QVERIFY(st.error().isCancelled());
            QVERIFY2(clock.elapsed() < 6000, "the cancel did not stop wineboot");
            QVERIFY(!winePrefixReady(h.prefix));
        }
        // No Wine: a clear error, nothing started.
        WineHost none;
        none.problems << QStringLiteral("Wine was not found.");
        QCOMPARE(ensureWinePrefix(none, CancellationToken{}, Log(QStringLiteral("test"))).error().code, ErrorCode::DependencyMissing);
    }

    // wineserver -k only when no other run of this app uses the prefix.
    void wineServerStoppedOnlyWhenIdle()
    {
        const QString wineDir = dir(QStringLiteral("idle/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const WineHost h = hostIn(wineDir, m_root.filePath(QStringLiteral("idle/prefix")));
        QCOMPARE(activeWineRuns(h.prefix), 0);
        {
            WineRunScope other(h.prefix);
            QCOMPARE(activeWineRuns(h.prefix), 1);
            QVERIFY(!stopWineServerIfIdle(h, Log(QStringLiteral("test"))));
        }
        QCOMPARE(activeWineRuns(h.prefix), 0);
        QVERIFY(stopWineServerIfIdle(h, Log(QStringLiteral("test"))));
        QCOMPARE(count(lines(m_wineLog), QStringLiteral("kill ")), 1);
        WineHost noServer = h;
        noServer.wineserver.clear();
        QVERIFY(!stopWineServerIfIdle(noServer, Log(QStringLiteral("test"))));
    }

    // ---- Linux and macOS ------------------------------------------------------------------

    void searchOrder()
    {
#ifdef Q_OS_WIN
        QSKIP("Wine is looked for on Linux and macOS only.");
#else
        const QString d = dir(QStringLiteral("search"));
        const auto prog = [&](const QString& rel) {
            const QString p = QDir(d).filePath(rel);
            QDir().mkpath(QFileInfo(p).absolutePath());
            return fwtest::writeTextFile(p, "#!/bin/sh\n") && makeExecutable(p) ? QFileInfo(p).absoluteFilePath() : QString();
        };
        const QString setting = prog(QStringLiteral("setting/bin/wine"));
        const QString envWine = prog(QStringLiteral("env/wine"));
        const QString bundled = prog(QStringLiteral("bundled/wine/bin/wine"));
        const QString system = prog(QStringLiteral("system/wine"));
        const QString onPath = prog(QStringLiteral("path/wine64"));
        const QString notExec = QDir(d).filePath(QStringLiteral("system/wine-noexec"));
        QVERIFY(fwtest::writeTextFile(notExec, "x"));
        QVERIFY(QFile::setPermissions(notExec, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        for (const QString& p : {setting, envWine, bundled, system, onPath})
            QVERIFY(!p.isEmpty());

        WineSearch s;
        s.configured = QDir(d).filePath(QStringLiteral("setting")); // a folder with bin/wine
        s.envValue = envWine;
        s.bundled = {QDir(d).filePath(QStringLiteral("bundled/missing/wine")), bundled};
        s.system = {notExec, system};
        s.pathDirs = {QDir(d).filePath(QStringLiteral("path"))};
        const QString prefix = m_root.filePath(QStringLiteral("search/prefix"));
        WineHost h = locateWine(s, prefix);
        QCOMPARE(h.wine, setting);
        QCOMPARE(h.foundBy, QStringLiteral("setting"));
        QCOMPARE(h.prefix, prefix);
        QVERIFY(h.ok());
        s.configured.clear();
        h = locateWine(s, prefix);
        QCOMPARE(h.wine, envWine);
        QCOMPARE(h.foundBy, kWineEnvVar);
        s.envValue.clear();
        h = locateWine(s, prefix);
        QCOMPARE(h.wine, bundled);
        QCOMPARE(h.foundBy, QStringLiteral("bundled"));
        s.bundled.clear();
        h = locateWine(s, prefix);
        QCOMPARE(h.wine, system); // the file without the exec bit is passed over
        QCOMPARE(h.foundBy, QStringLiteral("system"));
        s.system.clear();
        h = locateWine(s, prefix);
        QCOMPARE(h.wine, onPath); // "wine" is not there, "wine64" is
        QCOMPARE(h.foundBy, QStringLiteral("PATH"));
        s.pathDirs = {QDir(d).filePath(QStringLiteral("nowhere"))};
        h = locateWine(s, prefix);
        QVERIFY(!h.ok());
        QVERIFY(h.wine.isEmpty());
        QVERIFY(h.problems.first().startsWith(QStringLiteral("Wine was not found. Sony's Publishing Tools are Windows programs")));
        // A configured place without Wine is an error; the search does not go on.
        s.configured = QDir(d).filePath(QStringLiteral("nowhere"));
        s.system = {system};
        h = locateWine(s, prefix);
        QVERIFY(h.wine.isEmpty());
        QCOMPARE(h.problems, QStringList{QStringLiteral("Wine was not found at %1 (Settings > Tools). Choose the wine program, "
                                                        "or leave the setting empty to search for it.")
                                             .arg(s.configured)});
        // The wineserver beside wine.
        const QString server = prog(QStringLiteral("setting/bin/wineserver"));
        s.configured = setting;
        h = locateWine(s, prefix);
        QCOMPARE(h.wineserver, server);
#endif
    }

    // Settings > Tools: the Wine setting and row exist off Windows only; the
    // publisher row reports a Wine that cannot be used.
    void settingsAndProbes()
    {
        const SettingDef* pubTools = m_env.schema->find(keys::kPubToolsPath);
        QVERIFY(pubTools);
#ifdef Q_OS_WIN
        QVERIFY(pubTools->description.contains(QStringLiteral("toolchain\\ or bin\\")));
        QVERIFY(!pubTools->description.contains(QStringLiteral("Wine")));
        QVERIFY(!m_env.schema->contains(keys::kWineExecutable));
        QVERIFY(!hasDependency(QStringLiteral("sony.wine")));
#else
        QVERIFY(pubTools->description.contains(QStringLiteral("runs through Wine")));
        QVERIFY(pubTools->description.contains(QStringLiteral("toolchain/ or bin/")));
        QVERIFY(m_env.schema->contains(keys::kWineExecutable));
        QCOMPARE(m_env.schema->find(keys::kWineExecutable)->label, QStringLiteral("Wine"));
        QVERIFY(hasDependency(QStringLiteral("sony.wine")));
        const QString tools = makeWindowsToolkit(QStringLiteral("probe/tools"));
        QVERIFY(!tools.isEmpty());
        const QString wineDir = dir(QStringLiteral("probe/wine"));
        QVERIFY(makeFakeWine(wineDir));

        const DependencyInfo ready = probeWine(m_env.values({{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir}}));
        QVERIFY2(ready.status == DependencyStatus::Ready, qPrintable(ready.detail));
        QCOMPARE(ready.version, QStringLiteral("wine-9.0 (fake)"));
        QCOMPARE(ready.path, QDir(wineDir).filePath(QStringLiteral("wine")));
        QVERIFY2(ready.detail.contains(QStringLiteral("is created at the first FPKG run")), qPrintable(ready.detail));

        const QString nowhere = m_root.filePath(QStringLiteral("probe/no-wine"));
        const DependencyInfo missing = probeWine(m_env.values({{keys::kPubToolsPath, tools}, {keys::kWineExecutable, nowhere}}));
        QCOMPARE(missing.status, DependencyStatus::Missing);
        QVERIFY(missing.howToFix.contains(QStringLiteral("Install Wine")));

        const DependencyInfo pub = probePubCmd(m_env.values({{keys::kPubToolsPath, tools}, {keys::kWineExecutable, nowhere}}));
        QCOMPARE(pub.status, DependencyStatus::Error);
        QVERIFY2(pub.detail.contains(QStringLiteral("Wine was not found at")), qPrintable(pub.detail));
        QVERIFY(pub.howToFix.contains(QStringLiteral("Install Wine")));
        const DependencyInfo pubOk = probePubCmd(m_env.values({{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir}}));
        QVERIFY2(pubOk.status == DependencyStatus::Ready, qPrintable(pubOk.detail));

        // locatePublisher: Wine is attached only to a Windows program.
        const PubToolchain tc = locatePublisher(tools, wineDir);
        QVERIFY(tc.viaWine);
        QVERIFY(tc.host().has_value());
        QCOMPARE(tc.toolPath(QStringLiteral("/a b/c")), QStringLiteral("Z:\\a b\\c"));
        const QString native = dir(QStringLiteral("probe/native/toolchain"));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), QDir(native).filePath(kPubCmdExeName)));
        const PubToolchain direct = locatePublisher(QFileInfo(native).absolutePath(), wineDir);
        QVERIFY(!direct.viaWine);
        QVERIFY(!direct.host());
        QCOMPARE(direct.toolPath(QStringLiteral("/a b/c")), QStringLiteral("/a b/c"));
#endif
    }

    // PSVIETHOA FPKG Builder's own layouts for the toolkit (Linux archive:
    // sony-sdk/ beside app/; macOS: Contents/Resources/sony-sdk in the .app).
    void psviethoaToolkitLayouts()
    {
#ifdef Q_OS_WIN
        QSKIP("PSVIETHOA's Linux and macOS layouts are looked for on Linux and macOS only.");
#else
        const QString linuxRoot = dir(QStringLiteral("layout/linux"));
        QDir().mkpath(QDir(linuxRoot).filePath(QStringLiteral("app")));
        const QString linuxExe = QDir(linuxRoot).filePath(QStringLiteral("sony-sdk/toolchain/") + kPubCmdExeName);
        QVERIFY(put(linuxRoot, QStringLiteral("sony-sdk/toolchain/") + kPubCmdExeName, "MZ"));
        for (const QString& chosen : {linuxRoot, QDir(linuxRoot).filePath(QStringLiteral("app")),
                                      QDir(linuxRoot).filePath(QStringLiteral("sony-sdk"))}) {
            const PubToolchain t = locatePubTools(chosen, QString());
            QCOMPARE(t.exe, QFileInfo(linuxExe).absoluteFilePath());
            QCOMPARE(t.toolkitRoot, QFileInfo(QDir(linuxRoot).filePath(QStringLiteral("sony-sdk"))).absoluteFilePath());
        }
        const QString macRoot = dir(QStringLiteral("layout/mac"));
        const QString dotApp = QDir(macRoot).filePath(QStringLiteral("PSVIETHOA FPKG Builder.app"));
        const QString macExe = QDir(dotApp).filePath(QStringLiteral("Contents/Resources/sony-sdk/") + kPubCmdExeName); // flat
        QVERIFY(put(dotApp, QStringLiteral("Contents/Resources/sony-sdk/") + kPubCmdExeName, "MZ"));
        QCOMPARE(locatePubTools(dotApp, QString()).exe, QFileInfo(macExe).absoluteFilePath());
        QCOMPARE(locatePubTools(macRoot, QString()).exe, QFileInfo(macExe).absoluteFilePath());
        // The Wine inside that .app is the first one bundled.
        const QString appWine = QDir(dotApp).filePath(QStringLiteral("Contents/Resources/wine/bin/wine"));
        QVERIFY(bundledWineCandidates(QFileInfo(macExe).absolutePath()).contains(appWine));
#endif
    }

    // A whole build through the fake wine: the prefix is made first, the
    // publisher gets Z: paths for its arguments, TEMP and the project's
    // src_path values, and the package is verified. The source folder has a
    // space and non-ASCII characters and is reached through a symbolic link.
    void buildThroughWine()
    {
#ifdef Q_OS_WIN
        QSKIP("Wine runs Sony's tools on Linux and macOS only.");
#else
        const QString tools = makeWindowsToolkit(QStringLiteral("build/tools"));
        QVERIFY(!tools.isEmpty());
        const QString wineDir = dir(QStringLiteral("build/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const QString real = dir(QStringLiteral("build/Spiele Ü/PPSA01234-app"));
        QVERIFY(makeSimpleDump(real));
        const QString link = m_root.filePath(QStringLiteral("build/linked game"));
        QVERIFY(QFile::link(real, link));
        const QString out = m_root.filePath(QStringLiteral("build/out"));
        QDir(defaultWinePrefix()).removeRecursively();

        FpkgBuildJob job(requestFrom<BuildRequest>({{QStringLiteral("source"), link}, {QStringLiteral("output"), out}}));
        auto r = runJob(job, {{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir},
                               {keys::kPlayGoChunkCount, 4}, {general::keys::kFreeSpaceMarginMiB, 0}});
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().toLogString()));
        const QString pkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        QCOMPARE(r->outputs, QStringList{pkg});
        QVERIFY(checkPackageHeader(pkg).ok);
        QCOMPARE(r->verification, Verification::Passed);

        const QStringList wine = lines(m_wineLog);
        QCOMPARE(count(wine, QStringLiteral("boot ")), 1);
        QVERIFY(wine.first().startsWith(QStringLiteral("boot ")));
        QCOMPARE(count(wine, QStringLiteral("run\t")), 2); // img_create, img_verify
        QVERIFY(winePrefixReady(defaultWinePrefix()));

        const auto runs = publisherRuns();
        QCOMPARE(runs.size(), 2);
        const QJsonArray argv = runs[0].value(QStringLiteral("argv")).toArray();
        QCOMPARE(argv.at(0).toString(), QStringLiteral("img_create"));
        QVERIFY2(argv.at(3).toString().startsWith(QStringLiteral("Z:\\")), qPrintable(argv.at(3).toString()));
        QVERIFY(argv.at(3).toString().endsWith(QStringLiteral(".gp5")));
        QVERIFY(argv.at(4).toString().startsWith(QStringLiteral("Z:\\")));
        QVERIFY(!argv.at(4).toString().contains(u'/'));
        QVERIFY(runs[0].value(QStringLiteral("TEMP")).toString().startsWith(QStringLiteral("Z:\\")));
        const QJsonArray verify = runs[1].value(QStringLiteral("argv")).toArray();
        QCOMPARE(verify.at(0).toString(), QStringLiteral("img_verify"));
        QVERIFY(verify.last().toString().startsWith(QStringLiteral("Z:\\")));

        // A second build starts no second wineboot.
        QFile::remove(m_wineLog);
        const QString out2 = m_root.filePath(QStringLiteral("build/out2"));
        FpkgBuildJob again(requestFrom<BuildRequest>({{QStringLiteral("source"), real}, {QStringLiteral("output"), out2}}));
        auto r2 = runJob(again, {{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir},
                                  {keys::kPlayGoChunkCount, 4}, {general::keys::kFreeSpaceMarginMiB, 0}});
        QVERIFY2(r2.ok(), qPrintable(r2.ok() ? QString() : r2.error().toLogString()));
        QCOMPARE(count(lines(m_wineLog), QStringLiteral("boot ")), 0);
#endif
    }

    // Through Wine the tool's ruler reaches the app in bursts (a 3-minute Mac
    // build showed "about 5 hours left", 2 Dec 2026): while it packs, the bar
    // has no size and there is no time left, whatever ruler lines arrive.
    void packingThroughWineHasNoTimeLeft()
    {
#ifdef Q_OS_WIN
        QSKIP("Wine runs Sony's tools on Linux and macOS only.");
#else
        const QString tools = makeWindowsToolkit(QStringLiteral("eta/tools"));
        QVERIFY(!tools.isEmpty());
        const QString wineDir = dir(QStringLiteral("eta/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const QString game = dir(QStringLiteral("eta/PPSA01234-app"));
        QVERIFY(makeSimpleDump(game));
        setEnv("FAKE_PUBCMD_MODE", QStringLiteral("slow")); // a ruler over about 10 s
        const auto restore = qScopeGuard([] { qunsetenv("FAKE_PUBCMD_MODE"); });
        int packing = 0, sized = 0, timed = 0;
        FpkgBuildJob job(requestFrom<BuildRequest>({{QStringLiteral("source"), game},
                                                    {QStringLiteral("output"), m_root.filePath(QStringLiteral("eta/out"))}}));
        auto r = runJob(job, {{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir},
                              {keys::kPlayGoChunkCount, 4}, {general::keys::kFreeSpaceMarginMiB, 0}},
                        {}, [&](const ProgressSnapshot& s) {
                            if (s.phase != QLatin1String("Packing"))
                                return;
                            ++packing;
                            sized += s.indeterminate ? 0 : 1;
                            timed += (s.etaMs >= 0 || s.jobEtaMs >= 0) ? 1 : 0;
                        });
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().toLogString()));
        QVERIFY(packing > 0);
        QCOMPARE(sized, 0);
        QCOMPARE(timed, 0);
#endif
    }

    // The project's src_path values are Z: paths (kept with the project).
    void projectPathsAreZPaths()
    {
#ifdef Q_OS_WIN
        QSKIP("Wine runs Sony's tools on Linux and macOS only.");
#else
        const QString tools = makeWindowsToolkit(QStringLiteral("gp5/tools"));
        const QString wineDir = dir(QStringLiteral("gp5/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const QString game = dir(QStringLiteral("gp5/My Game/PPSA01234-app"));
        QVERIFY(makeSimpleDump(game));
        const QString out = m_root.filePath(QStringLiteral("gp5/out"));
        FpkgBuildJob job(requestFrom<BuildRequest>({{QStringLiteral("source"), game}, {QStringLiteral("output"), out}}));
        auto r = runJob(job, {{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir}, {keys::kPlayGoChunkCount, 4},
                               {keys::kKeepIntermediate, true}, {general::keys::kFreeSpaceMarginMiB, 0}});
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().toLogString()));
        QString gp5;
        QDirIterator it(out, {QStringLiteral("*.gp5")}, QDir::Files, QDirIterator::Subdirectories);
        if (it.hasNext())
            gp5 = it.next();
        QVERIFY2(!gp5.isEmpty(), "the project was not kept");
        const QString text = QString::fromUtf8(readAll(gp5));
        QVERIFY(text.contains(QStringLiteral("src_path=\"Z:\\")));
        QVERIFY(!text.contains(QStringLiteral("src_path=\"/")));
        // A file taken from the game as it is (param.json is a patched copy).
        QVERIFY2(text.contains(QStringLiteral("\\My Game\\PPSA01234-app\\Data\\A.pak\"")), qPrintable(text.left(3000)));
#endif
    }

    // A cancelled build: the run ends and the prefix's wineserver is stopped.
    void cancelThroughWine()
    {
#ifdef Q_OS_WIN
        QSKIP("Wine runs Sony's tools on Linux and macOS only.");
#else
        const QString tools = makeWindowsToolkit(QStringLiteral("cancel/tools"));
        const QString wineDir = dir(QStringLiteral("cancel/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const QString game = dir(QStringLiteral("cancel/PPSA01234-app"));
        QVERIFY(makeSimpleDump(game));
        EnvVar slow("FAKE_PUBCMD_MODE", "slow");
        CancellationSource cancel;
        std::thread canceller([&] {
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 20000 && !readAll(m_wineLog).contains("img_create"))
                QThread::msleep(50);
            QThread::msleep(500);
            cancel.cancel();
        });
        QElapsedTimer clock;
        clock.start();
        FpkgBuildJob job(requestFrom<BuildRequest>({{QStringLiteral("source"), game},
                                                    {QStringLiteral("output"), m_root.filePath(QStringLiteral("cancel/out"))}}));
        auto r = runJob(job, {{keys::kPubToolsPath, tools}, {keys::kWineExecutable, wineDir}, {keys::kPlayGoChunkCount, 4},
                               {general::keys::kFreeSpaceMarginMiB, 0}},
                        cancel.token());
        canceller.join();
        QVERIFY(!r.ok());
        QVERIFY2(r.error().isCancelled(), qPrintable(r.error().toLogString()));
        QVERIFY2(clock.elapsed() < 9000, "the slow publisher was not stopped");
        QCOMPARE(count(lines(m_wineLog), QStringLiteral("kill ")), 1);
#endif
    }

    // Wine's own failure line fails the run even with exit code 0.
    void wineFailureLineFailsTheRun()
    {
#ifdef Q_OS_WIN
        QSKIP("Wine runs Sony's tools on Linux and macOS only.");
#else
        const QString tools = makeWindowsToolkit(QStringLiteral("failline/tools"));
        const QString wineDir = dir(QStringLiteral("failline/wine"));
        QVERIFY(makeFakeWine(wineDir));
        const PubToolchain tc = locatePublisher(tools, wineDir);
        QVERIFY2(tc.ok(), qPrintable(tc.problems.join(u' ')));
        EnvVar mode("FAKE_WINE_MODE", "failline");
        ToolRunOptions o;
        o.program = tc.exe;
        o.wine = tc.host();
        o.arguments = imgVerifyArgs(QString(32, u'0'), false, m_root.filePath(QStringLiteral("failline/x.pkg")));
        o.workingDirectory = tc.binDir;
        auto r = runPubTool(o, CancellationToken{});
        QVERIFY(r.ok());
        QCOMPARE(r->exitCode, 0);
        QVERIFY(!r->ok());
        QCOMPARE(r->errors, QStringList{QStringLiteral("wine: could not load kernel32.dll, status c0000135")});
        QVERIFY(r->commandLine.contains(QStringLiteral("Z:\\")));
#endif
    }
};

QTEST_GUILESS_MAIN(TstFpkgWine)
#include "tst_fpkg_wine.moc"
