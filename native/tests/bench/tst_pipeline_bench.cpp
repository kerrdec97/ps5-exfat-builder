// End-to-end benchmark: whole queue jobs (build, verify, extract, convert,
// compare, zstd packs, archives as sources) on a synthetic game, measured the
// way a user waits for them.
//
// One case per run of this program gives clean numbers for the process:
// wall time, CPU time (user + kernel, all threads), peak memory, bytes the
// process asked the system to read and write, and the time of every phase.
// Each finished case is one JSON line in FW_PIPE_OUT.
//
//   FW_PIPE_WORK    folder for the synthetic game and the outputs (kept, so
//                   the game is made once); unset: a small game in a
//                   temporary folder, one quick pass over every case as a test
//   FW_PIPE_CASES   case names, comma separated (see kCases below)
//   FW_PIPE_MIB     size of the synthetic game (default 1024)
//   FW_PIPE_SMALL   number of small files in it (default 4000)
//   FW_PIPE_REPEAT  runs of each case (default 1)
//   FW_PIPE_COLD=1  drops the inputs from the system's file cache first
//                   (Windows: opening a file unbuffered does that)
//   FW_PIPE_OUT     file the JSON lines are appended to
//   FW_PIPE_LABEL   free text copied into every line ("baseline", "after")
//   FW_PIPE_SET     other settings: "exfat.extractParallel=true;pfs.threads=4"
//   FW_BENCH_MODE / FW_BENCH_THREADS / FW_BENCH_BUFFER_MIB as in the other
//                   benchmarks (engines/BenchSettings.h)
//
// All data is synthetic. No timing is asserted: a slow machine is no failure.

#include "core/FileUtil.h"
#include "core/Settings.h"
#include "core/Zip.h"
#include "engines/BenchSettings.h"
#include "engines/general/Module.h"
#include "support/TestRegistry.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

using namespace fw;

namespace {

constexpr qint64 kMiB = 1024 * 1024;

qint64 envInt(const char* name, qint64 fallback)
{
    bool ok = false;
    const qint64 v = qEnvironmentVariable(name).toLongLong(&ok);
    return ok && v >= 0 ? v : fallback;
}

// ---- what the process used ------------------------------------------------------------

struct Usage {
    double cpuSeconds = 0;
    qint64 peakBytes = 0; // over the life of the process
    qint64 readBytes = 0;
    qint64 writtenBytes = 0;
};

Usage usageNow()
{
    Usage u;
#ifdef Q_OS_WIN
    const HANDLE me = GetCurrentProcess();
    FILETIME created, ended, kernel, user;
    if (GetProcessTimes(me, &created, &ended, &kernel, &user)) {
        const auto s = [](const FILETIME& t) { return double((quint64(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 1e7; };
        u.cpuSeconds = s(kernel) + s(user);
    }
    PROCESS_MEMORY_COUNTERS mem{};
    if (K32GetProcessMemoryInfo(me, &mem, sizeof mem))
        u.peakBytes = qint64(mem.PeakWorkingSetSize);
    IO_COUNTERS io{};
    if (GetProcessIoCounters(me, &io)) {
        u.readBytes = qint64(io.ReadTransferCount);
        u.writtenBytes = qint64(io.WriteTransferCount);
    }
#else
    rusage r{};
    getrusage(RUSAGE_SELF, &r);
    const auto s = [](const timeval& t) { return double(t.tv_sec) + double(t.tv_usec) / 1e6; };
    u.cpuSeconds = s(r.ru_utime) + s(r.ru_stime);
#ifdef Q_OS_MACOS
    u.peakBytes = qint64(r.ru_maxrss);
#else
    u.peakBytes = qint64(r.ru_maxrss) * 1024;
    QFile io(QStringLiteral("/proc/self/io"));
    if (io.open(QIODevice::ReadOnly))
        for (const QByteArray& line : io.readAll().split('\n')) {
            if (line.startsWith("rchar: "))
                u.readBytes = line.mid(7).toLongLong();
            else if (line.startsWith("wchar: "))
                u.writtenBytes = line.mid(7).toLongLong();
        }
#endif
#endif
    return u;
}

// Drops `path` (a file, or every file of a folder) from the file cache.
void dropFromCache(const QString& path)
{
#ifdef Q_OS_WIN
    const auto one = [](const QString& p) {
        const QString n = QDir::toNativeSeparators(toLongPath(p));
        const HANDLE h = CreateFileW(reinterpret_cast<const wchar_t*>(n.utf16()), GENERIC_READ,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_NO_BUFFERING, nullptr);
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    };
    if (QFileInfo(path).isFile())
        return one(path);
    QDirIterator it(path, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext())
        one(it.next());
#else
    Q_UNUSED(path);
#endif
}

// ---- the synthetic game ---------------------------------------------------------------

struct Rng {
    quint64 s;
    quint64 next()
    {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
};

// One 64 KiB block of what game files hold: about half is already packed
// (noise), the rest is vertex-like records, tables and text, a little is empty.
void fillBlock(char* p, qint64 n, quint64 seed)
{
    Rng r{seed * 0x9E3779B97F4A7C15ull + 0x1234567};
    for (int i = 0; i < 4; ++i)
        r.next();
    const int kind = int(r.next() % 100);
    if (kind < 50) { // packed
        for (qint64 i = 0; i + 8 <= n; i += 8) {
            const quint64 v = r.next();
            std::memcpy(p + i, &v, 8);
        }
        for (qint64 i = n & ~qint64(7); i < n; ++i)
            p[i] = char(r.next());
    } else if (kind < 75) { // 16-byte records: slowly changing numbers with noisy low bytes
        quint32 a = quint32(r.next()), b = quint32(r.next());
        for (qint64 i = 0; i < n; ++i) {
            const qint64 in = i & 15;
            if (in == 0) {
                a += quint32(r.next() & 0x3FF);
                b ^= quint32(r.next() & 0xFF);
            }
            p[i] = in < 4 ? char(a >> (8 * in)) : in < 8 ? char(b >> (8 * (in - 4))) : in < 12 ? char(0x3F - (in & 1)) : char(0);
        }
    } else if (kind < 95) { // text and tables
        static const char* const words[] = {"texture", "mesh_", "0x00FF", "material", "\r\n", "animation", "=", "level/", "\t",
                                            "shader", ".bin", "sound_", "1.0000", "0.5", "index", " "};
        qint64 i = 0;
        while (i < n) {
            const char* w = words[r.next() & 15];
            for (; *w && i < n; ++w)
                p[i++] = *w;
            if (i < n && (r.next() & 3) == 0)
                p[i++] = char('0' + r.next() % 10);
        }
    } else {
        std::memset(p, 0, size_t(n));
    }
}

bool writeGameFile(const QString& path, qint64 size, quint64 seed)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    std::vector<char> buf(size_t(std::min<qint64>(16 * kMiB, std::max<qint64>(size, 1))));
    for (qint64 off = 0; off < size;) {
        const qint64 take = std::min<qint64>(qint64(buf.size()), size - off);
        const int parts = int(std::max(1u, std::min(16u, std::thread::hardware_concurrency())));
        const qint64 blocks = (take + 65535) / 65536;
        std::vector<std::thread> t;
        for (int k = 0; k < parts && k < blocks; ++k)
            t.emplace_back([&, k] {
                for (qint64 b = k; b < blocks; b += parts)
                    fillBlock(buf.data() + b * 65536, std::min<qint64>(65536, take - b * 65536), seed + quint64(off / 65536 + b));
            });
        for (auto& x : t)
            x.join();
        if (f.write(buf.data(), take) != take)
            return false;
        off += take;
    }
    return true;
}

const QByteArray kParamJson = R"({"applicationCategoryType":0,"contentId":"UP0000-PPSA00001_00-BENCHMARK0000000","contentVersion":"01.000.000","localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Pipeline Bench"}},"masterVersion":"01.00","requiredSystemSoftwareVersion":"0x0400000000000000","sdkVersion":"0x0400000000000000","titleId":"PPSA00001"})";

// Half of the bytes in four big files, most of the rest in 24 medium ones and
// `small` small ones in nested folders, as unpacked dumps look.
bool makeGame(const QString& root, qint64 bytes, int small)
{
    const QString stamp = root + QStringLiteral(".ready");
    const QByteArray want = QByteArray::number(bytes) + '/' + QByteArray::number(small) + "/v2";
    QFile s(stamp);
    if (s.open(QIODevice::ReadOnly) && s.readAll() == want)
        return true;
    s.close();
    QDir(root).removeRecursively();
    if (!fwtest::writeTextFile(root + QStringLiteral("/sce_sys/param.json"), kParamJson)
        || !writeGameFile(root + QStringLiteral("/eboot.bin"), 24 * kMiB < bytes / 8 ? 24 * kMiB : bytes / 8, 7)
        || !writeGameFile(root + QStringLiteral("/sce_sys/icon0.png"), 300000, 8))
        return false;
    for (int i = 0; i < 4; ++i)
        if (!writeGameFile(root + QStringLiteral("/data/archive_%1.pak").arg(i), bytes / 8, quint64(100000 + i * 1000000)))
            return false;
    for (int i = 0; i < 24; ++i)
        if (!writeGameFile(root + QStringLiteral("/data/level%1/stream.bin").arg(i), bytes * 3 / 8 / 24, quint64(20000000 + i * 100000)))
            return false;
    const qint64 rest = bytes / 8;
    for (int i = 0; i < small; ++i) {
        const qint64 size = std::max<qint64>(1, rest / small / 2 + (i * 7919LL) % std::max<qint64>(1, rest / small));
        if (!writeGameFile(root + QStringLiteral("/assets/g%1/f%2_%3.dat").arg(i % 40).arg(i).arg(i % 7), size, quint64(90000000 + i * 64)))
            return false;
    }
    QFile w(stamp);
    return w.open(QIODevice::WriteOnly) && w.write(want) == want.size();
}

} // namespace

class TestPipelineBench : public QObject {
    Q_OBJECT

private:
    // What a case needs before it is timed, the job, and which file or folder
    // it reads (for a cold run) and makes.
    struct Case {
        const char* name;
        QString kind;
        QJsonObject params;
        QStringList inputs;
        QString output;
        QVariantMap settings;
        const char* needs = nullptr; // a case whose output this one reads
    };

    QString game() const { return m_root + QStringLiteral("/game"); }
    QString out(const char* n) const { return m_root + QStringLiteral("/out/") + QLatin1String(n); }

    std::vector<Case> cases() const
    {
        const QString zip = m_root + QStringLiteral("/game.zip"), seven = m_root + QStringLiteral("/game.7z");
        const auto build = [](const QString& source, const QString& output, const char* format = nullptr) {
            QJsonObject o{{"source", source}, {"output", output}};
            if (format)
                o.insert(QStringLiteral("format"), QLatin1String(format));
            return o;
        };
        const auto level = [](int l) { return QVariantMap{{QStringLiteral("pfs.compressionLevel"), l}}; };
        const QString exfat = out("a.exfat"), ffpkg = out("a.ffpkg"), ffpfs = out("a.ffpfs"), ffpfsc = out("a.ffpfsc");
        const QString x = m_root + QStringLiteral("/x/");
        return {
            {"exfat-build", "image.exfat.build", build(game(), exfat), {game()}, exfat, {}},
            {"ffpkg-build", "image.ffpkg.build", build(game(), ffpkg), {game()}, ffpkg, {}},
            {"ffpfs-build", "image.pfs.build", build(game(), ffpfs, "ffpfs"), {game()}, ffpfs, {}},
            {"ffpfsc6-build", "image.pfs.build", build(game(), ffpfsc, "ffpfsc"), {game()}, ffpfsc, level(6)},
            {"ffpfsc9-build", "image.pfs.build", build(game(), out("a9.ffpfsc"), "ffpfsc"), {game()}, out("a9.ffpfsc"), level(9)},
            {"ffpfsc1-build", "image.pfs.build", build(game(), out("a1.ffpfsc"), "ffpfsc"), {game()}, out("a1.ffpfsc"), level(1)},
            {"exfat-verify", "image.exfat.verify", {{"image", exfat}}, {exfat}, {}, {}, "exfat-build"},
            {"exfat-compare", "image.exfat.verify", {{"image", exfat}, {"source", game()}}, {exfat, game()}, {}, {}, "exfat-build"},
            {"ffpkg-verify", "image.ffpkg.verify", {{"image", ffpkg}}, {ffpkg}, {}, {}, "ffpkg-build"},
            {"ffpfs-verify", "image.pfs.verify", {{"image", ffpfs}}, {ffpfs}, {}, {}, "ffpfs-build"},
            {"ffpfsc-verify", "image.pfs.verify", {{"image", ffpfsc}}, {ffpfsc}, {}, {}, "ffpfsc6-build"},
            {"exfat-extract", "image.exfat.extract", {{"image", exfat}, {"output", x + "exfat"}}, {exfat}, x + "exfat", {}, "exfat-build"},
            {"ffpkg-extract", "image.ffpkg.extract", {{"image", ffpkg}, {"output", x + "ffpkg"}}, {ffpkg}, x + "ffpkg", {}, "ffpkg-build"},
            {"ffpfs-extract", "image.pfs.extract", {{"image", ffpfs}, {"output", x + "ffpfs"}, {"deep", true}}, {ffpfs}, x + "ffpfs", {}, "ffpfs-build"},
            {"ffpfsc-extract", "image.pfs.extract", {{"image", ffpfsc}, {"output", x + "ffpfsc"}, {"deep", true}}, {ffpfsc}, x + "ffpfsc", {}, "ffpfsc6-build"},
            {"exfat-to-ffpfsc", "image.convert", {{"image", exfat}, {"format", "ffpfsc"}, {"output", out("c.ffpfsc")}}, {exfat}, out("c.ffpfsc"), level(6), "exfat-build"},
            {"ffpfsc-to-exfat", "image.convert", {{"image", ffpfsc}, {"format", "exfat"}, {"output", out("c.exfat")}}, {ffpfsc}, out("c.exfat"), {}, "ffpfsc6-build"},
            {"ffpkg-to-exfat", "image.convert", {{"image", ffpkg}, {"format", "exfat"}, {"output", out("d.exfat")}}, {ffpkg}, out("d.exfat"), {}, "ffpkg-build"},
            {"compare", "image.compare", {{"a", exfat}, {"b", game()}, {"depth", "full"}}, {exfat, game()}, {}, {}, "exfat-build"},
            {"zstd-pack", "ampr.pack", {{"source", game()}, {"output", x + "packed"}}, {game()}, x + "packed", {}},
            {"zstd-unpack", "game.extract", {{"source", x + "packed"}, {"output", x + "unpacked"}}, {x + "packed"}, x + "unpacked", {}, "zstd-pack"},
            {"zip-to-exfat", "image.exfat.build", build(zip, out("z.exfat")), {zip}, out("z.exfat"), {}, "make-zip"},
            {"zip-to-ffpfsc", "image.pfs.build", build(zip, out("z.ffpfsc"), "ffpfsc"), {zip}, out("z.ffpfsc"), level(6), "make-zip"},
            {"7z-to-exfat", "image.exfat.build", build(seven, out("s.exfat")), {seven}, out("s.exfat"), {}, "make-7z"},
            {"exfat-build-sha", "image.exfat.build", build(game(), out("f.exfat")), {game()}, out("f.exfat"),
             {{general::keys::kWriteFingerprint, true}}},
        };
    }

    const Case* find(const std::vector<Case>& all, const QString& name) const
    {
        for (const Case& c : all)
            if (name == QLatin1String(c.name))
                return &c;
        return nullptr;
    }

    // Removes what an earlier run of the case left.
    static void clear(const QString& path)
    {
        if (path.isEmpty())
            return;
        QFile::remove(path);
        QFile::remove(path + QStringLiteral(".sha256"));
        if (QFileInfo(path).isDir())
            QDir(path).removeRecursively();
    }

    QString makeZip()
    {
        const QString path = m_root + QStringLiteral("/game.zip");
        if (QFileInfo::exists(path))
            return {};
        zip::Writer w;
        if (auto st = w.open(path); !st.ok())
            return st.error().toLogString();
        QDirIterator it(game(), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString p = it.next();
            auto st = w.addFile(QStringLiteral("PPSA00001/") + QDir(game()).relativeFilePath(p), p, zip::Method::Deflate, CancellationToken());
            if (!st.ok())
                return st.error().toLogString();
        }
        const auto st = w.finish();
        return st.ok() ? QString() : st.error().toLogString();
    }

    Result<JobOutcome> runJob(const Case& c, QJsonObject* phases)
    {
        FW_TRY_ASSIGN(auto job, m_registry->jobs.create(c.kind, c.params));
        QTemporaryDir temp(m_root + QStringLiteral("/tmp-XXXXXX"));
        ProgressSnapshot last;
        std::mutex mutex;
        ProgressReporter reporter([&](const ProgressSnapshot& s) {
            std::lock_guard lock(mutex);
            if (s.sequence >= last.sequence)
                last = s;
        }, 20);
        const SettingsValues settings = m_store->snapshot().withOverrides(c.settings);
        JobContext ctx{QStringLiteral("bench"), CancellationToken(), &reporter, Log(QStringLiteral("bench")), settings, temp.path()};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
        FW_TRY(job->validate(ctx.settings));
        auto r = job->run(ctx);
        std::lock_guard lock(mutex);
        for (qsizetype i = 0; i < last.phaseNames.size() && i < last.phaseMs.size(); ++i)
            phases->insert(last.phaseNames[i], double(last.phaseMs[i]) / 1000.0);
        return r;
    }

    void prepare(const std::vector<Case>& all, const char* needs)
    {
        if (!needs)
            return;
        const QByteArray what(needs);
        if (what == "make-zip") {
            const QString why = makeZip();
            QVERIFY2(why.isEmpty(), qPrintable(why));
            return;
        }
        if (what == "make-7z")
            return; // made by hand; without it the case is left out
        const Case* c = find(all, QLatin1String(needs));
        QVERIFY(c);
        if (QFileInfo::exists(c->output))
            return;
        prepare(all, c->needs);
        QJsonObject ignored;
        const auto r = runJob(*c, &ignored);
        QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_appData.isValid());
        fwtest::isolateAppData(m_appData);
        m_root = qEnvironmentVariable("FW_PIPE_WORK");
        m_quick = m_root.isEmpty();
        if (m_quick) {
            QVERIFY(m_work.isValid());
            m_root = m_work.path();
        }
        QDir().mkpath(m_root + QStringLiteral("/out"));
        QDir().mkpath(m_root + QStringLiteral("/x"));
        m_registry = std::make_unique<fwtest::Registry>();
        m_store = std::make_unique<SettingsStore>(m_registry->schema, m_appData.filePath(QStringLiteral("settings.json")));
        (void)m_store->load();
        (void)m_store->setValue(general::keys::kFreeSpaceMarginMiB, 0);
        (void)m_store->setValue(general::keys::kAutoRetryCount, 0);
        // Any other setting: FW_PIPE_SET="exfat.extractParallel=true;exfat.extractThreads=8".
        for (const QString& pair : qEnvironmentVariable("FW_PIPE_SET").split(u';', Qt::SkipEmptyParts)) {
            const Status set = m_store->setValue(pair.section(u'=', 0, 0).trimmed(), pair.section(u'=', 1).trimmed());
            QVERIFY2(set.ok(), qPrintable(pair));
        }
        const auto perf = benchsettings::fromEnvironment();
        QVERIFY2(perf.problem.isEmpty(), qPrintable(perf.problem));
        (void)m_store->setValue(general::keys::kPerformanceMode, perf.mode);
        (void)m_store->setValue(general::keys::kWorkerThreads, int(envInt("FW_BENCH_THREADS", 0)));
        (void)m_store->setValue(general::keys::kIoBufferMiB, int(perf.bufferBytes / kMiB));
        m_threads = perf.threads;
        m_mib = m_quick ? 12 : envInt("FW_PIPE_MIB", 1024);
        QVERIFY(makeGame(game(), m_mib * kMiB, m_quick ? 60 : int(envInt("FW_PIPE_SMALL", 4000))));
    }

    void bench()
    {
        const auto all = cases();
        QStringList names = qEnvironmentVariable("FW_PIPE_CASES").split(u',', Qt::SkipEmptyParts);
        if (names.isEmpty())
            for (const Case& c : all)
                names << QLatin1String(c.name);
        const bool cold = qEnvironmentVariable("FW_PIPE_COLD") == u"1";
        const int repeat = m_quick ? 1 : int(std::max<qint64>(1, envInt("FW_PIPE_REPEAT", 1)));
        for (const QString& name : std::as_const(names)) {
            const Case* c = find(all, name);
            QVERIFY2(c, qPrintable(QStringLiteral("no case called ") + name));
            if (qstrcmp(c->needs, "make-7z") == 0 && !QFileInfo::exists(c->inputs.value(0))) {
                qInfo("%s left out: there is no %s", c->name, qPrintable(c->inputs.value(0)));
                continue;
            }
            prepare(all, c->needs);
            if (QTest::currentTestFailed())
                return;
            for (int r = 0; r < repeat; ++r) {
                clear(c->output);
                if (cold)
                    for (const QString& in : c->inputs)
                        dropFromCache(in);
                QJsonObject phases;
                const Usage before = usageNow();
                QElapsedTimer t;
                t.start();
                const auto res = runJob(*c, &phases);
                const double wall = double(t.nsecsElapsed()) / 1e9;
                const Usage after = usageNow();
                QVERIFY2(res.ok(), res.ok() ? "" : qPrintable(name + u": " + res.error().toLogString()));
                QVERIFY2(res->verification != Verification::Failed, qPrintable(name + u": " + res->verificationDetail));
                const double cpu = after.cpuSeconds - before.cpuSeconds;
                QJsonObject line{{"label", qEnvironmentVariable("FW_PIPE_LABEL")},
                                 {"case", name},
                                 {"mib", double(m_mib)},
                                 {"cold", cold},
                                 {"threads", m_threads},
                                 {"seconds", wall},
                                 {"mibPerSecond", wall > 0 ? double(m_mib) / wall : 0},
                                 {"cpuSeconds", cpu},
                                 {"peakMiB", double(after.peakBytes) / double(kMiB)},
                                 {"readMiB", double(after.readBytes - before.readBytes) / double(kMiB)},
                                 {"writtenMiB", double(after.writtenBytes - before.writtenBytes) / double(kMiB)},
                                 {"outputMiB", QFileInfo(c->output).isFile() ? double(QFileInfo(c->output).size()) / double(kMiB) : 0},
                                 {"verification", verificationName(res->verification)},
                                 {"phases", phases}};
                qInfo("%-18s %7.2f s %8.0f MiB/s  cpu %6.1f s  peak %5.0f MiB  read %6.0f  written %6.0f MiB  %s", c->name, wall,
                      double(m_mib) / wall, cpu, double(after.peakBytes) / double(kMiB), line["readMiB"].toDouble(),
                      line["writtenMiB"].toDouble(), QJsonDocument(phases).toJson(QJsonDocument::Compact).constData());
                const QString file = qEnvironmentVariable("FW_PIPE_OUT");
                if (!file.isEmpty()) {
                    QFile f(file);
                    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Append));
                    f.write(QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n');
                }
            }
        }
    }

private:
    QTemporaryDir m_appData;
    QTemporaryDir m_work;
    QString m_root;
    bool m_quick = true;
    qint64 m_mib = 0;
    int m_threads = 1;
    std::unique_ptr<fwtest::Registry> m_registry;
    std::unique_ptr<SettingsStore> m_store;
};

QTEST_GUILESS_MAIN(TestPipelineBench)
#include "tst_pipeline_bench.moc"
