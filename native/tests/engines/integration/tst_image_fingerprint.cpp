// The image fingerprint (engines/general/Fingerprint.h): the `.sha256` file a
// build writes beside a finished image when verification.writeFingerprint is
// on, and the comparison every Verify job makes with it.
//
// First the functions on plain files (what is written, what a difference
// looks like, whose file it is), then the real build, verify and edit jobs of
// the three image formats. All data is synthetic; nothing here says anything
// about a console (MOCK).

#include "core/DriveKind.h"
#include "core/FileUtil.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "connect/ps5/Module.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Fingerprint.h"
#include "engines/general/Module.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

#include <atomic>
#include <functional>
#include <memory>

using namespace fw;
namespace fp = fw::general::fingerprint;

namespace {

constexpr qint64 kMiB = 1024 * 1024;
const QString kOn = general::keys::kWriteFingerprint;

struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    explicit Env(const QString& dir)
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
        store = std::make_unique<SettingsStore>(schema, dir + QStringLiteral("/settings.json"));
        (void)store->load();
        (void)store->setValue(general::keys::kFreeSpaceMarginMiB, 0);
        (void)store->setValue(general::keys::kAutoRetryCount, 0);
        (void)store->setValue(general::keys::kVerifyAfterBuild, true);
        (void)store->setValue(general::keys::kVerifyMode, QStringLiteral("full"));
    }
    SettingsValues settings(const QVariantMap& overrides = {}) const { return store->snapshot().withOverrides(overrides); }
    Result<JobOutcome> run(const QString& kind, const QJsonObject& params, const QVariantMap& overrides = {},
                           QStringList* steps = nullptr)
    {
        FW_TRY_ASSIGN(auto job, jobs.create(kind, params));
        QTemporaryDir temp;
        ProgressReporter reporter([steps](const ProgressSnapshot& s) {
            if (steps && !steps->contains(s.phase))
                steps->append(s.phase);
        }, 0);
        CancellationToken token;
        JobContext ctx{QStringLiteral("fp"), token, &reporter, Log(QStringLiteral("fp")), settings(overrides), temp.path()};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
        FW_TRY(job->validate(ctx.settings));
        return job->run(ctx);
    }
};

QString describe(const Result<JobOutcome>& r)
{
    if (!r.ok())
        return QStringLiteral("error ") + errorCodeName(r.error().code) + QStringLiteral(" ") + r.error().toLogString();
    return QStringLiteral("outcome ") + verificationName(r->verification) + QStringLiteral(" ") + r->summary + QStringLiteral(" | ")
         + r->verificationDetail + QStringLiteral(" | warnings: ") + r->warnings.join(QStringLiteral(" / "));
}

QByteArray noise(qint64 n, quint32 seed)
{
    QByteArray b(qsizetype(n), Qt::Uninitialized);
    quint32 x = seed * 2654435761u + 1;
    for (qint64 i = 0; i < n; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        b[qsizetype(i)] = char(x >> 11);
    }
    return b;
}

bool put(const QString& path, const QByteArray& data)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size();
}

QByteArray bytesOf(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QString shaOf(const QString& path)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytesOf(path), QCryptographicHash::Sha256).toHex());
}

// Changes one byte and leaves the file's date as it was: what a failing
// drive or a bad copy does.
bool flipByteKeepingDate(const QString& path, qint64 at)
{
    const QDateTime date = QFileInfo(path).lastModified();
    QFile f(path);
    if (!f.open(QIODevice::ReadWrite) || !f.seek(at))
        return false;
    char c = 0;
    if (f.read(&c, 1) != 1 || !f.seek(at))
        return false;
    c = char(c ^ 0x5A);
    if (f.write(&c, 1) != 1 || !f.flush())
        return false;
    return f.setFileTime(date, QFileDevice::FileModificationTime);
}

bool setDate(const QString& path, const QDateTime& date)
{
    QFile f(path);
    return f.open(QIODevice::ReadWrite) && f.setFileTime(date, QFileDevice::FileModificationTime);
}

const QByteArray kEbootMagic("\x54\x14\xF5\xEE", 4);
const QString kParam = QStringLiteral(
    "{\"titleId\":\"PPSA09999\",\"contentId\":\"UP0000-PPSA09999_00-FINGERPRINT00000\",\"contentVersion\":\"01.000.000\","
    "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"Fingerprint Test\"}}}");

struct Fmt {
    QString id, buildKind, verifyKind, editKind, ext;
};

const QList<Fmt>& formats()
{
    static const QList<Fmt> f = {
        {QStringLiteral("exfat"), exfat::kJobBuild, exfat::kJobVerify, exfat::kJobEdit, QStringLiteral(".exfat")},
        {QStringLiteral("ffpkg"), ufs2::kinds::kBuild, ufs2::kinds::kVerify, ufs2::kinds::kEdit, QStringLiteral(".ffpkg")},
        {QStringLiteral("ffpfs"), pfs::kinds::kBuild, pfs::kinds::kVerify, QString(), QStringLiteral(".ffpfs")},
        {QStringLiteral("ffpfsc"), pfs::kinds::kBuild, pfs::kinds::kVerify, QString(), QStringLiteral(".ffpfsc")},
    };
    return f;
}

const Fmt& fmt(const QString& id)
{
    for (const Fmt& f : formats())
        if (f.id == id)
            return f;
    qFatal("unknown format %s", qPrintable(id));
    return formats().front();
}

QJsonObject buildParams(const Fmt& f, const QString& source, const QString& output, bool replace = false)
{
    QJsonObject p{{QStringLiteral("source"), source}, {QStringLiteral("output"), output}};
    if (f.buildKind == pfs::kinds::kBuild)
        p.insert(QStringLiteral("format"), f.ext.mid(1));
    if (replace)
        p.insert(QStringLiteral("replaceExisting"), true);
    return p;
}

} // namespace

class TestImageFingerprint : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    std::unique_ptr<Env> m_env;
    int m_n = 0;

    QString fresh(const QString& name)
    {
        const QString d = m_dir.filePath(QStringLiteral("t%1").arg(++m_n));
        QDir().mkpath(d);
        return QDir(d).filePath(name);
    }

    // A small game: big.bin is where a byte can change without any structure noticing.
    QString game(const QByteArray& big)
    {
        const QString d = fresh(QStringLiteral("game"));
        if (!put(d + QStringLiteral("/eboot.bin"), kEbootMagic + noise(60000, 1))
            || !put(d + QStringLiteral("/sce_sys/param.json"), kParam.toUtf8())
            || !put(d + QStringLiteral("/notes.txt"), QByteArrayLiteral("to be deleted by an edit\n"))
            || !put(d + QStringLiteral("/data/big.bin"), big))
            return {};
        return d;
    }

    struct Ctx {
        CancellationSource source;
        ProgressReporter reporter;
        QTemporaryDir temp;
        JobContext ctx;
        Ctx(const SettingsValues& s, ProgressReporter::Sink sink = {})
            : reporter(std::move(sink), 0),
              ctx{QStringLiteral("fp"), source.token(), &reporter, Log(QStringLiteral("fp")), s, temp.path()}
        {
            reporter.begin(QStringLiteral("Working"), 0);
        }
    };

    static JobOutcome passedOutcome()
    {
        JobOutcome o;
        o.verification = Verification::Passed;
        o.verificationDetail = QStringLiteral("Structure intact.");
        o.summary = QStringLiteral("The image is intact.");
        return o;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_env = std::make_unique<Env>(m_dir.path());
    }

    void theSettingIsOffByDefault()
    {
        const SettingDef* d = m_env->schema->find(kOn);
        QVERIFY(d);
        QCOMPARE(d->defaultValue.toBool(), false);
        QCOMPARE(d->section, QStringLiteral("Verification"));
        QVERIFY(!m_env->settings().boolean(kOn));
    }

    // ---- the file's text ----------------------------------------------------------------

    void textRoundTrip()
    {
        fp::Record r;
        r.sha256 = QString(64, u'a');
        r.fileName = QStringLiteral("Astro Bot (PPSA01325).exfat");
        r.size = 123456789012;
        r.modified = QDateTime(QDate(2026, 12, 5), QTime(14, 3, 11), QTimeZone::UTC);
        const QByteArray text = fp::format(r);
        // What `sha256sum -c` reads: comment lines, then "<hash> *<name>", LF only.
        QVERIFY(!text.contains('\r'));
        const QList<QByteArray> lines = text.split('\n');
        QCOMPARE(lines.size(), 5); // marker, size, modified, hash, the end
        QVERIFY(lines[0].startsWith("# exFAT Image Builder fingerprint"));
        QCOMPARE(lines[1], QByteArrayLiteral("# size: 123456789012"));
        QCOMPARE(lines[2], QByteArrayLiteral("# modified: 2026-12-05T14:03:11Z"));
        QCOMPARE(lines[3], QByteArray(64, 'a') + " *Astro Bot (PPSA01325).exfat");
        QVERIFY(lines[4].isEmpty());

        const auto back = fp::parse(text);
        QVERIFY(back.ok());
        QCOMPARE(back->sha256, r.sha256);
        QCOMPARE(back->fileName, r.fileName);
        QCOMPARE(back->size, r.size);
        QCOMPARE(back->modified, r.modified);
        QVERIFY(back->ours);

        // A name sha256sum has to escape.
        r.fileName = QStringLiteral("odd\\name\nhere.exfat");
        const QByteArray odd = fp::format(r);
        QVERIFY(odd.contains("\n\\" + QByteArray(64, 'a') + " *odd\\\\name\\nhere.exfat\n"));
        const auto oddBack = fp::parse(odd);
        QVERIFY(oddBack.ok());
        QCOMPARE(oddBack->fileName, r.fileName);
    }

    void readsOtherTools_data()
    {
        QTest::addColumn<QByteArray>("text");
        QTest::addColumn<QString>("name");
        const QByteArray h = QByteArrayLiteral("0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef");
        QTest::newRow("sha256sum binary") << h + " *Game.exfat\n" << QStringLiteral("Game.exfat");
        QTest::newRow("sha256sum text") << h + "  Game.exfat\n" << QStringLiteral("Game.exfat");
        QTest::newRow("windows line ends and a byte order mark") << QByteArrayLiteral("\xEF\xBB\xBF") + h + " *Game.exfat\r\n"
                                                                   << QStringLiteral("Game.exfat");
        QTest::newRow("bsd") << "SHA256 (Game.exfat) = " + h + "\n" << QStringLiteral("Game.exfat");
        QTest::newRow("bare hash") << h + "\n" << QString();
        QTest::newRow("comments first") << "# made elsewhere\n\n" + h + " *Game.exfat\n" << QStringLiteral("Game.exfat");
    }

    void readsOtherTools()
    {
        QFETCH(QByteArray, text);
        QFETCH(QString, name);
        const auto r = fp::parse(text);
        QVERIFY(r.ok());
        QCOMPARE(r->sha256, QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
        QCOMPARE(r->fileName, name);
        QVERIFY(!r->ours);
        QCOMPARE(r->size, qint64(-1));
        QVERIFY(!r->modified.isValid());
    }

    void textWithoutAHashIsNotAFingerprint()
    {
        for (const QByteArray& text : {QByteArray(), QByteArrayLiteral("# exFAT Image Builder fingerprint\n# size: 5\n"),
                                       QByteArrayLiteral("d41d8cd98f00b204e9800998ecf8427e *Game.exfat\n"), // an MD5
                                       QByteArrayLiteral("hello\n")}) {
            const auto r = fp::parse(text);
            QVERIFY(!r.ok());
            QCOMPARE(r.error().code, ErrorCode::CorruptData);
        }
    }

    // ---- on plain files -------------------------------------------------------------------

    void writesAndChecks()
    {
        const QString image = fresh(QStringLiteral("Game.exfat"));
        QVERIFY(put(image, noise(300000, 7)));
        QStringList steps;
        Ctx c(m_env->settings({{kOn, true}}), [&steps](const ProgressSnapshot& s) {
            if (!steps.contains(s.phase))
                steps << s.phase;
        });
        JobOutcome built;
        general::writeFingerprintAfterBuild(image, c.ctx, built);
        QVERIFY2(built.warnings.isEmpty(), qPrintable(built.warnings.join(u'/')));
        const QString side = fp::sidecarPath(image);
        QCOMPARE(side, image + QStringLiteral(".sha256"));
        QVERIFY(QFileInfo(side).isFile());
        QCOMPARE(built.details.value(QStringLiteral("fingerprint")).toString(), shaOf(image));
        QCOMPARE(built.details.value(QStringLiteral("fingerprintFile")).toString(), side);
        QVERIFY(built.outputs.isEmpty()); // the image is the job's output, not this file
        QVERIFY(steps.contains(QStringLiteral("Writing fingerprint")));

        const auto rec = fp::read(image);
        QVERIFY(rec.ok() && rec.value().has_value());
        QCOMPARE((*rec)->sha256, shaOf(image));
        QCOMPARE((*rec)->fileName, QStringLiteral("Game.exfat"));
        QCOMPARE((*rec)->size, qint64(300000));
        QVERIFY(qAbs((*rec)->modified.secsTo(QFileInfo(image).lastModified(QTimeZone::UTC))) <= 1);
        QVERIFY((*rec)->ours);
        QVERIFY(bytesOf(side).endsWith(shaOf(image).toLatin1() + " *Game.exfat\n"));

        JobOutcome checked = passedOutcome();
        const Status st = general::checkFingerprint(image, c.ctx, checked);
        QVERIFY(st.ok());
        QCOMPARE(checked.verification, Verification::Passed);
        QCOMPARE(checked.verificationDetail, QStringLiteral("Structure intact. The fingerprint (Game.exfat.sha256) matches."));
        QCOMPARE(checked.details.value(QStringLiteral("fingerprint")).toString(), QStringLiteral("match"));
        QCOMPARE(checked.summary, QStringLiteral("The image is intact."));
        QVERIFY(steps.contains(QStringLiteral("Checking fingerprint")));

        // A copy made at another time is still the same image.
        QVERIFY(setDate(image, QFileInfo(image).lastModified().addDays(3)));
        JobOutcome copied = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c.ctx, copied).ok());
        QCOMPARE(copied.verification, Verification::Passed);
    }

    void aDifferenceFailsTheVerification()
    {
        const QString image = fresh(QStringLiteral("Game.ffpkg"));
        const QByteArray data = noise(300000, 8);
        QVERIFY(put(image, data));
        Ctx c(m_env->settings({{kOn, true}}));
        JobOutcome built;
        general::writeFingerprintAfterBuild(image, c.ctx, built);
        const QByteArray sidecar = bytesOf(fp::sidecarPath(image));
        QVERIFY(!sidecar.isEmpty());

        // One byte, the date as it was: silent damage.
        QVERIFY(flipByteKeepingDate(image, 123456));
        JobOutcome damaged = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c.ctx, damaged).ok());
        QCOMPARE(damaged.verification, Verification::Failed);
        QCOMPARE(damaged.summary, QStringLiteral("The image does not match its fingerprint."));
        QVERIFY2(damaged.verificationDetail.contains(QStringLiteral("although its size and date are the same")),
                 qPrintable(damaged.verificationDetail));
        QCOMPARE(damaged.details.value(QStringLiteral("fingerprint")).toString(), QStringLiteral("mismatch"));

        // The same bytes with another date: changed, or damaged in a copy. Still a failure, and it says what to do.
        QVERIFY(setDate(image, QFileInfo(image).lastModified().addSecs(3600)));
        JobOutcome changed = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c.ctx, changed).ok());
        QCOMPARE(changed.verification, Verification::Failed);
        QVERIFY2(changed.verificationDetail.contains(QStringLiteral("changed or damaged after the fingerprint was made")),
                 qPrintable(changed.verificationDetail));
        QVERIFY(changed.verificationDetail.contains(QStringLiteral("delete Game.ffpkg.sha256")));

        // Cut short: said without reading the image.
        QVERIFY(put(image, data.left(200000)));
        QStringList steps;
        Ctx c2(m_env->settings(), [&steps](const ProgressSnapshot& s) { steps << s.phase; });
        JobOutcome shorter = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c2.ctx, shorter).ok());
        QCOMPARE(shorter.verification, Verification::Failed);
        QVERIFY2(shorter.verificationDetail.contains(QStringLiteral("200000 bytes"))
                     && shorter.verificationDetail.contains(QStringLiteral("300000 bytes")),
                 qPrintable(shorter.verificationDetail));
        QVERIFY(!steps.contains(QStringLiteral("Checking fingerprint")));

        // The fingerprint itself is never written by a check.
        QCOMPARE(bytesOf(fp::sidecarPath(image)), sidecar);
    }

    void aCheckDoesNothingWithoutAFingerprintOrAfterAFailure()
    {
        const QString image = fresh(QStringLiteral("Game.exfat"));
        QVERIFY(put(image, noise(50000, 9)));
        Ctx c(m_env->settings({{kOn, true}}));
        JobOutcome none = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c.ctx, none).ok());
        QCOMPARE(none.verification, Verification::Passed);
        QCOMPARE(none.verificationDetail, QStringLiteral("Structure intact."));
        QVERIFY(!none.details.contains(QStringLiteral("fingerprint")));
        QVERIFY(!QFileInfo::exists(fp::sidecarPath(image))); // a check never writes one

        // A wrong fingerprint beside an image whose own check already failed: that failure stands as it is.
        QVERIFY(put(fp::sidecarPath(image), QByteArray(64, 'f') + " *Game.exfat\n"));
        JobOutcome failed;
        failed.verification = Verification::Failed;
        failed.verificationDetail = QStringLiteral("The image is damaged: the boot sector.");
        QVERIFY(general::checkFingerprint(image, c.ctx, failed).ok());
        QCOMPARE(failed.verificationDetail, QStringLiteral("The image is damaged: the boot sector."));
    }

    void aFileThatIsNoFingerprintIsAWarning()
    {
        const QString image = fresh(QStringLiteral("Game.exfat"));
        QVERIFY(put(image, noise(50000, 10)));
        QVERIFY(put(fp::sidecarPath(image), QByteArrayLiteral("notes about this image\n")));
        Ctx c(m_env->settings());
        JobOutcome o = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c.ctx, o).ok());
        QCOMPARE(o.verification, Verification::Passed);
        QCOMPARE(o.warnings.size(), 1);
        QVERIFY2(o.warnings.first().contains(QStringLiteral("was not compared with Game.exfat.sha256")), qPrintable(o.warnings.first()));
    }

    void aFingerprintFromElsewhereIsReadButNeverReplaced()
    {
        const QString image = fresh(QStringLiteral("Game.exfat"));
        QVERIFY(put(image, noise(50000, 11)));
        const QString side = fp::sidecarPath(image);
        // The user's own, made with sha256sum, and right.
        const QByteArray theirs = shaOf(image).toLatin1() + "  Game.exfat\n";
        QVERIFY(put(side, theirs));
        Ctx c(m_env->settings({{kOn, true}}));
        JobOutcome checked = passedOutcome();
        QVERIFY(general::checkFingerprint(image, c.ctx, checked).ok());
        QCOMPARE(checked.verification, Verification::Passed);
        QCOMPARE(checked.details.value(QStringLiteral("fingerprint")).toString(), QStringLiteral("match"));

        // A build that replaces the image leaves that file alone and says so.
        QVERIFY(put(image, noise(50000, 12)));
        JobOutcome built;
        general::writeFingerprintAfterBuild(image, c.ctx, built);
        QCOMPARE(bytesOf(side), theirs);
        QCOMPARE(built.warnings.size(), 1);
        QVERIFY2(built.warnings.first().contains(QStringLiteral("was not written by this app")), qPrintable(built.warnings.first()));
        QVERIFY(!built.details.contains(QStringLiteral("fingerprint")));
        // So does an edit, and with the setting off nothing is said at all.
        JobOutcome edited;
        general::refreshFingerprintAfterEdit(image, c.ctx, edited);
        QCOMPARE(bytesOf(side), theirs);
        Ctx off(m_env->settings());
        JobOutcome quiet;
        general::writeFingerprintAfterBuild(image, off.ctx, quiet);
        general::refreshFingerprintAfterEdit(image, off.ctx, quiet);
        QCOMPARE(bytesOf(side), theirs);
        QVERIFY(quiet.warnings.isEmpty());
    }

    void itsOwnOldFingerprintGoesWithTheImageItWasFor()
    {
        const QString image = fresh(QStringLiteral("Game.exfat"));
        QVERIFY(put(image, noise(50000, 13)));
        const QString side = fp::sidecarPath(image);
        Ctx on(m_env->settings({{kOn, true}}));
        Ctx off(m_env->settings());
        JobOutcome o;
        general::writeFingerprintAfterBuild(image, on.ctx, o);
        QVERIFY(QFileInfo::exists(side));

        // Setting off, nothing beside the image: nothing is written.
        const QString other = fresh(QStringLiteral("Other.exfat"));
        QVERIFY(put(other, noise(1000, 14)));
        JobOutcome none;
        general::writeFingerprintAfterBuild(other, off.ctx, none);
        QVERIFY(!QFileInfo::exists(fp::sidecarPath(other)));
        QVERIFY(none.warnings.isEmpty() && none.details.isEmpty());

        // The image is built again with the setting off: the old fingerprint would call the new image damaged.
        QVERIFY(put(image, noise(50000, 15)));
        JobOutcome rebuilt;
        general::writeFingerprintAfterBuild(image, off.ctx, rebuilt);
        QVERIFY(!QFileInfo::exists(side));
        QVERIFY(rebuilt.warnings.isEmpty());

        // Edited with the setting on: written again. With it off: removed.
        general::writeFingerprintAfterBuild(image, on.ctx, o);
        QVERIFY(put(image, noise(60000, 16)));
        JobOutcome edited;
        general::refreshFingerprintAfterEdit(image, on.ctx, edited);
        const auto rec = fp::read(image);
        QVERIFY(rec.ok() && rec.value().has_value());
        QCOMPARE((*rec)->sha256, shaOf(image));
        QCOMPARE((*rec)->size, qint64(60000));
        QVERIFY(put(image, noise(70000, 17)));
        JobOutcome editedOff;
        general::refreshFingerprintAfterEdit(image, off.ctx, editedOff);
        QVERIFY(!QFileInfo::exists(side));
        // And an edit of an image that never had one writes none, setting on or not.
        general::refreshFingerprintAfterEdit(image, on.ctx, editedOff);
        QVERIFY(!QFileInfo::exists(side));
    }

    // A conversion that deletes its verified source image takes this app's
    // fingerprint of it along, and leaves a file of the user's where it is.
    void aDeletedSourceImageTakesItsFingerprintAlong()
    {
        const Fmt& f = fmt(QStringLiteral("exfat"));
        const QString src = game(noise(200000, 30));
        for (const bool ours : {true, false}) {
            const QString image = fresh(QStringLiteral("Game.exfat"));
            const auto built = m_env->run(f.buildKind, buildParams(f, src, image), {{kOn, ours}});
            QVERIFY2(built.ok() && built->verification == Verification::Passed, qPrintable(describe(built)));
            const QString side = fp::sidecarPath(image);
            if (!ours)
                QVERIFY(put(side, shaOf(image).toLatin1() + "  Game.exfat\n"));
            QVERIFY(QFileInfo::exists(side));
            const QString packed = QFileInfo(image).absolutePath() + QStringLiteral("/Game.ffpfsc");
            const auto converted = m_env->run(pfs::kinds::kBuild,
                                              {{QStringLiteral("source"), image}, {QStringLiteral("output"), packed},
                                               {QStringLiteral("format"), QStringLiteral("ffpfsc")}},
                                              {{pfs::keys::kDeleteSourceAfterConvert, true}});
            QVERIFY2(converted.ok() && converted->verification == Verification::Passed, qPrintable(describe(converted)));
            QVERIFY2(converted->details.value(QStringLiteral("sourceDeleted")).toBool(), qPrintable(describe(converted)));
            QVERIFY(!QFileInfo::exists(image));
            QCOMPARE(QFileInfo::exists(side), !ours);
        }
    }

    void aCancelNeverLeavesAWrongFingerprint()
    {
        const QString image = fresh(QStringLiteral("Game.exfat"));
        QVERIFY(put(image, noise(9 * kMiB, 18)));
        const QString side = fp::sidecarPath(image);

        // Cancelled before: the build's image is kept, so the job goes on to this step with a cancelled token.
        {
            Ctx c(m_env->settings({{kOn, true}}));
            c.source.cancel();
            JobOutcome o;
            general::writeFingerprintAfterBuild(image, c.ctx, o);
            QVERIFY(!QFileInfo::exists(side));
            QCOMPARE(o.warnings.size(), 1);
            QVERIFY2(o.warnings.first().contains(QStringLiteral("was not written because the job was cancelled")),
                     qPrintable(o.warnings.first()));
        }
        // Cancelled while the image is read.
        {
            CancellationSource* src = nullptr;
            Ctx c(m_env->settings({{kOn, true}}), [&src](const ProgressSnapshot& s) {
                if (src && s.phase == QStringLiteral("Writing fingerprint") && s.done >= 4 * kMiB)
                    src->cancel();
            });
            src = &c.source;
            JobOutcome o;
            general::writeFingerprintAfterBuild(image, c.ctx, o);
            QVERIFY(c.ctx.token.isCancelled());
            QVERIFY(!QFileInfo::exists(side));
            QCOMPARE(o.warnings.size(), 1);
        }
        // An edit that is cancelled there takes the old fingerprint away: it no longer fits.
        {
            Ctx on(m_env->settings({{kOn, true}}));
            JobOutcome o;
            general::writeFingerprintAfterBuild(image, on.ctx, o);
            QVERIFY(QFileInfo::exists(side));
            QVERIFY(put(image, noise(9 * kMiB, 19)));
            Ctx c(m_env->settings({{kOn, true}}));
            c.source.cancel();
            JobOutcome edited;
            general::refreshFingerprintAfterEdit(image, c.ctx, edited);
            QVERIFY(!QFileInfo::exists(side));
        }
        // A verify job that is cancelled while it compares is cancelled.
        {
            Ctx on(m_env->settings({{kOn, true}}));
            JobOutcome o;
            general::writeFingerprintAfterBuild(image, on.ctx, o);
            Ctx c(m_env->settings());
            c.source.cancel();
            JobOutcome checked = passedOutcome();
            const Status st = general::checkFingerprint(image, c.ctx, checked);
            QVERIFY(!st.ok());
            QVERIFY(st.error().isCancelled());
        }
    }

    // ---- through the jobs -----------------------------------------------------------------

    void formats_data()
    {
        QTest::addColumn<QString>("format");
        for (const Fmt& f : formats())
            QTest::newRow(qPrintable(f.id)) << f.id;
    }

    void aBuildWritesItAndVerifyComparesIt_data() { formats_data(); }
    void aBuildWritesItAndVerifyComparesIt()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        const QString src = game(noise(700000, 20));
        QVERIFY(!src.isEmpty());

        // Off, as it is by default: an image and nothing else.
        const QString plain = fresh(QStringLiteral("Plain") + f.ext);
        const auto off = m_env->run(f.buildKind, buildParams(f, src, plain));
        QVERIFY2(off.ok() && off->verification == Verification::Passed, qPrintable(describe(off)));
        QCOMPARE(QDir(QFileInfo(plain).absolutePath()).entryList(QDir::Files | QDir::Hidden), QStringList{QFileInfo(plain).fileName()});

        // On.
        const QString image = fresh(QStringLiteral("Game") + f.ext);
        QStringList steps;
        const auto built = m_env->run(f.buildKind, buildParams(f, src, image), {{kOn, true}}, &steps);
        QVERIFY2(built.ok() && built->verification == Verification::Passed, qPrintable(describe(built)));
        QVERIFY2(built->warnings.filter(QStringLiteral("ingerprint")).isEmpty(), qPrintable(describe(built)));
        QCOMPARE(built->outputs, QStringList{image});
        QVERIFY(steps.contains(QStringLiteral("Writing fingerprint")));
        const auto rec = fp::read(image);
        QVERIFY(rec.ok() && rec.value().has_value());
        QCOMPARE((*rec)->sha256, shaOf(image));
        QCOMPARE((*rec)->size, QFileInfo(image).size());
        QCOMPARE((*rec)->fileName, QFileInfo(image).fileName());
        QVERIFY((*rec)->ours);
        QCOMPARE(built->details.value(QStringLiteral("fingerprint")).toString(), shaOf(image));
        // Nothing else was left beside the image.
        QCOMPARE(QDir(QFileInfo(image).absolutePath()).entryList(QDir::Files | QDir::Hidden, QDir::Name),
                 (QStringList{QFileInfo(image).fileName(), QFileInfo(image).fileName() + QStringLiteral(".sha256")}));

        // Verify, on its own and against the folder, with the setting off: the file beside the image is what counts.
        for (const QJsonObject& p : {QJsonObject{{QStringLiteral("image"), image}},
                                     QJsonObject{{QStringLiteral("image"), image}, {QStringLiteral("source"), src}}}) {
            QStringList vsteps;
            const auto verified = m_env->run(f.verifyKind, p, {}, &vsteps);
            QVERIFY2(verified.ok() && verified->verification == Verification::Passed, qPrintable(describe(verified)));
            QVERIFY2(verified->verificationDetail.contains(QStringLiteral("The fingerprint (Game%1.sha256) matches.").arg(f.ext)),
                     qPrintable(describe(verified)));
            QVERIFY(vsteps.contains(QStringLiteral("Checking fingerprint")));
        }

        // A changed byte is a failed verification in every format, whoever notices it first.
        QVERIFY(flipByteKeepingDate(image, QFileInfo(image).size() / 2));
        const auto damaged = m_env->run(f.verifyKind, {{QStringLiteral("image"), image}});
        QVERIFY2(!damaged.ok() || damaged->verification == Verification::Failed, qPrintable(describe(damaged)));

        // Built again over it with the setting off: the fingerprint of the old image is gone.
        const auto again = m_env->run(f.buildKind, buildParams(f, src, image, true), {{exfat::keys::kOverwriteExisting, true}});
        QVERIFY2(again.ok() && again->verification == Verification::Passed, qPrintable(describe(again)));
        QVERIFY(!QFileInfo::exists(fp::sidecarPath(image)));
        const auto clean = m_env->run(f.verifyKind, {{QStringLiteral("image"), image}});
        QVERIFY2(clean.ok() && clean->verification == Verification::Passed, qPrintable(describe(clean)));
        QVERIFY(!clean->verificationDetail.contains(QStringLiteral("ingerprint")));
    }

    // "Read back from the drive itself": before an image is verified, in a
    // build and in a job of its own, unless the setting or the drive says no.
    void aVerificationReadsFromTheDrive_data() { formats_data(); }
    void aVerificationReadsFromTheDrive()
    {
        QFETCH(QString, format);
        const Fmt& f = fmt(format);
        const QString src = game(noise(300000, 23));
        std::atomic<int> dropped = 0;
        auto sink = std::make_shared<CallbackSink>([&](const LogRecord& r) {
            dropped += r.message.contains(QStringLiteral("from the drive itself"));
        });
        Logger::instance().addSink(sink);
        const auto remove = qScopeGuard([&] { Logger::instance().removeSink(sink); });
        const QString key = general::keys::kReadFromDrive;
        QCOMPARE(m_env->settings().string(key), QStringLiteral("external"));
        for (const QString& when : {QStringLiteral("always"), QStringLiteral("never"), QStringLiteral("external")}) {
            const int expected = when == u"always" || (when == u"external" && isExternalDrive(m_dir.path())) ? 1 : 0;
            const QString image = fresh(QStringLiteral("Game") + f.ext);
            dropped = 0;
            const auto built = m_env->run(f.buildKind, buildParams(f, src, image), {{key, when}});
            QVERIFY2(built.ok() && built->verification == Verification::Passed, qPrintable(describe(built)));
            QCOMPARE(dropped.load(), expected);
            dropped = 0;
            const auto verified = m_env->run(f.verifyKind, {{QStringLiteral("image"), image}}, {{key, when}});
            QVERIFY2(verified.ok() && verified->verification == Verification::Passed, qPrintable(describe(verified)));
            QCOMPARE(dropped.load(), expected);
            if (f.editKind.isEmpty() || f.id.startsWith(u"ffpfs"))
                continue;
            dropped = 0;
            const QJsonObject op{{QStringLiteral("op"), QStringLiteral("delete")},
                                 {f.id == u"exfat" ? QStringLiteral("imagePath") : QStringLiteral("path"), QStringLiteral("notes.txt")}};
            const auto edited = m_env->run(f.editKind, {{QStringLiteral("image"), image}, {QStringLiteral("operations"), QJsonArray{op}}},
                                           {{key, when}});
            QVERIFY2(edited.ok() && edited->verification == Verification::Passed, qPrintable(describe(edited)));
            QCOMPARE(dropped.load(), expected);
        }
    }

    // What the fingerprint is for: a byte of a game file changes in a finished
    // exFAT image. No structure is touched and exFAT has no checksum of file
    // data, so a check of the image on its own cannot see it.
    void damageNoStructureShowsIsCaught()
    {
        const Fmt& f = fmt(QStringLiteral("exfat"));
        const QByteArray big = noise(700000, 21);
        const QString src = game(big);
        const QString image = fresh(QStringLiteral("Game.exfat"));
        const auto built = m_env->run(f.buildKind, buildParams(f, src, image), {{kOn, true}});
        QVERIFY2(built.ok() && built->verification == Verification::Passed, qPrintable(describe(built)));
        const qint64 at = bytesOf(image).indexOf(big.mid(300000, 64));
        QVERIFY(at > 0);
        QVERIFY(flipByteKeepingDate(image, at + 10));

        const QJsonObject alone{{QStringLiteral("image"), image}};
        for (const QString& mode : {QStringLiteral("structure"), QStringLiteral("full")}) {
            const auto v = m_env->run(f.verifyKind, alone, {{general::keys::kVerifyMode, mode}});
            QVERIFY2(v.ok(), qPrintable(describe(v)));
            QCOMPARE(v->verification, Verification::Failed);
            QCOMPARE(v->summary, QStringLiteral("The image does not match its fingerprint."));
            QVERIFY2(v->verificationDetail.contains(QStringLiteral("although its size and date are the same")), qPrintable(describe(v)));
        }
        // Without the fingerprint the same check passes: nothing else could have told.
        QVERIFY(QFile::remove(fp::sidecarPath(image)));
        const auto blind = m_env->run(f.verifyKind, alone);
        QVERIFY2(blind.ok() && blind->verification == Verification::Passed, qPrintable(describe(blind)));
    }

    void anEditKeepsTheFingerprintTrue_data()
    {
        QTest::addColumn<QString>("format");
        QTest::addColumn<bool>("settingOn");
        QTest::newRow("exfat, on") << QStringLiteral("exfat") << true;
        QTest::newRow("exfat, off") << QStringLiteral("exfat") << false;
        QTest::newRow("ffpkg, on") << QStringLiteral("ffpkg") << true;
        QTest::newRow("ffpkg, off") << QStringLiteral("ffpkg") << false;
    }

    void anEditKeepsTheFingerprintTrue()
    {
        QFETCH(QString, format);
        QFETCH(bool, settingOn);
        const Fmt& f = fmt(format);
        const QString src = game(noise(300000, 22));
        const QString image = fresh(QStringLiteral("Game") + f.ext);
        const auto built = m_env->run(f.buildKind, buildParams(f, src, image), {{kOn, true}});
        QVERIFY2(built.ok() && built->verification == Verification::Passed, qPrintable(describe(built)));
        const QString before = shaOf(image);

        const QJsonObject op = f.id == u"exfat"
            ? QJsonObject{{QStringLiteral("op"), QStringLiteral("delete")}, {QStringLiteral("imagePath"), QStringLiteral("notes.txt")}}
            : QJsonObject{{QStringLiteral("op"), QStringLiteral("delete")}, {QStringLiteral("path"), QStringLiteral("notes.txt")}};
        const auto edited = m_env->run(f.editKind, {{QStringLiteral("image"), image}, {QStringLiteral("operations"), QJsonArray{op}}},
                                       {{kOn, settingOn}});
        QVERIFY2(edited.ok() && edited->verification != Verification::Failed, qPrintable(describe(edited)));
        QVERIFY(shaOf(image) != before);

        const auto rec = fp::read(image);
        QVERIFY(rec.ok());
        if (settingOn) {
            QVERIFY(rec.value().has_value());
            QCOMPARE((*rec)->sha256, shaOf(image));
        } else {
            QVERIFY(!rec.value().has_value());
        }
        const auto verified = m_env->run(f.verifyKind, {{QStringLiteral("image"), image}});
        QVERIFY2(verified.ok() && verified->verification == Verification::Passed, qPrintable(describe(verified)));
        QCOMPARE(verified->verificationDetail.contains(QStringLiteral("matches")), settingOn);
    }
};

QTEST_MAIN(TestImageFingerprint)
#include "tst_image_fingerprint.moc"
