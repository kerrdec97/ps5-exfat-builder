#include "engines/fpkg/WineHost.h"

#include "core/Paths.h"
#include "core/Tr.h"
#include "engines/fpkg/WineDownload.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QStandardPaths>
#include <QScopeGuard>
#include <QThread>

#include <chrono>
#include <tuple>

#ifdef Q_OS_MACOS
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace fw::fpkg {

namespace {

// `text` (an FW_TR_NOOP literal) in English to `english` and in the interface
// language to `shown`.
template <typename... Args>
void note(QStringList& english, QStringList& shown, const QString& text, const Args&... args)
{
    if constexpr (sizeof...(Args) == 0) {
        english << text;
        shown << i18n::translate(text);
    } else {
        english << text.arg(args...);
        shown << i18n::translate(text).arg(args...);
    }
}

QString expandHome(QString path)
{
    if (path == u'~' || path.startsWith(QStringLiteral("~/")))
        path = QDir::home().filePath(path.mid(2));
    return path;
}

bool isProgram(const QString& path)
{
    const QFileInfo fi(path);
    return fi.isFile() && fi.isExecutable();
}

QStringList unique(const QStringList& in)
{
    QStringList out;
    for (const QString& s : in)
        if (!s.isEmpty() && !out.contains(s))
            out << s;
    return out;
}

QMutex& runsMutex()
{
    static QMutex m;
    return m;
}

QHash<QString, int>& runs()
{
    static QHash<QString, int> h;
    return h;
}

QString prefixKey(const QString& prefix)
{
    return QDir::cleanPath(QFileInfo(prefix).absoluteFilePath());
}

QString findWineServer(const QString& wine)
{
    const QDir dir = QFileInfo(wine).absoluteDir();
    QStringList c{dir.filePath(QStringLiteral("wineserver")), dir.filePath(QStringLiteral("wineserver64"))};
    for (const QString& p : c)
        if (isProgram(p))
            return QFileInfo(p).absoluteFilePath();
    for (const QString& name : {QStringLiteral("wineserver"), QStringLiteral("wineserver64")})
        if (const QString p = QStandardPaths::findExecutable(name); !p.isEmpty())
            return p;
#ifndef Q_OS_WIN
    // Debian and Ubuntu keep it out of PATH.
    for (const QString& p : {QStringLiteral("/usr/lib/wine/wineserver64"), QStringLiteral("/usr/lib/wine/wineserver"),
                             QStringLiteral("/usr/lib64/wine/wineserver")})
        if (isProgram(p))
            return p;
#endif
    return {};
}

} // namespace

QString toWinePath(const QString& posixPath)
{
    if (!posixPath.startsWith(u'/'))
        return posixPath;
    QString clean = QDir::cleanPath(posixPath);
    clean.replace(u'/', u'\\');
    return QStringLiteral("Z:") + clean;
}

QString fromWinePath(const QString& winePath)
{
    if (winePath.size() < 2 || winePath.at(0).toUpper() != u'Z' || winePath.at(1) != u':')
        return winePath;
    QString rest = winePath.mid(2);
    rest.replace(u'\\', u'/');
    if (!rest.startsWith(u'/'))
        rest.prepend(u'/');
    return QDir::cleanPath(rest);
}

bool isWindowsProgram(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    return f.read(2) == QByteArrayLiteral("MZ");
}

bool needsWine(const QString& program)
{
#ifdef Q_OS_WIN
    Q_UNUSED(program);
    return false;
#else
    return !program.isEmpty() && isWindowsProgram(program);
#endif
}

QStringList wineCandidatesFor(const QString& configured)
{
    if (configured.trimmed().isEmpty())
        return {};
    const QFileInfo fi(expandHome(QDir::cleanPath(QDir::fromNativeSeparators(configured.trimmed()))));
    if (fi.isFile())
        return {fi.absoluteFilePath()};
    const QDir d(fi.absoluteFilePath());
    return {d.filePath(QStringLiteral("wine")),
            d.filePath(QStringLiteral("bin/wine")),
            d.filePath(QStringLiteral("wine/bin/wine")),
            d.filePath(QStringLiteral("Contents/Resources/wine/bin/wine")),
            d.filePath(QStringLiteral("wine64")),
            d.filePath(QStringLiteral("bin/wine64"))};
}

QStringList bundledWineCandidates(const QString& toolBinDir)
{
    QStringList c;
    if (!toolBinDir.isEmpty()) {
        QDir dir(QFileInfo(toolBinDir).absoluteFilePath());
        for (int level = 0; level < 5; ++level) {
            c << dir.filePath(QStringLiteral("wine/bin/wine"));
            if (!dir.cdUp())
                break;
        }
    }
    if (QCoreApplication::instance())
        c << QDir(Paths::bundledToolsDir()).filePath(QStringLiteral("wine/bin/wine")) << QDir(Paths::resourceDir()).filePath(QStringLiteral("wine/bin/wine"));
    return unique(c);
}

namespace {
QMutex& candidatesMutex()
{
    static QMutex m;
    return m;
}
std::optional<QStringList>& candidatesOverride()
{
    static std::optional<QStringList> c;
    return c;
}
} // namespace

void setSystemWineCandidatesForTests(const std::optional<QStringList>& candidates)
{
    QMutexLocker lock(&candidatesMutex());
    candidatesOverride() = candidates;
}

QStringList defaultSystemWineCandidates()
{
    {
        QMutexLocker lock(&candidatesMutex());
        if (candidatesOverride())
            return *candidatesOverride();
    }
#if defined(Q_OS_MACOS)
    return {QStringLiteral("/Applications/Wine Stable.app/Contents/Resources/wine/bin/wine"),
            QStringLiteral("/Applications/Wine Devel.app/Contents/Resources/wine/bin/wine"),
            QStringLiteral("/Applications/Wine Staging.app/Contents/Resources/wine/bin/wine"),
            QStringLiteral("/opt/homebrew/bin/wine"),
            QStringLiteral("/usr/local/bin/wine"),
            QStringLiteral("/usr/local/bin/wine64")};
#elif defined(Q_OS_WIN)
    return {};
#else
    return {QStringLiteral("/usr/bin/wine"),
            QStringLiteral("/usr/bin/wine64"),
            QStringLiteral("/usr/local/bin/wine"),
            QStringLiteral("/usr/local/bin/wine64"),
            QStringLiteral("/usr/lib/wine/wine64"),
            QStringLiteral("/usr/lib64/wine/wine64"),
            QStringLiteral("/opt/wine-stable/bin/wine"),
            QStringLiteral("/opt/wine-staging/bin/wine"),
            QStringLiteral("/opt/wine-devel/bin/wine")};
#endif
}

QString defaultWinePrefix()
{
    return QDir(Paths::localDir()).filePath(QStringLiteral("wine-prefix"));
}

bool rosettaMissing()
{
#ifdef Q_OS_MACOS
    // hw.optional.arm64 is 1 on Apple Silicon, also for a program that runs
    // under Rosetta itself.
    int arm64 = 0;
    size_t size = sizeof(arm64);
    if (sysctlbyname("hw.optional.arm64", &arm64, &size, nullptr, 0) != 0 || arm64 != 1)
        return false;
    return !QFileInfo::exists(kRosettaRuntime);
#else
    return false;
#endif
}

WineHost locateWine(const WineSearch& search, const QString& prefix)
{
    WineHost h;
    h.prefix = prefix;
    const auto found = [&](const QString& path, const QString& by) {
        h.wine = QFileInfo(path).absoluteFilePath();
        h.foundBy = by;
    };
    // A configured place that has no Wine is an error, as for the other tools:
    // the search does not go on behind the user's back.
    const QString settingsPage = FW_TR_NOOP("Settings > Tools");
    for (const auto& [base, by, where, shownWhere] :
         {std::tuple{search.configured, QStringLiteral("setting"), settingsPage, i18n::translate(settingsPage)},
          std::tuple{search.envValue, kWineEnvVar, kWineEnvVar, kWineEnvVar}}) {
        if (base.trimmed().isEmpty() || !h.wine.isEmpty())
            continue;
        for (const QString& c : wineCandidatesFor(base))
            if (isProgram(c)) {
                found(c, by);
                break;
            }
        if (h.wine.isEmpty()) {
            const QString text = FW_TR_NOOP("Wine was not found at %1 (%2). Choose the wine program, or leave the "
                                            "setting empty to search for it.");
            const QString path = QDir::toNativeSeparators(base.trimmed());
            h.problems << text.arg(path, where);
            h.shownProblems << i18n::translate(text).arg(path, shownWhere);
            return h;
        }
    }
    if (h.wine.isEmpty())
        for (const QString& c : search.bundled)
            if (isProgram(c)) {
                found(c, QStringLiteral("bundled"));
                break;
            }
    if (h.wine.isEmpty())
        for (const QString& c : search.downloaded)
            if (isProgram(c)) {
                found(c, QStringLiteral("downloaded"));
                break;
            }
    if (h.wine.isEmpty())
        for (const QString& c : search.system)
            if (isProgram(c)) {
                found(c, QStringLiteral("system"));
                break;
            }
    if (h.wine.isEmpty())
        for (const QString& name : search.pathNames)
            if (const QString p = QStandardPaths::findExecutable(name, search.pathDirs); !p.isEmpty()) {
                found(p, QStringLiteral("PATH"));
                break;
            }
    if (h.wine.isEmpty() && search.downloadOffered) {
        h.downloadOffered = true;
        note(h.problems, h.shownProblems,
             FW_TR_NOOP("Wine is not downloaded yet. Sony's Publishing Tools are Windows programs: download Wine once "
                        "(about %1 MB) in Settings > Tools, or choose your own wine program there."),
             wineDownloadMegabytes());
        return h;
    }
    if (h.wine.isEmpty()) {
        note(h.problems, h.shownProblems,
             FW_TR_NOOP("Wine was not found. Sony's Publishing Tools are Windows programs: install Wine (Linux: "
                        "your distribution's wine package; macOS: Wine Stable from WineHQ or Homebrew) or choose "
                        "the wine program in Settings > Tools."));
        return h;
    }
    h.wineserver = findWineServer(h.wine);
    if (rosettaMissing()) {
        h.rosettaMissing = true;
        note(h.problems, h.shownProblems,
             FW_TR_NOOP("Wine needs Rosetta 2 on this Mac. Install it (in Terminal: softwareupdate "
                        "--install-rosetta), then check again."));
    }
    return h;
}

WineHost locateWineFor(const QString& toolBinDir, const QString& configured)
{
    WineSearch s;
    s.configured = configured;
    s.envValue = qEnvironmentVariable(kWineEnvVar.toLatin1().constData());
    s.bundled = bundledWineCandidates(toolBinDir);
    if (winePolicy() == WinePolicy::Download) {
        if (const QString downloaded = downloadedWineProgram(); !downloaded.isEmpty())
            s.downloaded << downloaded;
        s.downloadOffered = true;
    }
    s.system = defaultSystemWineCandidates();
    return locateWine(s);
}

bool winePrefixReady(const QString& prefix)
{
    return !prefix.isEmpty() && QFileInfo(QDir(prefix).filePath(QStringLiteral("system.reg"))).isFile();
}

QProcessEnvironment wineEnvironment(const QProcessEnvironment& base, const QString& prefix)
{
    QProcessEnvironment env = base;
    env.insert(QStringLiteral("WINEPREFIX"), QDir::toNativeSeparators(prefix));
    env.insert(QStringLiteral("WINEDEBUG"), QStringLiteral("-all"));
    env.insert(QStringLiteral("WINEDLLOVERRIDES"), kWineDllOverrides);
    return env;
}

void wrapForWine(ProcessSpec& spec, const WineHost& host)
{
    QStringList args{QDir::fromNativeSeparators(spec.program)};
    for (const QString& a : std::as_const(spec.arguments))
        args << toWinePath(a);
    spec.program = host.wine;
    spec.arguments = args;
    spec.environment = wineEnvironment(spec.environment, host.prefix);
    for (const QString& k : {QStringLiteral("TEMP"), QStringLiteral("TMP")})
        if (spec.environment.contains(k))
            spec.environment.insert(k, toWinePath(spec.environment.value(k)));
}

Status ensureWinePrefix(const WineHost& host, const CancellationToken& token, const Log& log, int timeoutMs)
{
    if (!host.ok())
        return Error(ErrorCode::DependencyMissing, host.problems.join(u' '));
    QElapsedTimer clock;
    clock.start();
    // One prefix is created at a time; a caller that waits can still be cancelled.
    static QMutex mutex;
    while (!mutex.tryLock(250)) {
        if (token.isCancelled())
            return Error::cancelled();
    }
    const auto unlock = qScopeGuard([] { mutex.unlock(); });
    if (winePrefixReady(host.prefix))
        return success();
    const QString parent = QFileInfo(host.prefix).absolutePath();
    if (!QDir().mkpath(parent))
        return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1 for the Wine prefix.").arg(parent));
    log.info(QStringLiteral("Creating the app's Wine prefix %1 (once; this can take a minute).").arg(host.prefix));
    const QProcessEnvironment env = wineEnvironment(QProcessEnvironment::systemEnvironment(), host.prefix);
    ProcessSpec boot;
    boot.program = host.wine;
    boot.arguments = {QStringLiteral("wineboot.exe"), QStringLiteral("--init")};
    boot.workingDirectory = parent;
    boot.environment = env;
    boot.timeout = std::chrono::milliseconds(timeoutMs);
    auto r = runProcess(boot, token);
    if (!r.ok())
        return Error(ErrorCode::ExternalToolFailed, QStringLiteral("Wine could not be started: %1").arg(r.error().message),
                     r.error().detail);
    if (r->cancelled)
        return Error::cancelled();
    // The registry files are written when the prefix's wineserver ends.
    if (!host.wineserver.isEmpty()) {
        ProcessSpec wait;
        wait.program = host.wineserver;
        wait.arguments = {QStringLiteral("-w")};
        wait.workingDirectory = parent;
        wait.environment = env;
        wait.timeout = std::chrono::milliseconds(std::max<qint64>(10000, timeoutMs - clock.elapsed()));
        auto w = runProcess(wait, token);
        if (w.ok() && w->cancelled)
            return Error::cancelled();
    }
    while (!winePrefixReady(host.prefix) && clock.elapsed() < timeoutMs) {
        if (token.isCancelled())
            return Error::cancelled();
        QThread::msleep(250);
    }
    if (!winePrefixReady(host.prefix)) {
        const QString out = r->output.trimmed().right(600);
        return Error(ErrorCode::ExternalToolFailed,
                     QStringLiteral("The Wine prefix %1 could not be created (wineboot exit code %2).")
                         .arg(host.prefix)
                         .arg(r->exitCode),
                     out);
    }
    log.info(QStringLiteral("Wine prefix ready (%1 s).").arg(clock.elapsed() / 1000));
    return success();
}

int activeWineRuns(const QString& prefix)
{
    QMutexLocker lock(&runsMutex());
    return runs().value(prefixKey(prefix), 0);
}

WineRunScope::WineRunScope(QString prefix) : m_prefix(prefixKey(prefix))
{
    QMutexLocker lock(&runsMutex());
    ++runs()[m_prefix];
}

WineRunScope::~WineRunScope()
{
    QMutexLocker lock(&runsMutex());
    if (--runs()[m_prefix] <= 0)
        runs().remove(m_prefix);
}

bool stopWineServerIfIdle(const WineHost& host, const Log& log)
{
    if (host.wineserver.isEmpty() || activeWineRuns(host.prefix) > 0)
        return false;
    ProcessSpec kill;
    kill.program = host.wineserver;
    kill.arguments = {QStringLiteral("-k")};
    kill.workingDirectory = QFileInfo(host.prefix).absolutePath();
    kill.environment = wineEnvironment(QProcessEnvironment::systemEnvironment(), host.prefix);
    kill.timeout = std::chrono::milliseconds(15000);
    CancellationSource never;
    (void)runProcess(kill, never.token());
    log.info(QStringLiteral("Stopped the Wine processes of the app's prefix (wineserver -k)."));
    return true;
}

bool isWineFailureLine(const QString& line)
{
    const QString s = line.trimmed();
    if (!s.startsWith(QStringLiteral("wine:")))
        return false;
    static const char* const notices[] = {"created the configuration directory", "configuration in", "has been updated"};
    for (const char* n : notices)
        if (s.contains(QLatin1String(n), Qt::CaseInsensitive))
            return false;
    return true;
}

} // namespace fw::fpkg
