// A job whose process is ended half way: a crash, the Task Manager, a power cut.
//
// The other tests cancel jobs or copy the queue file "as it was at the crash".
// Here a second copy of this program really runs the job with the app's own
// modules and queue, and is killed while it writes or while it reads its
// output back. What the next start finds is then checked:
//
//   * nothing has the output's final name: a half image is never an image;
//   * the game folder (the source) is as it was;
//   * the saved queue brings the job back as Interrupted;
//   * Retry builds it to the end, verified, with the game's files in it, and
//     what the killed run left (the working file, its temporary folder) is gone.
//
// Rows: every image format killed while writing and while verifying, a packed
// folder, and an extraction.

#include "core/FileUtil.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "connect/ps5/Module.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestSupport.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <cstdio>

using namespace fw;

namespace {

// The app's modules and queue, as tst_real_game has them.
struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    std::unique_ptr<JobQueue> queue;
    Env(const QString& settingsFile, const QString& queueFile)
    {
        ModuleContext ctx{*schema, deps, jobs};
        general::registerModule(ctx);
        exfat::registerModule(ctx);
        ufs2::registerModule(ctx);
        pfs::registerModule(ctx);
        fpkg::registerModule(ctx);
        ampr::registerModule(ctx);
        ps5::registerModule(ctx);
        integration::registerModule(ctx);
        store = std::make_unique<SettingsStore>(schema, settingsFile);
        (void)store->load();
        queue = std::make_unique<JobQueue>(*store, jobs);
        queue->setPersistencePath(queueFile);
    }
};

// The copy that is killed: runs the one job of `spec` and says on its
// standard output how far it is ("P <fraction> <phase>").
int runChild(const QString& specFile)
{
    QFile f(specFile);
    if (!f.open(QIODevice::ReadOnly))
        return 3;
    const QJsonObject spec = QJsonDocument::fromJson(f.readAll()).object();
    Paths::overrideRoot(spec.value(QStringLiteral("root")).toString());
    Env env(spec.value(QStringLiteral("settings")).toString(), spec.value(QStringLiteral("queue")).toString());
    QObject::connect(env.queue.get(), &JobQueue::jobChanged, [&](const QString& id) {
        const auto r = env.queue->record(id);
        if (!r)
            return;
        std::printf("P %.4f %s|%s\n", r->state == JobState::Running ? r->progress.overallFraction : -1.0,
                    qPrintable(jobStateName(r->state)), qPrintable(r->progress.phase));
        std::fflush(stdout);
    });
    QObject::connect(env.queue.get(), &JobQueue::jobFinished, [&](const QString& id) {
        const auto r = env.queue->record(id);
        std::printf("END %s\n", r ? qPrintable(jobStateName(r->state)) : "?");
        std::fflush(stdout);
    });
    const auto id = env.queue->enqueue(spec.value(QStringLiteral("kind")).toString(), spec.value(QStringLiteral("params")).toObject(), {});
    if (!id.ok()) {
        std::printf("REFUSED %s\n", qPrintable(id.error().toLogString()));
        std::fflush(stdout);
        return 4;
    }
    // Looked at often: a phase that takes a tenth of a second is still seen.
    QTimer look;
    QString lastPhase;
    double lastFraction = 0;
    QObject::connect(&look, &QTimer::timeout, [&] {
        const auto r = env.queue->record(*id);
        if (r && r->state == JobState::Running && (r->progress.phase != lastPhase || r->progress.overallFraction >= lastFraction + 0.01)) {
            lastPhase = r->progress.phase;
            lastFraction = r->progress.overallFraction;
            std::printf("P %.4f Running|%s\n", r->progress.overallFraction, qPrintable(lastPhase));
            std::fflush(stdout);
        }
    });
    look.start(2);
    return QCoreApplication::exec(); // until it is killed
}

struct Entry {
    bool dir = false;
    qint64 size = 0;
    QByteArray sha;
};
using Manifest = QMap<QString, Entry>;

Manifest manifestOf(const QString& root)
{
    Manifest m;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        const QFileInfo fi = it.fileInfo();
        Entry e;
        e.dir = fi.isDir();
        if (!e.dir) {
            e.size = fi.size();
            QFile f(p);
            QCryptographicHash h(QCryptographicHash::Sha256);
            if (!f.open(QIODevice::ReadOnly) || !h.addData(&f))
                e.sha = "unreadable";
            else
                e.sha = h.result().toHex();
        }
        m.insert(QDir(root).relativeFilePath(p), e);
    }
    return m;
}

QString diffManifests(const Manifest& expected, const Manifest& actual)
{
    QStringList out;
    for (auto it = expected.begin(); it != expected.end(); ++it) {
        const auto a = actual.constFind(it.key());
        if (a == actual.cend())
            out << QStringLiteral("missing: ") + it.key();
        else if (a->dir != it->dir || a->size != it->size || a->sha != it->sha)
            out << QStringLiteral("differs: ") + it.key();
    }
    for (auto it = actual.begin(); it != actual.end(); ++it)
        if (!expected.contains(it.key()))
            out << QStringLiteral("not expected: ") + it.key();
    return out.mid(0, 12).join(u'\n');
}

QStringList listAll(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        out << QDir(root).relativeFilePath(p) + (it.fileInfo().isDir() ? QStringLiteral("/") : QStringLiteral(" (%1)").arg(it.fileInfo().size()));
    }
    out.sort();
    return out;
}

// Bytes no compressor shrinks, written fast: one random megabyte, stamped
// with the file's number and its own position so that no two blocks are alike.
bool writeBig(const QString& path, qint64 size, quint32 seed)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    QByteArray block(1 << 20, Qt::Uninitialized);
    QRandomGenerator rng(seed);
    rng.fillRange(reinterpret_cast<quint32*>(block.data()), block.size() / 4);
    for (qint64 at = 0; at < size; at += block.size()) {
        const quint64 stamp = (quint64(seed) << 40) ^ quint64(at);
        memcpy(block.data(), &stamp, sizeof stamp);
        const qint64 n = std::min<qint64>(block.size(), size - at);
        if (f.write(block.constData(), n) != n)
            return false;
    }
    return f.flush();
}

} // namespace

class TestKillRecovery : public QObject {
    Q_OBJECT

    QTemporaryDir m_temp;
    QString m_game;
    Manifest m_source;

    QString path(const QString& rel) const { return m_temp.filePath(rel); }

    struct Killed {
        bool killed = false; // ended by the test while the job ran
        double at = 0;       // the job's progress when it was killed
        QString phase, note;
    };

    // Starts the copy of this program for one job and ends it once the job
    // has passed `killAt` of its way and, if given, is in a phase called `killInPhase`.
    Killed runAndKill(const QString& name, const QString& kind, const QJsonObject& params, double killAt, const QByteArray& killInPhase = {})
    {
        Killed k;
        const QString specFile = path(name + QStringLiteral(".spec.json"));
        const QJsonObject spec{{QStringLiteral("root"), path(QStringLiteral("appdata"))},
                               {QStringLiteral("settings"), path(name + QStringLiteral(".settings.json"))},
                               {QStringLiteral("queue"), path(name + QStringLiteral(".queue.json"))},
                               {QStringLiteral("kind"), kind},
                               {QStringLiteral("params"), params}};
        if (!fwtest::writeTextFile(specFile, QJsonDocument(spec).toJson())) {
            k.note = QStringLiteral("could not write the job's description");
            return k;
        }
        QProcess p;
        p.setProcessChannelMode(QProcess::SeparateChannels);
        p.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--killed-child"), specFile});
        if (!p.waitForStarted(20000)) {
            k.note = QStringLiteral("the copy did not start");
            return k;
        }
        QElapsedTimer t;
        t.start();
        QByteArray pending;
        while (t.elapsed() < 180000 && p.state() == QProcess::Running) {
            p.waitForReadyRead(20);
            pending += p.readAllStandardOutput();
            qsizetype nl;
            while ((nl = pending.indexOf('\n')) >= 0) {
                const QByteArray line = pending.left(nl).trimmed();
                pending.remove(0, nl + 1);
                if (line.startsWith("END ") || line.startsWith("REFUSED ")) {
                    k.note = QStringLiteral("the job ended before it could be killed: ") + QString::fromUtf8(line);
                    p.kill();
                    p.waitForFinished(20000);
                    return k;
                }
                if (!line.startsWith("P "))
                    continue;
                const QList<QByteArray> parts = line.mid(2).split(' ');
                const double fraction = parts.value(0).toDouble();
                const QByteArray where = line.mid(2 + parts.value(0).size() + 1);
                if (fraction >= killAt && (killInPhase.isEmpty() || where.contains(killInPhase))) {
                    p.kill(); // TerminateProcess / SIGKILL: no clean-up runs
                    p.waitForFinished(20000);
                    k.killed = true;
                    k.at = fraction;
                    k.phase = QString::fromUtf8(where);
                    return k;
                }
            }
        }
        k.note = QStringLiteral("the copy ended by itself or never got that far");
        p.kill();
        p.waitForFinished(20000);
        return k;
    }

    // The next start: the saved queue, restored. The one job in it.
    struct Next {
        std::unique_ptr<Env> env;
        std::optional<JobRecord> job;
    };
    Next nextStart(const QString& name)
    {
        Next n;
        n.env = std::make_unique<Env>(path(name + QStringLiteral(".settings.json")), path(name + QStringLiteral(".queue.json")));
        if (!n.env->queue->restoreQueue().ok())
            return n;
        const auto all = n.env->queue->records();
        if (all.size() == 1)
            n.job = all.front();
        return n;
    }

    std::optional<JobRecord> finish(JobQueue& q, const Result<QString>& id)
    {
        if (!id.ok())
            return std::nullopt;
        q.holdQueue(false);
        (void)QTest::qWaitFor([&] { const auto r = q.record(*id); return r && isTerminal(r->state); }, 600000);
        return q.record(*id);
    }

    static QString describe(const std::optional<JobRecord>& r)
    {
        if (!r)
            return QStringLiteral("no record");
        if (r->error)
            return jobStateName(r->state) + QStringLiteral(": ") + r->error->toLogString();
        if (r->outcome)
            return jobStateName(r->state) + QStringLiteral(": ") + verificationName(r->outcome->verification) + u' ' + r->outcome->summary
                   + u' ' + r->outcome->verificationDetail;
        return jobStateName(r->state);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_temp.isValid());
        fwtest::isolateAppData(m_temp);
        Paths::overrideRoot(path(QStringLiteral("appdata"))); // the same folders the killed copies use
        m_game = path(QStringLiteral("PPSA09999"));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/eboot.bin"), QByteArray("\x7f" "ELF") + QByteArray(90000, 'e')));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/sce_sys/param.json"),
                                      R"({"titleId":"PPSA09999","contentId":"IV9999-PPSA09999_00-KILLTESTGAME0000","contentVersion":"01.000.000","localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Kill Test"}}})"));
        for (int i = 0; i < 6; ++i)
            QVERIFY(writeBig(m_game + QStringLiteral("/data/part%1.bin").arg(i), qint64(56) * 1024 * 1024 + i * 4099, quint32(100 + i)));
        for (int i = 0; i < 40; ++i)
            QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/data/small/s%1.txt").arg(i), QByteArray(3000 + i * 517, char('a' + i % 26))));
        m_source = manifestOf(m_game);
        QCOMPARE(m_source.size(), 51);
    }

    void buildIsKilled_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QString>("ext");
        QTest::addColumn<double>("killAt");
        const struct {
            const char* id;
            QString kind;
            const char* ext;
        } formats[] = {{"exfat", exfat::kJobBuild, "exfat"},
                       {"ffpkg", ufs2::kinds::kBuild, "ffpkg"},
                       {"ffpfs", pfs::kinds::kBuild, "ffpfs"},
                       {"ffpfsc", pfs::kinds::kBuild, "ffpfsc"}};
        for (const auto& f : formats) {
            QTest::addRow("%s, while writing", f.id) << f.kind << QString::fromLatin1(f.ext) << 0.25;
            QTest::addRow("%s, while verifying", f.id) << f.kind << QString::fromLatin1(f.ext) << 0.8;
        }
    }

    void buildIsKilled()
    {
        QFETCH(QString, kind);
        QFETCH(QString, ext);
        QFETCH(double, killAt);
        const QString name = ext + (killAt < 0.5 ? QStringLiteral("-w") : QStringLiteral("-v"));
        const QString dir = path(QStringLiteral("out-") + name);
        const QString image = dir + QStringLiteral("/game.") + ext;
        QJsonObject params{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}};
        if (ext.startsWith(QStringLiteral("ffpfs")))
            params.insert(QStringLiteral("format"), ext);

        const bool whileVerifying = killAt > 0.5;
        Killed k;
        for (int attempt = 0; attempt < 5 && !k.killed; ++attempt) {
            (void)removeTreeSafely(dir);
            QFile::remove(path(name + QStringLiteral(".queue.json")));
            k = runAndKill(name, kind, params, whileVerifying ? 0.0 : killAt, whileVerifying ? QByteArray("Verif") : QByteArray());
        }
        // Reading a small image back takes a blink on a fast drive: the copy
        // can be through before it is seen there.
        if (!k.killed && whileVerifying)
            QSKIP("The verification was over before the copy could be killed in it (five tries).");
        QVERIFY2(k.killed, qPrintable(k.note));
        qInfo().noquote() << QStringLiteral("killed at %1 % (%2); left: %3").arg(k.at * 100, 0, 'f', 0).arg(k.phase, listAll(dir).join(QStringLiteral(", ")));

        // A half image never has the image's name, and the game is as it was.
        QVERIFY2(!QFileInfo::exists(image), "the killed build left a file under the image's final name");
        QCOMPARE(diffManifests(m_source, manifestOf(m_game)), QString());

        // The next start.
        Next next = nextStart(name);
        QVERIFY2(next.job.has_value(), "the saved queue did not bring the job back");
        QCOMPARE(next.job->state, JobState::Interrupted);
        QVERIFY(next.job->error.has_value());
        // The killed copy's temporary folder belongs to nobody now.
        (void)Paths::sweepStaleTemp(24);
        QVERIFY2(QDir(Paths::tempRoot()).entryList({QStringLiteral("fw-job-*")}, QDir::Dirs).isEmpty(),
                 qPrintable(QDir(Paths::tempRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).join(u' ')));

        // Retry: to the end, verified, nothing of the killed run beside it.
        const auto again = finish(*next.env->queue, next.env->queue->retry(next.job->id));
        QVERIFY2(again && again->state == JobState::Succeeded && again->outcome && again->outcome->verification == Verification::Passed,
                 qPrintable(describe(again)));
        QVERIFY(QFileInfo(image).isFile());
        QStringList left;
        for (const QString& n : QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
            if (n != QFileInfo(image).fileName())
                left << n;
        QVERIFY2(left.isEmpty(), qPrintable(left.join(u' ')));
        const auto compared = finish(*next.env->queue, next.env->queue->enqueue(integration::kCompareJob,
                                                                               {{QStringLiteral("a"), image}, {QStringLiteral("b"), m_game}}, {}));
        QVERIFY2(compared && compared->state == JobState::Succeeded && compared->outcome, qPrintable(describe(compared)));
        QVERIFY2(compared->outcome->details.value(QStringLiteral("identical")).toBool(), qPrintable(compared->outcome->summary));
        QCOMPARE(diffManifests(m_source, manifestOf(m_game)), QString());
        (void)removeTreeSafely(dir);
    }

    // A packed folder: what is at the output's name after the kill is not a
    // game that passes for packed, and packing again gives the whole game.
    void packingIsKilled()
    {
        const QString name = QStringLiteral("packed");
        const QString dir = path(QStringLiteral("out-packed"));
        const QString out = dir + QStringLiteral("/game");
        const QJsonObject params{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}};
        Killed k;
        for (int attempt = 0; attempt < 3 && !k.killed; ++attempt) {
            (void)removeTreeSafely(dir);
            QFile::remove(path(name + QStringLiteral(".queue.json")));
            k = runAndKill(name, ampr::kPackJob, params, 0.3);
        }
        QVERIFY2(k.killed, qPrintable(k.note));
        qInfo().noquote() << QStringLiteral("killed at %1 % (%2); left: %3").arg(k.at * 100, 0, 'f', 0).arg(k.phase, listAll(dir).mid(0, 12).join(QStringLiteral(", ")));
        QCOMPARE(diffManifests(m_source, manifestOf(m_game)), QString());

        Next next = nextStart(name);
        QVERIFY2(next.job.has_value(), "the saved queue did not bring the job back");
        QCOMPARE(next.job->state, JobState::Interrupted);
        const auto again = finish(*next.env->queue, next.env->queue->retry(next.job->id));
        QVERIFY2(again && again->state == JobState::Succeeded && again->outcome && again->outcome->verification != Verification::Failed,
                 qPrintable(describe(again)));
        const QString back = dir + QStringLiteral("/unpacked");
        const auto unpacked = finish(*next.env->queue, next.env->queue->enqueue(ampr::kUnpackJob,
                                                                               {{QStringLiteral("source"), out}, {QStringLiteral("output"), back}}, {}));
        QVERIFY2(unpacked && unpacked->state == JobState::Succeeded, qPrintable(describe(unpacked)));
        // Packing adds the runtime and its index; the game's own files are all there.
        Manifest got = manifestOf(back);
        for (const char* added : {"fakelib", "fakelib/libSceAmpr.sprx", "ampr_emu.index"})
            got.remove(QLatin1String(added));
        QCOMPARE(diffManifests(m_source, got), QString());
        (void)removeTreeSafely(dir);
    }

    // An extraction into a new folder, killed while it writes the files and
    // while it reads them back: the folder's name is taken only by a whole
    // extraction, and Retry gives every file. What the killed run left is
    // known as the app's own and replaced, never "a folder that exists".
    void extractionIsKilled_data()
    {
        QTest::addColumn<QString>("buildKind");
        QTest::addColumn<QString>("extractKind");
        QTest::addColumn<QString>("ext");
        QTest::addColumn<bool>("whileVerifying");
        const struct {
            const char* id;
            QString build, extract;
        } formats[] = {{"exfat", exfat::kJobBuild, exfat::kJobExtract},
                       {"ffpkg", ufs2::kinds::kBuild, ufs2::kinds::kExtract},
                       {"ffpfs", pfs::kinds::kBuild, pfs::kinds::kExtract},
                       {"ffpfsc", pfs::kinds::kBuild, pfs::kinds::kExtract}};
        for (const auto& f : formats) {
            QTest::addRow("%s, while extracting", f.id) << f.build << f.extract << QString::fromLatin1(f.id) << false;
            // The PFS extraction has one phase: it does not read its files back.
            if (f.extract != pfs::kinds::kExtract)
                QTest::addRow("%s, while verifying", f.id) << f.build << f.extract << QString::fromLatin1(f.id) << true;
        }
    }

    void extractionIsKilled()
    {
        QFETCH(QString, buildKind);
        QFETCH(QString, extractKind);
        QFETCH(QString, ext);
        QFETCH(bool, whileVerifying);
        const QString name = QStringLiteral("x-") + ext + (whileVerifying ? QStringLiteral("-v") : QStringLiteral("-w"));
        const QString dir = path(QStringLiteral("out-") + name);
        (void)removeTreeSafely(dir);
        QVERIFY(QDir().mkpath(dir));
        const QString imageName = QStringLiteral("game.") + ext;
        const QString image = dir + u'/' + imageName;
        {
            Env env(path(QStringLiteral("x.settings.json")), path(QStringLiteral("x.queue.json")));
            QJsonObject build{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}};
            if (ext.startsWith(QStringLiteral("ffpfs")))
                build.insert(QStringLiteral("format"), ext);
            const auto built = finish(*env.queue, env.queue->enqueue(buildKind, build, {}));
            QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        }
        const QByteArray imageSha = manifestOf(dir).value(imageName).sha;
        const QString out = dir + QStringLiteral("/files");
        QJsonObject params{{QStringLiteral("image"), image}, {QStringLiteral("output"), out}};
        if (ext.startsWith(QStringLiteral("ffpfs")))
            params.insert(QStringLiteral("deep"), true);
        Killed k;
        for (int attempt = 0; attempt < 5 && !k.killed; ++attempt) {
            for (const QString& n : QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
                if (n != imageName) {
                    (void)removeTreeSafely(dir + u'/' + n);
                    QFile::remove(dir + u'/' + n);
                }
            QFile::remove(path(name + QStringLiteral(".queue.json")));
            k = runAndKill(name, extractKind, params, whileVerifying ? 0.0 : 0.1, whileVerifying ? QByteArray("Verif") : QByteArray("Extract"));
        }
        if (!k.killed && whileVerifying)
            QSKIP("The verification was over before the copy could be killed in it (five tries).");
        QVERIFY2(k.killed, qPrintable(k.note));
        qInfo().noquote() << QStringLiteral("killed at %1 % (%2); left: %3").arg(k.at * 100, 0, 'f', 0).arg(k.phase, listAll(dir).mid(0, 6).join(QStringLiteral(", ")));
        QVERIFY2(!QFileInfo::exists(out), "the killed extraction left a folder under the final name");

        Next next = nextStart(name);
        QVERIFY2(next.job.has_value(), "the saved queue did not bring the job back");
        QCOMPARE(next.job->state, JobState::Interrupted);
        const auto again = finish(*next.env->queue, next.env->queue->retry(next.job->id));
        QVERIFY2(again && again->state == JobState::Succeeded && again->outcome
                     && again->outcome->verification == (extractKind == pfs::kinds::kExtract ? Verification::NotRun : Verification::Passed),
                 qPrintable(describe(again)));
        QCOMPARE(diffManifests(m_source, manifestOf(out)), QString());
        QStringList left;
        for (const QString& n : QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
            if (n != imageName && n != QStringLiteral("files"))
                left << n;
        QVERIFY2(left.isEmpty(), qPrintable(left.join(u' ')));
        QCOMPARE(manifestOf(dir).value(imageName).sha, imageSha); // the image was only read
        (void)removeTreeSafely(dir);
    }

    // A conversion: the image it converts is as it was, nothing has the new
    // image's name, and Retry gives an image with the game's files.
    void conversionIsKilled_data()
    {
        QTest::addColumn<QString>("buildKind");
        QTest::addColumn<QString>("from");
        QTest::addColumn<QString>("to");
        QTest::addRow("exfat to ffpfsc") << exfat::kJobBuild << QStringLiteral("exfat") << QStringLiteral("ffpfsc");
        QTest::addRow("ffpfsc to exfat") << pfs::kinds::kBuild << QStringLiteral("ffpfsc") << QStringLiteral("exfat");
        QTest::addRow("ffpkg to ffpfs") << ufs2::kinds::kBuild << QStringLiteral("ffpkg") << QStringLiteral("ffpfs");
    }

    void conversionIsKilled()
    {
        QFETCH(QString, buildKind);
        QFETCH(QString, from);
        QFETCH(QString, to);
        const QString name = QStringLiteral("c-") + from + u'-' + to;
        const QString dir = path(QStringLiteral("out-") + name);
        (void)removeTreeSafely(dir);
        QVERIFY(QDir().mkpath(dir));
        const QString imageName = QStringLiteral("game.") + from;
        const QString image = dir + u'/' + imageName;
        {
            Env env(path(QStringLiteral("x.settings.json")), path(QStringLiteral("x.queue.json")));
            QJsonObject build{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}};
            if (from.startsWith(QStringLiteral("ffpfs")))
                build.insert(QStringLiteral("format"), from);
            const auto built = finish(*env.queue, env.queue->enqueue(buildKind, build, {}));
            QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        }
        const QByteArray imageSha = manifestOf(dir).value(imageName).sha;
        const QString outName = QStringLiteral("converted.") + to;
        const QString out = dir + u'/' + outName;
        const QJsonObject params{{QStringLiteral("image"), image}, {QStringLiteral("output"), out}, {QStringLiteral("format"), to}};
        Killed k;
        for (int attempt = 0; attempt < 3 && !k.killed; ++attempt) {
            for (const QString& n : QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
                if (n != imageName) {
                    (void)removeTreeSafely(dir + u'/' + n);
                    QFile::remove(dir + u'/' + n);
                }
            QFile::remove(path(name + QStringLiteral(".queue.json")));
            k = runAndKill(name, integration::kConvertJob, params, 0.4);
        }
        QVERIFY2(k.killed, qPrintable(k.note));
        qInfo().noquote() << QStringLiteral("killed at %1 % (%2); left: %3").arg(k.at * 100, 0, 'f', 0).arg(k.phase, listAll(dir).mid(0, 6).join(QStringLiteral(", ")));
        QVERIFY2(!QFileInfo::exists(out), "the killed conversion left a file under the new image's name");
        QCOMPARE(manifestOf(dir).value(imageName).sha, imageSha);

        Next next = nextStart(name);
        QVERIFY2(next.job.has_value(), "the saved queue did not bring the job back");
        QCOMPARE(next.job->state, JobState::Interrupted);
        (void)Paths::sweepStaleTemp(24);
        QVERIFY2(QDir(Paths::tempRoot()).entryList({QStringLiteral("fw-job-*")}, QDir::Dirs).isEmpty(),
                 qPrintable(QDir(Paths::tempRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).join(u' ')));
        const auto again = finish(*next.env->queue, next.env->queue->retry(next.job->id));
        QVERIFY2(again && again->state == JobState::Succeeded && again->outcome && again->outcome->verification == Verification::Passed,
                 qPrintable(describe(again)));
        QStringList left;
        for (const QString& n : QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
            if (n != imageName && n != outName)
                left << n;
        QVERIFY2(left.isEmpty(), qPrintable(left.join(u' ')));
        const auto compared = finish(*next.env->queue, next.env->queue->enqueue(integration::kCompareJob,
                                                                               {{QStringLiteral("a"), out}, {QStringLiteral("b"), m_game}}, {}));
        QVERIFY2(compared && compared->state == JobState::Succeeded && compared->outcome, qPrintable(describe(compared)));
        QVERIFY2(compared->outcome->details.value(QStringLiteral("identical")).toBool(), qPrintable(compared->outcome->summary));
        QCOMPARE(manifestOf(dir).value(imageName).sha, imageSha);
        (void)removeTreeSafely(dir);
    }
};

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QStringList args = QCoreApplication::arguments();
    if (args.size() == 3 && args.at(1) == QStringLiteral("--killed-child"))
        return runChild(args.at(2));
    TestKillRecovery test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_kill_recovery.moc"
