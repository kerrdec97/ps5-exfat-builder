// core/Sha256, core/ParallelWork and core/DriveKind: the pieces the faster
// extraction, checking and fingerprints stand on.

#include "core/DriveKind.h"
#include "core/FileCache.h"
#include "core/FileReadAhead.h"
#include "core/FileUtil.h"
#include "core/ParallelWork.h"
#include "core/Sha256.h"
#include "core/WorkLoad.h"

#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QTest>

#ifdef Q_OS_LINUX
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <mutex>
#include <new>
#include <set>
#include <vector>

using namespace fw;

class TestFastIo : public QObject {
    Q_OBJECT

private slots:
    void sha256KnownVectors()
    {
        // FIPS 180-4 examples.
        QCOMPARE(Sha256::hash("").toHex(), QByteArray("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
        QCOMPARE(Sha256::hash("abc").toHex(), QByteArray("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
        QCOMPARE(Sha256::hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").toHex(),
                 QByteArray("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
        QCOMPARE(Sha256::hash(QByteArray(1000000, 'a')).toHex(),
                 QByteArray("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
        qInfo("SHA-256 by %s", Sha256::backend());
    }

    // Every length around the block and padding limits, in pieces of every size.
    void sha256LikeQt()
    {
        QRandomGenerator rng(20261225);
        QByteArray data(4096, Qt::Uninitialized);
        for (char& c : data)
            c = char(rng.bounded(256));
        for (qsizetype n = 0; n <= 300; ++n) {
            const QByteArrayView v(data.constData(), n);
            QCOMPARE(Sha256::hash(v), QCryptographicHash::hash(v, QCryptographicHash::Sha256));
        }
        for (int round = 0; round < 200; ++round) {
            Sha256 h;
            qsizetype at = 0;
            while (at < data.size()) {
                const qsizetype n = std::min<qsizetype>(data.size() - at, rng.bounded(0, 200));
                h.addData(QByteArrayView(data.constData() + at, n));
                at += n;
            }
            QCOMPARE(h.result(), QCryptographicHash::hash(data, QCryptographicHash::Sha256));
        }
    }

    void sha256OfFile()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f.bin"));
        const QByteArray data = QByteArray("fingerprint").repeated(700001);
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
        f.close();
        const auto hash = sha256File(path, {}, nullptr);
        QVERIFY(hash.ok());
        QCOMPARE(hash.value().toLower().toLatin1(), QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    }

    void everyItemOnce_data()
    {
        QTest::addColumn<int>("threads");
        QTest::newRow("0") << 0;
        QTest::newRow("1") << 1;
        QTest::newRow("7") << 7;
        QTest::newRow("more than items") << 500;
    }
    void everyItemOnce()
    {
        QFETCH(int, threads);
        std::vector<std::atomic<int>> seen(200);
        std::atomic<bool> badWorker{false};
        const Status st = forEachParallel(seen.size(), threads, {}, [&](size_t i, int worker) -> Status {
            ++seen[i];
            if (worker < 0 || worker >= std::max(1, threads))
                badWorker = true;
            return success();
        });
        QVERIFY(st.ok());
        QVERIFY(!badWorker);
        for (const auto& n : seen)
            QCOMPARE(n.load(), 1);
        QVERIFY(forEachParallel(0, threads, {}, [](size_t, int) -> Status { return Error(ErrorCode::Internal, QStringLiteral("no")); }).ok());
    }

    void firstFailureStopsTheRest()
    {
        std::atomic<int> done{0};
        const Status st = forEachParallel(100000, 8, {}, [&](size_t i, int) -> Status {
            ++done;
            if (i == 5)
                return Error(ErrorCode::IoError, QStringLiteral("five"));
            QThread::usleep(20);
            return success();
        });
        QVERIFY(!st.ok());
        QCOMPARE(st.error().message, QStringLiteral("five"));
        QVERIFY2(done < 50000, "the other threads went on after the failure");
    }

    void cancelAndExceptions()
    {
        CancellationSource source;
        std::atomic<int> done{0};
        const Status cancelled = forEachParallel(100000, 4, source.token(), [&](size_t, int) -> Status {
            if (++done == 50)
                source.cancel();
            return success();
        });
        QVERIFY(!cancelled.ok() && cancelled.error().isCancelled());
        for (const int threads : {1, 4}) {
            const Status memory = forEachParallel(10, threads, {}, [](size_t, int) -> Status { throw std::bad_alloc(); });
            QVERIFY(!memory.ok());
            QCOMPARE(memory.error().code, ErrorCode::Internal);
        }
    }

    // The threads work at the performance mode of the one that asked.
    void keepsTheWorkLoad()
    {
        const qint64 before = workLoadScopesEntered(kWorkLoadLowImpact);
        {
            WorkLoadScope scope(kWorkLoadLowImpact);
            std::mutex m;
            std::set<int> modes;
            QVERIFY(forEachParallel(64, 4, {}, [&](size_t, int) -> Status {
                        std::lock_guard lock(m);
                        modes.insert(currentWorkLoad());
                        return success();
                    }).ok());
            QCOMPARE(modes, std::set<int>{kWorkLoadLowImpact});
        }
        QVERIFY(workLoadScopesEntered(kWorkLoadLowImpact) > before);
    }

    // Whatever this computer's drive is: the answer is stable, a folder that
    // does not exist yet has its parent's, and a network path is not guessed.
    void driveKinds()
    {
        QTemporaryDir dir;
        const DriveKind kind = driveKind(dir.path());
        qInfo("temporary folder: %s, drive %s", qPrintable(driveKindName(kind)), qPrintable(physicalDriveId(dir.path())));
        QCOMPARE(driveKind(dir.filePath(QStringLiteral("not/there/yet"))), kind);
        QCOMPARE(physicalDriveId(dir.filePath(QStringLiteral("not/there/yet"))), physicalDriveId(dir.path()));
#ifdef Q_OS_WIN
        QCOMPARE(driveKind(QStringLiteral("//no-such-host-fw/share/folder")), DriveKind::Unknown);
        QVERIFY(physicalDriveId(QStringLiteral("//no-such-host-fw/share/folder")).isEmpty());
        QVERIFY(!physicalDriveId(dir.path()).isEmpty());
#endif
        overrideDriveKindForTests(DriveKind::HardDisk);
        QCOMPARE(driveKind(dir.path()), DriveKind::HardDisk);
        clearDriveKindOverride();
        QCOMPARE(driveKind(dir.path()), kind);
    }

    // Forgetting what the system holds of a file changes nothing in it, also
    // while it is open and when the last bytes were only just written.
    void dropsAFileFromMemory()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("written.bin"));
        const QByteArray data(9 * 1024 * 1024 + 11, 'x');
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QCOMPARE(f.write(data), qint64(data.size()));
        QVERIFY(f.flush());
        QVERIFY(dropFromFileCache(path));
        QVERIFY(f.seek(0));
        QCOMPARE(f.readAll(), data);
        f.close();
        QVERIFY(dropFromFileCache(path));
#ifdef Q_OS_LINUX
        // The system tells which pages it holds: hardly any (tmpfs has no drive to go back to).
        if (QStorageInfo(path).fileSystemType() != "tmpfs") {
            QVERIFY(f.open(QIODevice::ReadOnly));
            void* const map = ::mmap(nullptr, size_t(data.size()), PROT_READ, MAP_SHARED, f.handle(), 0);
            QVERIFY(map != MAP_FAILED);
            const size_t page = size_t(::sysconf(_SC_PAGESIZE));
            std::vector<unsigned char> held((size_t(data.size()) + page - 1) / page);
            QCOMPARE(::mincore(map, size_t(data.size()), held.data()), 0);
            const auto count = std::count_if(held.begin(), held.end(), [](unsigned char c) { return c & 1; });
            ::munmap(map, size_t(data.size()));
            f.close();
            QVERIFY2(size_t(count) < held.size() / 10, qPrintable(QString::number(count)));
        }
#endif
        QFile again(path);
        QVERIFY(again.open(QIODevice::ReadOnly));
        QCOMPARE(again.readAll(), data);
        QVERIFY(!dropFromFileCache(dir.filePath(QStringLiteral("not there"))));
        qInfo("temporary folder is on an external drive: %d", int(isExternalDrive(dir.path())));
        QCOMPARE(isExternalDrive(dir.filePath(QStringLiteral("not/there/yet"))), isExternalDrive(dir.path()));
        QVERIFY(!isExternalDrive(QStringLiteral("//no-such-host-fw/share/folder")));
    }

    // Files are opened ahead of the job, at most a window of them; one that
    // is missing, has no path or is in use changes nothing.
    void readsAhead()
    {
        QTemporaryDir dir;
        std::vector<FileReadAhead::Item> items;
        for (int i = 0; i < 600; ++i) {
            const QString path = dir.filePath(QString::number(i));
            if (i % 50 != 7) { // a few are missing
                QFile f(path);
                QVERIFY(f.open(QIODevice::WriteOnly) && f.write(QByteArray(i, 'x')) == i);
            }
            items.push_back({i % 50 == 9 ? QString() : path, i});
        }
        QVERIFY(!FileReadAhead(items, 1).active());
        QVERIFY(!FileReadAhead({items.begin(), items.begin() + 5}, 8).active());
        {
            FileReadAhead ahead(items, 8);
            QVERIFY(ahead.active());
            QTRY_COMPARE(ahead.handled(), size_t(256));
            QTest::qSleep(30);
            QCOMPARE(ahead.handled(), size_t(256)); // no further than the window
            ahead.reached(100);
            QTRY_COMPARE(ahead.handled(), size_t(356));
            ahead.reached(100);
            ahead.reached(50); // never backwards
            ahead.reached(500);
            QTRY_VERIFY(ahead.handled() >= size_t(455)); // those the job passed are left to it
        }
        {
            FileReadAhead stoppedAtOnce(items, 8);
        }
        // Every file can be deleted: no handle stays open.
        QVERIFY(QDir(dir.path()).removeRecursively());
    }
};

QTEST_GUILESS_MAIN(TestFastIo)
#include "tst_fast_io.moc"
