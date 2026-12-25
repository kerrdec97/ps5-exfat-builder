// Performance modes (core/WorkLoad.h): Low impact and Balanced lower the CPU
// and disk priority of every thread that works for a job. Checked here:
//  * what the system reports about a thread inside a scope, and after it;
//  * that a thread in Low impact really gets less of a contended CPU core;
//  * that the queue runs a job, and the threads the job starts, in the mode
//    of its settings (Settings › Performance, or the Build page's choice);
//  * that the image builds do their work in the mode: every thread an engine
//    starts enters it.
// The disk side is asserted as the priority the system reports, not as a
// measured throughput (that depends on the drive and on what else runs).

#include "core/FileUtil.h"
#include "core/Settings.h"
#include "core/WorkLoad.h"
#include "engines/exfat/Module.h"
#include "engines/general/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestRegistry.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <thread>

#ifdef Q_OS_WIN
#include <windows.h>
#elif defined(Q_OS_LINUX)
#include <pthread.h>
#include <sched.h>
#endif

using namespace fw;

namespace {

struct Seen {
    int mode = -1;
    ThreadLoad load;
};

Seen seeHere() { return {currentWorkLoad(), currentThreadLoad()}; }

// What a thread started from this one sees when it takes this thread's mode,
// as the engines' threads do.
Seen seeInAThreadOfMine()
{
    Seen s;
    std::thread t([&s, load = currentWorkLoad()] {
        WorkLoadScope scope(load);
        s = seeHere();
    });
    t.join();
    return s;
}

std::atomic<Seen*> g_jobThread{nullptr};
std::atomic<Seen*> g_jobChild{nullptr};

// Records the mode of the thread the queue runs it on.
class LoadJob final : public Job {
public:
    QString kind() const override { return QStringLiteral("test.load"); }
    QString title() const override { return QStringLiteral("load"); }
    QStringList phases() const override { return {QStringLiteral("Working")}; }
    QJsonObject parameters() const override { return {}; }
    Result<JobOutcome> run(JobContext&) override
    {
        if (Seen* s = g_jobThread.load())
            *s = seeHere();
        if (Seen* s = g_jobChild.load())
            *s = seeInAThreadOfMine();
        return JobOutcome{};
    }
};

bool waitForEnd(JobQueue& q, const QString& id, int ms = 120000)
{
    return QTest::qWaitFor([&] {
        auto r = q.record(id);
        return r && r->isTerminal();
    }, ms);
}

// The expectation for one mode, in the platform's own figures.
void checkMode(const Seen& s, int mode, const ThreadLoad& normal)
{
    QCOMPARE(s.mode, mode);
    if (!s.load.known)
        QSKIP("the system does not report this thread's priorities");
#ifdef Q_OS_WIN
    if (mode == kWorkLoadLowImpact) {
        QVERIFY2(s.load.cpu < THREAD_PRIORITY_BELOW_NORMAL, qPrintable(QString::number(s.load.cpu)));
        QCOMPARE(s.load.disk, 0); // very low
    } else if (mode == kWorkLoadBalanced) {
        QCOMPARE(s.load.cpu, int(THREAD_PRIORITY_BELOW_NORMAL));
        QCOMPARE(s.load.disk, std::min(1, normal.disk)); // low
    } else {
        QCOMPARE(s.load.cpu, normal.cpu);
        QCOMPARE(s.load.disk, normal.disk);
    }
#elif defined(Q_OS_MACOS)
    // The classes a thread starts with differ between kinds of thread there:
    // only that a lower mode changed something is asserted.
    if (mode != kWorkLoadMaximum)
        QVERIFY2(s.load.cpu != normal.cpu || s.load.disk != normal.disk, "the thread is as before");
#else
    if (mode == kWorkLoadLowImpact) {
        QCOMPARE(s.load.cpu, 19);
        // The disk class needs ioprio_set(2); WSL 1 and some containers refuse it.
        if (s.load.disk != 3)
            qInfo("the disk class is %d, not idle: this kernel does not take ioprio_set", s.load.disk);
    } else if (mode == kWorkLoadBalanced) {
        QCOMPARE(s.load.cpu, 10);
    } else {
        QCOMPARE(s.load.cpu, normal.cpu);
    }
#endif
}

bool put(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
// The core the calling thread runs on now (-1: unknown), and a way to keep a
// thread on one core.
int coreOfThisThread()
{
#ifdef Q_OS_WIN
    const DWORD core = GetCurrentProcessorNumber();
    return core < 64 ? int(core) : -1;
#elif defined(Q_OS_LINUX)
    return sched_getcpu();
#else
    return -1;
#endif
}

bool pinTo(int core)
{
    if (core < 0)
        return false;
#ifdef Q_OS_WIN
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << core) != 0;
#elif defined(Q_OS_LINUX)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    return false;
#endif
}
#endif

} // namespace

class TstWorkLoad : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    ThreadLoad m_normal;

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        std::thread t([this] { m_normal = currentThreadLoad(); });
        t.join();
    }

    void settingValues()
    {
        QCOMPARE(workLoadFromSetting(QStringLiteral("lowImpact")), kWorkLoadLowImpact);
        QCOMPARE(workLoadFromSetting(QStringLiteral("balanced")), kWorkLoadBalanced);
        QCOMPARE(workLoadFromSetting(QStringLiteral("maximum")), kWorkLoadMaximum);
        QCOMPARE(workLoadFromSetting(QString()), kWorkLoadMaximum);
        QCOMPARE(currentWorkLoad(), kWorkLoadMaximum);
    }

#ifdef Q_OS_WIN
    // The system or another program (a scheduled task, a build server) may
    // start the app with a low disk priority: a mode never raises it, inside
    // the scope or after it.
    void aLowDiskPriorityIsNotRaised_data()
    {
        QTest::addColumn<int>("mode");
        QTest::addColumn<int>("start");
        QTest::newRow("balanced, starts low") << kWorkLoadBalanced << 1;
        QTest::newRow("balanced, starts very low") << kWorkLoadBalanced << 0;
        QTest::newRow("low impact, starts low") << kWorkLoadLowImpact << 1;
    }

    void aLowDiskPriorityIsNotRaised()
    {
        QFETCH(int, mode);
        QFETCH(int, start);
        ThreadLoad before, inside, after;
        std::thread t([&] {
            using SetFn = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG);
            auto set = reinterpret_cast<SetFn>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationThread")));
            ULONG level = ULONG(start);
            if (set)
                (void)set(GetCurrentThread(), 22, &level, sizeof(level)); // ThreadIoPriority
            before = currentThreadLoad();
            {
                WorkLoadScope scope(mode);
                inside = currentThreadLoad();
            }
            after = currentThreadLoad();
        });
        t.join();
        if (!before.known || before.disk != start)
            QSKIP("the system does not take a disk priority for this thread");
        QVERIFY2(inside.disk <= start, qPrintable(QString::number(inside.disk)));
        QCOMPARE(after.disk, start);
        QCOMPARE(after.cpu, before.cpu);
    }
#endif

    void aScopeLowersTheThreadAndGivesItBack_data()
    {
        QTest::addColumn<int>("mode");
        QTest::newRow("low impact") << kWorkLoadLowImpact;
        QTest::newRow("balanced") << kWorkLoadBalanced;
        QTest::newRow("maximum") << kWorkLoadMaximum;
    }

    void aScopeLowersTheThreadAndGivesItBack()
    {
        QFETCH(int, mode);
        Seen inside, child, nested, after;
        const qint64 before = workLoadScopesEntered(mode);
        // A thread of its own: on Linux a thread cannot raise itself again.
        std::thread t([&] {
            {
                WorkLoadScope scope(mode);
                inside = seeHere();
                child = seeInAThreadOfMine();
                // Nothing raises a thread that is in a lower mode.
                WorkLoadScope up(kWorkLoadMaximum);
                WorkLoadScope other(mode == kWorkLoadLowImpact ? kWorkLoadBalanced : kWorkLoadLowImpact);
                nested = seeHere();
            }
            after = seeHere();
        });
        t.join();
        checkMode(inside, mode, m_normal);
        if (QTest::currentTestFailed())
            return;
        checkMode(child, mode, m_normal);
        if (mode != kWorkLoadMaximum) {
            QCOMPARE(nested.mode, mode);
            QCOMPARE(nested.load.cpu, inside.load.cpu);
            QCOMPARE(nested.load.disk, inside.load.disk);
            QVERIFY(workLoadScopesEntered(mode) >= before + 2); // the thread and its child
        }
        QCOMPARE(after.mode, kWorkLoadMaximum);
#if defined(Q_OS_WIN)
        // Given back (Linux cannot without administrator rights: see WorkLoad.h).
        QCOMPARE(after.load.cpu, m_normal.cpu);
        QCOMPARE(after.load.disk, m_normal.disk);
#elif defined(Q_OS_MACOS)
        if (mode != kWorkLoadMaximum && inside.load.known)
            QVERIFY2(after.load.cpu != inside.load.cpu || after.load.disk != inside.load.disk, "the thread kept the lower mode");
#endif
    }

    // Two threads spin on one CPU core for a while, one of them in Low
    // impact: it must get far less of the core than the other.
    void lowImpactGetsLessOfABusyCore()
    {
#if !defined(Q_OS_WIN) && !defined(Q_OS_LINUX)
        QSKIP("no way to put two threads on one core here");
#else
        std::atomic_bool stop{false}, pinned{true};
        std::atomic<quint64> normalWork{0}, lowWork{0};
        std::atomic_int ready{0};
        const int core = coreOfThisThread();
        const auto spin = [&](std::atomic<quint64>& counter, int mode) {
            if (!pinTo(core))
                pinned = false;
            WorkLoadScope scope(mode);
            ++ready;
            quint64 n = 0;
            volatile quint64 sink = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                for (int i = 0; i < 20000; ++i)
                    sink = sink + quint64(i);
                ++n;
                counter.store(n, std::memory_order_relaxed);
            }
        };
        std::thread pinner([&] {
            std::thread a(spin, std::ref(normalWork), kWorkLoadMaximum);
            std::thread b(spin, std::ref(lowWork), kWorkLoadLowImpact);
            while (ready.load() < 2)
                std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            stop = true;
            a.join();
            b.join();
        });
        pinner.join();
        if (!pinned)
            QSKIP("the threads could not be put on one core");
        qInfo("one core, 0.7 s: normal thread %llu rounds, Low impact thread %llu rounds", static_cast<unsigned long long>(normalWork.load()),
              static_cast<unsigned long long>(lowWork.load()));
        QVERIFY(normalWork.load() > 50);
        QVERIFY2(lowWork.load() * 4 < normalWork.load(), "the Low impact thread got more than a fifth of the core");
#endif
    }

    // The queue: the job's thread, and a thread the job starts, are in the
    // mode of the job's settings; the pool's thread is not left in it.
    void theQueueRunsAJobInItsMode_data() { aScopeLowersTheThreadAndGivesItBack_data(); }

    void theQueueRunsAJobInItsMode()
    {
        QFETCH(int, mode);
        const QString name = mode == kWorkLoadLowImpact ? QStringLiteral("lowImpact")
                             : mode == kWorkLoadBalanced ? QStringLiteral("balanced") : QStringLiteral("maximum");
        fwtest::Registry reg;
        reg.jobs.add(QStringLiteral("test.load"), QStringLiteral("Load"),
                     [](const QJsonObject&) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new LoadJob); });
        SettingsStore store(reg.schema, m_root.filePath(QStringLiteral("queue-%1/settings.json").arg(name)));
        QVERIFY(store.load().ok());
        JobQueue q(store, reg.jobs);

        // As the Build page sends it: for this job only.
        Seen job, child;
        g_jobThread = &job;
        g_jobChild = &child;
        auto id = q.enqueue(QStringLiteral("test.load"), {}, {{general::keys::kPerformanceMode, name}});
        QVERIFY2(id.ok(), id.ok() ? "" : qPrintable(id.error().toLogString()));
        QVERIFY(waitForEnd(q, id.value()));
        QCOMPARE(q.record(id.value())->state, JobState::Succeeded);
        checkMode(job, mode, m_normal);
        if (QTest::currentTestFailed())
            return;
        checkMode(child, mode, m_normal);

        // The next job, at the default (Maximum), is at full speed again.
        Seen next;
        g_jobThread = &next;
        g_jobChild = nullptr;
        auto id2 = q.enqueue(QStringLiteral("test.load"), {});
        QVERIFY(id2.ok());
        QVERIFY(waitForEnd(q, id2.value()));
        g_jobThread = nullptr;
        checkMode(next, kWorkLoadMaximum, m_normal);

        // And from Settings › Performance, for every job.
        QVERIFY(store.setValue(general::keys::kPerformanceMode, name).ok());
        Seen fromSettings;
        g_jobThread = &fromSettings;
        auto id3 = q.enqueue(QStringLiteral("test.load"), {});
        QVERIFY(id3.ok());
        QVERIFY(waitForEnd(q, id3.value()));
        g_jobThread = nullptr;
        checkMode(fromSettings, mode, m_normal);
    }

    // The image builds: the job's thread and every thread the engine starts
    // (reader, writer, compression workers) enter the mode.
    void imageBuildsWorkInTheMode_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QString>("extension");
        QTest::addColumn<int>("threadsAtLeast"); // the job's own and the engine's
        QTest::newRow("exfat") << exfat::kJobBuild << QStringLiteral(".exfat") << 2;
        QTest::newRow("ffpkg") << ufs2::kinds::kBuild << QStringLiteral(".ffpkg") << 2;
        QTest::newRow("ffpfsc") << pfs::kinds::kBuild << QStringLiteral(".ffpfsc") << 3;
    }

    void imageBuildsWorkInTheMode()
    {
        QFETCH(QString, kind);
        QFETCH(QString, extension);
        QFETCH(int, threadsAtLeast);
        const QString game = m_root.filePath(QStringLiteral("game"));
        if (!QFileInfo(game).isDir()) {
            QVERIFY(put(game + QStringLiteral("/eboot.bin"), QByteArray("\x7f" "ELF", 4) + QByteArray(100000, 'e')));
            QVERIFY(put(game + QStringLiteral("/sce_sys/param.json"), "{\"titleId\":\"PPSA01234\"}"));
            QVERIFY(fwtest::writeRandomFile(game + QStringLiteral("/data/a.bin"), 3 * 1024 * 1024, 5));
            QVERIFY(put(game + QStringLiteral("/data/text.txt"), QByteArray(2 * 1024 * 1024, 't')));
        }
        fwtest::Registry reg;
        SettingsStore store(reg.schema, m_root.filePath(QStringLiteral("build-%1/settings.json").arg(extension.mid(1))));
        QVERIFY(store.load().ok());
        QVERIFY(store.setValue(general::keys::kFreeSpaceMarginMiB, 0).ok());
        JobQueue q(store, reg.jobs);
        const QString out = m_root.filePath(QStringLiteral("out/low") + extension);
        QFile::remove(out);
        const qint64 before = workLoadScopesEntered(kWorkLoadLowImpact);
        QJsonObject params{{QStringLiteral("source"), game}, {QStringLiteral("output"), out}};
        if (kind == pfs::kinds::kBuild)
            params.insert(QStringLiteral("format"), extension.mid(1));
        auto id = q.enqueue(kind, params,
                            {{general::keys::kPerformanceMode, QStringLiteral("lowImpact")}, {general::keys::kWorkerThreads, 2}});
        QVERIFY2(id.ok(), id.ok() ? "" : qPrintable(id.error().toLogString()));
        QVERIFY(waitForEnd(q, id.value()));
        auto rec = q.record(id.value());
        QVERIFY2(rec->state == JobState::Succeeded, qPrintable(rec->error ? rec->error->toLogString() : QString()));
        QVERIFY(QFileInfo(out).isFile());
        const qint64 entered = workLoadScopesEntered(kWorkLoadLowImpact) - before;
        QVERIFY2(entered >= threadsAtLeast, qPrintable(QStringLiteral("only %1 thread(s) worked in Low impact").arg(entered)));

        // At Maximum nothing enters a lower mode.
        const QString out2 = m_root.filePath(QStringLiteral("out/max") + extension);
        QFile::remove(out2);
        const qint64 low = workLoadScopesEntered(kWorkLoadLowImpact), balanced = workLoadScopesEntered(kWorkLoadBalanced);
        params.insert(QStringLiteral("output"), out2);
        auto id2 = q.enqueue(kind, params);
        QVERIFY(id2.ok());
        QVERIFY(waitForEnd(q, id2.value()));
        QCOMPARE(q.record(id2.value())->state, JobState::Succeeded);
        QCOMPARE(workLoadScopesEntered(kWorkLoadLowImpact), low);
        QCOMPARE(workLoadScopesEntered(kWorkLoadBalanced), balanced);

        // The same bytes whatever the mode (PFS and exFAT carry the build's time; UFS2 too): the size at least.
        QCOMPARE(QFileInfo(out).size(), QFileInfo(out2).size());
    }
};

QTEST_MAIN(TstWorkLoad)
#include "tst_workload.moc"
