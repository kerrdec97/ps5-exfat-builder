// A drive that fills up while a job writes to it (opt-in).
//
// Before a job starts, the app checks that its result fits. This test is
// about what the check cannot see: another program takes the room while the
// job is half way. Each row starts a job whose output goes to a small drive,
// pauses it once it has written a part, fills the drive, lets the job go on,
// and expects:
//
//   * the job fails and says the drive is full (not "could not write", which
//     sends a user looking for a broken drive or a locked file);
//   * nothing is left on the drive: no half image, no working file or folder;
//   * the game folder or image it read from is as it was;
//   * with the room back, Retry ends verified with the game's files.
//
//   FW_SMALL_DRIVE  a folder on a small file system that only this test uses,
//                   with 1.8 GiB to 8 GiB free. On Linux, as root:
//                     mount -t tmpfs -o size=2g,mode=1777 tmpfs /mnt/fwsmall
//                   The folder must be empty; the test leaves it empty.
//
// Unset, every function is skipped. A file system that keeps the room for a
// file as soon as it gets its size (NTFS, exFAT) cannot be filled under a job
// whose file has its size already: such a row is skipped with a note.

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
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <QStorageInfo>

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

class TestDiskFull : public QObject {
    Q_OBJECT

    QTemporaryDir m_temp;
    QString m_small, m_game;
    Manifest m_source;
    std::unique_ptr<Env> m_env;

    QString path(const QString& rel) const { return m_temp.filePath(rel); }
    bool off() const { return m_small.isEmpty(); }

    static qint64 bytesUnder(const QString& dir)
    {
        qint64 n = 0;
        QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            n += it.fileInfo().size();
        }
        return n;
    }

    // Takes all the room that is left on the small drive.
    qint64 fill()
    {
        QFile f(m_small + QStringLiteral("/_filler.bin"));
        if (!f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Unbuffered))
            return -1;
        qint64 written = 0;
        for (qint64 chunk = 1 << 20; chunk >= 512; chunk /= 4) {
            const QByteArray block(chunk, 'F');
            while (f.write(block) == chunk)
                written += chunk;
            f.unsetError();
        }
        return written;
    }
    void unfill() { QFile::remove(m_small + QStringLiteral("/_filler.bin")); }

    std::optional<JobRecord> wait(const Result<QString>& id)
    {
        if (!id.ok()) {
            JobRecord r;
            r.state = JobState::Failed;
            r.error = id.error();
            return r;
        }
        (void)QTest::qWaitFor([&] { const auto r = m_env->queue->record(*id); return r && isTerminal(r->state); }, 600000);
        return m_env->queue->record(*id);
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

    // One job whose output is `out` (a file or a folder in `dir` on the small
    // drive): started, the drive filled under it, then run again with room.
    // `filesAre`: the folder that must hold the game's files at the end, if any.
    void fillUnder(const QString& kind, const QJsonObject& params, const QString& dir, const QString& out, Verification expected,
                   const QString& filesAre = {})
    {
        QVERIFY(QDir().mkpath(dir));
        const auto id = m_env->queue->enqueue(kind, params, {});
        QVERIFY2(id.ok(), id.ok() ? "" : qPrintable(id.error().toLogString()));
        // Until a part of the result is written: then the job stands still
        // (a fast drive would have the rest written before it is full).
        const qint64 atLeast = 8 * 1024 * 1024;
        qint64 seen = 0;
        const bool half = QTest::qWaitFor([&] {
            const auto r = m_env->queue->record(*id);
            return (r && isTerminal(r->state)) || (seen = bytesUnder(dir)) >= atLeast;
        }, 120000);
        QVERIFY2(half, "the job wrote nothing to the small drive");
        m_env->queue->pauseJob(*id);
        (void)QTest::qWaitFor([&] {
            const auto r = m_env->queue->record(*id);
            return r && (isTerminal(r->state) || r->state == JobState::Paused);
        }, 60000);
        if (const auto r = m_env->queue->record(*id); !r || isTerminal(r->state)) {
            const QString how = describe(r);
            (void)removeTreeSafely(dir);
            QVERIFY2(false, qPrintable(QStringLiteral("the job ended before the drive could be filled under it: ") + how));
        }
        const qint64 filled = fill();
        m_env->queue->resumeJob(*id);
        const auto first = wait(id);
        qInfo().noquote() << QStringLiteral("filled with %1 MiB when %2 MiB were written: %3")
                                 .arg(filled / 1048576).arg(seen / 1048576).arg(describe(first).left(300));
        if (first && first->state == JobState::Succeeded) {
            // The file had its size and the drive kept that room: nothing to see here.
            unfill();
            (void)removeTreeSafely(dir);
            QSKIP("This drive keeps the room for a file that has its size: it could not be filled under the job.");
        }
        QVERIFY2(first && first->state == JobState::Failed && first->error, qPrintable(describe(first)));
        QVERIFY2(first->error->code == ErrorCode::InsufficientSpace,
                 qPrintable(QStringLiteral("a full drive was reported as %1").arg(describe(first))));
        QVERIFY2(!QFileInfo::exists(out), "the failed job left something under the result's name");
        QVERIFY2(listAll(dir).isEmpty(), qPrintable(QStringLiteral("left on the drive: ") + listAll(dir).mid(0, 8).join(QStringLiteral(", "))));
        QCOMPARE(diffManifests(m_source, manifestOf(m_game)), QString());

        // With the room back.
        unfill();
        const auto again = wait(m_env->queue->retry(*id));
        QVERIFY2(again && again->state == JobState::Succeeded && again->outcome && again->outcome->verification == expected,
                 qPrintable(describe(again)));
        QVERIFY(QFileInfo::exists(out));
        if (!filesAre.isEmpty())
            QCOMPARE(diffManifests(m_source, manifestOf(filesAre)), QString());
        else if (QFileInfo(out).isFile()) {
            const auto compared = wait(m_env->queue->enqueue(integration::kCompareJob, {{QStringLiteral("a"), out}, {QStringLiteral("b"), m_game}}, {}));
            QVERIFY2(compared && compared->state == JobState::Succeeded && compared->outcome
                         && compared->outcome->details.value(QStringLiteral("identical")).toBool(),
                     qPrintable(describe(compared)));
        }
        QVERIFY(removeTreeSafely(dir).ok());
    }

    // An image of the game on the ordinary drive, to extract or convert from.
    QString imageOf(const QString& kind, const QString& ext)
    {
        const QString image = path(QStringLiteral("images/game.") + ext);
        if (QFileInfo::exists(image))
            return image;
        QJsonObject build{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}};
        if (ext.startsWith(QStringLiteral("ffpfs")))
            build.insert(QStringLiteral("format"), ext);
        const auto built = wait(m_env->queue->enqueue(kind, build, {}));
        return built && built->state == JobState::Succeeded ? image : QString();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_temp.isValid());
        fwtest::isolateAppData(m_temp);
        const QString small = qEnvironmentVariable("FW_SMALL_DRIVE");
        if (small.isEmpty())
            return;
        QVERIFY2(QFileInfo(small).isDir(), "FW_SMALL_DRIVE is not a folder");
        QVERIFY2(QDir(small).isEmpty(), "FW_SMALL_DRIVE is not empty: the test only uses a folder of its own");
        const qint64 free = QStorageInfo(small).bytesAvailable();
        QVERIFY2(free >= qint64(1800) << 20 && free <= qint64(8) << 30,
                 qPrintable(QStringLiteral("FW_SMALL_DRIVE has %1 MiB free; 1.8 GiB to 8 GiB are wanted").arg(free >> 20)));
        QVERIFY2(QStorageInfo(small).rootPath() != QStorageInfo(m_temp.path()).rootPath(),
                 "FW_SMALL_DRIVE is on the drive of the temporary folder: filling it would fill that one");
        m_small = QDir(small).absolutePath();
        m_game = path(QStringLiteral("PPSA09998"));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/eboot.bin"), QByteArray("\x7f" "ELF") + QByteArray(90000, 'e')));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/sce_sys/param.json"),
                                      R"({"titleId":"PPSA09998","contentId":"IV9999-PPSA09998_00-FULLTESTGAME0000","contentVersion":"01.000.000","localizedParameters":{"defaultLanguage":"en-US","en-US":{"titleName":"Full Test"}}})"));
        for (int i = 0; i < 5; ++i)
            QVERIFY(writeBig(m_game + QStringLiteral("/data/part%1.bin").arg(i), qint64(72) * 1024 * 1024 + i * 4099, quint32(200 + i)));
        for (int i = 0; i < 30; ++i)
            QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/data/small/s%1.txt").arg(i), QByteArray(3000 + i * 517, char('a' + i % 26))));
        m_source = manifestOf(m_game);
        m_env = std::make_unique<Env>(path(QStringLiteral("settings.json")), path(QStringLiteral("queue.json")));
        // No reserve: the drive is small, and the test is about the room running out, not about the reserve.
        QVERIFY(m_env->store->setValue(QStringLiteral("storage.freeSpaceMarginMiB"), 0).ok());
    }

    void cleanupTestCase()
    {
        m_env.reset();
        if (!off()) {
            unfill();
            for (const QString& n : QDir(m_small).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
                (void)removeTreeSafely(m_small + u'/' + n);
        }
    }

    void cleanup()
    {
        if (!off())
            unfill();
    }

    void buildOnADriveThatFills_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QString>("ext");
        QTest::addRow("exfat") << exfat::kJobBuild << QStringLiteral("exfat");
        QTest::addRow("ffpkg") << ufs2::kinds::kBuild << QStringLiteral("ffpkg");
        QTest::addRow("ffpfs") << pfs::kinds::kBuild << QStringLiteral("ffpfs");
        QTest::addRow("ffpfsc") << pfs::kinds::kBuild << QStringLiteral("ffpfsc");
    }

    void buildOnADriveThatFills()
    {
        if (off())
            QSKIP("Set FW_SMALL_DRIVE to a folder on a small drive of its own to run this.");
        QFETCH(QString, kind);
        QFETCH(QString, ext);
        const QString dir = m_small + QStringLiteral("/build-") + ext;
        const QString out = dir + QStringLiteral("/game.") + ext;
        QJsonObject params{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}};
        if (ext.startsWith(QStringLiteral("ffpfs")))
            params.insert(QStringLiteral("format"), ext);
        fillUnder(kind, params, dir, out, Verification::Passed);
    }

    void packingOnADriveThatFills()
    {
        if (off())
            QSKIP("Set FW_SMALL_DRIVE to a folder on a small drive of its own to run this.");
        const QString dir = m_small + QStringLiteral("/pack");
        const QString out = dir + QStringLiteral("/game");
        fillUnder(ampr::kPackJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}}, dir, out, Verification::Passed);
    }

    void extractionOnADriveThatFills_data()
    {
        QTest::addColumn<QString>("buildKind");
        QTest::addColumn<QString>("extractKind");
        QTest::addColumn<QString>("ext");
        QTest::addRow("exfat") << exfat::kJobBuild << exfat::kJobExtract << QStringLiteral("exfat");
        QTest::addRow("ffpkg") << ufs2::kinds::kBuild << ufs2::kinds::kExtract << QStringLiteral("ffpkg");
        QTest::addRow("ffpfs") << pfs::kinds::kBuild << pfs::kinds::kExtract << QStringLiteral("ffpfs");
        QTest::addRow("ffpfsc") << pfs::kinds::kBuild << pfs::kinds::kExtract << QStringLiteral("ffpfsc");
    }

    void extractionOnADriveThatFills()
    {
        if (off())
            QSKIP("Set FW_SMALL_DRIVE to a folder on a small drive of its own to run this.");
        QFETCH(QString, buildKind);
        QFETCH(QString, extractKind);
        QFETCH(QString, ext);
        const QString image = imageOf(buildKind, ext);
        QVERIFY2(!image.isEmpty(), "the image to extract could not be built");
        const QByteArray imageSha = manifestOf(QFileInfo(image).absolutePath()).value(QFileInfo(image).fileName()).sha;
        const QString dir = m_small + QStringLiteral("/extract-") + ext;
        const QString out = dir + QStringLiteral("/files");
        QJsonObject params{{QStringLiteral("image"), image}, {QStringLiteral("output"), out}};
        if (ext.startsWith(QStringLiteral("ffpfs")))
            params.insert(QStringLiteral("deep"), true);
        // (The files are compared before the folder is removed: `filesAre`.)
        fillUnder(extractKind, params, dir, out, extractKind == pfs::kinds::kExtract ? Verification::NotRun : Verification::Passed, out);
        QCOMPARE(manifestOf(QFileInfo(image).absolutePath()).value(QFileInfo(image).fileName()).sha, imageSha);
    }

    void conversionOnADriveThatFills_data()
    {
        QTest::addColumn<QString>("buildKind");
        QTest::addColumn<QString>("from");
        QTest::addColumn<QString>("to");
        QTest::addRow("exfat to ffpfsc") << exfat::kJobBuild << QStringLiteral("exfat") << QStringLiteral("ffpfsc");
        QTest::addRow("ffpfsc to exfat") << pfs::kinds::kBuild << QStringLiteral("ffpfsc") << QStringLiteral("exfat");
        QTest::addRow("ffpfs to ffpkg") << pfs::kinds::kBuild << QStringLiteral("ffpfs") << QStringLiteral("ffpkg");
    }

    void conversionOnADriveThatFills()
    {
        if (off())
            QSKIP("Set FW_SMALL_DRIVE to a folder on a small drive of its own to run this.");
        QFETCH(QString, buildKind);
        QFETCH(QString, from);
        QFETCH(QString, to);
        const QString image = imageOf(buildKind, from);
        QVERIFY2(!image.isEmpty(), "the image to convert could not be built");
        const QByteArray imageSha = manifestOf(QFileInfo(image).absolutePath()).value(QFileInfo(image).fileName()).sha;
        const QString dir = m_small + QStringLiteral("/convert-") + from + u'-' + to;
        const QString out = dir + QStringLiteral("/converted.") + to;
        fillUnder(integration::kConvertJob, {{QStringLiteral("image"), image}, {QStringLiteral("output"), out}, {QStringLiteral("format"), to}},
                  dir, out, Verification::Passed);
        QCOMPARE(manifestOf(QFileInfo(image).absolutePath()).value(QFileInfo(image).fileName()).sha, imageSha);
    }
};

QTEST_GUILESS_MAIN(TestDiskFull)
#include "tst_disk_full.moc"
