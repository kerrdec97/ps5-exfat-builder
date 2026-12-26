// What the job queue promises about jobs that wait, compete or come back: two
// jobs never save to the same file, share a hard disk or run out of space
// against each other, and what a crash, a held file or a closing app leaves
// behind is told and kept (development audit of 5.5.0, queue findings).

#include "core/DriveKind.h"
#include "core/FileUtil.h"
#include "core/Paths.h"
#include "core/Power.h"
#include "core/Settings.h"
#include "core/SpaceShare.h"
#include "engines/general/Module.h"
#include "jobs/JobHistory.h"
#include "jobs/JobQueue.h"
#include "support/TestRegistry.h"
#include "support/TestSupport.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

using namespace fw;

namespace {

const QString kFake = QStringLiteral("test.fake");

// Works for "steps" x "stepMs"; "need" bytes are asked for first.
class FakeJob : public Job {
public:
    explicit FakeJob(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return kFake; }
    QString title() const override { return m_p.value(QStringLiteral("title")).toString(QStringLiteral("Fake")); }
    QJsonObject parameters() const override { return m_p; }
    bool runsWhileHeld() const override { return m_p.value(QStringLiteral("system")).toBool(); }
    bool persistent() const override { return !m_p.value(QStringLiteral("fleeting")).toBool(); }
    bool autoRetry() const override { return !m_p.value(QStringLiteral("once")).toBool(); }
    Result<JobOutcome> run(JobContext& ctx) override
    {
        const int steps = m_p.value(QStringLiteral("steps")).toInt(1);
        ctx.progress->beginPhase(0, steps);
        if (const qint64 need = qint64(m_p.value(QStringLiteral("need")).toDouble()); need > 0)
            FW_TRY(ensureFreeSpace(m_p.value(QStringLiteral("output")).toString(), need, 0));
        for (int i = 0; i < steps; ++i) {
            if (!ctx.token.checkpoint())
                return Error::cancelled();
            QThread::msleep(m_p.value(QStringLiteral("stepMs")).toInt(5));
            ctx.progress->advance(1);
        }
        if (m_p.value(QStringLiteral("fail")).toBool())
            return Error(ErrorCode::IoError, QStringLiteral("The cable was pulled"));
        JobOutcome o;
        o.verification = Verification::Passed;
        return o;
    }

private:
    QJsonObject m_p;
};

QJsonObject params(const QString& title, int steps = 1, const QJsonObject& more = {})
{
    QJsonObject p = more;
    p.insert(QStringLiteral("title"), title);
    p.insert(QStringLiteral("steps"), steps);
    return p;
}

} // namespace

class TstQueueRules : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    fwtest::Registry m_reg;
    int m_n = 0;

    QString path(const QString& name) const { return m_root.filePath(name); }
    std::unique_ptr<SettingsStore> store(int jobsAtOnce = 1)
    {
        auto s = std::make_unique<SettingsStore>(m_reg.schema, path(QStringLiteral("s%1/settings.json").arg(++m_n)));
        (void)s->load();
        (void)s->setValue(general::keys::kMaxConcurrentJobs, jobsAtOnce);
        return s;
    }
    static JobState stateOf(const JobQueue& q, const Result<QString>& id) { return q.record(id.value())->state; }
    static bool reaches(const JobQueue& q, const Result<QString>& id, JobState st, int ms = 10000)
    {
        return QTest::qWaitFor([&] { return stateOf(q, id) == st; }, ms);
    }
    static QJsonArray savedJobs(const QString& file)
    {
        QFile f(file);
        return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("jobs")).toArray() : QJsonArray();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        m_reg.jobs.add(kFake, QStringLiteral("Fake"),
                       [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new FakeJob(p)); });
    }
    void cleanup() { clearDriveKindOverride(); }

    // The second of two builds with one output would replace the image the
    // first has just made. It is refused while the first waits or runs.
    void twoJobsNeverSaveToTheSameFile()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        q.holdQueue(true);
        const QString out = path(QStringLiteral("images/Game.exfat"));
        auto a = q.enqueue(kFake, params(QStringLiteral("First"), 20, {{QStringLiteral("output"), out}}));
        QVERIFY(a.ok());
        auto b = q.enqueue(kFake, params(QStringLiteral("Second"), 1, {{QStringLiteral("output"), out}}));
        QVERIFY(!b.ok());
        QCOMPARE(b.error().code, ErrorCode::AlreadyExists);
        QVERIFY2(b.error().message.contains(QStringLiteral("First")) && b.error().message.contains(QStringLiteral("Game.exfat")),
                 qPrintable(b.error().message));
#ifdef Q_OS_WIN
        QVERIFY(!q.enqueue(kFake, params(QStringLiteral("Third"), 1, {{QStringLiteral("output"), out.toUpper()}})).ok());
#endif
        q.holdQueue(false);
        QVERIFY(reaches(q, a, JobState::Running));
        QVERIFY(!q.enqueue(kFake, params(QStringLiteral("Second"), 1, {{QStringLiteral("output"), out}})).ok());
        QVERIFY(reaches(q, a, JobState::Succeeded));
        // Afterwards it is the job's own question whether an image may be replaced.
        QVERIFY(q.enqueue(kFake, params(QStringLiteral("Second"), 1, {{QStringLiteral("output"), out}})).ok());
        // A folder takes the results of many jobs.
        const QString folder = path(QStringLiteral("packages"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(q.enqueue(kFake, params(QStringLiteral("P1"), 1, {{QStringLiteral("output"), folder}})).ok());
        QVERIFY(q.enqueue(kFake, params(QStringLiteral("P2"), 1, {{QStringLiteral("output"), folder}})).ok());
        QVERIFY(QTest::qWaitFor([&] { return q.runningCount() + q.pendingCount() == 0; }, 10000));
    }

    // Two jobs that both fit on the drive, but not together: the second waits
    // for the first instead of filling the drive under it.
    void aJobWaitsForTheRoomAnotherOneStillNeeds()
    {
        overrideDriveKindForTests(DriveKind::SolidState);
        auto s = store(2);
        const QString dir = path(QStringLiteral("space"));
        QVERIFY(QDir().mkpath(dir));
        const auto space = diskSpace(dir);
        QVERIFY(space.ok());
        const double need = double(space->available) * 0.85; // both fit only near the end of the first
        JobQueue q(*s, m_reg.jobs);
        auto a = q.enqueue(kFake, params(QStringLiteral("Big one"), 120, {{QStringLiteral("need"), need}, {QStringLiteral("output"), dir + QStringLiteral("/a.exfat")}}));
        QVERIFY(reaches(q, a, JobState::Running));
        QTest::qWait(60); // it has asked by now
        auto b = q.enqueue(kFake, params(QStringLiteral("Big two"), 1, {{QStringLiteral("need"), need}, {QStringLiteral("output"), dir + QStringLiteral("/b.exfat")}}));
        QVERIFY(QTest::qWaitFor([&] { return q.record(*b)->waitsFor == JobRecord::WaitsFor::Space; }, 5000));
        QCOMPARE(stateOf(q, b), JobState::Queued);
        QCOMPARE(q.record(*b)->waitsForTitle, QStringLiteral("Big one"));
        QCOMPARE(stateOf(q, a), JobState::Running);
        QVERIFY(reaches(q, b, JobState::Succeeded));
        QCOMPARE(stateOf(q, a), JobState::Succeeded);
        QVERIFY(q.record(*a)->finished <= q.record(*b)->started);
        QCOMPARE(q.record(*b)->attempt, 1); // waiting is no failed attempt
        // Alone on the drive and still too big: that is a failure.
        auto c = q.enqueue(kFake, params(QStringLiteral("Too big"), 1, {{QStringLiteral("need"), double(space->total) * 2}, {QStringLiteral("output"), dir + QStringLiteral("/c.exfat")}}));
        QVERIFY(reaches(q, c, JobState::Failed));
        QCOMPARE(q.record(*c)->error->code, ErrorCode::InsufficientSpace);
    }

    // It waits for the job that needs the room, not for whatever else runs:
    // with other work always going, its turn would never come.
    void aJobThatWaitsForRoomIsNotHeldUpByOthers()
    {
        overrideDriveKindForTests(DriveKind::SolidState);
        auto s = store(3);
        const QString dir = path(QStringLiteral("space2"));
        QVERIFY(QDir().mkpath(dir));
        const auto space = diskSpace(dir);
        QVERIFY(space.ok());
        const double need = double(space->available) * 0.85; // both fit only near the end of the first
        JobQueue q(*s, m_reg.jobs);
        auto a = q.enqueue(kFake, params(QStringLiteral("Big one"), 120, {{QStringLiteral("need"), need}, {QStringLiteral("output"), dir + QStringLiteral("/a.exfat")}}));
        QVERIFY(reaches(q, a, JobState::Running));
        QTest::qWait(60);
        auto other = q.enqueue(kFake, params(QStringLiteral("Elsewhere"), 1000));
        auto b = q.enqueue(kFake, params(QStringLiteral("Big two"), 1, {{QStringLiteral("need"), need}, {QStringLiteral("output"), dir + QStringLiteral("/b.exfat")}}));
        QVERIFY(QTest::qWaitFor([&] { return q.record(*b)->waitsFor == JobRecord::WaitsFor::Space; }, 5000));
        QCOMPARE(q.record(*b)->waitsForTitle, QStringLiteral("Big one"));
        QVERIFY(reaches(q, b, JobState::Succeeded));
        QCOMPARE(stateOf(q, a), JobState::Succeeded);
        QCOMPARE(stateOf(q, other), JobState::Running);
        q.cancel(*other);
        QVERIFY(reaches(q, other, JobState::Cancelled));
    }

    void whatOtherJobsNeedShrinksAsTheyWrite()
    {
        double done = 0.0;
        SpaceShare first(QStringLiteral("First"), [&] { return done; });
        SpaceShare second(QStringLiteral("Second"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        QCOMPARE(SpaceShare::neededByOthers(root, 1000), qint64(0)); // no job on this thread
        {
            SpaceShareScope scope(&first);
            SpaceShare::claim(root, 600, 1000);
            QCOMPARE(SpaceShare::neededByOthers(root, 1000), qint64(0)); // its own
        }
        SpaceShareScope scope(&second);
        QString who;
        QCOMPARE(SpaceShare::neededByOthers(root, 1000, &who), qint64(600));
        QCOMPARE(who, QStringLiteral("First"));
        QCOMPARE(SpaceShare::neededByOthers(QStringLiteral("Y:/"), 1000), qint64(0));
        QCOMPARE(SpaceShare::neededByOthers(root, 800), qint64(400)); // 200 written
        done = 0.5;
        QCOMPARE(SpaceShare::neededByOthers(root, 1000), qint64(300)); // half way: the file grows at its end
        done = 1.0;
        QCOMPARE(SpaceShare::neededByOthers(root, 1000), qint64(0));
    }

    // A job asks for room more than once (a One Shot for all of it, then each
    // step for its own part): the later, smaller question does not give away
    // what the job still needs. A larger one takes its place.
    void aLaterSmallerQuestionKeepsWhatTheJobStillNeeds()
    {
        double done = 0.0;
        SpaceShare first(QStringLiteral("First"), [&] { return done; });
        SpaceShare second(QStringLiteral("Second"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        const auto asFirst = [&](qint64 bytes, qint64 available) {
            SpaceShareScope scope(&first);
            SpaceShare::claim(root, bytes, available);
        };
        const auto secondSees = [&](qint64 available) {
            SpaceShareScope scope(&second);
            return SpaceShare::neededByOthers(root, available);
        };
        asFirst(600, 1000);
        asFirst(10, 1000);
        QCOMPARE(secondSees(1000), qint64(600));
        done = 0.5; // half of it written
        asFirst(10, 700);
        QCOMPARE(secondSees(700), qint64(300));
        asFirst(900, 700);
        QCOMPARE(secondSees(700), qint64(900));
        done = 1.0;
        QCOMPARE(secondSees(700), qint64(0));
    }

    // What the drive has lost since is what all the jobs wrote together: it is
    // taken off their sum once, not off each of them.
    void theDrivesLossIsCountedOnceForSeveralJobs()
    {
        double a = 0.0, b = 0.0;
        SpaceShare first(QStringLiteral("First"), [&] { return a; });
        SpaceShare second(QStringLiteral("Second"), [&] { return b; });
        SpaceShare third(QStringLiteral("Third"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        {
            SpaceShareScope scope(&first);
            SpaceShare::claim(root, 60, 200);
        }
        {
            SpaceShareScope scope(&second);
            SpaceShare::claim(root, 60, 190);
        }
        SpaceShareScope scope(&third);
        QCOMPARE(SpaceShare::neededByOthers(root, 190), qint64(110));
        a = b = 0.5; // 30 written by each
        QCOMPARE(SpaceShare::neededByOthers(root, 140), qint64(60));
        a = b = 0.8; // everything written, both verify
        QCOMPARE(SpaceShare::neededByOthers(root, 80), qint64(0));
    }

    // A job that has ended leaves its files on the drive: that loss is not
    // what the jobs still running have written.
    void whatAFinishedJobWroteIsNotTakenOffTheOthers()
    {
        double b = 0.0;
        auto first = std::make_unique<SpaceShare>(QStringLiteral("First"), [] { return 0.0; });
        SpaceShare second(QStringLiteral("Second"), [&] { return b; });
        SpaceShare third(QStringLiteral("Third"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        {
            SpaceShareScope scope(first.get());
            SpaceShare::claim(root, 60, 200);
        }
        {
            SpaceShareScope scope(&second);
            SpaceShare::claim(root, 100, 190);
        }
        first.reset(); // wrote its 60 and ended
        b = 0.1;       // 10 of 100 written
        SpaceShareScope scope(&third);
        QCOMPARE(SpaceShare::neededByOthers(root, 120), qint64(90));
    }

    // Nor is what the asking job wrote itself since its first question.
    void whatTheAskingJobWroteIsNotTakenOffTheOthers()
    {
        SpaceShare first(QStringLiteral("First"), [] { return 0.0; });
        SpaceShare second(QStringLiteral("Second"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        {
            SpaceShareScope scope(&first);
            SpaceShare::claim(root, 600, 1000);
        }
        SpaceShareScope scope(&second);
        SpaceShare::claim(root, 100, 1000);
        QCOMPARE(SpaceShare::neededByOthers(root, 900), qint64(600)); // its own 100 are written
    }

    // A job that asks again after writing a part (the next step of a One Shot)
    // keeps what it wrote in its account: the drive's loss holds it too, and a
    // third job must not take it for progress of the job that has written nothing.
    void whatAJobWroteBeforeItAskedAgainStaysCounted()
    {
        double b = 0.0;
        SpaceShare first(QStringLiteral("First"), [] { return 0.0; });
        SpaceShare second(QStringLiteral("Second"), [&] { return b; });
        SpaceShare third(QStringLiteral("Third"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        {
            SpaceShareScope scope(&first);
            SpaceShare::claim(root, 100, 500); // writes nothing yet
        }
        {
            SpaceShareScope scope(&second);
            SpaceShare::claim(root, 200, 500);
            b = 0.5; // 100 written: 400 free
            SpaceShare::claim(root, 100, 400); // its next step
        }
        SpaceShareScope scope(&third);
        QCOMPARE(SpaceShare::neededByOthers(root, 400), qint64(200)); // 100 and 100, not 100
    }

    // A job that has written everything and only verifies needs no room, also
    // for a job that has written a part itself (a conversion whose unpacked
    // files are on the same drive): it is not kept waiting for nothing.
    void aJobThatOnlyVerifiesKeepsNobodyWaiting()
    {
        double a = 0.0, b = 0.0;
        SpaceShare converting(QStringLiteral("Converting"), [&] { return a; });
        SpaceShare verifying(QStringLiteral("Verifying"), [&] { return b; });
        const QString root = QStringLiteral("X:/");
        {
            SpaceShareScope scope(&verifying);
            QVERIFY(SpaceShare::claimIfRoom(root, 100, 100, 205));
        }
        SpaceShareScope scope(&converting);
        QVERIFY(SpaceShare::claimIfRoom(root, 45, 45, 205)); // unpacks 45
        a = 0.5; // unpacked
        b = 0.6; // its 100 written, 60 % of the way: it verifies
        qint64 others = -1;
        QVERIFY(SpaceShare::claimIfRoom(root, 45, 45, 60, &others)); // the image: 45 of the 60 that are free
        QCOMPARE(others, qint64(0));
    }

    // A One Shot asks for all of it, then each step for its part: the step is
    // part of what was asked before, not room on top of it.
    void aStepIsPartOfWhatTheJobAskedBefore()
    {
        double a = 0.0;
        SpaceShare oneShot(QStringLiteral("One Shot"), [&] { return a; });
        SpaceShare other(QStringLiteral("Other"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        {
            SpaceShareScope scope(&other);
            QVERIFY(SpaceShare::claimIfRoom(root, 100, 100, 320));
        }
        SpaceShareScope scope(&oneShot);
        QVERIFY(SpaceShare::claimIfRoom(root, 200, 200, 320)); // both steps: 100 + 200 of 320
        qint64 others = -1;
        QVERIFY(SpaceShare::claimIfRoom(root, 100, 100, 320, &others)); // step 1 of it
        QCOMPARE(others, qint64(100));
        a = 0.5; // step 1 written: 220 free
        QVERIFY(SpaceShare::claimIfRoom(root, 100, 100, 220, &others)); // step 2
        QCOMPARE(others, qint64(100));
        QVERIFY(!SpaceShare::claimIfRoom(root, 130, 130, 220, &others)); // more than was asked: no room beside the other
    }

    // The question and the claim are one step (two jobs that start together).
    void roomIsCheckedAndTakenInOneStep()
    {
        SpaceShare first(QStringLiteral("First"), [] { return 0.0; });
        SpaceShare second(QStringLiteral("Second"), [] { return 0.0; });
        SpaceShare third(QStringLiteral("Third"), [] { return 0.0; });
        const QString root = QStringLiteral("X:/");
        QVERIFY(SpaceShare::claimIfRoom(root, 5, 5, 5)); // no job on this thread: the drive as it is
        QVERIFY(!SpaceShare::claimIfRoom(root, 10, 10, 5));
        {
            SpaceShareScope scope(&first);
            QVERIFY(SpaceShare::claimIfRoom(root, 650, 600, 1000));
        }
        {
            SpaceShareScope scope(&second);
            qint64 others = -1;
            QString who;
            QVERIFY(!SpaceShare::claimIfRoom(root, 500, 450, 1000, &others, &who));
            QCOMPARE(others, qint64(600));
            QCOMPARE(who, QStringLiteral("First"));
            QCOMPARE(SpaceShare::neededByOthers(root, 1000), qint64(600));
            QVERIFY(SpaceShare::claimIfRoom(root, 400, 350, 1000, &others));
        }
        SpaceShareScope scope(&third);
        QCOMPARE(SpaceShare::neededByOthers(root, 1000), qint64(950)); // a refused question claimed nothing
    }

    // Two builds on one hard disk take longer together than one after the
    // other. SSDs and "No limit" run both.
    void oneJobAtATimeOnAHardDisk_data()
    {
        QTest::addColumn<bool>("hardDisk");
        QTest::addColumn<QString>("setting");
        QTest::addColumn<bool>("together");
        QTest::newRow("hard disk") << true << QStringLiteral("one") << false;
        QTest::newRow("no limit") << true << QStringLiteral("any") << true;
        QTest::newRow("SSD") << false << QStringLiteral("one") << true;
    }
    void oneJobAtATimeOnAHardDisk()
    {
        QFETCH(bool, hardDisk);
        QFETCH(QString, setting);
        QFETCH(bool, together);
        if (physicalDriveId(m_root.path()).isEmpty())
            QSKIP("This system does not name the drive of the temporary folder.");
        overrideDriveKindForTests(hardDisk ? DriveKind::HardDisk : DriveKind::SolidState);
        auto s = store(2);
        QVERIFY(s->setValue(general::keys::kJobsPerDrive, setting).ok());
        JobQueue q(*s, m_reg.jobs);
        auto a = q.enqueue(kFake, params(QStringLiteral("A"), 120, {{QStringLiteral("output"), path(QStringLiteral("hdd/a.exfat"))}}));
        auto b = q.enqueue(kFake, params(QStringLiteral("B"), 1, {{QStringLiteral("output"), path(QStringLiteral("hdd2/b.exfat"))}}));
        // A job that touches no drive at all is not held up.
        auto c = q.enqueue(kFake, params(QStringLiteral("C"), 1));
        if (together) {
            // (The drive is asked on another thread.) B is short: it may be over already.
            QTRY_VERIFY(stateOf(q, b) != JobState::Queued);
            QCOMPARE(stateOf(q, a), JobState::Running);
        } else {
            QTRY_COMPARE(q.record(*b)->waitsFor, JobRecord::WaitsFor::SameDrive);
            QCOMPARE(stateOf(q, b), JobState::Queued);
            QCOMPARE(q.record(*b)->waitsForTitle, QStringLiteral("A"));
            QVERIFY(stateOf(q, c) != JobState::Queued);
            QCOMPARE(stateOf(q, a), JobState::Running);
        }
        QVERIFY(reaches(q, b, JobState::Succeeded) && reaches(q, c, JobState::Succeeded) && reaches(q, a, JobState::Succeeded));
        QCOMPARE(q.record(*b)->waitsFor, JobRecord::WaitsFor::Nothing);
    }

    // Paused to let another job go first: it leaves the disk alone.
    void aPausedJobDoesNotKeepItsHardDisk()
    {
        if (physicalDriveId(m_root.path()).isEmpty())
            QSKIP("This system does not name the drive of the temporary folder.");
        overrideDriveKindForTests(DriveKind::HardDisk);
        auto s = store(2);
        JobQueue q(*s, m_reg.jobs);
        auto a = q.enqueue(kFake, params(QStringLiteral("A"), 100, {{QStringLiteral("output"), path(QStringLiteral("hdd/pa.exfat"))}}));
        auto b = q.enqueue(kFake, params(QStringLiteral("B"), 1, {{QStringLiteral("output"), path(QStringLiteral("hdd2/pb.exfat"))}}));
        QTRY_COMPARE(q.record(*b)->waitsFor, JobRecord::WaitsFor::SameDrive);
        q.pauseJob(*a);
        QVERIFY(reaches(q, b, JobState::Succeeded));
        QCOMPARE(stateOf(q, a), JobState::Paused);
        q.resumeJob(*a);
        QVERIFY(reaches(q, a, JobState::Succeeded));
    }

    // An update check that failed is on no list: "Retry all" neither counts nor runs it.
    void retryAllLeavesTheAppsOwnJobsAlone()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        auto own = q.enqueue(kFake, params(QStringLiteral("Check for updates"), 1,
                                           {{QStringLiteral("fail"), true}, {QStringLiteral("system"), true}, {QStringLiteral("fleeting"), true},
                                            {QStringLiteral("once"), true}}));
        auto report = q.enqueue(kFake, params(QStringLiteral("Create a problem report"), 1,
                                              {{QStringLiteral("fail"), true}, {QStringLiteral("system"), true}}));
        QVERIFY(reaches(q, own, JobState::Failed) && reaches(q, report, JobState::Failed));
        QCOMPARE(q.retryableCount(), 1);
        QCOMPARE(q.retryFailed().size(), 1);
        QVERIFY(!q.record(*own)->retried);
    }

    // Cancel, change an option, build again: the first job is on its way out.
    void aCancelledJobGivesUpItsOutput()
    {
        overrideDriveKindForTests(DriveKind::SolidState);
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        const QString out = path(QStringLiteral("again/game.exfat"));
        auto first = q.enqueue(kFake, params(QStringLiteral("First"), 5, {{QStringLiteral("stepMs"), 200}, {QStringLiteral("output"), out}}));
        QVERIFY(reaches(q, first, JobState::Running));
        const auto again = params(QStringLiteral("Second"), 1, {{QStringLiteral("output"), out}});
        auto refused = q.enqueue(kFake, again);
        QVERIFY(!refused.ok());
        QCOMPARE(refused.error().code, ErrorCode::AlreadyExists);
        q.cancel(*first);
        QCOMPARE(stateOf(q, first), JobState::Cancelling);
        auto second = q.enqueue(kFake, again);
        QVERIFY2(second.ok(), second.ok() ? "" : qPrintable(second.error().message));
        QVERIFY(reaches(q, second, JobState::Succeeded));
        QCOMPARE(stateOf(q, first), JobState::Cancelled);
    }

    void aJobThatWaitsForTheSameFolderSaysSo()
    {
        overrideDriveKindForTests(DriveKind::SolidState);
        auto s = store(2);
        JobQueue q(*s, m_reg.jobs);
        const QString folder = path(QStringLiteral("shared"));
        QVERIFY(QDir().mkpath(folder));
        auto a = q.enqueue(kFake, params(QStringLiteral("Package one"), 30, {{QStringLiteral("output"), folder}}));
        auto b = q.enqueue(kFake, params(QStringLiteral("Package two"), 1, {{QStringLiteral("output"), folder}}));
        QCOMPARE(stateOf(q, b), JobState::Queued);
        QCOMPARE(q.record(*b)->waitsFor, JobRecord::WaitsFor::SameFiles);
        QCOMPARE(q.record(*b)->waitsForTitle, QStringLiteral("Package one"));
        QVERIFY(reaches(q, b, JobState::Succeeded));
    }

    // An update check or a problem report runs beside a build, and a build
    // does not wait for a slow download.
    void systemJobsTakeNoPlace()
    {
        auto s = store(1);
        JobQueue q(*s, m_reg.jobs);
        auto build = q.enqueue(kFake, params(QStringLiteral("Build"), 60));
        auto report = q.enqueue(kFake, params(QStringLiteral("Report"), 1, {{QStringLiteral("system"), true}}));
        QVERIFY(reaches(q, report, JobState::Succeeded));
        QCOMPARE(stateOf(q, build), JobState::Running);
        QVERIFY(reaches(q, build, JobState::Succeeded));
        auto download = q.enqueue(kFake, params(QStringLiteral("Download"), 60, {{QStringLiteral("system"), true}}));
        auto next = q.enqueue(kFake, params(QStringLiteral("Next"), 1));
        QVERIFY(reaches(q, next, JobState::Succeeded));
        QCOMPARE(stateOf(q, download), JobState::Running);
        QVERIFY(reaches(q, download, JobState::Succeeded));
    }

    // Written down as running before anything can go wrong: after a crash the
    // job comes back as interrupted, not as one that never ran.
    void aStartedJobIsSavedAsRunning()
    {
        auto s = store();
        const QString file = path(QStringLiteral("crash/queue.json"));
        QByteArray atCrash;
        {
            JobQueue q(*s, m_reg.jobs);
            q.setPersistencePath(file);
            q.holdQueue(true);
            auto a = q.enqueue(kFake, params(QStringLiteral("Crasher"), 60));
            QVERIFY(a.ok());
            q.holdQueue(false);
            QCOMPARE(stateOf(q, a), JobState::Running);
            const QJsonArray jobs = savedJobs(file);
            QCOMPARE(jobs.size(), 1);
            QCOMPARE(jobs.at(0).toObject().value(QStringLiteral("state")).toString(), jobStateName(JobState::Running));
            QFile f(file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            atCrash = f.readAll();
            q.cancelAll();
            QVERIFY(reaches(q, a, JobState::Cancelled));
        }
        QVERIFY(fwtest::writeTextFile(file, atCrash));
        JobQueue again(*s, m_reg.jobs);
        again.setPersistencePath(file);
        QVERIFY(again.restoreQueue().ok());
        QCOMPARE(int(again.records().size()), 1);
        QCOMPARE(again.records().front().state, JobState::Interrupted);
        QVERIFY(again.records().front().error->message.contains(QStringLiteral(".part")));
    }

#ifdef Q_OS_WIN
    // Another program holds queue.json while the app starts. The jobs in it
    // are not replaced by the new, empty queue; they are there the next time.
    void aHeldQueueFileIsNotOverwritten()
    {
        auto s = store();
        const QString file = path(QStringLiteral("held/queue.json"));
        {
            JobQueue q(*s, m_reg.jobs);
            q.setPersistencePath(file);
            q.holdQueue(true);
            QVERIFY(q.enqueue(kFake, params(QStringLiteral("Precious"))).ok());
        }
        QCOMPARE(savedJobs(file).size(), 1);
        const QString native = QDir::toNativeSeparators(file);
        HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        QVERIFY(h != INVALID_HANDLE_VALUE);
        auto release = qScopeGuard([&] { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); });
        {
            JobQueue q(*s, m_reg.jobs);
            q.setPersistencePath(file);
            const Status st = q.restoreQueue();
            QVERIFY(!st.ok());
            QCOMPARE(st.error().code, ErrorCode::IoError);
            QSignalSpy failed(&q, &JobQueue::persistenceFailed);
            q.holdQueue(true);
            QVERIFY(q.enqueue(kFake, params(QStringLiteral("New"))).ok()); // tries to save
            QCOMPARE(failed.count(), 1);
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
            QCOMPARE(savedJobs(file).size(), 1);
            QVERIFY(q.enqueue(kFake, params(QStringLiteral("Newer"))).ok());
            QCOMPARE(savedJobs(file).size(), 3); // both new ones and the old one
        }
        JobQueue q(*s, m_reg.jobs);
        q.setPersistencePath(file);
        QVERIFY(q.restoreQueue().ok());
        QStringList titles;
        for (const auto& r : q.records())
            titles << r.title;
        titles.sort();
        QCOMPARE(titles, (QStringList{QStringLiteral("New"), QStringLiteral("Newer"), QStringLiteral("Precious")}));
    }
#endif

    // A payload that lost its connection may have reached the console.
    void aJobThatMayNotRepeatIsNotRetriedByItself()
    {
        auto s = store();
        QVERIFY(s->setValue(general::keys::kAutoRetryCount, 2).ok());
        JobQueue q(*s, m_reg.jobs);
        auto once = q.enqueue(kFake, params(QStringLiteral("Payload"), 1, {{QStringLiteral("fail"), true}, {QStringLiteral("once"), true}}));
        QVERIFY(QTest::qWaitFor([&] { return isTerminal(stateOf(q, once)); }, 5000));
        QCOMPARE(stateOf(q, once), JobState::Failed);
        QCOMPARE(q.record(*once)->attempt, 1);
        for (const char* kind : {"ps5.payload.send", "ps5.dpi.install"}) {
            auto job = m_reg.jobs.create(QLatin1String(kind), {});
            QVERIFY2(job.ok(), kind);
            QVERIFY2(!job.value()->autoRetry(), kind);
        }
        auto build = m_reg.jobs.create(QStringLiteral("image.exfat.build"), {});
        QVERIFY(build.ok() && build.value()->autoRetry());
    }

    // "Start now" lets jobs through a paused queue. Pausing after that is the
    // later word: one of them that still waits for its turn waits like the rest.
    void pausingHoldsWhatWasStartedByHandAndStillWaits()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        q.holdQueue(true);
        auto a = q.enqueue(kFake, params(QStringLiteral("Long"), 30, {{QStringLiteral("stepMs"), 25}}));
        auto b = q.enqueue(kFake, params(QStringLiteral("Next")));
        q.startNow(QStringList{*a, *b});
        QVERIFY(reaches(q, a, JobState::Running));
        QCOMPARE(stateOf(q, b), JobState::Queued);
        q.holdQueue(false); // Resume, then Pause again
        q.holdQueue(true);
        QVERIFY(reaches(q, a, JobState::Succeeded));
        QTest::qWait(200);
        QCOMPARE(stateOf(q, b), JobState::Queued);
        q.holdQueue(false);
        QVERIFY(reaches(q, b, JobState::Succeeded));
    }

    // Retry is offered by the row, by the message about the failure and by
    // Home: asked twice, it is still one new job.
    void retryingTwiceGivesOneJob()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        auto bad = q.enqueue(kFake, params(QStringLiteral("Bad"), 1, {{QStringLiteral("fail"), true}}));
        QVERIFY(reaches(q, bad, JobState::Failed));
        q.holdQueue(true);
        const auto first = q.retry(*bad), second = q.retry(*bad);
        QVERIFY(first.ok() && second.ok());
        QCOMPARE(*second, *first);
        QCOMPARE(q.records().size(), size_t(2));
        // Once that job is gone, asking again is a new job.
        QVERIFY(q.remove(*first));
        const auto third = q.retry(*bad);
        QVERIFY(third.ok());
        QVERIFY(*third != *first);
        QCOMPARE(q.records().size(), size_t(2));
        // And once it has ended (it fails again), "Run again" runs it again:
        // the row of a finished job must not answer with a job that is over.
        q.holdQueue(false);
        QVERIFY(reaches(q, third, JobState::Failed));
        q.holdQueue(true);
        const auto fourth = q.retry(*bad);
        QVERIFY(fourth.ok());
        QVERIFY(*fourth != *third);
        QCOMPARE(q.records().size(), size_t(3));
        QCOMPARE(stateOf(q, fourth), JobState::Queued);
        QCOMPARE(q.removeWaiting(), 1);
    }

    // What may already have changed something on the console (a payload sent)
    // is not repeated with all the others: it is named, and retried by itself.
    void retryAllLeavesWhatMayHaveChangedTheConsole()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        auto build = q.enqueue(kFake, params(QStringLiteral("Build"), 1, {{QStringLiteral("fail"), true}}));
        auto payload = q.enqueue(kFake, params(QStringLiteral("Send payload"), 1, {{QStringLiteral("fail"), true}, {QStringLiteral("once"), true}}));
        QVERIFY(reaches(q, build, JobState::Failed) && reaches(q, payload, JobState::Failed));
        QCOMPARE(q.retryableCount(), 1);
        q.holdQueue(true);
        QStringList refused;
        const QStringList again = q.retryFailed(&refused);
        QCOMPARE(again.size(), 1);
        QCOMPARE(q.record(again.first())->title, QStringLiteral("Build"));
        QCOMPARE(refused.size(), 1);
        QVERIFY2(refused.first().startsWith(QStringLiteral("Send payload: ")), qPrintable(refused.first()));
        QVERIFY(!q.record(*payload)->retried);
        QVERIFY(q.retry(*payload).ok()); // by itself, as before
        QCOMPARE(q.removeWaiting(), 2);
    }

    // "Retry all" runs each job that failed once more, once.
    void retryAllTakesEveryJobThatFailedOnce()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        auto good = q.enqueue(kFake, params(QStringLiteral("Good")));
        auto bad = q.enqueue(kFake, params(QStringLiteral("Bad"), 1, {{QStringLiteral("fail"), true}}));
        auto worse = q.enqueue(kFake, params(QStringLiteral("Worse"), 1, {{QStringLiteral("fail"), true}}));
        QVERIFY(reaches(q, worse, JobState::Failed) && reaches(q, bad, JobState::Failed) && reaches(q, good, JobState::Succeeded));
        QCOMPARE(q.retryableCount(), 2);
        q.holdQueue(true);
        const QStringList again = q.retryFailed();
        QCOMPARE(again.size(), 2);
        QCOMPARE(q.record(again.at(0))->title, QStringLiteral("Bad"));
        QCOMPARE(q.record(again.at(1))->title, QStringLiteral("Worse"));
        QVERIFY(q.record(*bad)->retried && q.record(*worse)->retried);
        QCOMPARE(q.retryableCount(), 0);
        QVERIFY(q.retryFailed().isEmpty());
        QCOMPARE(q.removeWaiting(), 2);
    }

    void waitingJobsMoveToEitherEnd()
    {
        auto s = store();
        JobQueue q(*s, m_reg.jobs);
        auto done = q.enqueue(kFake, params(QStringLiteral("Done")));
        QVERIFY(reaches(q, done, JobState::Succeeded));
        q.holdQueue(true);
        auto a = q.enqueue(kFake, params(QStringLiteral("A")));
        auto b = q.enqueue(kFake, params(QStringLiteral("B")));
        auto c = q.enqueue(kFake, params(QStringLiteral("C")));
        const auto order = [&] {
            QString out;
            for (const auto& r : q.records())
                out += r.title.left(1);
            return out;
        };
        QCOMPARE(order(), QStringLiteral("DABC"));
        QVERIFY(q.moveToFront(*c));
        QCOMPARE(order(), QStringLiteral("DCAB"));
        QVERIFY(q.moveToEnd(*a));
        QCOMPARE(order(), QStringLiteral("DCBA"));
        QCOMPARE(q.runningCount(), 0); // a held queue stays held
        QSignalSpy idle(&q, &JobQueue::idle);
        QCOMPARE(q.removeWaiting(), 3);
        QCOMPARE(order(), QStringLiteral("D"));
        QCOMPARE(idle.count(), 1);
        QVERIFY(b.ok());
    }

    // Raised during a long build, the limit counts at once.
    void moreJobsAtTheSameTimeCountsAtOnce()
    {
        overrideDriveKindForTests(DriveKind::SolidState);
        auto s = store(1);
        JobQueue q(*s, m_reg.jobs);
        auto a = q.enqueue(kFake, params(QStringLiteral("A"), 60));
        auto b = q.enqueue(kFake, params(QStringLiteral("B"), 1));
        QCOMPARE(stateOf(q, b), JobState::Queued);
        QVERIFY(s->setValue(general::keys::kMaxConcurrentJobs, 2).ok());
        QVERIFY(stateOf(q, b) != JobState::Queued);
        QVERIFY(reaches(q, a, JobState::Succeeded));
    }

    // The computer stays awake for a start time or a retry that is due.
    void keepsAwakeForWhatIsAboutToStart()
    {
        auto s = store();
        QVERIFY(s->setValue(general::keys::kKeepAwake, true).ok());
        JobQueue q(*s, m_reg.jobs);
        q.holdQueue(true);
        // (On Linux and macOS the refusal comes a moment later.)
        if (!power::setKeepAwake(true) || QTest::qWaitFor([] { return !power::isKeepingAwake(); }, 700))
            QSKIP("This system has no way to keep the computer awake.");
        power::setKeepAwake(false);
        QVERIFY(q.enqueue(kFake, params(QStringLiteral("Tonight"))).ok());
        QVERIFY(!power::isKeepingAwake());
        q.setStartExpected(true);
        QVERIFY(power::isKeepingAwake());
        q.setStartExpected(false);
        QVERIFY(!power::isKeepingAwake());
        QCOMPARE(q.removeWaiting(), 1);
        q.holdQueue(false);
        QVERIFY(s->setValue(general::keys::kAutoRetryCount, 1).ok());
        auto id = q.enqueue(kFake, params(QStringLiteral("Again"), 1, {{QStringLiteral("fail"), true}}));
        QVERIFY(QTest::qWaitFor([&] { return q.record(*id)->isWaitingToRetry(); }, 5000));
        QVERIFY(power::isKeepingAwake());
        q.cancel(*id);
        QVERIFY(!power::isKeepingAwake());
    }

    // The user cancelled it, then closed the app: it does not come back.
    void aCancelledJobStaysCancelledWhenTheAppCloses()
    {
        auto s = store();
        const QString file = path(QStringLiteral("cancelled/queue.json"));
        JobQueue q(*s, m_reg.jobs);
        q.setPersistencePath(file);
        auto a = q.enqueue(kFake, params(QStringLiteral("Not wanted"), 5, {{QStringLiteral("stepMs"), 150}}));
        QVERIFY(reaches(q, a, JobState::Running));
        q.cancel(*a);
        QCOMPARE(stateOf(q, a), JobState::Cancelling);
        QVERIFY(q.shutdown(5000));
        QCOMPARE(stateOf(q, a), JobState::Cancelled);
        QCOMPARE(savedJobs(file).size(), 0);
    }

    // A power cut can leave half a line at the end of the history.
    void aTornHistoryLineDoesNotSwallowTheNext()
    {
        const QString file = path(QStringLiteral("torn/history.jsonl"));
        JobRecord r;
        r.id = QStringLiteral("J1");
        r.title = QStringLiteral("Before");
        r.state = JobState::Succeeded;
        r.finished = QDateTime::currentDateTime();
        QVERIFY(JobHistory(file).append(r).ok());
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::Append));
            f.write("{\"id\":\"J2\",\"tit");
        }
        r.title = QStringLiteral("After");
        QVERIFY(JobHistory(file).append(r).ok());
        const auto recent = JobHistory(file).recent(5);
        QCOMPARE(int(recent.size()), 2);
        QCOMPARE(recent.front().title, QStringLiteral("After"));
        QCOMPARE(recent.back().title, QStringLiteral("Before"));
    }

    // The folder of a job whose app crashed goes at the next start, not a day
    // later: it can hold a whole unpacked game, which the retry has no room for.
    void aCrashedJobsFolderIsSweptAtOnce()
    {
        const QString custom = path(QStringLiteral("user temp"));
        QVERIFY(QDir().mkpath(custom));
        const QString crashed = custom + QStringLiteral("/fw-job-J101112-001-20261225101112-abcdef");
        const QString unknown = custom + QStringLiteral("/fw-job-J101112-002-20261225101112-abcdef");
        QString marker;
        {
            TempDir running(QStringLiteral("job-J101112-003"), custom);
            QVERIFY(running.isValid());
            QFile f(running.filePath(TempDir::ownerMarkerName()));
            QVERIFY(f.open(QIODevice::ReadOnly));
            marker = QString::fromUtf8(f.readAll());
            QVERIFY(TempDir::isInUse(running.path()) && !TempDir::isOrphaned(running.path()));
            const QString own = QStringLiteral("owner %1 ").arg(QCoreApplication::applicationPid());
            QVERIFY(marker.contains(own));
            // The same process id, started at another time: that process is gone.
            const QString line = marker.mid(marker.indexOf(own), marker.indexOf(u'\n', marker.indexOf(own)) - marker.indexOf(own));
            const QString place = line.section(u' ', 3);
            QVERIFY(!place.isEmpty());
            QString gone = marker;
            gone.replace(line, own + QStringLiteral("1 ") + place);
            QVERIFY(fwtest::writeTextFile(crashed + u'/' + TempDir::ownerMarkerName(), gone.toUtf8()));
            // A process of another account or computer (a shared folder) cannot be looked for from here.
            const QString elsewhere = custom + QStringLiteral("/fw-job-J101112-004-20261225101112-abcdef");
            QString foreign = marker;
            foreign.replace(line, own + QStringLiteral("1 0123456789abcdef"));
            QVERIFY(fwtest::writeTextFile(elsewhere + u'/' + TempDir::ownerMarkerName(), foreign.toUtf8()));
            QVERIFY(!TempDir::isOrphaned(elsewhere));
            QString none = marker;
            none.remove(none.indexOf(own), none.indexOf(u'\n', none.indexOf(own)) - none.indexOf(own) + 1);
            QVERIFY(fwtest::writeTextFile(unknown + u'/' + TempDir::ownerMarkerName(), none.toUtf8()));
            QVERIFY(TempDir::isOrphaned(crashed) && !TempDir::isOrphaned(unknown));
            QCOMPARE(Paths::sweepStaleTempIn(custom, 24), 1);
            QVERIFY(!QFileInfo::exists(crashed));
            QVERIFY(QFileInfo(unknown).isDir()); // nobody can tell whose it is: the day counts
            QVERIFY(QFileInfo(elsewhere).isDir());
            QVERIFY(QFileInfo(running.path()).isDir());
        }
    }

    // Removing languages or undoing a rename must keep off a game another job uses.
    void jobsNameTheGameTheyChange()
    {
        const QString game = path(QStringLiteral("dumps/Game"));
        FakeJob strip(QJsonObject{{QStringLiteral("gameRoot"), game}});
        QCOMPARE(strip.busyPaths(), QStringList{QDir::cleanPath(game)});
        const QString log = path(QStringLiteral("undo/log.json"));
        const QJsonArray entries{QJsonObject{{QStringLiteral("from"), game}, {QStringLiteral("to"), game + QStringLiteral(" (2)")}},
                                 QJsonObject{{QStringLiteral("from"), path(QStringLiteral("dumps/Old"))}, {QStringLiteral("to"), path(QStringLiteral("dumps/New"))}, {QStringLiteral("undone"), true}}};
        QVERIFY(fwtest::writeTextFile(log, QJsonDocument(QJsonObject{{QStringLiteral("entries"), entries}}).toJson()));
        auto undo = m_reg.jobs.create(QStringLiteral("library.rename"), {{QStringLiteral("mode"), QStringLiteral("undo")}, {QStringLiteral("undoLog"), log}});
        QVERIFY(undo.ok());
        QCOMPARE(undo.value()->busyPaths(), (QStringList{QDir::cleanPath(game), QDir::cleanPath(game + QStringLiteral(" (2)"))}));
    }
};

QTEST_GUILESS_MAIN(TstQueueRules)
#include "tst_queue_rules.moc"
