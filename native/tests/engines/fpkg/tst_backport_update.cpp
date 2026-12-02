// Backport update packages (the ppr-pkg Companion's Backport tab): the pure
// rules (versions, names, wrapper folders, firmware groups, request checks),
// the package inspector (kind, base digest, param.json, delta reference
// search), the SDK Fix toolchain check, the whole job against the stand-in
// publisher (tests/engines/fpkg/fake_pubcmd.cpp), and an end-to-end run with
// the owner's real Sony toolkit when FW_BACKPORT_E2E_TOOLKIT (a toolkit
// folder) and FW_BACKPORT_E2E_GAME (a game folder with sce_sys/param.json)
// are set.

#include "core/Log.h"
#include "core/Paths.h"
#include "engines/fpkg/AsciiAliases.h"
#include "engines/fpkg/BackportUpdate.h"
#include "engines/fpkg/ContentNaming.h"
#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/PackageInspect.h"
#include "engines/fpkg/PackageSupplement.h"
#include "core/Zip.h"
#include "engines/fpkg/Toolchain.h"

#include "FpkgTestUtil.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QProcess>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include <archive.h>
#include <archive_entry.h>

#include <atomic>
#include <mutex>
#include <thread>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

using namespace fw;
using namespace fw::fpkg;
using namespace fpkgtest;

namespace {

la_ssize_t appendTo7z(struct archive*, void* client, const void* buffer, size_t length)
{
    QFile* f = static_cast<QFile*>(client);
    return f->write(static_cast<const char*>(buffer), qint64(length)) == qint64(length) ? la_ssize_t(length) : -1;
}

// A 7z of these files, made with libarchive's writer (linked only into the tests).
bool write7z(const QString& path, const QList<QPair<QString, QByteArray>>& files)
{
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    struct archive* a = archive_write_new();
    bool ok = archive_write_set_format_7zip(a) == ARCHIVE_OK;
    ok = ok && archive_write_set_options(a, "7zip:compression=lzma2,7zip:compression-level=1") == ARCHIVE_OK;
    ok = ok && archive_write_open(a, &out, nullptr, appendTo7z, nullptr) == ARCHIVE_OK;
    for (const auto& [name, data] : files) {
        if (!ok)
            break;
        struct archive_entry* e = archive_entry_new();
        archive_entry_copy_pathname_w(e, name.toStdWString().c_str());
        archive_entry_set_filetype(e, AE_IFREG);
        archive_entry_set_perm(e, 0644);
        archive_entry_set_mtime(e, 1717243200, 0);
        archive_entry_set_size(e, data.size());
        ok = archive_write_header(a, e) == ARCHIVE_OK
             && (data.isEmpty() || archive_write_data(a, data.constData(), size_t(data.size())) == la_ssize_t(data.size()));
        archive_entry_free(e);
    }
    ok = archive_write_close(a) == ARCHIVE_OK && ok;
    archive_write_free(a);
    return ok && out.flush();
}

// The Backport job only runs a publisher whose two files are in the table of
// verified SDK Fix releases, and the table has no hook for tests. For as long
// as this object lives the stand-in's own pair is in it. (The table is handed
// out as const; it is filled when first used and lives in writable memory.)
class TrustedStandIn {
public:
    TrustedStandIn(const QString& pubCmd, const QString& library)
    {
        const auto sha256 = [](const QString& path) {
            return QString::fromLatin1(QCryptographicHash::hash(readAll(path), QCryptographicHash::Sha256).toHex()).toUpper();
        };
        table().append(SdkFixRelease{QStringLiteral("stand-in"), sha256(pubCmd), sha256(library), true});
    }
    ~TrustedStandIn() { table().removeLast(); }
    TrustedStandIn(const TrustedStandIn&) = delete;
    TrustedStandIn& operator=(const TrustedStandIn&) = delete;

private:
    static QList<SdkFixRelease>& table() { return const_cast<QList<SdkFixRelease>&>(sdkFixReleases()); }
};

} // namespace

class TstBackportUpdate : public QObject {
    Q_OBJECT
private:
    QTemporaryDir m_tmp;
    int m_runs = 0;
    QString dir(const QString& name)
    {
        const QString d = QDir(m_tmp.path()).filePath(name);
        QDir().mkpath(d);
        return d;
    }

    // Validates and runs the job as the queue does, with a temporary folder of its own.
    Result<JobOutcome> runBackport(const BackportUpdateRequest& request, const SettingsValues& values,
                                   const CancellationToken& token = {})
    {
        FpkgBackportJob job(request);
        if (const Status valid = job.validate(values); !valid.ok())
            return valid.error();
        ProgressReporter reporter([](const ProgressSnapshot&) {}, 0);
        JobContext ctx;
        ctx.jobId = QStringLiteral("B%1").arg(++m_runs);
        ctx.token = token;
        ctx.progress = &reporter;
        ctx.log = Log(job.kind(), ctx.jobId);
        ctx.settings = values;
        ctx.tempDir = dir(QStringLiteral("jobtemp-%1").arg(m_runs));
        auto result = job.run(ctx);
        QDir(ctx.tempDir).removeRecursively();
        return result;
    }

    // The names in `folder` that start with a dot: work folders the job must not leave.
    static QStringList workFoldersIn(const QString& folder)
    {
        return QDir(folder).entryList({QStringLiteral(".*")}, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    }

    static QStringList packagesIn(const QString& folder)
    {
        return QDir(folder).entryList({QStringLiteral("*.pkg")}, QDir::Files, QDir::Name);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_tmp.isValid());
        if (qEnvironmentVariableIsSet("FW_E2E_KEEP"))
            m_tmp.setAutoRemove(false);
        fwtest::isolateAppData(m_tmp);
        QVERIFY(confineEngineTo(m_tmp.path()));
    }

    void versionCarry()
    {
        QCOMPARE(nextBackportVersion(QStringLiteral("01.000.000")), QStringLiteral("01.000.001"));
        QCOMPARE(nextBackportVersion(QStringLiteral("01.000.999")), QStringLiteral("01.001.000"));
        QCOMPARE(nextBackportVersion(QStringLiteral("01.999.999")), QStringLiteral("02.000.000"));
        QCOMPARE(nextBackportVersion(QStringLiteral("99.999.999")), QString());
        QCOMPARE(nextBackportVersion(QStringLiteral("1.0.0")), QString());
    }

    void updateVersionRules()
    {
        QCOMPARE(backportUpdateVersion(QStringLiteral("01.005.000"), {}).value(), QStringLiteral("01.005.001"));
        QCOMPARE(backportUpdateVersion(QStringLiteral("01.005.000"), QStringLiteral(" 01.006.000 ")).value(), QStringLiteral("01.006.000"));
        auto low = backportUpdateVersion(QStringLiteral("01.005.000"), QStringLiteral("01.005.000"));
        QVERIFY(!low.ok());
        QVERIFY(errorOf(low).message.contains(QStringLiteral("must be greater than the base")));
        auto max = backportUpdateVersion(QStringLiteral("99.999.999"), {});
        QVERIFY(!max.ok());
        QVERIFY(errorOf(max).message.contains(QStringLiteral("maximum version")));
        QVERIFY(!backportUpdateVersion(QStringLiteral("x"), {}).ok());
    }

    void names()
    {
        QCOMPARE(backportPackageName(QStringLiteral("PPSA01234"), QStringLiteral("4xx")), QStringLiteral("PPSA01234-backport-4xx.pkg"));
        QCOMPARE(backportPackageName(QStringLiteral("PPSA01234"), QStringLiteral("5xxplus")), QStringLiteral("PPSA01234-backport-5xxplus.pkg"));
        const QString out = dir(QStringLiteral("names"));
        const QString wanted = QDir(out).filePath(QStringLiteral("PPSA01234-backport-4xx.pkg"));
        QCOMPARE(availableOutputPath(wanted), wanted);
        put(out, QStringLiteral("PPSA01234-backport-4xx.pkg"), "old");
        QCOMPARE(QFileInfo(availableOutputPath(wanted)).fileName(), QStringLiteral("PPSA01234-backport-4xx-2.pkg"));
        put(out, QStringLiteral("PPSA01234-backport-4xx-2.pkg.naps_metric.json"), "{}");
        QCOMPARE(QFileInfo(availableOutputPath(wanted)).fileName(), QStringLiteral("PPSA01234-backport-4xx-3.pkg"));
    }

    void wrapperFolders()
    {
        const QString b = dir(QStringLiteral("wrap"));
        put(b, QStringLiteral("PPSA01234-app/eboot.bin"), "e");
        put(b, QStringLiteral("PPSA01234-app/sce_module/libc.prx"), "m");
        QCOMPARE(QFileInfo(resolveBackportFolder(b)).fileName(), QStringLiteral("PPSA01234-app"));
        // A folder holding only sce_module is not a wrapper.
        const QString m = dir(QStringLiteral("onlymodule"));
        put(m, QStringLiteral("sce_module/libc.prx"), "m");
        QCOMPARE(QDir::cleanPath(resolveBackportFolder(m)), QDir::cleanPath(QFileInfo(m).absoluteFilePath()));
    }

    void firmwareGroups()
    {
        QCOMPARE(firmwareGroupFromName(QStringLiteral("FW 4xx PPSA31544 FINAL FANTASY (01.000.001) backport files.zip")), QStringLiteral("4xx"));
        QCOMPARE(firmwareGroupFromName(QStringLiteral("FW 5xx+ PPSA31544 X backport files.zip")), QStringLiteral("5xxplus"));
        QCOMPARE(firmwareGroupFromName(QStringLiteral("SDK 7 Game.zip")), QStringLiteral("5xxplus"));
        QCOMPARE(firmwareGroupFromName(QStringLiteral("Game.zip")), QString());
    }

    // GitHub #100: a base package the Publishing Tools did not build is
    // refused when the job is checked, from the install metadata at the end
    // of the file, not after hours of verifying and packing ("NAPS metadata
    // missing"). The fingerprints are the measured ones (PackageSupplement.h).
    void baseBuiltByAnotherEngineIsRefusedAtOnce()
    {
        const QString base = dir(QStringLiteral("naps"));
        // A package: anything, then the stored install-metadata ZIP.
        const auto makePackage = [&](const QString& name, const QList<std::pair<QString, QByteArray>>& members) {
            const QString zipPath = QDir(base).filePath(name + QStringLiteral(".si.zip"));
            zip::Writer w;
            if (!w.open(zipPath).ok())
                return QString();
            for (const auto& [n, d] : members)
                if (!w.addData(n, d, zip::Method::Store).ok())
                    return QString();
            if (!w.finish().ok())
                return QString();
            QFile z(zipPath);
            if (!z.open(QIODevice::ReadOnly))
                return QString();
            const QString pkg = QDir(base).filePath(name);
            put(base, name, QByteArray("\x7F" "FIH", 4) + QByteArray(300000, 'p') + z.readAll());
            return pkg;
        };
        const QByteArray meta18(4096, 'm');
        QList<std::pair<QString, QByteArray>> lib{{QStringLiteral("common/etc/naps_meta_18.dat"), meta18}};
        QList<std::pair<QString, QByteArray>> sony{{QStringLiteral("common/etc/naps_meta_18.dat"), meta18}};
        for (const char* id : {"300", "301", "302", "308"}) {
            lib.append({QStringLiteral("common/etc/naps_meta_%1.dat").arg(QLatin1String(id)), QByteArray(48, 'n')});
            sony.append({QStringLiteral("common/etc/naps_meta_%1.dat").arg(QLatin1String(id)), QByteArray(72, 'n')});
        }
        for (auto* list : {&lib, &sony}) {
            list->append({QStringLiteral("common/etc/pfsimage.xml"), "<pfsimage/>"});
            list->append({QStringLiteral("common/etc/playgo-chunk.dat"), QByteArray(416, 'c')});
            list->append({QStringLiteral("config/UP0000-PPSA00000_00-0000000000000000/playgo-chunk.crc"), QByteArray(64, 'r')});
        }
        sony.append({QStringLiteral("common/etc/playgo-scenario.json"), "{}"});
        const QString libPkg = makePackage(QStringLiteral("lib.pkg"), lib);
        const QString sonyPkg = makePackage(QStringLiteral("sony.pkg"), sony);
        const QString strippedPkg = makePackage(QStringLiteral("stripped.pkg"), {{QStringLiteral("common/etc/pfsimage.xml"), "<x/>"}});
        QVERIFY(!libPkg.isEmpty() && !sonyPkg.isEmpty() && !strippedPkg.isEmpty());
        put(base, QStringLiteral("plain.pkg"), QByteArray(200000, 'x')); // no metadata archive at all

        auto l = readPackageSupplement(libPkg);
        QVERIFY(l.ok() && l->found);
        QCOMPARE(l->members.size(), 8);
        QCOMPARE(l->sizes.value(QStringLiteral("common/etc/naps_meta_300.dat")), qint64(48));
        QCOMPARE(l->producer, PackageProducer::LibProsperoPkg);
        QCOMPARE(readPackageSupplement(sonyPkg)->producer, PackageProducer::PublishingTools);
        QCOMPARE(readPackageSupplement(strippedPkg)->producer, PackageProducer::NoNapsMetadata);
        auto plain = readPackageSupplement(QDir(base).filePath(QStringLiteral("plain.pkg")));
        QVERIFY(plain.ok() && !plain->found);
        QCOMPARE(plain->producer, PackageProducer::Unknown);

        // The job is refused before anything runs; the other bases pass this check.
        const QString b4 = dir(QStringLiteral("naps/b4"));
        put(b4, QStringLiteral("eboot.bin"), "e");
        BackportUpdateRequest r;
        r.backport4xx = b4;
        FpkgSettings s;
        r.basePackage = libPkg;
        const QString refusal = errorOf(validateBackportRequest(r, s)).message;
        QVERIFY2(refusal.contains(QStringLiteral("not built with Sony's Publishing Tools")) && refusal.contains(QStringLiteral("NAPS metadata missing")),
                 qPrintable(refusal));
        r.basePackage = strippedPkg;
        QVERIFY(errorOf(validateBackportRequest(r, s)).message.contains(QStringLiteral("no NAPS metadata")));
        for (const QString& ok : {sonyPkg, QDir(base).filePath(QStringLiteral("plain.pkg"))}) {
            r.basePackage = ok;
            const Status st = validateBackportRequest(r, s);
            QVERIFY2(st.ok() || !st.error().message.contains(QStringLiteral("NAPS")), qPrintable(st.ok() ? QString() : st.error().message));
        }
    }

    void requestChecks()
    {
        const QString base = dir(QStringLiteral("req"));
        put(base, QStringLiteral("base.pkg"), QByteArray(100, 'x'));
        const QString b4 = dir(QStringLiteral("req/b4"));
        put(b4, QStringLiteral("eboot.bin"), "e");
        BackportUpdateRequest r;
        r.basePackage = QDir(base).filePath(QStringLiteral("base.pkg"));
        FpkgSettings s;
        QVERIFY(errorOf(validateBackportRequest(r, s)).message.contains(QStringLiteral("at least one backport")));
        r.backport4xx = b4;
        r.backport5xx = QDir(b4).filePath(QStringLiteral("nested"));
        QDir().mkpath(r.backport5xx);
        QVERIFY(errorOf(validateBackportRequest(r, s)).message.contains(QStringLiteral("separate trees")));
        r.backport5xx.clear();
        r.output = QDir(b4).filePath(QStringLiteral("out"));
        QVERIFY(errorOf(validateBackportRequest(r, s)).message.contains(QStringLiteral("outside the 4.xx backport files")));
        r.output.clear();
        r.version = QStringLiteral("1.2");
        QVERIFY(errorOf(validateBackportRequest(r, s)).message.contains(QStringLiteral("NN.NNN.NNN")));
        // Round trip through the job parameters.
        r.version = QStringLiteral("01.000.001");
        auto back = BackportUpdateRequest::fromJson(r.toJson());
        QVERIFY(back.ok());
        QCOMPARE(back->backport4xx, r.backport4xx);
        QCOMPARE(back->version, r.version);
        QVERIFY(!BackportUpdateRequest::fromJson(QJsonObject{}).ok());
    }

    void inspectFullPackage()
    {
        const QString d = dir(QStringLiteral("inspect"));
        QByteArray pkg("\x7F" "FIH", 4);
        pkg += QByteArray(0x2C, '\0');
        QByteArray digest;
        for (int i = 0; i < 32; ++i)
            digest += char(0xA0 + i);
        pkg += digest;                      // 0x30..0x4F
        pkg += QByteArray(4096, '\0');
        pkg += QByteArray("{\"ageLevel\":{\"default\":0},\"contentId\":\"UP0000-PPSA01234_00-GOLDENTEST000000\","
                          "\"contentVersion\":\"01.002.000\",\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
                          "\"en-US\":{\"titleName\":\"Golden\"}}}");
        pkg += QByteArray(2048, '\0');
        put(d, QStringLiteral("base.pkg"), pkg);
        CancellationSource cs;
        auto id = inspectPackage(QDir(d).filePath(QStringLiteral("base.pkg")), cs.token());
        QVERIFY(id.ok());
        QCOMPARE(id->kind, PackageKind::Ps5);
        QCOMPARE(id->digest, digest);
        QVERIFY(id->hasParam);
        QCOMPARE(id->contentId, QStringLiteral("UP0000-PPSA01234_00-GOLDENTEST000000"));
        QCOMPARE(id->titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(id->version, QStringLiteral("01.002.000"));
        QCOMPARE(id->title, QStringLiteral("Golden"));

        QByteArray delta("\x7F" "LIH", 4);
        delta += QByteArray(200, '\0') + digest + QByteArray(100, '\0') + digest;
        put(d, QStringLiteral("update.pkg"), delta);
        auto di = inspectPackage(QDir(d).filePath(QStringLiteral("update.pkg")), cs.token());
        QVERIFY(di.ok());
        QCOMPARE(di->kind, PackageKind::Ps5Delta);
        QCOMPARE(countOccurrences(QDir(d).filePath(QStringLiteral("update.pkg")), digest, cs.token()).value(), qint64(2));
        put(d, QStringLiteral("short.pkg"), "abc");
        QVERIFY(!inspectPackage(QDir(d).filePath(QStringLiteral("short.pkg")), cs.token()).ok());
    }

    void updateImageHoldsSeveralParams()
    {
        // As Sony's remastered/update images: the new param.json first, then
        // the base's copies with the old version.
        const QString d = dir(QStringLiteral("remastered"));
        const auto obj = [](const char* v) {
            return QByteArray("{\"contentId\":\"UP0000-PPSA01234_00-GOLDENTEST000000\",\"contentVersion\":\"") + v
                 + QByteArray("\",\"titleId\":\"PPSA01234\"}");
        };
        QByteArray pkg("\x7F" "FIH", 4);
        pkg += QByteArray(4000, '\0') + obj("01.005.001") + QByteArray(9000, '\0') + obj("01.005.000")
             + QByteArray(2000, '\0') + obj("01.005.000") + QByteArray(100, '\0');
        put(d, QStringLiteral("r.pkg"), pkg);
        CancellationSource cs;
        auto id = inspectPackage(QDir(d).filePath(QStringLiteral("r.pkg")), cs.token());
        QVERIFY(id.ok());
        QCOMPARE(id->version, QStringLiteral("01.005.001"));
    }

    // A crafted tail: runs of '{' before every "contentId" and no closing
    // brace anywhere. The search has a work limit and gives up quickly.
    void hostileTailIsGivenUpQuickly()
    {
        const QString d = dir(QStringLiteral("hostile"));
        QByteArray pkg("\x7F" "FIH", 4);
        pkg += QByteArray(4096, '\0');
        const QByteArray unit("{{{{{{{{{{{{\"contentId\"");
        pkg.reserve(pkg.size() + 4 * 1024 * 1024 + unit.size());
        for (int n = 0; n < 4 * 1024 * 1024; n += int(unit.size()))
            pkg += unit;
        put(d, QStringLiteral("hostile.pkg"), pkg);
        const QString path = QDir(d).filePath(QStringLiteral("hostile.pkg"));

        QElapsedTimer t;
        t.start();
        auto id = inspectPackage(path, CancellationToken());
        QVERIFY(id.ok());
        QCOMPARE(id->kind, PackageKind::Ps5);
        QVERIFY(!id->hasParam);
        QVERIFY2(t.elapsed() < 30000, qPrintable(QStringLiteral("%1 ms").arg(t.elapsed())));

        // Cancel is seen between candidates, not only between 8 MiB blocks.
        CancellationSource cs;
        std::thread canceller([&] {
            QThread::msleep(5);
            cs.cancel(QStringLiteral("test"));
        });
        auto cancelled = findParamJsonInPackage(path, cs.token());
        canceller.join();
        QVERIFY(!cancelled.ok());
        QVERIFY(errorOf(cancelled).isCancelled());

        // A real param.json behind a short run of the pattern is still found.
        QByteArray mixed("\x7F" "FIH", 4);
        mixed += QByteArray(4096, '\0');
        mixed += QByteArray("{\"contentId\":\"UP0000-PPSA01234_00-GOLDENTEST000000\",\"contentVersion\":\"01.000.000\"}");
        mixed += QByteArray(512, '\0');
        for (int n = 0; n < 40; ++n)
            mixed += unit;
        put(d, QStringLiteral("mixed.pkg"), mixed);
        auto found = inspectPackage(QDir(d).filePath(QStringLiteral("mixed.pkg")), CancellationToken());
        QVERIFY(found.ok());
        QCOMPARE(found->version, QStringLiteral("01.000.000"));
    }

    void countAcrossBlocks()
    {
        // The needle straddles the 8 MiB read boundary.
        const QString d = dir(QStringLiteral("blocks"));
        const QByteArray needle("NEEDLE-0123456789-NEEDLE");
        QByteArray data(8 * 1024 * 1024 - 10, 'z');
        data += needle;
        data += QByteArray(1000, 'z');
        data += needle;
        put(d, QStringLiteral("big.bin"), data);
        CancellationSource cs;
        QCOMPARE(countOccurrences(QDir(d).filePath(QStringLiteral("big.bin")), needle, cs.token()).value(), qint64(2));
    }

    void playGoTableScan()
    {
        const QString d = dir(QStringLiteral("plgx"));
        QByteArray table = buildPlgx({{langBit(QStringLiteral("en-US")), "c0"}, {langBit(QStringLiteral("ja-JP")), "c1"}},
                                     {{1, "s", {0, 1}}}, 0, QStringLiteral("en-US"), langBit(QStringLiteral("en-US")));
        QByteArray pkg("\x7F" "FIH", 4);
        pkg += QByteArray(5000, '\0') + table + QByteArray(300, '\0');
        put(d, QStringLiteral("p.pkg"), pkg);
        CancellationSource cs;
        auto found = findPlayGoChunkDatInPackage(QDir(d).filePath(QStringLiteral("p.pkg")), cs.token());
        QVERIFY(found.ok());
        QVERIFY(found->has_value());
        QCOMPARE(**found, table);

        // A base built from a dump's own layout can have more than 255 chunks (up to 800).
        std::vector<PlgxChunk> many;
        for (int c = 0; c < 300; ++c)
            many.push_back({langBit(QStringLiteral("en-US")), QByteArray("c") + QByteArray::number(c)});
        const QByteArray big = buildPlgx(many, {{1, "s", {0, 299}}}, 0, QStringLiteral("en-US"), langBit(QStringLiteral("en-US")));
        QByteArray pkg300("\x7F" "FIH", 4);
        pkg300 += QByteArray(5000, '\0') + big + QByteArray(300, '\0');
        put(d, QStringLiteral("p300.pkg"), pkg300);
        auto found300 = findPlayGoChunkDatInPackage(QDir(d).filePath(QStringLiteral("p300.pkg")), cs.token());
        QVERIFY(found300.ok());
        QVERIFY(found300->has_value());
        QCOMPARE(**found300, big);
        auto parsed = parsePlayGoChunkDat(**found300);
        QVERIFY(parsed.ok());
        QCOMPARE(parsed->chunkCount, 300);
    }

    void sdkFixToolchain()
    {
        // Wrong hashes: refused with the Companion's text.
        const QString tk = dir(QStringLiteral("toolkit/toolchain"));
        put(tk, QStringLiteral("prospero-pub-cmd.exe"), "not sony");
        PubToolchain tc;
        tc.exe = QDir(tk).filePath(QStringLiteral("prospero-pub-cmd.exe"));
        tc.binDir = tk;
        SdkFixStatus st = checkSdkFixToolchain(tc);
        QVERIFY(!st.ready());
        QVERIFY(st.text.contains(QStringLiteral("libScePubTools.dll is missing")));
        put(tk, QStringLiteral("libScePubTools.dll"), "not sony either");
        st = checkSdkFixToolchain(tc);
        QVERIFY(st.text.startsWith(QStringLiteral("Not a verified SDK Fix toolchain")));
        QVERIFY(!checkSdkFixToolchain(PubToolchain{}).ready());
        QCOMPARE(sdkFixReleases().size(), 3);
        QCOMPARE(sdkFixReleases().first().label, QStringLiteral("sdk-fpkg279-fix15"));
        QVERIFY(sdkFixReleases().first().recommended);
        QCOMPARE(sdkFixExtFiles().size(), 7);
    }

    void staleWorkFoldersAreSwept()
    {
        // As left by a crash: listed in the index with a marker of a process that no longer runs.
        const QString out = dir(QStringLiteral("sweep"));
        const QString dead = QDir(out).filePath(QStringLiteral(".ppr-backport-ppsa01234-0badf00d"));
        const QString mine = QDir(out).filePath(QStringLiteral(".ppr-backport-ppsa01234-12345678"));
        const QString unmarked = QDir(out).filePath(QStringLiteral(".ppr-sdkbase-abc"));
        const QString foreign = QDir(out).filePath(QStringLiteral("My Game"));
        // The marker of a process that does not run. The id of a real one that
        // has ended may be given to another process at any moment; this value
        // is no process id at all (they are multiples of four on Windows and
        // far smaller everywhere).
        const qint64 deadPid = 0x7FFFFFF1;
        put(dead, QStringLiteral(".fw-owned"), QByteArray::number(deadPid));
        put(dead, QStringLiteral("update.partial.pkg"), QByteArray(1000, 'x'));
        put(mine, QStringLiteral(".fw-owned"), QByteArray::number(QCoreApplication::applicationPid()));
        put(unmarked, QStringLiteral("package.partial.pkg"), "x");
        put(foreign, QStringLiteral(".fw-owned"), QByteArray::number(deadPid));
        const QString index = QDir(Paths::localDir()).filePath(QStringLiteral("state/backport-work.txt"));
        QVERIFY(fwtest::writeTextFile(index, QStringList{QDir::toNativeSeparators(dead), QDir::toNativeSeparators(mine),
                                                         QDir::toNativeSeparators(unmarked), QDir::toNativeSeparators(foreign),
                                                         QDir::toNativeSeparators(QDir(out).filePath(QStringLiteral(".ppr-backport-gone-1")))}
                                                 .join(u'\n').toUtf8()));
        QVERIFY(!processIsRunning(deadPid));
        QCOMPARE(sweepStaleBackportWork(), 1);
        QVERIFY(!QFileInfo::exists(dead));
        QVERIFY(QFileInfo::exists(mine));
        QVERIFY(QFileInfo::exists(unmarked));
        QVERIFY(QFileInfo::exists(foreign));
        const QByteArray left = readAll(index);
        QVERIFY(!left.contains("0badf00d"));
        QVERIFY(!left.contains("gone-1"));
        QVERIFY(left.contains("12345678"));
    }

    void sweepKeepsUnreachableFoldersAndSeesReusedIds()
    {
        const QString out = dir(QStringLiteral("sweep2"));
        const QString index = QDir(Paths::localDir()).filePath(QStringLiteral("state/backport-work.txt"));
        // A folder made by this run is its own: the marker carries the process id and start time.
        const QString own = QDir(out).filePath(QStringLiteral(".fw-stage-0000aaaa"));
        QVERIFY(createTrackedWorkFolder(own).ok());
        const QByteArray marker = readAll(QDir(own).filePath(QStringLiteral(".fw-owned")));
        QVERIFY(marker.startsWith(QByteArray::number(QCoreApplication::applicationPid())));
        // As left by an earlier process that had the id this one has now: the same id, another start time.
        const QString reused = QDir(out).filePath(QStringLiteral(".fw-stage-0000bbbb"));
        put(reused, QStringLiteral(".fw-owned"), QByteArray::number(QCoreApplication::applicationPid()) + " 12345");
        put(reused, QStringLiteral("big.bin"), "x");
        // On a drive that is not connected right now: the line must survive the sweep.
        QString offline;
        for (char letter = 'Z'; letter >= 'D' && offline.isEmpty(); --letter)
            if (!QFileInfo::exists(QStringLiteral("%1:/").arg(QLatin1Char(letter))))
                offline = QStringLiteral("%1:\\out\\.fw-stage-0000cccc").arg(QLatin1Char(letter));
        QStringList lines = QString::fromUtf8(readAll(index)).split(u'\n', Qt::SkipEmptyParts);
        lines << QDir::toNativeSeparators(reused);
        if (!offline.isEmpty())
            lines << offline;
        QVERIFY(fwtest::writeTextFile(index, lines.join(u'\n').toUtf8()));

        const int removed = sweepStaleBackportWork();
        QVERIFY(QFileInfo::exists(own));
#ifdef Q_OS_WIN
        QCOMPARE(removed, 1);
        QVERIFY(!QFileInfo::exists(reused));
        if (!offline.isEmpty())
            QVERIFY(readAll(index).contains("0000cccc"));
#else
        Q_UNUSED(removed);
#endif
        removeTrackedWorkFolder(own);
        QVERIFY(!QFileInfo::exists(own));
    }

    // An update keeps the base's PlayGo layout whatever the PlayGo settings say.
    void updateSettingsKeepTheBaseLayout()
    {
        FpkgSettings s;
        s.playGoFallback = false;
        s.useSourcePlayGoTable = true;
        s.playGoAllLanguages = true;
        s.outputConflict = OutputConflict::Overwrite;
        const FpkgSettings in = backportUpdateSettings(s, 7, {QStringLiteral("en-US"), QStringLiteral("ja-JP")});
        QCOMPARE(in.playGoChunkCount, 7);
        QCOMPARE(in.playGoForcedLanguages, (QStringList{QStringLiteral("en-US"), QStringLiteral("ja-JP")}));
        QVERIFY(in.playGoFallback && !in.useSourcePlayGoTable && !in.playGoAllLanguages);
        QCOMPARE(in.outputConflict, OutputConflict::Fail);
        QCOMPARE(in.postVerify, PostVerify::HeaderOnly);
        QVERIFY(!in.clearVersionFileUri && !in.lowerRequiredFirmware && !in.clearAttribute3);
        // The base's table could not be read: the user's PlayGo settings stay.
        const FpkgSettings plain = backportUpdateSettings(s, 0, {});
        QVERIFY(!plain.playGoFallback && plain.useSourcePlayGoTable && plain.playGoAllLanguages);
        // The base a dual backport builds gets the layout its updates get: the
        // generated one, never the game folder's own table.
        const FpkgSettings base = backportBaseSettings(s);
        QVERIFY(!base.useSourcePlayGoTable);
        QCOMPARE(base.playGoFallback, s.playGoFallback);
        QCOMPARE(base.postVerify, PostVerify::HeaderOnly);
        QCOMPARE(base.outputConflict, OutputConflict::Fail);
    }

    void digestPlausibility()
    {
        QByteArray digest;
        for (int i = 0; i < 32; ++i)
            digest += char(0xA0 + i);
        QVERIFY(isPlausibleDigest(digest));
        QVERIFY(!isPlausibleDigest(QByteArray(32, '\0')));
        QVERIFY(!isPlausibleDigest(QByteArray(32, 'x')));
        QVERIFY(!isPlausibleDigest(QByteArray("\x01\x02\x03\x04", 4).repeated(8)));
        QVERIFY(!isPlausibleDigest(digest.left(31)));
    }

    // Whatever spelling comes back names the same folder; `aliased` says
    // whether it is the 8.3 one, which is only used when it is shorter.
    void publisherTemp()
    {
        const QString folder = dir(QStringLiteral("publisher temporary folder"));
        const QString full = QDir::toNativeSeparators(QFileInfo(folder).absoluteFilePath());
        bool aliased = true;
        const QString t = publisherTempPath(folder, &aliased);
        QCOMPARE(aliased, t != full);
        if (aliased)
            QVERIFY2(t.size() < full.size(), qPrintable(t));
        QVERIFY(put(QDir::fromNativeSeparators(t), QStringLiteral("probe.txt"), "through the returned path"));
        QCOMPARE(readAll(QDir(folder).filePath(QStringLiteral("probe.txt"))), QByteArray("through the returned path"));
        QCOMPARE(publisherTempPath(folder, nullptr), t);
        // A folder that does not exist has no short name.
        const QString missing = QDir(m_tmp.path()).filePath(QStringLiteral("no such folder for the publisher"));
        aliased = true;
        QCOMPARE(publisherTempPath(missing, &aliased), QDir::toNativeSeparators(QFileInfo(missing).absoluteFilePath()));
        QVERIFY(!aliased);
    }

    // The whole job against the stand-in publisher: the base build, one update
    // per firmware group and the checks between them, the names, the clean-up,
    // and what a failed or cancelled run leaves.
    void backportJobWithTheStandInPublisher()
    {
        const QString toolkit = dir(QStringLiteral("standin/toolkit"));
        const QString bin = QDir(toolkit).filePath(QStringLiteral("toolchain"));
        const QString pubCmd = QDir(bin).filePath(QStringLiteral("prospero-pub-cmd.exe"));
        QVERIFY(QDir().mkpath(bin));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), pubCmd));
        QVERIFY(put(bin, QStringLiteral("libScePubTools.dll"), "the stand-in's library"));
        for (const QString& helper : sdkFixExtFiles())
            QVERIFY(put(bin, QStringLiteral("ext/") + helper, "x"));
        const PubToolchain tc = locatePubTools(toolkit, QString());
        QVERIFY2(tc.ok(), qPrintable(tc.problems.join(u' ')));

        const QString game = dir(QStringLiteral("standin/PPSA01234-app"));
        QVERIFY(makeSimpleDump(game));
        const QString b4 = dir(QStringLiteral("standin/FW 4xx backport files"));
        QVERIFY(put(b4, QStringLiteral("eboot.bin"), QByteArray("\x7F" "ELF", 4) + QByteArray(40, '4')));
        QVERIFY(put(b4, QStringLiteral("fakelib/libkernel_sys.sprx"), "4xx library"));
        const QString b5 = dir(QStringLiteral("standin/FW 5xx backport files"));
        QVERIFY(put(b5, QStringLiteral("eboot.bin"), QByteArray("\x7F" "ELF", 4) + QByteArray(50, '5')));
        const QString out = QDir(m_tmp.path()).filePath(QStringLiteral("standin/out"));
        const QString log = QDir(m_tmp.path()).filePath(QStringLiteral("standin/publisher.log"));
        EnvVar logVariable("FAKE_PUBCMD_LOG", log.toUtf8());
        const auto commands = [&] {
            QList<QStringList> runs;
            for (const QByteArray& line : readAll(log).split('\n')) {
                if (line.trimmed().isEmpty())
                    continue;
                QStringList argv;
                for (const auto& a : QJsonDocument::fromJson(line).object().value(QStringLiteral("argv")).toArray())
                    argv << a.toString();
                runs << argv;
            }
            return runs;
        };

        Env env;
        const SettingsValues values = env.values({{keys::kPubToolsPath, toolkit}, {general::keys::kFreeSpaceMarginMiB, 0}});
        BackportUpdateRequest request;
        request.gameFolder = game;
        request.backport4xx = b4;
        request.backport5xx = b5;
        request.output = out;
        request.buildBase = true;

        // Not a verified SDK Fix toolchain: refused before anything is built.
        QVERIFY(!checkSdkFixToolchain(tc).ready());
        QCOMPARE(errorOf(runBackport(request, values)).code, ErrorCode::DependencyMissing);
        QVERIFY(!QFileInfo::exists(out));
        QVERIFY(commands().isEmpty());

        const TrustedStandIn trusted(pubCmd, QDir(bin).filePath(QStringLiteral("libScePubTools.dll")));
        QVERIFY2(checkSdkFixToolchain(tc).ready(), qPrintable(checkSdkFixToolchain(tc).text));

        // ---- base + 4.xx + 5.xx+ -----------------------------------------------------------
        auto built = runBackport(request, values);
        QVERIFY2(built.ok(), qPrintable(errorOf(built).toLogString()));
        const QString basePkg = QDir(out).filePath(kStem + QStringLiteral(".pkg"));
        const QString update4 = QDir(out).filePath(QStringLiteral("PPSA01234-backport-4xx.pkg"));
        const QString update5 = QDir(out).filePath(QStringLiteral("PPSA01234-backport-5xxplus.pkg"));
        QCOMPARE(built->outputs, (QStringList{basePkg, update4, update5}));
        QCOMPARE(packagesIn(out), (QStringList{QFileInfo(update4).fileName(), QFileInfo(update5).fileName(), QFileInfo(basePkg).fileName()}));
        QCOMPARE(built->verification, Verification::Passed);
        QCOMPARE(built->details.value(QStringLiteral("version")).toString(), QStringLiteral("01.000.001"));
        QVERIFY2(built->summary.contains(QStringLiteral("version 01.000.001")), qPrintable(built->summary));
        const auto base = inspectPackage(basePkg, CancellationToken());
        QVERIFY(base.ok());
        QCOMPARE(base->kind, PackageKind::Ps5);
        QCOMPARE(base->version, QStringLiteral("01.000.000"));
        QVERIFY(isPlausibleDigest(base->digest));
        QCOMPARE(built->details.value(QStringLiteral("baseDigest")).toString(), base->digestHex);
        for (const QString& update : {update4, update5}) {
            const auto delta = inspectPackage(update, CancellationToken());
            QVERIFY(delta.ok());
            QCOMPARE(delta->kind, PackageKind::Ps5Delta);
            const auto references = countOccurrences(update, base->digest, CancellationToken());
            QVERIFY(references.ok());
            QVERIFY2(references.value() >= 1, qPrintable(update));
            QVERIFY(QFileInfo(update + QStringLiteral(".naps_metric.json")).isFile());
            QVERIFY(QFileInfo(QDir(out).filePath(QFileInfo(update).completeBaseName() + QStringLiteral("-build-logs"))).isDir());
        }
        // No work folder is left, and none stays listed for the sweep.
        QCOMPARE(workFoldersIn(out), QStringList());
        const QString index = QDir(Paths::localDir()).filePath(QStringLiteral("state/backport-work.txt"));
        QVERIFY(!readAll(index).contains(QDir::toNativeSeparators(out).toUtf8()));
        // The base is built once and checked; each update is built against that very file,
        // and its full image is checked before the update gets its name.
        {
            const QList<QStringList> runs = commands();
            QStringList names;
            for (const QStringList& argv : runs)
                names << argv.value(0);
            const QStringList checked{QStringLiteral("img_create"), QStringLiteral("img_verify"), QStringLiteral("img_verify")};
            QCOMPARE(names, checked + checked + checked);
            QVERIFY(!runs[0].contains(QStringLiteral("--ref_pkg_path")));
            for (const int create : {3, 6}) {
                const qsizetype at = runs[create].indexOf(QStringLiteral("--ref_pkg_path"));
                QVERIFY(at > 0 && at + 1 < runs[create].size());
                QCOMPARE(runs[create].at(at + 1), QDir::toNativeSeparators(basePkg));
                QVERIFY2(runs[create + 1].last().endsWith(QStringLiteral(".remastered.pkg")), qPrintable(runs[create + 1].last()));
            }
        }
        const QByteArray baseBytes = readAll(basePkg);
        const QByteArray update4Bytes = readAll(update4);

        // ---- the existing base and no game folder: the base is extracted, and nothing is replaced ----
        QFile::remove(log);
        BackportUpdateRequest again;
        again.basePackage = basePkg;
        again.backport4xx = b4;
        again.output = out;
        auto second = runBackport(again, values);
        QVERIFY2(second.ok(), qPrintable(errorOf(second).toLogString()));
        const QString update4b = QDir(out).filePath(QStringLiteral("PPSA01234-backport-4xx-2.pkg"));
        QCOMPARE(second->outputs, QStringList{update4b});
        QCOMPARE(readAll(update4), update4Bytes);
        QCOMPARE(readAll(basePkg), baseBytes);
        QVERIFY(readAll(update4b).contains(base->digest));
        QCOMPARE(workFoldersIn(out), QStringList());
        {
            const QList<QStringList> runs = commands();
            QVERIFY(runs.size() >= 4);
            QCOMPARE(runs[0].value(0), QStringLiteral("img_verify")); // the base, before anything is built against it
            QStringList names;
            for (const QStringList& argv : runs)
                names << argv.value(0);
            QCOMPARE(names.count(QStringLiteral("img_extract")), 1);
            QCOMPARE(names.count(QStringLiteral("img_create")), 1);
        }

        // ---- GitHub #102: the backport as a 7z archive, with a wrapper folder --------------------
        {
            const QString seven = QDir(m_tmp.path()).filePath(QStringLiteral("standin/backport 4xx.7z"));
            QVERIFY(write7z(seven, {{QStringLiteral("FW 4xx backport files/eboot.bin"), readAll(QDir(b4).filePath(QStringLiteral("eboot.bin")))},
                                    {QStringLiteral("FW 4xx backport files/fakelib/libkernel_sys.sprx"), QByteArray("4xx library")}}));
            // A file that only has the name of an archive is still refused before anything runs.
            const QString fake = QDir(m_tmp.path()).filePath(QStringLiteral("standin/not an archive.7z"));
            QVERIFY(put(QFileInfo(fake).absolutePath(), QFileInfo(fake).fileName(), "plain text"));
            BackportUpdateRequest notArchive = again;
            notArchive.backport4xx = fake;
            QCOMPARE(errorOf(runBackport(notArchive, values)).code, ErrorCode::NotFound);

            BackportUpdateRequest fromSeven = again;
            fromSeven.backport4xx = seven;
            auto third = runBackport(fromSeven, values);
            QVERIFY2(third.ok(), qPrintable(errorOf(third).toLogString()));
            const QString update4c = QDir(out).filePath(QStringLiteral("PPSA01234-backport-4xx-3.pkg"));
            QCOMPARE(third->outputs, QStringList{update4c});
            QCOMPARE(workFoldersIn(out), QStringList());
            QFile::remove(update4c);
            QFile::remove(update4c + QStringLiteral(".naps_metric.json"));
            QDir(QDir(out).filePath(QFileInfo(update4c).completeBaseName() + QStringLiteral("-build-logs"))).removeRecursively();
        }

        // ---- a failed update: the publisher refuses the base ------------------------------------
        const QStringList before = packagesIn(out);
        {
            EnvVar mode("FAKE_PUBCMD_MODE", "nonaps");
            again.gameFolder = game;
            auto failed = runBackport(again, values);
            QCOMPARE(errorOf(failed).code, ErrorCode::ExternalToolFailed);
            QVERIFY2(errorOf(failed).message.contains(QStringLiteral("not built by the Publishing Tools")),
                     qPrintable(errorOf(failed).message));
            QCOMPARE(workFoldersIn(out), QStringList());
            QCOMPARE(packagesIn(out), before);
        }

        // ---- cancelled while the publisher builds the update ------------------------------------
        {
            EnvVar mode("FAKE_PUBCMD_MODE", "slow");
            CancellationSource cancel;
            std::atomic<bool> sawPartial{false}, finished{false};
            std::thread canceller([&] {
                while (!sawPartial && !finished) {
                    for (const QString& work : workFoldersIn(out))
                        if (!QDir(QDir(out).filePath(work)).entryList({QStringLiteral("*.partial.pkg")}, QDir::Files).isEmpty())
                            sawPartial = true;
                    if (!sawPartial)
                        QThread::msleep(25);
                }
                cancel.cancel(QStringLiteral("test"));
            });
            auto cancelled = runBackport(again, values, cancel.token());
            finished = true;
            canceller.join();
            QVERIFY2(sawPartial, "the publisher had written nothing when the job ended");
            QVERIFY2(errorOf(cancelled).isCancelled(), qPrintable(errorOf(cancelled).toLogString()));
            QCOMPARE(workFoldersIn(out), QStringList());
            QCOMPARE(packagesIn(out), before);
        }
        QCOMPARE(readAll(basePkg), baseBytes);
        QVERIFY(!readAll(index).contains(QDir::toNativeSeparators(out).toUtf8()));

        // ---- cancelled while the publisher checks a finished package (GitHub #97) ----------------
        // The package is kept under its name, and the job finishes as with
        // verification off: its outcome lists what was verified and the kept
        // package, Skipped, and nothing more is built.
        const auto cancelWhileChecking = [&](const BackportUpdateRequest& r, const QByteArray& only, const QByteArray& skip = {}) {
            const QString started = QDir(m_tmp.path()).filePath(QStringLiteral("standin/verify.started"));
            QFile::remove(started);
            QFile::remove(started + QStringLiteral(".skipped"));
            EnvVar slow("FAKE_PUBCMD_VERIFY", "slow");
            EnvVar marker("FAKE_PUBCMD_VERIFY_STARTED", started.toUtf8());
            EnvVar picked("FAKE_PUBCMD_VERIFY_ONLY", only);
            EnvVar skipped("FAKE_PUBCMD_VERIFY_SKIP", skip);
            CancellationSource cancel;
            std::atomic<bool> finished{false};
            std::thread canceller([&] {
                while (!finished && !QFileInfo::exists(started))
                    QThread::msleep(25);
                cancel.cancel(QStringLiteral("test"));
            });
            auto result = runBackport(r, values, cancel.token());
            finished = true;
            canceller.join();
            return std::make_pair(QFileInfo::exists(started), result);
        };
        const auto warnedAbout = [](const JobOutcome& o, const QString& text) {
            for (const QString& w : o.warnings)
                if (w.contains(text))
                    return true;
            return false;
        };
        {
            // The base it built: kept, and no update is built against it.
            BackportUpdateRequest r = request;
            r.output = QDir(m_tmp.path()).filePath(QStringLiteral("standin/vcancel-base"));
            r.backport5xx.clear();
            const auto [checked, finished] = cancelWhileChecking(r, QByteArray());
            QVERIFY2(checked, "img_verify never ran");
            QVERIFY2(finished.ok(), qPrintable(errorOf(finished).toLogString()));
            const QString kept = QDir(r.output).filePath(kStem + QStringLiteral(".pkg"));
            QCOMPARE(finished->outputs, QStringList{kept});
            QCOMPARE(finished->verification, Verification::Skipped);
            QVERIFY(finished->details.value(QStringLiteral("verificationCancelled")).toBool());
            QCOMPARE(finished->details.value(QStringLiteral("basePackage")).toString(), kept);
            QVERIFY2(warnedAbout(*finished, QDir::toNativeSeparators(kept)), qPrintable(finished->warnings.join(u'|')));
            QVERIFY2(warnedAbout(*finished, QStringLiteral("no update was built")), qPrintable(finished->warnings.join(u'|')));
            QCOMPARE(packagesIn(r.output), QStringList{kStem + QStringLiteral(".pkg")});
            QCOMPARE(workFoldersIn(r.output), QStringList());
            const auto inspected = inspectPackage(kept, CancellationToken());
            QVERIFY(inspected.ok());
            QCOMPARE(inspected->kind, PackageKind::Ps5);
        }
        {
            // The first of two updates: kept; the second is not built.
            BackportUpdateRequest r;
            r.basePackage = basePkg;
            r.gameFolder = game;
            r.backport4xx = b4;
            r.backport5xx = b5;
            r.output = QDir(m_tmp.path()).filePath(QStringLiteral("standin/vcancel-update"));
            const auto [checked, finished] = cancelWhileChecking(r, QByteArrayLiteral("remastered"));
            QVERIFY2(checked, "the update's image was never checked");
            QVERIFY2(finished.ok(), qPrintable(errorOf(finished).toLogString()));
            const QString kept = QDir(r.output).filePath(QStringLiteral("PPSA01234-backport-4xx.pkg"));
            QCOMPARE(finished->outputs, QStringList{kept});
            QCOMPARE(finished->verification, Verification::Skipped);
            QVERIFY(finished->details.value(QStringLiteral("verificationCancelled")).toBool());
            QCOMPARE(finished->details.value(QStringLiteral("version")).toString(), QStringLiteral("01.000.001"));
            QCOMPARE(finished->details.value(QStringLiteral("baseDigest")).toString(), base->digestHex);
            QVERIFY2(warnedAbout(*finished, QDir::toNativeSeparators(kept)), qPrintable(finished->warnings.join(u'|')));
            QVERIFY2(warnedAbout(*finished, QStringLiteral("Cancelled before the 5.xx+ update could be built.")),
                     qPrintable(finished->warnings.join(u'|')));
            QCOMPARE(packagesIn(r.output), QStringList{QStringLiteral("PPSA01234-backport-4xx.pkg")});
            QCOMPARE(workFoldersIn(r.output), QStringList());
            const auto delta = inspectPackage(kept, CancellationToken());
            QVERIFY(delta.ok());
            QCOMPARE(delta->kind, PackageKind::Ps5Delta);
            QVERIFY(readAll(kept).contains(base->digest));
        }
        {
            // The last update of a dual backport: the verified base and the
            // verified first update are outputs as well.
            BackportUpdateRequest r = request;
            r.output = QDir(m_tmp.path()).filePath(QStringLiteral("standin/vcancel-dual"));
            const auto [checked, finished] = cancelWhileChecking(r, QByteArrayLiteral("remastered"), QByteArrayLiteral("2"));
            QVERIFY2(checked, "the second update's image was never checked");
            QVERIFY2(finished.ok(), qPrintable(errorOf(finished).toLogString()));
            const QString keptBase = QDir(r.output).filePath(kStem + QStringLiteral(".pkg"));
            const QString verified = QDir(r.output).filePath(QStringLiteral("PPSA01234-backport-4xx.pkg"));
            const QString kept = QDir(r.output).filePath(QStringLiteral("PPSA01234-backport-5xxplus.pkg"));
            QCOMPARE(finished->outputs, (QStringList{keptBase, verified, kept}));
            QCOMPARE(finished->verification, Verification::Skipped);
            QVERIFY(finished->details.value(QStringLiteral("verificationCancelled")).toBool());
            QVERIFY2(warnedAbout(*finished, QDir::toNativeSeparators(kept)), qPrintable(finished->warnings.join(u'|')));
            QVERIFY(!warnedAbout(*finished, QStringLiteral("Cancelled before")));
            QVERIFY2(finished->summary.contains(QStringLiteral("PPSA01234-backport-4xx.pkg, PPSA01234-backport-5xxplus.pkg")),
                     qPrintable(finished->summary));
            QCOMPARE(packagesIn(r.output), (QStringList{QFileInfo(verified).fileName(), QFileInfo(kept).fileName(),
                                                        QFileInfo(keptBase).fileName()}));
            QCOMPARE(workFoldersIn(r.output), QStringList());
            for (const QString& update : {verified, kept})
                QVERIFY2(QFileInfo(update + QStringLiteral(".naps_metric.json")).isFile(), qPrintable(update));
        }
        QCOMPARE(readAll(basePkg), baseBytes);

#ifdef Q_OS_WIN
        // ---- the verified base cannot be renamed (a scanner holds it) and the job is cancelled meanwhile ----
        // It is copied to its name instead, and the cancel does not cut that copy
        // short: the work folder holds the only copy, and it is removed when the
        // job ends. The cancel stops the job once the base has its name.
        {
            const QString heldOut = QDir(m_tmp.path()).filePath(QStringLiteral("standin/held"));
            BackportUpdateRequest held = request;
            held.output = heldOut;
            held.backport5xx.clear();
            CancellationSource cancel;
            HANDLE scanner = INVALID_HANDLE_VALUE;
            QString heldPath;
            QByteArray heldBytes;
            std::mutex sinkMutex;
            // Sinks are called as the line is logged: the base is held as soon as
            // the build has given it its name in the work folder, and the job is
            // cancelled when the rename to the output folder is refused.
            const auto sink = std::make_shared<CallbackSink>([&](const LogRecord& r) {
                std::lock_guard lock(sinkMutex);
                if (scanner == INVALID_HANDLE_VALUE) {
                    for (const QString& work : workFoldersIn(heldOut)) {
                        const QString p = QDir(QDir(heldOut).filePath(work)).filePath(kStem + QStringLiteral(".pkg"));
                        if (!work.startsWith(QStringLiteral(".ppr-sdkbase-")) || !QFileInfo(p).isFile())
                            continue;
                        heldBytes = readAll(p);
                        scanner = CreateFileW(QDir::toNativeSeparators(p).toStdWString().c_str(), GENERIC_READ,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE /* no delete, no rename */, nullptr,
                                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        heldPath = p;
                    }
                }
                if (r.message.startsWith(QStringLiteral("MoveFileEx failed")))
                    cancel.cancel(QStringLiteral("test"));
            });
            Logger::instance().addSink(sink);
            auto cancelled = runBackport(held, values, cancel.token());
            Logger::instance().removeSink(sink);
            if (scanner != INVALID_HANDLE_VALUE)
                CloseHandle(scanner);
            QVERIFY2(!heldPath.isEmpty(), "the base was never seen in its work folder");
            QVERIFY2(scanner != INVALID_HANDLE_VALUE, "the base could not be held");
            QVERIFY2(cancel.token().isCancelled(), "the rename of the base was not refused");
            QVERIFY2(errorOf(cancelled).isCancelled(), qPrintable(errorOf(cancelled).toLogString()));
            const QString finalBase = QDir(heldOut).filePath(kStem + QStringLiteral(".pkg"));
            QVERIFY(!heldBytes.isEmpty());
            QCOMPARE(readAll(finalBase), heldBytes);
            QCOMPARE(packagesIn(heldOut), QStringList{kStem + QStringLiteral(".pkg")});
            QCOMPARE(QDir(heldOut).entryList({QStringLiteral("*.part")}, QDir::Files | QDir::Hidden), QStringList());
            // The work folder could not go while the file was held.
            removeTrackedWorkFolder(QFileInfo(heldPath).absolutePath());
            QCOMPARE(workFoldersIn(heldOut), QStringList());
            QVERIFY(!readAll(index).contains(QDir::toNativeSeparators(heldOut).toUtf8()));
        }
#endif
    }

    // ---- end to end with real tools (skipped without them) -----------------------------
    void endToEnd()
    {
        const QString toolkit = qEnvironmentVariable("FW_BACKPORT_E2E_TOOLKIT");
        const QString gameSrc = qEnvironmentVariable("FW_BACKPORT_E2E_GAME");
        if (toolkit.isEmpty() || gameSrc.isEmpty())
            QSKIP("Set FW_BACKPORT_E2E_TOOLKIT and FW_BACKPORT_E2E_GAME for the real Sony toolkit run.");
        const PubToolchain tc = locatePubTools(toolkit);
        QVERIFY2(tc.ok(), qPrintable(tc.problems.join(u' ')));
        QVERIFY2(checkSdkFixToolchain(tc).ready(), qPrintable(checkSdkFixToolchain(tc).text));

        // A copy of the game with what a package needs (keystone, icon) and two
        // backport folders that replace and add files.
        const QString game = dir(QStringLiteral("e2e/game"));
        QDirIterator it(gameSrc, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString rel = QDir(gameSrc).relativeFilePath(f);
            QDir().mkpath(QFileInfo(QDir(game).filePath(rel)).absolutePath());
            QVERIFY(QFile::copy(f, QDir(game).filePath(rel)));
        }
        if (!QFileInfo::exists(QDir(game).filePath(QStringLiteral("sce_sys/keystone"))))
            put(game, QStringLiteral("sce_sys/keystone"), QByteArray(96, 'K'));
        const QString b4 = dir(QStringLiteral("e2e/backport4"));
        QFile::copy(QDir(game).filePath(QStringLiteral("eboot.bin")), QDir(b4).filePath(QStringLiteral("eboot.bin")));
        put(b4, QStringLiteral("fakelib/backport-marker-4xx.txt"), "4xx backport");
        const QString b5 = dir(QStringLiteral("e2e/backport5"));
        QFile::copy(QDir(game).filePath(QStringLiteral("eboot.bin")), QDir(b5).filePath(QStringLiteral("eboot.bin")));
        put(b5, QStringLiteral("fakelib/backport-marker-5xx.txt"), "5xx+ backport");
        const QString out = dir(QStringLiteral("e2e/out"));

        Env env;
        QVariantMap sv{{keys::kPubToolsPath, toolkit}};
        BackportUpdateRequest r;
        r.gameFolder = game;
        r.backport4xx = b4;
        r.backport5xx = b5;
        r.output = out;
        r.buildBase = true;
        FpkgBackportJob job(r);
        const SettingsValues values = env.values(sv);
        const Status valid = job.validate(values);
        QVERIFY2(valid.ok(), valid.ok() ? "" : qPrintable(valid.error().message));
        ProgressReporter reporter([](const ProgressSnapshot&) {}, 0);
        JobContext ctx;
        ctx.jobId = QStringLiteral("E2E");
        ctx.progress = &reporter;
        ctx.log = Log(job.kind(), ctx.jobId);
        ctx.settings = values;
        ctx.tempDir = dir(QStringLiteral("e2e/jobtemp"));
        auto res = job.run(ctx);
        QVERIFY2(res.ok(), res.ok() ? "" : qPrintable(res.error().message + QStringLiteral(" | ") + res.error().detail));
        qInfo() << "outputs" << res->outputs;
        qInfo() << "summary" << res->summary << res->verificationDetail;
        QCOMPARE(res->outputs.size(), 3);
        const QString titleId = QFileInfo(res->outputs[1]).fileName().left(9);
        QCOMPARE(QFileInfo(res->outputs[1]).fileName(), QStringLiteral("%1-backport-4xx.pkg").arg(titleId));
        QCOMPARE(QFileInfo(res->outputs[2]).fileName(), QStringLiteral("%1-backport-5xxplus.pkg").arg(titleId));
        CancellationSource cs;
        const auto baseId = inspectPackage(res->outputs[0], cs.token());
        QVERIFY(baseId.ok());
        for (int i = 1; i <= 2; ++i) {
            const auto d = inspectPackage(res->outputs[i], cs.token());
            QVERIFY(d.ok());
            QCOMPARE(d->kind, PackageKind::Ps5Delta);
            QVERIFY(countOccurrences(res->outputs[i], baseId->digest, cs.token()).value() >= 1);
        }
        // Nothing else left in the output folder but the logs, metrics and packages.
        for (const QFileInfo& fi : QDir(out).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
            QVERIFY2(!fi.fileName().startsWith(QStringLiteral(".ppr-backport-")), qPrintable(fi.fileName()));

        // A second run against the existing base: the existing updates are kept, new ones get -2.
        BackportUpdateRequest again;
        again.basePackage = res->outputs[0];
        again.backport4xx = b4;
        again.output = out;
        FpkgBackportJob job2(again);
        ProgressReporter reporter2([](const ProgressSnapshot&) {}, 0);
        ctx.progress = &reporter2;
        ctx.tempDir = dir(QStringLiteral("e2e/jobtemp2"));
        auto res2 = job2.run(ctx);
        QVERIFY2(res2.ok(), res2.ok() ? "" : qPrintable(res2.error().message));
        QCOMPARE(QFileInfo(res2->outputs.value(0)).fileName(), QStringLiteral("%1-backport-4xx-2.pkg").arg(titleId));
    }
};

QTEST_GUILESS_MAIN(TstBackportUpdate)
#include "tst_backport_update.moc"
