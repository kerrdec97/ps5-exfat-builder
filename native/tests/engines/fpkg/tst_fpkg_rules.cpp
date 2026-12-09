// FPKG engine: naming, param.json, size class, scanner and dump rules, PlayGo
// layouts and tables, GP5 bytes (goldens written by Python's ElementTree, see
// tests/data/fpkg/make_goldens.py), tool output parsing, header check,
// conflict policy, input repairs, settings, toolchain lookup, source stagers.

#include "FpkgTestUtil.h"

#include "core/FsLinks.h"
#include "core/Tr.h"
#include "engines/fpkg/AsciiAliases.h"
#include "engines/fpkg/ContentNaming.h"
#include "engines/fpkg/DlcInclude.h"
#include "engines/fpkg/DumpRules.h"
#include "engines/fpkg/FpkgBuilder.h"
#include "engines/fpkg/Gp5.h"
#include "engines/fpkg/InputRepair.h"
#include "engines/fpkg/PackageHeader.h"
#include "engines/fpkg/ParamJson.h"
#include "engines/fpkg/PlayGo.h"
#include "engines/fpkg/PubCmd.h"
#include "engines/fpkg/SourceScanner.h"
#include "engines/fpkg/SourceStager.h"
#include "engines/fpkg/Toolchain.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

using namespace fw;
using namespace fw::fpkg;
using namespace fpkgtest;

namespace {

json::Value parsed(const char* text)
{
    auto r = json::parse(QByteArray(text));
    return r.ok() ? r.value() : json::Value();
}

QByteArray fakePackage(bool fih, bool marker, int mode = 13, char signedByte = 0, quint64 sb = 0x1000, int size = 0x2000)
{
    QByteArray d(size, '\0');
    if (fih) {
        d.replace(0, 4, QByteArray("\x7F" "FIH", 4));
        d[5] = signedByte;
        putLe64(d, 0x20, sb);
        if (sb + 0x380 <= quint64(size)) {
            putLe16(d, int(sb) + 0x1C, quint16(mode));
            if (marker)
                d.replace(int(sb) + 0x370, 16, "PPRPLAIN-NOAUTH!");
        }
    }
    return d;
}

QByteArray makeUcp(const QList<QPair<QByteArray, QByteArray>>& entries)
{
    const int header = 0x60, rec = 0x40;
    qint64 cursor = header + qint64(entries.size()) * rec;
    std::vector<qint64> offsets;
    for (const auto& e : entries) {
        offsets.push_back(cursor);
        cursor = ((cursor + e.second.size()) / 16 + 1) * 16;
    }
    const qint64 total = entries.isEmpty() ? header : cursor;
    QByteArray d(int(total), '\0');
    qToBigEndian<quint32>(0xB228C60A, d.data());
    qToBigEndian<quint32>(1, d.data() + 4);
    qToBigEndian<quint64>(quint64(total), d.data() + 8);
    qToBigEndian<quint32>(quint32(entries.size()), d.data() + 0x10);
    qToBigEndian<quint32>(0x40, d.data() + 0x14);
    for (int i = 0; i < entries.size(); ++i) {
        const int r = header + i * rec;
        d.replace(r, entries[i].first.size(), entries[i].first);
        qToBigEndian<quint64>(quint64(offsets[size_t(i)]), d.data() + r + 32);
        qToBigEndian<quint64>(quint64(entries[i].second.size()), d.data() + r + 40);
        d.replace(int(offsets[size_t(i)]), entries[i].second.size(), entries[i].second);
    }
    const QByteArray digest = QCryptographicHash::hash(d, QCryptographicHash::Sha1);
    d.replace(0x1C, 20, digest);
    return d;
}

class FakeStager : public SourceStager {
public:
    QString displayName() const override { return QStringLiteral("test image"); }
    QStringList extensions() const override { return {QStringLiteral("exfat")}; }
    Status stage(const QString&, const QString&, const CancellationToken&, ProgressReporter*) override { return success(); }
};

} // namespace

namespace {

QByteArray sceVersionRecord(const QByteArray& name, quint64 version)
{
    QByteArray r(4, '\0');
    qToLittleEndian<quint16>(quint16(name.size() + 17), r.data() + 2);
    r += char(8);
    r += name;
    QByteArray v(8, '\0');
    qToBigEndian<quint64>(version, v.data());
    return r + v + v;
}

// A SELF whose header names 0x40 as its size; the trailer starts `early` bytes before that.
QByteArray makeSelf(const QByteArray& magic, int early, const QByteArray& trailer)
{
    QByteArray d(0x20, '\0');
    d.replace(0, 4, magic);
    qToLittleEndian<quint64>(0x40, d.data() + 0x10);
    d += QByteArray(0x20 - early, 'E');
    return d + trailer;
}

QByteArray makeNpbind(const QList<QByteArray>& ids)
{
    QByteArray d(0x214, '\0');
    qToBigEndian<quint32>(0xD294A018u, d.data());
    qToBigEndian<quint32>(1, d.data() + 4);
    qToBigEndian<quint32>(0x214, d.data() + 0x0C);
    qToBigEndian<quint32>(0x40, d.data() + 0x14);
    qToBigEndian<quint32>(quint32(ids.size()), d.data() + 0x1C);
    for (int i = 0; i < ids.size(); ++i) {
        const int at = 0x80 + i * 0x40;
        qToBigEndian<quint16>(0x10, d.data() + at);
        qToBigEndian<quint16>(quint16(ids[i].size()), d.data() + at + 2);
        d.replace(at + 4, ids[i].size(), ids[i]);
    }
    d.replace(0x200, 20, QCryptographicHash::hash(d.left(0x200), QCryptographicHash::Sha1));
    return d;
}

} // namespace

class TstFpkgRules : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;

    QString dir(const QString& name)
    {
        const QString p = m_root.filePath(name);
        QDir(p).removeRecursively();
        QDir().mkpath(p);
        return p;
    }

    // Golden plan: real paths mapped to C:\dump and C:\out.
    QByteArray goldenProject(const QString& dump, const QString& out, const QVariantMap& settings, BuildPlan* planOut = nullptr)
    {
        Env env;
        const FpkgSettings s = FpkgSettings::from(env.values(settings));
        PlanOptions po;
        po.roots = {dump};
        po.outputDir = out;
        auto plan = planBuild(po, s, CancellationToken());
        if (!plan.ok()) {
            qWarning() << plan.error().toLogString();
            return {};
        }
        const auto toTool = [&](const QString& real) {
            const QString r = QDir::cleanPath(real);
            QString mapped = r;
            if (r.startsWith(dump + u'/'))
                mapped = QStringLiteral("C:/dump/") + r.mid(dump.size() + 1);
            else if (r.startsWith(out + u'/'))
                mapped = QStringLiteral("C:/out/") + r.mid(out.size() + 1);
            return mapped.replace(u'/', u'\\');
        };
        const QByteArray bytes = writeGp5(projectFromPlan(plan.value(), s, toTool));
        if (planOut)
            *planOut = plan.value();
        return bytes;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        QVERIFY(confineEngineTo(m_root.path()));
    }

    // ---- naming --------------------------------------------------------------------
    void contentVersionAndNames()
    {
        QVERIFY(!ContentVersion::parse(QStringLiteral("1.00")));
        QVERIFY(!ContentVersion::parse(QStringLiteral("01.00.000")));
        const auto v = ContentVersion::parse(QStringLiteral("01.512.000"));
        QVERIFY(v);
        QCOMPARE(v->text(), QStringLiteral("01.512.000"));
        QCOMPARE(v->packageComponent(), QStringLiteral("01512"));
        QCOMPARE(ContentVersion::parse(QStringLiteral("01.000.000"))->packageComponent(), QStringLiteral("0100"));
        QCOMPARE(ContentVersion::parse(QStringLiteral("01.020.000"))->packageComponent(), QStringLiteral("0120"));
        QCOMPARE(ContentVersion::parse(QStringLiteral("01.000.000"))->next().text(), QStringLiteral("01.001.000"));
        QCOMPARE(ContentVersion::parse(QStringLiteral("01.999.005"))->next().text(), QStringLiteral("02.000.000"));
        // At the top the suggestion never goes below its input.
        QCOMPARE(ContentVersion::parse(QStringLiteral("99.999.005"))->next().text(), QStringLiteral("99.999.999"));
        QVERIFY(isValidContentId(kCid));
        QVERIFY(!isValidContentId(kCid + u'\n'));
        QCOMPARE(ContentVersion::parse(QStringLiteral("01.002.000"))->compare(*ContentVersion::parse(QStringLiteral("01.001.999"))), 1);
        QCOMPARE(ContentVersion::parse(QStringLiteral("01.001.000"))->compare(*ContentVersion::parse(QStringLiteral("01.001.000"))), 0);

        const QString stem = packageStem(kCid, *ContentVersion::parse(QStringLiteral("01.020.000")));
        QCOMPARE(stem, kCid + QStringLiteral("-A0120-V0120"));
        QCOMPARE(fullPackageName(stem), stem + QStringLiteral(".pkg"));
        QCOMPARE(updatePackageName(stem), QStringLiteral("UPDATE_") + stem + QStringLiteral(".pkg"));
        QCOMPARE(companionName(stem), stem + QStringLiteral(".remastered.pkg"));
        QCOMPARE(numberedName(QStringLiteral("a.pkg"), 1), QStringLiteral("a (1).pkg"));
        QCOMPARE(numberedName(QStringLiteral("a.remastered.pkg"), 2), QStringLiteral("a (2).remastered.pkg"));

        QVERIFY(isValidContentId(kCid));
        QVERIFY(isValidContentId(QStringLiteral("UP0000-PPSA01234_01-ABCDEFGHIJKLMNOP")));
        QVERIFY(!hasStandardContentIdSuffix(QStringLiteral("UP0000-PPSA01234_01-ABCDEFGHIJKLMNOP")));
        QVERIFY(!isValidContentId(QStringLiteral("PPSA01234")));
        QVERIFY(!isValidContentId(QStringLiteral("up0000-PPSA01234_00-ABCDEFGHIJKLMNOP")));
        QCOMPARE(titleIdOf(kCid), QStringLiteral("PPSA01234"));
    }

    // ---- param.json -----------------------------------------------------------------
    void paramPatch()
    {
        ParamPatchOptions o;
        // DRM: missing, non-string, "free" -> "standard"; "standard" untouched.
        for (const char* text : {"{}", "{\"applicationDrmType\":5}", "{\"applicationDrmType\":\"free\"}"}) {
            json::Value p = parsed(text);
            QVERIFY(!applyParamPatch(p, o).isEmpty());
            QCOMPARE(p.value(QStringLiteral("applicationDrmType")).toString(), QStringLiteral("standard"));
        }
        {
            json::Value p = parsed("{\"applicationDrmType\":\"standard\",\"versionFileUri\":\"\",\"attribute3\":0}");
            o.clearAttribute3 = true;
            QVERIFY(applyParamPatch(p, o).isEmpty());
        }
        {
            json::Value p = parsed("{\"versionFileUri\":\"http://x\",\"attribute3\":8388736}");
            ParamPatchOptions off;
            off.clearVersionFileUri = false;
            applyParamPatch(p, off);
            QCOMPARE(p.value(QStringLiteral("versionFileUri")).toString(), QStringLiteral("http://x"));
            QCOMPARE(p.value(QStringLiteral("attribute3")).toInt(), qint64(8388736));
            ParamPatchOptions on;
            on.clearAttribute3 = true;
            applyParamPatch(p, on);
            QCOMPARE(p.value(QStringLiteral("versionFileUri")).toString(), QString());
            QCOMPARE(p.value(QStringLiteral("attribute3")).toInt(), qint64(0));
        }
        {
            json::Value p = parsed("{\"versionFileUri\":7}");
            applyParamPatch(p, o);
            QCOMPARE(p.value(QStringLiteral("versionFileUri")).numberText(), QStringLiteral("7")); // non-string kept
        }
        // Firmware lowering only when higher than the SDK's firmware.
        {
            json::Value p = parsed("{\"sdkVersion\":\"0x0114000000080001\",\"requiredSystemSoftwareVersion\":\"0x0200000000000000\"}");
            applyParamPatch(p, o);
            QCOMPARE(p.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0114000000000000"));
            json::Value q = parsed("{\"sdkVersion\":\"0x0114000000080001\",\"requiredSystemSoftwareVersion\":\"0x0100000000000000\"}");
            applyParamPatch(q, o);
            QCOMPARE(q.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0100000000000000"));
            json::Value z = parsed("{\"sdkVersion\":\"0x0000000000080001\",\"requiredSystemSoftwareVersion\":\"0x0200000000000000\"}");
            applyParamPatch(z, o);
            QCOMPARE(z.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0200000000000000"));
        }
        // Version and title only when they differ; title goes to the default language.
        {
            json::Value p = parsed("{\"contentVersion\":\"01.000.000\",\"localizedParameters\":{\"defaultLanguage\":\"fr-FR\",\"fr-FR\":{\"titleName\":\"A\"}}}");
            ParamPatchOptions t;
            t.contentVersion = QStringLiteral("01.000.000");
            t.title = QStringLiteral("A");
            const QStringList none = applyParamPatch(p, t);
            QCOMPARE(none.size(), 1); // DRM only
            t.contentVersion = QStringLiteral("01.001.000");
            t.title = QStringLiteral("B");
            applyParamPatch(p, t);
            QCOMPARE(p.value(QStringLiteral("contentVersion")).toString(), QStringLiteral("01.001.000"));
            QCOMPARE(p.path(QStringLiteral("localizedParameters.fr-FR.titleName")).toString(), QStringLiteral("B"));
            json::Value bare = parsed("{}");
            applyParamPatch(bare, t);
            QCOMPARE(bare.path(QStringLiteral("localizedParameters.en-US.titleName")).toString(), QStringLiteral("B"));
        }
        // Serialisation: Python indent=2 + "\n", CRLF, raw UTF-8.
        QCOMPARE(serializeParamJson(parsed("{\"a\":[1,{\"b\":\"\\u00e9\"}],\"c\":{}}")),
                 QByteArray("{\r\n  \"a\": [\r\n    1,\r\n    {\r\n      \"b\": \"\xC3\xA9\"\r\n    }\r\n  ],\r\n  \"c\": {}\r\n}\r\n"));
    }

    void sizeClassThresholds()
    {
        QCOMPARE(chooseSizeClass(kSizeClass0Max, 0).attributePub, 0);
        QCOMPARE(chooseSizeClass(kSizeClass0Max + 1, 0).attributePub, 1);
        QCOMPARE(chooseSizeClass(kSizeClass1Max, 0).attributePub, 1);
        QCOMPARE(chooseSizeClass(kSizeClass1Max + 1, 0).attributePub, 2);
        QCOMPARE(chooseSizeClass(kSizeClass2Max + 1, 0).attributePub, 2);
        // Mount level transitions.
        QCOMPARE(chooseSizeClass(kMountLevel2Max, 2).mountLevel, 2);
        QCOMPARE(chooseSizeClass(kMountLevel2Max, 2).attributePub, 0);
        QCOMPARE(chooseSizeClass(kMountLevel2Max + 1, 2).mountLevel, 1);
        QCOMPARE(chooseSizeClass(kSizeClass1Max, 2).mountLevel, 1);
        QCOMPARE(chooseSizeClass(kSizeClass1Max, 1).attributePub, 1);
        QCOMPARE(chooseSizeClass(kSizeClass1Max + 1, 1).mountLevel, 0);
        QCOMPARE(chooseSizeClass(kSizeClass1Max + 1, 2).mountLevel, 0);
        QCOMPARE(chooseSizeClass(kSizeClass0Max + 1, 1).mountLevel, 1);
        // Estimate formula.
        QCOMPARE(estimatePackageBytes(0, 0), 512LL * 1024 * 1024);
        QCOMPARE(estimatePackageBytes(100LL * 1000 * 1000 * 1000, 10), 101LL * 1000 * 1000 * 1000 + 40960);
        QCOMPARE(estimatePackageBytes(101, 0), 101 + 512LL * 1024 * 1024);
    }

    void sizeClassParamRules()
    {
        {
            json::Value p = parsed("{}");
            QCOMPARE(errorOf(applyPackageSizeClass(p, 1, 1)).code, ErrorCode::CorruptData); // category missing
        }
        {
            json::Value p = parsed("{\"applicationCategoryType\":1}");
            auto d = applyPackageSizeClass(p, 1, 1);
            QVERIFY(d.ok());
            QVERIFY(!d->applied);
            QVERIFY(!d->warnings.isEmpty());
            QVERIFY(!p.contains(QStringLiteral("attributePub")));
        }
        for (const char* bad : {"{\"applicationCategoryType\":0,\"kernel\":{\"addcontMountLevel\":1.0}}",
                                "{\"applicationCategoryType\":0,\"kernel\":{\"addcontMountLevel\":true}}",
                                "{\"applicationCategoryType\":0,\"kernel\":{\"addcontMountLevel\":\"1\"}}",
                                "{\"applicationCategoryType\":0,\"kernel\":{\"addcontMountLevel\":3}}",
                                "{\"applicationCategoryType\":0,\"kernel\":[]}",
                                "{\"applicationCategoryType\":0.5}"}) {
            json::Value p = parsed(bad);
            QVERIFY2(!applyPackageSizeClass(p, 1, 1).ok(), bad);
        }
        {
            json::Value p = parsed("{\"applicationCategoryType\":0,\"kernel\":{\"addcontMountLevel\":2,\"appSizeInGib\":3}}");
            auto d = applyPackageSizeClass(p, 170LL * 1000 * 1000 * 1000, 100);
            QVERIFY(d.ok());
            QCOMPARE(d->attributePub, 1);
            QCOMPARE(p.value(QStringLiteral("attributePub")).toInt(), qint64(1));
            QCOMPARE(p.path(QStringLiteral("kernel.addcontMountLevel")).toInt(), qint64(1));
            QVERIFY(!p.value(QStringLiteral("kernel")).contains(QStringLiteral("appSizeInGib")));
            QVERIFY(!d->warnings.isEmpty());
        }
        {
            json::Value p = parsed("{\"applicationCategoryType\":0}");
            QCOMPARE(errorOf(applyPackageSizeClass(p, 200LL * 1000 * 1000 * 1000, kLv2MaxFiles + 1)).code, ErrorCode::Unsupported);
            json::Value q = parsed("{\"applicationCategoryType\":0}");
            auto big = applyPackageSizeClass(q, 300LL * 1000 * 1000 * 1000, 10);
            QVERIFY(big.ok()); // above the largest class: a warning, img_create decides
            QCOMPARE(big->attributePub, 2);
            QVERIFY(!big->warnings.isEmpty());
        }
    }

    // ---- img_verify on a package built from a dump -----------------------------------------
    void imgVerifyErrorsAreSorted()
    {
        // The lines of two real 5.0.1 logs (a folder source and an image source).
        const QStringList onlyUsual = {
            QStringLiteral("Format of the SELF file is not valid. (libc.prx, sceversion format)"),
            QStringLiteral("Format of the SELF file is not valid. (libc.prx)"),
            QStringLiteral("Format of the SELF file is not valid. (eboot.bin, sceversion format)"),
            QStringLiteral("SDK version must be 6.00.00.00-00.00.00.0.0."),
            QStringLiteral("Required System Software version < Required SDK version."),
            QStringLiteral("Number of Error(s) : 46"),
            QStringLiteral("Result : ERROR"),
            QStringLiteral("2026-11-10 09:50:35 Verify Process finished with error(s)."),
        };
        const ImgVerifyFindings a = sortImgVerifyErrors(onlyUsual);
        QVERIFY(a.problems.isEmpty());
        QCOMPARE(a.expected, 5);

        const QStringList withProblems = {
            QStringLiteral("The following file is mandatory, but not found. (pic1.png)"),
            QStringLiteral("The following file is mandatory, but not found. (pic2.png)"),
            QStringLiteral("Format of the SELF file is not valid. (libc.prx, invalid header)"),
            QStringLiteral("Format of the SELF file is not valid. (libSceAppContent.sprx, SDK version is not consistent (expected:1.00.00.00-00.00.00.0.0, actual:2.00.00.00-00.00.00.0.0))"),
            QStringLiteral("The file/directory must not exist. (eboot.bin.auth_info)"),
            QStringLiteral("SDK version must be 1.00.00.00-00.00.00.0.0."),
            QStringLiteral("Number of Error(s) : 14"),
        };
        const ImgVerifyFindings b = sortImgVerifyErrors(withProblems);
        QCOMPARE(b.problems, (QStringList{QStringLiteral("The following file is mandatory, but not found. (pic1.png)"),
                                          QStringLiteral("The following file is mandatory, but not found. (pic2.png)"),
                                          QStringLiteral("The file/directory must not exist. (eboot.bin.auth_info)")}));
        QCOMPARE(b.expected, 3);
        QVERIFY(sortImgVerifyErrors({}).problems.isEmpty());

        // A package that carries a real SDK version (fix15): the SDK version
        // messages are problems, the fake-signed executables stay usual.
        const ImgVerifyFindings c = sortImgVerifyErrors(onlyUsual, false);
        QCOMPARE(c.problems, (QStringList{QStringLiteral("SDK version must be 6.00.00.00-00.00.00.0.0."),
                                          QStringLiteral("Required System Software version < Required SDK version.")}));
        QCOMPARE(c.expected, 3);
    }

    // A backported dump keeps its VRR flag and requires firmware 1.00:
    // img_verify then reports a rule for store submissions. It is no problem
    // with the package, with or without a real SDK version in it (the lines
    // of a 5.3.1 log, 8 December 2026).
    void imgVerifyVrrFirmwareRuleIsNoProblem()
    {
        const QStringList lines = {
            QStringLiteral("Format of the SELF file is not valid. (eboot.bin, library version (lower/upper limit) is not consistent)"),
            QStringLiteral("Format of the SELF file is not valid. (libSceAgc.sprx, sceversion format)"),
            QStringLiteral("Format of the SELF file is not valid. (libSceAppContent.sprx, SDK version is not consistent (expected:4.00.00.00-00.00.00.0.0, actual:2.00.00.00-00.00.00.0.0))"),
            QStringLiteral("Required System Software version < 05.00 (VRR flag requirement)."),
            QStringLiteral("Number of Error(s) : 65"),
            QStringLiteral("Number of Warning(s) : 5"),
            QStringLiteral("Result : ERROR"),
            QStringLiteral("2026-12-08 18:44:27 Verify Process finished with error(s)."),
        };
        for (const bool sdkFieldsExpected : {false, true}) {
            const ImgVerifyFindings f = sortImgVerifyErrors(lines, sdkFieldsExpected);
            QVERIFY2(f.problems.isEmpty(), qPrintable(f.problems.join(QLatin1Char('|'))));
            QCOMPARE(f.expected, 3);
            QCOMPARE(f.vrrFirmwareRule, 1);
        }
        // The other message about the required firmware is not touched by this.
        const ImgVerifyFindings other = sortImgVerifyErrors({QStringLiteral("Required System Software version < Required SDK version.")}, false);
        QCOMPARE(other.problems.size(), 1);
        QCOMPARE(other.vrrFirmwareRule, 0);
        // A real problem beside the rule is still reported.
        QStringList more = lines;
        more << QStringLiteral("The following file is mandatory, but not found. (pic1.png)");
        const ImgVerifyFindings both = sortImgVerifyErrors(more, false);
        QCOMPARE(both.problems, QStringList{QStringLiteral("The following file is mandatory, but not found. (pic1.png)")});
        QCOMPARE(both.vrrFirmwareRule, 1);
    }

    // ---- dump rules and scanner -----------------------------------------------------------
    void exclusionRules()
    {
        const QStringList root;
        const QStringList sceSys{QStringLiteral("sce_sys")};
        QVERIFY(!baseExclusionReason(sceSys, QStringLiteral("keystone"), false).size());
        QVERIFY(baseExclusionReason(sceSys, QStringLiteral("PARAM.SFO"), false).size());
        QVERIFY(baseExclusionReason(sceSys, QStringLiteral("playgo-chunk.dat"), false).size());
        QVERIFY(baseExclusionReason(sceSys, QStringLiteral("about"), true).size());
        QVERIFY(baseExclusionReason({QStringLiteral("sce_sys"), QStringLiteral("trophy2")}, QStringLiteral("x.dds"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("SCE_SYS"), QStringLiteral("a"), QStringLiteral("b")}, QStringLiteral("x.auth_info"), false).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("x.dds"), false).size());
        // Dumper leftovers next to executables, wherever they are (img_verify: "must not exist").
        QVERIFY(baseExclusionReason(root, QStringLiteral("eboot.bin.auth_info"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("sce_module")}, QStringLiteral("libc.prx.AUTH_INFO"), false).size());
        QVERIFY(!baseExclusionReason(root, QStringLiteral("eboot.bin"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("a.GP5"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("x.playgo-scenario.json"), false).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral("sce_suppl"), true).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral(".gp5-assets"), true).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("sce_sc"), true).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral("ampr_emu.index"), false).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral("game.ffpkg"), false).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("game.pkg"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("fakelib")}, QStringLiteral("libScePlayGo.sprx"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("Thumbs.db"), false).size());
        QVERIFY(baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("__MACOSX"), true).size());
        QVERIFY(isJunkFileName(QStringLiteral("._x")));
        QVERIFY(isJunkFileName(QStringLiteral("ehthumbs_vista.db")));
        QVERIFY(isJunkFileName(QStringLiteral("link.URL")));
        QVERIFY(!isJunkFileName(QStringLiteral("thumbs.dbx")));

        LeftoverOptions on;
        LeftoverOptions off{true, false, false};
        LeftoverContext none;
        QVERIFY(leftoverReason(root, QStringLiteral("_DUBLEX_"), true, on, none).size());
        QVERIFY(leftoverReason(root, QStringLiteral("_Dublex_"), true, on, none).size()); // any case, like every other rule
        QVERIFY(!leftoverReason(root, QStringLiteral("_DUBLEX_2"), true, on, none).size());
        QVERIFY(!leftoverReason(root, QStringLiteral("_DUBLEX_"), true, off, none).size());
        LeftoverContext onlySaved;
        onlySaved.childNames = {QStringLiteral("Saved")};
        QVERIFY(leftoverReason(root, QStringLiteral("Engine"), true, on, onlySaved).size());
        LeftoverContext more;
        more.childNames = {QStringLiteral("Saved"), QStringLiteral("Binaries")};
        QVERIFY(!leftoverReason(root, QStringLiteral("Engine"), true, on, more).size());
        QVERIFY(leftoverReason({QStringLiteral("Engine")}, QStringLiteral("Saved"), true, on, none).size());
        LeftoverContext paks;
        paks.rootFolderHasContentPaks = true;
        QVERIFY(leftoverReason({QStringLiteral("MyGame")}, QStringLiteral("Saved"), true, on, paks).size());
        QVERIFY(!leftoverReason({QStringLiteral("MyGame")}, QStringLiteral("Saved"), true, on, none).size());
        QVERIFY(leftoverReason({QStringLiteral("fakelib")}, QStringLiteral("ampr_emu.index"), false, on, none).size());
        QVERIFY(!leftoverReason({QStringLiteral("fakelib")}, QStringLiteral("ampr_emu.index"), false, off, none).size());
        // The option decides only fakelib/ampr_emu.index: the root index and
        // fakelib/libSceAmpr.sprx are base exclusions, whatever it says.
        QVERIFY(baseExclusionReason({QStringLiteral("fakelib")}, QStringLiteral("libSceAmpr.sprx"), false).size());
        QVERIFY(!leftoverReason(root, QStringLiteral("ampr_emu.index"), false, on, none).size());
        LeftoverOptions noDlc{false, true, true};
        QVERIFY(leftoverReason(root, QStringLiteral("dlc_emu.ini"), false, noDlc, none).size());
        QVERIFY(leftoverReason({QStringLiteral("fakelib2")}, QStringLiteral("libSceAppContent.prx"), false, noDlc, none).size());
        QVERIFY(!leftoverReason(root, QStringLiteral("dlc_emu.ini"), false, on, none).size());

        QVERIFY(pathRuleProblem(QStringLiteral("Data/ok_name-1.pak")).isEmpty());
        QVERIFY(pathRuleProblem(QStringLiteral("Data/space ")).isEmpty()); // only a trailing dot is refused
        QVERIFY(!pathRuleProblem(QStringLiteral("Data/trail.")).isEmpty());
        QVERIFY(!pathRuleProblem(QStringLiteral("Data/50%.pak")).isEmpty());
        QVERIFY(!pathRuleProblem(QStringLiteral("Data/a;b")).isEmpty());
        QVERIFY(!pathRuleProblem(QStringLiteral("D\u00e4ta/x.pak")).isEmpty());
        QVERIFY(!pathRuleProblem(QStringLiteral("Data//x")).isEmpty());
        QVERIFY(!pathRuleProblem(QStringLiteral("Data/\tx")).isEmpty());
    }

    void scannerOrderAndEmptyFolders()
    {
        const QString d = dir(QStringLiteral("scan"));
        for (const char* n : {"b.bin", "_x.bin", "A.bin", "1.bin", "Zeta/z.bin", "alpha/a.bin"})
            put(d, QString::fromLatin1(n), "x");
        put(d, QStringLiteral("sce_sys/keystone"), QByteArray(96, 'K'));
        QDir().mkpath(QDir(d).filePath(QStringLiteral("sce_sys/trophy2")));       // never an empty dir
        QDir().mkpath(QDir(d).filePath(QStringLiteral("Empty/Inner")));
        put(d, QStringLiteral("JunkOnly/Thumbs.db"), "x");
        put(d, QStringLiteral("Emptied/x.gp4"), "x");
        put(d, QStringLiteral("Bad/50%.bin"), "x");
        auto r = scanSource({d}, {}, CancellationToken());
        QVERIFY(r.ok());
        QStringList rels;
        for (const auto& f : r->files)
            rels << f.rel;
        QCOMPARE(rels, (QStringList{QStringLiteral("1.bin"), QStringLiteral("_x.bin"), QStringLiteral("A.bin"),
                                    QStringLiteral("alpha/a.bin"), QStringLiteral("b.bin"), QStringLiteral("Bad/50%.bin"),
                                    QStringLiteral("sce_sys/keystone"), QStringLiteral("Zeta/z.bin")}));
        QCOMPARE(r->emptyDirs, (QStringList{QStringLiteral("Empty/Inner"), QStringLiteral("JunkOnly")}));
        QCOMPARE(int(r->badPaths.size()), 1);
        QCOMPARE(r->badPaths.front().rel, QStringLiteral("Bad/50%.bin"));
        QCOMPARE(r->keystoneSize, qint64(96));
        QVERIFY(r->hasFileUnder(QStringLiteral("zeta")));
        QVERIFY(!r->hasFileUnder(QStringLiteral("Empty")));
        bool emptiedListed = false;
        for (const auto& e : r->excluded)
            if (e.rel == u"Emptied/x.gp4")
                emptiedListed = !e.reason.isEmpty();
        QVERIFY(emptiedListed);
    }

    void scannerOverlayKeepsBaseSpelling()
    {
        const QString upd = dir(QStringLiteral("ovl/upd"));
        const QString base = dir(QStringLiteral("ovl/base"));
        put(upd, QStringLiteral("data/new.pak"), "new");
        put(upd, QStringLiteral("data/SHARED.PAK"), "updated");
        put(base, QStringLiteral("Data/Shared.pak"), "old");
        put(base, QStringLiteral("Data/base.pak"), "base");
        put(base, QStringLiteral("playgo-chunks/001.bin"), "payload of an earlier build");
        auto r = scanSource({upd, base}, {}, CancellationToken());
        QVERIFY(r.ok());
        QCOMPARE(int(r->files.size()), 3);
        QCOMPARE(r->files[0].rel, QStringLiteral("Data/base.pak"));
        QCOMPARE(r->files[0].root, 1);
        QCOMPARE(r->files[1].rel, QStringLiteral("Data/new.pak"));
        QCOMPARE(r->files[2].rel, QStringLiteral("Data/Shared.pak")); // base spelling ...
        QCOMPARE(r->files[2].root, 0);                                // ... update data
        QCOMPARE(readAll(r->files[2].absPath), QByteArray("updated"));
        QCOMPARE(r->filesFromRoot[0], 2);
    }

    void scannerRejectsLinksAndCancels()
    {
        const QString d = dir(QStringLiteral("links"));
        put(d, QStringLiteral("real/a.bin"), "x");
        // (The link is removed when the test leaves: nothing is deleted through it.)
        JunctionGuard link(QDir(d).filePath(QStringLiteral("link")));
        const Status linked = createDirectoryJunction(link.path(), QDir(d).filePath(QStringLiteral("real")));
        if (!linked.ok())
            QSKIP(qPrintable(QStringLiteral("No folder link can be made in the temporary folder (%1).").arg(linked.error().message)));
        auto r = scanSource({d}, {}, CancellationToken());
        QVERIFY(!r.ok());
        QCOMPARE(errorOf(r).code, ErrorCode::Unsupported);
        QVERIFY(errorOf(r).message.contains(QStringLiteral("link")));
        link.release();
        QVERIFY(QFileInfo::exists(QDir(d).filePath(QStringLiteral("real/a.bin"))));

        const QString many = dir(QStringLiteral("many"));
        for (int i = 0; i < 2100; ++i)
            put(many, QStringLiteral("f%1.bin").arg(i), "");
        CancellationSource src;
        src.cancel();
        auto c = scanSource({many}, {}, src.token());
        QVERIFY(!c.ok());
        QVERIFY(errorOf(c).isCancelled());
        // The token is looked at once per `checkpointEvery` entries: every
        // entry here, and never in a tree smaller than the interval.
        ScanOptions o;
        o.checkpointEvery = 1;
        QVERIFY(errorOf(scanSource({many}, o, src.token())).isCancelled());
        o.checkpointEvery = 5000;
        QVERIFY(scanSource({many}, o, src.token()).ok());
    }

    // Package paths are case-insensitive: two entries of one folder whose
    // names differ only in case would merge (folders) or replace each other
    // (files), so the scan refuses them and names both.
    void scannerRejectsCaseTwins()
    {
        const QString probe = dir(QStringLiteral("casetwins-probe"));
        put(probe, QStringLiteral("a"), "x");
        if (QFileInfo::exists(QDir(probe).filePath(QStringLiteral("A"))))
            QSKIP("This file system is not case-sensitive, so such a folder cannot exist on it.");
        const auto expectClash = [](const QString& root, const QString& a, const QString& b) {
            auto r = scanSource({root}, {}, CancellationToken());
            QVERIFY(!r.ok());
            QCOMPARE(errorOf(r).code, ErrorCode::Unsupported);
            const QString msg = r.error().message;
            QVERIFY2(msg.contains(QDir::toNativeSeparators(QDir(root).filePath(a))), qPrintable(msg));
            QVERIFY2(msg.contains(QDir::toNativeSeparators(QDir(root).filePath(b))), qPrintable(msg));
        };

        const QString folders = dir(QStringLiteral("casetwins/folders"));
        put(folders, QStringLiteral("eboot.bin"), "e");
        put(folders, QStringLiteral("Data/a.pak"), "a");
        put(folders, QStringLiteral("data/b.pak"), "b");
        expectClash(folders, QStringLiteral("Data"), QStringLiteral("data"));

        const QString files = dir(QStringLiteral("casetwins/files"));
        put(files, QStringLiteral("eboot.bin"), "e");
        put(files, QStringLiteral("Docs/Readme.TXT"), "1");
        put(files, QStringLiteral("Docs/readme.txt"), "2");
        expectClash(files, QStringLiteral("Docs/Readme.TXT"), QStringLiteral("Docs/readme.txt"));

        const QString mixed = dir(QStringLiteral("casetwins/mixed"));
        put(mixed, QStringLiteral("Movie/a.bin"), "a");
        put(mixed, QStringLiteral("movie"), "a file");
        expectClash(mixed, QStringLiteral("Movie"), QStringLiteral("movie"));

        // Entries the package leaves out anyway (OS metadata) do not clash.
        const QString junk = dir(QStringLiteral("casetwins/junk"));
        put(junk, QStringLiteral("eboot.bin"), "e");
        put(junk, QStringLiteral("Thumbs.db"), "1");
        put(junk, QStringLiteral("thumbs.db"), "2");
        QVERIFY(scanSource({junk}, {}, CancellationToken()).ok());

        // Across roots (an update over its base) the same names are the overlay.
        const QString upd = dir(QStringLiteral("casetwins/upd"));
        const QString base = dir(QStringLiteral("casetwins/base"));
        put(upd, QStringLiteral("data/a.pak"), "new");
        put(base, QStringLiteral("Data/a.pak"), "old");
        auto overlay = scanSource({upd, base}, {}, CancellationToken());
        QVERIFY(overlay.ok());
        QCOMPARE(int(overlay->files.size()), 1);
        QCOMPARE(readAll(overlay->files[0].absPath), QByteArray("new"));
    }

    void dlcEmuIni()
    {
        const DlcEmuIni ini = parseDlcEmuIni(
            "; comment\r\n[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-DLC0000000000001\r\nmount_point=/app0/addcont0\r\n"
            "entitlement_key=00112233445566778899aabbccddeeff\r\n[PSAL]\r\ncontent_id=UP0000-PPSA01234_00-DLC0000000000002\r\n"
            "[PSAC]\r\nlabel=nocid\r\n[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-DLC0000000000001\r\n"
            "[psac]\r\ncontent_id=UP0000-PPSA01234_00-DLC0000000000003\r\nmount_point=/data/x\r\n");
        QCOMPARE(int(ini.entries.size()), 2);
        QCOMPARE(int(ini.allEntries.size()), 4);
        QCOMPARE(ini.entries[0].mountFolder(), QStringLiteral("addcont0"));
        QCOMPARE(ini.entries[0].entitlementKey, QStringLiteral("00112233445566778899aabbccddeeff"));
        QCOMPARE(ini.entries[1].mountFolder(), QString()); // not under /app0
        QCOMPARE(ini.warnings.size(), 1);                  // the duplicate
        QVERIFY(!parseDlcEmuIni(QByteArray(70 * 1024, 'x')).warnings.isEmpty());
        // A header with a trailing comment or an unknown name starts its own
        // entry: its keys never overwrite the entry before it.
        const DlcEmuIni odd = parseDlcEmuIni(
            "[PSAC]\ncontent_id=UP0000-PPSA01234_00-DLC000000000000A\nmount_point=/app0/addcont0\n"
            "[PSAC] ; second\ncontent_id=UP0000-PPSA01234_00-DLC000000000000B\nmount_point=/app0/addcont1\n"
            "[my-dlc]\ncontent_id=UP0000-PPSA01234_00-DLC000000000000C\nmount_point=/app0/addcont2\n");
        QCOMPARE(int(odd.entries.size()), 2);
        QCOMPARE(odd.entries[0].contentId, QStringLiteral("UP0000-PPSA01234_00-DLC000000000000A"));
        QCOMPARE(odd.entries[0].mountFolder(), QStringLiteral("addcont0"));
        QCOMPARE(odd.entries[1].mountFolder(), QStringLiteral("addcont1"));
        QCOMPARE(int(odd.allEntries.size()), 3);
        QCOMPARE(odd.allEntries[2].section, QStringLiteral("MY-DLC"));
        // A mount point never leads out of the game folder.
        DlcEmuEntry escape;
        escape.mountPoint = QStringLiteral("/app0/D:/elsewhere");
        QCOMPARE(escape.mountFolder(), QString());
        escape.mountPoint = QStringLiteral("/app0/../up");
        QCOMPARE(escape.mountFolder(), QString());
        QVERIFY(isAddcontFolderName(QStringLiteral("AddCont12")));
        QVERIFY(!isAddcontFolderName(QStringLiteral("addcont")));
        QVERIFY(bytesImportAmpr(QByteArray("....libSceAmpr.sprx....")));
    }

    // ---- PlayGo -------------------------------------------------------------------------------
    void scenarioFileRules()
    {
        const auto ok = checkScenarioFile(parsed(golden(QStringLiteral("source_scenario.json")).constData()));
        QVERIFY2(ok.valid, qPrintable(ok.problem));
        QCOMPARE(ok.supportedLanguages, (QStringList{QStringLiteral("en-US"), QStringLiteral("fr-FR")}));
        QCOMPARE(int(ok.scenarios.size()), 2);
        QCOMPARE(ok.scenarios[1].title, QStringLiteral("Multiplayer"));

        // Derived language list (not written back): chunk default + scenario keys, canonicalised.
        const auto derived = checkScenarioFile(parsed(
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"EN-us\",\"scenarios\":[{\"id\":0,"
            "\"type\":\"playmode\",\"en-US\":{\"title\":\"T\"},\"ja-jp\":{},\"xx\":{}}]}"));
        QVERIFY2(derived.valid, qPrintable(derived.problem));
        QCOMPARE(derived.supportedLanguages, (QStringList{QStringLiteral("en-US"), QStringLiteral("ja-JP")}));
        QCOMPARE(derived.chunkDefaultLanguage, QStringLiteral("en-US"));

        const char* bad[] = {
            "[]",
            "{\"scenarioCount\":0,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[]}",
            "{\"scenarioCount\":6,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":1,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"xx-XX\",\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":2,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":2,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}},{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"\",\"en-US\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"p\",\"fr-FR\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"chunkDefaultLanguage\":\"de-DE\",\"chunkSupportedLanguages\":[\"en-US\"],\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"chunkSupportedLanguages\":[],\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"chunkSupportedLanguages\":[\"en-US\",\"en-US\"],\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"chunkSupportedLanguages\":[\"en-US\",\"zz\"],\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
            "{\"scenarioCount\":true,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"p\",\"en-US\":{}}]}",
        };
        for (const char* b : bad) {
            const auto r = checkScenarioFile(parsed(b));
            QVERIFY2(!r.valid, b);
            QVERIFY2(!r.problem.isEmpty(), b);
        }
        QCOMPARE(scenarioFileBytes(defaultScenarioObject(QStringLiteral("en-US"))), golden(QStringLiteral("scenario_default_en-US.json")));
    }

    void payloadsAndFillers()
    {
        PlayGoInputs in;
        in.sourceScenario = golden(QStringLiteral("source_scenario.json"));
        QVERIFY(in.sourceScenario && !in.sourceScenario->isEmpty());
        in.files = {{QStringLiteral("eboot.bin"), 10}};
        for (const int n : {1, 2, 100}) {
            in.chunkCount = n;
            auto p = planPlayGo(in);
            QVERIFY(p.ok());
            QCOMPARE(p->layout, PlayGoLayout::Script);
            int languages = 0, fillers = 0;
            for (const auto& pl : p->payloads) {
                if (pl.filler)
                    ++fillers;
                else {
                    ++languages;
                    // Chunk 0 keeps the game data; language i (from 1) goes to chunk min(i, n - 1).
                    QCOMPARE(pl.chunk, std::min(languages, n - 1));
                }
            }
            QCOMPARE(languages, 2);
            QCOMPARE(fillers, std::max(0, n - 3));
            QCOMPARE(p->chunkInfo.chunks.front().attrs.back().second, QStringLiteral("en-US fr-FR")); // chunk 0: every language
            QCOMPARE(p->chunkInfo.scenarios.front().text, n == 1 ? QStringLiteral("0") : QStringLiteral("0-%1").arg(n - 1));
            QCOMPARE(p->fileChunk(QStringLiteral("eboot.bin")), std::optional<int>(0));
        }
        // More languages than chunks: the last chunk holds the rest.
        in.sourceScenario = QByteArray(
            "{\"chunkSupportedLanguages\":[\"en-US\",\"fr-FR\",\"de-DE\"],\"scenarioCount\":1,\"scenarioDefaultId\":0,"
            "\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"playmode\",\"en-US\":{\"title\":\"x\"}}]}");
        in.chunkCount = 2;
        auto p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->chunkInfo.chunks[0].attrs.back().second, QStringLiteral("en-US fr-FR de-DE"));
        QCOMPARE(p->chunkInfo.chunks[1].attrs.back().second, QStringLiteral("en-US fr-FR de-DE"));
        QCOMPARE(p->payloads[2].dst, QStringLiteral("playgo-languages/03-de-DE.bin"));
        QCOMPARE(p->payloads[2].chunk, 1);
        // Name collisions with game files; fillers off.
        in.chunkCount = 5;
        in.files.push_back({QStringLiteral("PLAYGO-CHUNKS/004.bin"), 5});
        p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->payloads.back().dst, QStringLiteral("playgo-chunks/004-2.bin"));
        in.fillEmptyChunks = false;
        p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(int(p->payloads.size()), 3);
        // Invalid scenario file: warning and a default scenario in the param.json language.
        in.sourceScenario = QByteArray("{\"scenarioCount\":9}");
        in.paramDefaultLanguage = QStringLiteral("ja-jp");
        p = planPlayGo(in);
        QVERIFY(!p->warnings.isEmpty());
        QCOMPARE(p->scenarioBytes, scenarioFileBytes(defaultScenarioObject(QStringLiteral("ja-JP"))));
        // Fallback off: minimal layout.
        in.fallback = false;
        p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->layout, PlayGoLayout::Minimal);
        QVERIFY(p->payloads.empty());
        QCOMPARE(p->fileChunk(QStringLiteral("eboot.bin")), std::optional<int>());
        in.chunkCount = 0;
        in.fallback = true;
        QVERIFY(!planPlayGo(in).ok());
    }

    void sourceTableParsing()
    {
        const quint64 header = langBit(QStringLiteral("en-US")) | langBit(QStringLiteral("fr-FR"));
        const QByteArray good = buildPlgx({{header, "A"}, {header, "B"}}, {{1, "S", {1}}}, 0, QStringLiteral("en-US"), header);
        auto t = parsePlayGoChunkDat(good);
        QVERIFY2(t.ok(), t.ok() ? "" : qPrintable(t.error().message));
        QCOMPARE(t->chunkCount, 2);
        QCOMPARE(t->scenarios.front().chunks, (std::vector<int>{1}));
        QCOMPARE(t->chunks[1].label, QStringLiteral("B"));
        QCOMPARE(languagesInMask(header), (QStringList{QStringLiteral("en-US"), QStringLiteral("fr-FR")}));

        QByteArray badMagic = good;
        badMagic[0] = 'x';
        QVERIFY(!parsePlayGoChunkDat(badMagic).ok());
        QByteArray badLen = good;
        putLe32(badLen, 0x10, quint32(good.size() + 1));
        QVERIFY(!parsePlayGoChunkDat(badLen).ok());
        QByteArray badVersion = good;
        putLe16(badVersion, 4, 0x0100);
        QVERIFY(!parsePlayGoChunkDat(badVersion).ok());
        QVERIFY(!parsePlayGoChunkDat(buildPlgx({}, {{1, "S", {}}}, 0, QStringLiteral("en-US"), header)).ok());
        std::vector<PlgxScenario> tooMany(65, PlgxScenario{1, "S", {0}});
        QVERIFY(!parsePlayGoChunkDat(buildPlgx({{header, "A"}}, tooMany, 0, QStringLiteral("en-US"), header)).ok());
        QVERIFY(!parsePlayGoChunkDat(buildPlgx({{header, "A"}}, {{1, "S", {0}}}, 1, QStringLiteral("en-US"), header)).ok());
        QVERIFY(!parsePlayGoChunkDat(buildPlgx({{header, "A"}}, {{1, "S", {0}}}, 0, QStringLiteral("de-DE"), header)).ok());
        QVERIFY(!parsePlayGoChunkDat(buildPlgx({{header, "A"}}, {{1, "S", {3}}}, 0, QStringLiteral("en-US"), header)).ok());
        QVERIFY(parsePlayGoChunkDat(buildPlgx({{0, "A"}}, {{1, "S", {0}}}, 0, QStringLiteral("en-US"), 0)).ok()); // no mask
        QVERIFY(parsePlayGoChunkDat(buildPlgx({{0, "A"}}, {{1, "S", {0}}}, 0, QStringLiteral("en-US"), 0))->trivial());

        // File map: FICM entry i <-> hash i.
        const QByteArray ficm = buildFicm({1, 0, 7});
        const QByteArray flt = buildFlt({ps5FlatPathHash(QStringLiteral("/Data/A.pak")), ps5FlatPathHash(QStringLiteral("/eboot.bin")),
                                         ps5FlatPathHash(QStringLiteral("/x.bin"))});
        const ChunkMap m = parseChunkMap(ficm, flt, 2);
        QCOMPARE(m.chunkOf(QStringLiteral("Data/A.pak")), 1);
        QCOMPARE(m.chunkOf(QStringLiteral("data/a.PAK")), 1); // the hash is over the upper-cased path
        QCOMPARE(m.chunkOf(QStringLiteral("x.bin")), 0);      // chunk 7 does not exist
        QVERIFY(!m.problem.isEmpty());
        const ChunkMap swapped = parseChunkMap(flt, ficm, 2);
        QVERIFY(swapped.misnamed);
        QCOMPARE(swapped.chunkOf(QStringLiteral("Data/A.pak")), 0);
    }

    void flatPathHashMatchesSecondPort()
    {
        const QList<QByteArray> lines = golden(QStringLiteral("flat_path_hash.txt")).split('\n');
        int checked = 0;
        for (const QByteArray& line : lines) {
            if (line.isEmpty())
                continue;
            const QList<QByteArray> parts = line.split('\t');
            QCOMPARE(parts.size(), 2);
            bool ok = false;
            const quint64 expected = parts[1].toULongLong(&ok, 16);
            QVERIFY(ok);
            QCOMPARE(ps5FlatPathHash(QString::fromLatin1(parts[0])), expected);
            ++checked;
        }
        QCOMPARE(checked, 7);
    }

    // ---- GP5 bytes ----------------------------------------------------------------------------------
    void gp5EscapingAndLayout()
    {
        Gp5Project p;
        p.passcode = kDefaultPasscode;
        p.contentId = kCid;
        p.files.push_back({QStringLiteral("a&b<c>\"d\"\r\n\t.bin"), QStringLiteral("C:\\x\\a&b.bin"), 0, true});
        const QByteArray text = writeGp5(p);
        QVERIFY(text.startsWith("<?xml version='1.0' encoding='utf-8'?>\r\n<psproject fmt=\"gp5\">\r\n  <volume>\r\n"));
        QVERIFY(text.contains("dst_path=\"a&amp;b&lt;c&gt;&quot;d&quot;&#13;&#10;&#09;.bin\" src_path=\"C:\\x\\a&amp;b.bin\" chunk=\"0\" pfs_compression=\"disable\" />"));
        QVERIFY(text.endsWith("</psproject>"));
        QVERIFY(!text.startsWith("\xEF\xBB\xBF"));
        QVERIFY(!QByteArray(text).replace("\r\n", "").contains('\n'));
        // Add-on volume: entitlement key, no chunk_info.
        p.volumeType = QStringLiteral("prospero_ac");
        p.entitlementKey = QStringLiteral("00112233445566778899aabbccddeeff");
        const QByteArray ac = writeGp5(p);
        QVERIFY(ac.contains("<package passcode=\"00000000000000000000000000000000\" content_id=\"" + kCid.toLatin1()
                            + "\" entitlement_key=\"00112233445566778899aabbccddeeff\" />"));
        QVERIFY(!ac.contains("chunk_info"));
        // Element text escaping and an empty <files />.
        XmlElement e{QStringLiteral("r"), {}, {}, {{QStringLiteral("t"), {}, QStringLiteral("a<&>\"b"), {}}, {QStringLiteral("files"), {}, {}, {}}}};
        QCOMPARE(writeEtreeDocument(e), QByteArray("<?xml version='1.0' encoding='utf-8'?>\n<r>\n  <t>a&lt;&amp;&gt;\"b</t>\n  <files />\n</r>"));
    }

    void goldenLayoutB()
    {
        const QString dump = dir(QStringLiteral("golden-b/dump"));
        const QString out = dir(QStringLiteral("golden-b/out"));
        QVERIFY(makeGoldenDump(dump));
        BuildPlan plan;
        const QByteArray gp5 = goldenProject(dump, out, {{keys::kPlayGoChunkCount, 3}}, &plan);
        QVERIFY(!gp5.isEmpty());
        QCOMPARE(gp5, golden(QStringLiteral("gp5_layout_b.gp5")));
        QCOMPARE(plan.playgo.scenarioBytes, golden(QStringLiteral("scenario_layout_b.json")));
        QCOMPARE(plan.paramBytes, golden(QStringLiteral("param_normalised.json")));
        QCOMPARE(plan.stem, kStem);
        QCOMPARE(plan.size.attributePub, 0);
        QVERIFY(plan.size.applied);
        bool sfoExcluded = false;
        for (const auto& e : plan.scan.excluded)
            if (e.rel == u"sce_sys/param.sfo")
                sfoExcluded = true;
        QVERIFY(sfoExcluded);
    }

    void goldenLayoutA()
    {
        const QString dump = dir(QStringLiteral("golden-a/dump"));
        const QString out = dir(QStringLiteral("golden-a/out"));
        QVERIFY(makeGoldenDump(dump));
        BuildPlan plan;
        const QByteArray gp5 = goldenProject(dump, out, {{keys::kPlayGoFallback, false}}, &plan);
        QVERIFY(!gp5.isEmpty());
        QCOMPARE(gp5, golden(QStringLiteral("gp5_layout_a.gp5")));
        QVERIFY(!plan.playgo.scenarioBytes.isEmpty());
        QCOMPARE(plan.playgo.scenarioBytes, golden(QStringLiteral("scenario_default_en-US.json")));
    }

    void goldenLayoutC()
    {
        const QString dump = dir(QStringLiteral("golden-c/dump"));
        const QString out = dir(QStringLiteral("golden-c/out"));
        QVERIFY(makeGoldenDump(dump));
        const quint64 header = langBit(QStringLiteral("en-US")) | langBit(QStringLiteral("fr-FR")) | langBit(QStringLiteral("de-DE"));
        put(dump, QStringLiteral("sce_sys/playgo-chunk.dat"),
            buildPlgx({{header, "Base"}, {langBit(QStringLiteral("fr-FR")), "French voice"}, {header, "Extra"}},
                      {{1, "Main", {0}}, {1, "Second", {2, 0}}}, 0, QStringLiteral("en-US"), header));
        const PlayGoFileMap map = buildFileMap({{QStringLiteral("Data/A.pak"), 1}, {QStringLiteral("Data/_x.bin"), 2},
                                                {QStringLiteral("eboot.bin"), 0}});
        put(dump, QStringLiteral("sce_sys/playgo-ficm.dat"), map.ficm);
        put(dump, QStringLiteral("sce_sys/playgo-hash-table.dat"), map.hashTable);
        BuildPlan plan;
        const QByteArray gp5 = goldenProject(dump, out, {}, &plan); // the dump's layout is kept by default
        QVERIFY(!gp5.isEmpty());
        QCOMPARE(gp5, golden(QStringLiteral("gp5_layout_c.gp5")));
        QCOMPARE(plan.playgo.layout, PlayGoLayout::SourceTable);
        QCOMPARE(plan.playgo.scenarioBytes, golden(QStringLiteral("scenario_layout_c.json")));

        // The same tables are not read while the setting is off (layout B).
        BuildPlan off;
        QVERIFY(!goldenProject(dump, out, {{keys::kUseSourcePlayGoTable, false}, {keys::kPlayGoChunkCount, 3}}, &off).isEmpty());
        QCOMPARE(off.playgo.layout, PlayGoLayout::Script);
    }

    void planRulesAndErrors()
    {
        Env env;
        const QString out = dir(QStringLiteral("plan/out"));
        const auto plan = [&](const QString& d, const QVariantMap& s = {}, const PlanOptions& base = {}) {
            PlanOptions po = base;
            po.roots = {d};
            po.outputDir = out;
            return planBuild(po, FpkgSettings::from(env.values(s)), CancellationToken());
        };
        {
            const QString d = dir(QStringLiteral("plan/nokeystone"));
            QVERIFY(makeSimpleDump(d));
            QFile::remove(QDir(d).filePath(QStringLiteral("sce_sys/keystone")));
            auto r = plan(d);
            QCOMPARE(errorOf(r).code, ErrorCode::CorruptData);
            QVERIFY(errorOf(r).message.contains(QStringLiteral("keystone")));
            put(d, QStringLiteral("sce_sys/keystone"), QByteArray(95, 'K'));
            QVERIFY(errorOf(plan(d)).message.contains(QStringLiteral("95 bytes")));
        }
        {
            const QString d = dir(QStringLiteral("plan/badnames"));
            QVERIFY(makeSimpleDump(d));
            put(d, QStringLiteral("Data/50%.pak"), "x");
            put(d, QStringLiteral("Data/a;b"), "x");
            auto r = plan(d);
            QCOMPARE(errorOf(r).code, ErrorCode::Unsupported);
            QVERIFY(errorOf(r).message.startsWith(QStringLiteral("2 file name(s)")));
        }
        {
            const QString d = dir(QStringLiteral("plan/badid"));
            QVERIFY(makeSimpleDump(d, QStringLiteral("XX")));
            QCOMPARE(errorOf(plan(d)).code, ErrorCode::CorruptData);
            const QString e = dir(QStringLiteral("plan/otherid"));
            QVERIFY(makeSimpleDump(e));
            PlanOptions po;
            po.contentId = QStringLiteral("UP0000-PPSA01234_00-ABCDEFGHIJKLMNOP");
            QCOMPARE(errorOf(plan(e, {}, po)).code, ErrorCode::InvalidArgument);
            po = {};
            po.contentVersion = QStringLiteral("01.002.000");
            po.title = QStringLiteral("Renamed");
            auto ok = plan(e, {}, po);
            QVERIFY(ok.ok());
            QCOMPARE(ok->stem, kCid + QStringLiteral("-A0102-V0102"));
            QVERIFY(ok->paramBytes.contains("\"titleName\": \"Renamed\""));
            QVERIFY(ok->paramBytes.contains("\"contentVersion\": \"01.002.000\""));
            const auto titleWarning = [](const BuildPlan& b) {
                return std::any_of(b.warnings.begin(), b.warnings.end(),
                                   [](const QString& w) { return w.contains(QStringLiteral("The title was changed")); });
            };
            QVERIFY(!titleWarning(*ok)); // no other language

            // Other languages keep their own name (GitHub #94): said once, only for a changed title.
            QVERIFY(put(e, QStringLiteral("sce_sys/param.json"),
                        QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":0,"
                                       "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"Game\"},"
                                       "\"de-DE\":{\"titleName\":\"Spiel\"},\"fr-FR\":{\"titleName\":\"Renamed\"}}}")
                            .arg(kCid).toUtf8()));
            // "Title for all languages" (default on, GitHub #94): every language takes the new title, nothing to say.
            po = {};
            QVERIFY(po.titleAllLanguages);
            po.title = QStringLiteral("Renamed");
            auto everywhere = plan(e, {}, po);
            QVERIFY(everywhere.ok());
            for (const char* lang : {"en-US", "de-DE", "fr-FR"})
                QCOMPARE(everywhere->param.path(QStringLiteral("localizedParameters.%1.titleName").arg(QLatin1String(lang))).toString(),
                         QStringLiteral("Renamed"));
            QVERIFY(!titleWarning(*everywhere));
            po.title = QStringLiteral("Game"); // unchanged: no language is renamed
            auto kept = plan(e, {}, po);
            QVERIFY(kept.ok());
            QCOMPARE(kept->param.path(QStringLiteral("localizedParameters.de-DE.titleName")).toString(), QStringLiteral("Spiel"));
            {
                // The default language has no title of its own: the Build page then shows (and
                // sends) a fallback, here another language's name or the folder's. That is no
                // rename, so the other languages keep their real names; the default language
                // gets the title, as before "Title for all languages".
                const QString n = dir(QStringLiteral("plan/notitle"));
                QVERIFY(makeSimpleDump(n));
                QVERIFY(put(n, QStringLiteral("sce_sys/param.json"),
                            QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":0,"
                                           "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{},"
                                           "\"ja-JP\":{\"titleName\":\"ゲーム\"}}}")
                                .arg(kCid).toUtf8()));
                PlanOptions fb;
                fb.title = QStringLiteral("PPSA01234-app"); // the folder's name
                auto f = plan(n, {}, fb);
                QVERIFY(f.ok());
                QCOMPARE(f->param.path(QStringLiteral("localizedParameters.ja-JP.titleName")).toString(), QStringLiteral("ゲーム"));
                QCOMPARE(f->param.path(QStringLiteral("localizedParameters.en-US.titleName")).toString(), QStringLiteral("PPSA01234-app"));
            }

            // Off: the default language only, as the reference toolkit does, and the log says so.
            po = {};
            po.titleAllLanguages = false;
            po.title = QStringLiteral("Renamed");
            auto renamed = plan(e, {}, po);
            QVERIFY(renamed.ok());
            QCOMPARE(renamed->param.path(QStringLiteral("localizedParameters.en-US.titleName")).toString(), QStringLiteral("Renamed"));
            QCOMPARE(renamed->param.path(QStringLiteral("localizedParameters.de-DE.titleName")).toString(), QStringLiteral("Spiel"));
            QVERIFY(titleWarning(*renamed));
            QVERIFY(std::any_of(renamed->warnings.begin(), renamed->warnings.end(), [](const QString& w) {
                return w.contains(QStringLiteral("en-US")) && w.contains(QStringLiteral("1 other language(s) keep their own name (de-DE)"));
            }));
            po.title = QStringLiteral("Game"); // the title the page read: nothing changed, nothing said
            auto same = plan(e, {}, po);
            QVERIFY(same.ok());
            QVERIFY(!titleWarning(*same));

            // The job keeps the choice; a job saved before the option existed takes the default (on).
            BuildRequest req;
            req.source = e;
            req.title = QStringLiteral("Renamed");
            QVERIFY(BuildRequest::fromJson(req.toJson())->titleAllLanguages);
            req.titleAllLanguages = false;
            QVERIFY(!BuildRequest::fromJson(req.toJson())->titleAllLanguages);
        }
        {
            // DLC emulator off: dlc_emu.ini left out, but an empty addcont0 is still an empty folder.
            const QString d = dir(QStringLiteral("plan/dlcoff"));
            QVERIFY(makeGoldenDump(d));
            put(d, QStringLiteral("fakelib/libSceAppContent.sprx"), "x");
            auto r = plan(d, {{keys::kKeepDlcEmulator, false}, {keys::kKeepEmptyFolders, false}});
            QVERIFY(r.ok());
            QVERIFY(!r->scan.findFile(QStringLiteral("dlc_emu.ini")));
            QVERIFY(!r->scan.findFile(QStringLiteral("fakelib/libSceAppContent.sprx")));
            QVERIFY(r->emptyDirs.isEmpty());
            auto on = plan(d, {{keys::kKeepEmptyFolders, false}});
            QVERIFY(on.ok());
            QCOMPARE(on->emptyDirs, QStringList{QStringLiteral("addcont0")}); // DLC mounts always declared
            put(d, QStringLiteral("dlc_emu.ini"), "[PSAC]\ncontent_id=UP0000-PPSA01234_00-GOLDENDLC0000001\nmount_point=/app0/addcont7\n");
            auto missing = plan(d);
            QVERIFY(missing.ok());
            QVERIFY(std::any_of(missing->warnings.begin(), missing->warnings.end(),
                                [](const QString& w) { return w.contains(QStringLiteral("addcont7")); }));
            // DLC data in the mount folder goes into the package; the log says so (GitHub #95).
            put(d, QStringLiteral("addcont7/data/dlc.pak"), "dlc");
            auto withData = plan(d);
            QVERIFY(withData.ok());
            QVERIFY(withData->scan.findFile(QStringLiteral("addcont7/data/dlc.pak")));
            QVERIFY(!withData->emptyDirs.contains(QStringLiteral("addcont7")));
            QVERIFY(std::any_of(withData->log.begin(), withData->log.end(), [](const QString& l) {
                return l.contains(QStringLiteral("UP0000-PPSA01234_00-GOLDENDLC0000001 mounts addcont7 (1 file(s)"));
            }));
        }
        {
            // Size class off and on.
            const QString d = dir(QStringLiteral("plan/size"));
            QVERIFY(makeSimpleDump(d));
            auto off = plan(d, {{keys::kAutoSizeClass, false}});
            QVERIFY(!off->paramBytes.contains("attributePub"));
            auto on = plan(d);
            QVERIFY(on.ok());
            QVERIFY(on->paramBytes.contains("\"attributePub\": 0"));
        }
        {
            // PS4 SELF: repaired copy when on, warning when off; AMPR import warning.
            const QString d = dir(QStringLiteral("plan/self"));
            QVERIFY(makeSimpleDump(d));
            put(d, QStringLiteral("eboot.bin"), QByteArray("\x4F\x15\x3D\x1D", 4) + QByteArray(60, '\0') + "libSceAmpr");
            auto on = plan(d);
            QVERIFY(on.ok());
            bool repaired = false;
            for (const auto& e : on->entries)
                if (e.dst == u"eboot.bin")
                    repaired = e.kind == EntryKind::RepairedSelf && e.src.contains(QStringLiteral("normalized-self"));
            QVERIFY(repaired);
            QVERIFY(std::any_of(on->warnings.begin(), on->warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("libSceAmpr")); }));
            auto off = plan(d, {{keys::kRepairSelf, false}});
            QVERIFY(off.ok());
            QVERIFY(std::any_of(off->warnings.begin(), off->warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("PS4 SELF")); }));
        }
        {
            // UCP: checked unless the setting is off.
            const QString d = dir(QStringLiteral("plan/ucp"));
            QVERIFY(makeSimpleDump(d));
            QByteArray stale = makeUcp({{"a.png", "hello"}});
            stale[stale.size() - 1] = 'Z';
            put(d, QStringLiteral("sce_sys/trophy2/trophy00.ucp"), stale);
            auto off = plan(d, {{keys::kRepairUcp, false}});
            QVERIFY(off.ok());
            for (const auto& e : off->entries)
                if (e.dst == u"sce_sys/trophy2/trophy00.ucp")
                    QCOMPARE(e.kind, EntryKind::GameFile);
            auto on = plan(d);
            QVERIFY(on.ok());
            bool repaired = false;
            for (const auto& e : on->entries)
                if (e.dst == u"sce_sys/trophy2/trophy00.ucp")
                    repaired = e.kind == EntryKind::RepairedUcp;
            QVERIFY(repaired);
            // An archive that cannot be read goes in as it is; the build is not stopped.
            put(d, QStringLiteral("sce_sys/trophy2/trophy00.ucp"), "garbage");
            auto unreadable = plan(d);
            QVERIFY(unreadable.ok());
            QVERIFY(std::any_of(unreadable->warnings.begin(), unreadable->warnings.end(),
                                [](const QString& w) { return w.contains(QStringLiteral("trophy00.ucp")); }));
            for (const auto& e : unreadable->entries)
                if (e.dst == u"sce_sys/trophy2/trophy00.ucp")
                    QCOMPARE(e.kind, EntryKind::GameFile);
        }
    }

    // ---- images, SELF, UCP -------------------------------------------------------------------------
    void imagesAndRepairs()
    {
        QCOMPARE(pngInfoFromBytes(makePng(2)).colorType, 2);
        QVERIFY(!pngInfoFromBytes("GIF89a").valid);
        QCOMPARE(presentationRequirement(QStringLiteral("icon0.png")), PngRequirement::Rgb);
        QCOMPARE(presentationRequirement(QStringLiteral("PIC1_03.PNG")), PngRequirement::Rgb);
        QCOMPARE(presentationRequirement(QStringLiteral("pic2_12.png")), PngRequirement::Rgba);
        QCOMPARE(presentationRequirement(QStringLiteral("pic3.png")), PngRequirement::None);
        QVERIFY(!pngMeets(pngInfoFromBytes(makePng(2, 16)), PngRequirement::Rgb));

        const QString d = dir(QStringLiteral("img"));
        put(d, QStringLiteral("sce_sys/icon0.png"), makePng(6));   // wrong: must be RGB
        put(d, QStringLiteral("sce_sys/icon0.dds"), "DDS ");
        put(d, QStringLiteral("sce_sys/pic2.dds"), "DDS ");        // PNG missing
        put(d, QStringLiteral("sce_sys/pic0.png"), makePng(2));
        put(d, QStringLiteral("sce_sys/pic0.dds"), "DDS ");        // fine already
        auto scan = scanSource({d}, {}, CancellationToken());
        QVERIFY(scan.ok());
        auto plan = planImageRecovery(scan.value(), true, true);
        QVERIFY(plan.ok());
        QCOMPARE(int(plan->conversions.size()), 2);
        QCOMPARE(plan->conversions[0].dst, QStringLiteral("sce_sys/icon0.png"));
        QCOMPARE(plan->conversions[0].replacedPngRel, QStringLiteral("sce_sys/icon0.png"));
        QCOMPARE(plan->conversions[1].dst, QStringLiteral("sce_sys/pic2.png"));
        QCOMPARE(plan->conversions[1].requirement, PngRequirement::Rgba);
        QCOMPARE(errorOf(planImageRecovery(scan.value(), true, false)).code, ErrorCode::DependencyMissing);
        QCOMPARE(errorOf(planImageRecovery(scan.value(), false, true)).code, ErrorCode::CorruptData);

        put(d, QStringLiteral("sce_sys/pic1.png"), makePng(6)); // wrong mode, no .dds
        scan = scanSource({d}, {}, CancellationToken());
        QVERIFY(scan.ok());
        QCOMPARE(errorOf(planImageRecovery(scan.value(), true, true)).code, ErrorCode::CorruptData);

        const QString d2 = dir(QStringLiteral("img2"));
        put(d2, QStringLiteral("sce_sys/Pic2.dds"), "DDS ");
        put(d2, QStringLiteral("sce_sys/pic2.DDS"), "DDS ");
        scan = scanSource({d2}, {}, CancellationToken());
        QVERIFY(scan.ok());
        if (scan->sceSysDds.size() == 2) // case-sensitive file systems only
            QVERIFY(errorOf(planImageRecovery(scan.value(), true, true)).message.contains(QStringLiteral("both")));

        // SELF copy with the PS5 signature; the source is untouched.
        const QString self = QDir(d).filePath(QStringLiteral("old.sprx"));
        put(d, QStringLiteral("old.sprx"), QByteArray("\x4F\x15\x3D\x1D", 4) + QByteArray(60, 'x'));
        QVERIFY(startsWithPs4SelfMagic(self));
        const QString copy = QDir(d).filePath(QStringLiteral("fixed/old.sprx"));
        const auto signatureOnly = selfRepairPlan(self);
        QVERIFY(signatureOnly && signatureOnly->rewriteMagic && signatureOnly->padding == 0);
        QVERIFY(writeSelfRepairCopy(self, copy, *signatureOnly, CancellationToken()).ok());
        QCOMPARE(readAll(copy).left(4), kPs5SelfMagic);
        QCOMPARE(readAll(copy).mid(4), QByteArray(60, 'x'));
        QCOMPARE(readAll(self).left(4), kPs4SelfMagic);

        // UCP digest.
        QVERIFY(isUcpPath(QStringLiteral("sce_sys/uds/uds00.ucp")));
        QVERIFY(!isUcpPath(QStringLiteral("sce_sys/uds/sub/uds00.ucp")));
        const QByteArray ucp = makeUcp({{"b.json", "{}"}, {"a.png", "png"}});
        QVERIFY(checkUcp(ucp).structureOk);
        QVERIFY(checkUcp(ucp).digestOk);
        QByteArray stale = ucp;
        stale[stale.size() - 20] = 'Q';
        QVERIFY(checkUcp(stale).structureOk);
        QVERIFY(!checkUcp(stale).digestOk);
        QVERIFY(checkUcp(withRepairedUcpDigest(stale)).digestOk);
        QByteArray truncated = ucp.left(ucp.size() - 16);
        QVERIFY(!checkUcp(truncated).structureOk);
        QVERIFY(!checkUcp("short").structureOk);
        // An entry whose offset + size wraps around is outside the file.
        QByteArray wrapping = ucp;
        qToBigEndian<quint64>(0xFFFFFFFFFFFFFFF0ull, wrapping.data() + 0x60 + 32);
        qToBigEndian<quint64>(0x20, wrapping.data() + 0x60 + 40);
        QVERIFY(!checkUcp(wrapping).structureOk);
        // Not an archive: returned as it is, nothing is written past its end.
        QCOMPARE(withRepairedUcpDigest("short"), QByteArray("short"));
    }

    // ---- the reference toolkit's rules (sdk-fpkg279-fix15) ----------------------------------------------
    void selfTrailerAndSdkVersion()
    {
        const QString d = dir(QStringLiteral("selftrailer"));
        const QByteArray trailer = sceVersionRecord("libc:", 0x0500003300000001ull) + sceVersionRecord("libSceFace:", 0x0600003800000001ull);
        QVERIFY(isCompleteSceVersion(trailer));
        QVERIFY(!isCompleteSceVersion(QByteArray()));
        QVERIFY(!isCompleteSceVersion(trailer.left(trailer.size() - 1)));
        QVERIFY(!isCompleteSceVersion(QByteArray(1, 'x') + trailer));
        QByteArray differing = trailer;
        differing[differing.size() - 1] = 'Z'; // the two copies of the version no longer match
        QVERIFY(!isCompleteSceVersion(differing));
        QByteArray noColon = sceVersionRecord("libc_", 1);
        QVERIFY(!isCompleteSceVersion(noColon));

        const auto file = [&](const QString& name, const QByteArray& bytes) {
            put(d, name, bytes);
            return QDir(d).filePath(name);
        };
        // Aligned PS5 SELF: nothing to correct, the SDK version is the highest record (major and minor).
        const QString aligned = file(QStringLiteral("aligned.prx"), makeSelf(kPs5SelfMagic, 0, trailer));
        QVERIFY(!selfRepairPlan(aligned));
        QCOMPARE(executableSdkVersion(aligned), std::optional<quint64>(0x0600000000000000ull));

        // The trailer starts 5 bytes early: 5 zero bytes are inserted in the copy.
        const QByteArray earlyBytes = makeSelf(kPs5SelfMagic, 5, trailer);
        const QString early = file(QStringLiteral("early.prx"), earlyBytes);
        const auto plan = selfRepairPlan(early);
        QVERIFY(plan.has_value());
        QVERIFY(*plan == (SelfRepairPlan{false, 0x3B, 5}));
        QVERIFY(plan->describe().contains(QStringLiteral(".sceversion")));
        QCOMPARE(executableSdkVersion(early), std::optional<quint64>(0x0600000000000000ull));
        const QString fixed = QDir(d).filePath(QStringLiteral("out/early.prx"));
        QVERIFY(writeSelfRepairCopy(early, fixed, *plan, CancellationToken()).ok());
        const QByteArray fixedBytes = readAll(fixed);
        QCOMPARE(fixedBytes.size(), earlyBytes.size() + 5);
        QCOMPARE(fixedBytes.left(0x3B), earlyBytes.left(0x3B));
        QCOMPARE(fixedBytes.mid(0x3B, 5), QByteArray(5, '\0'));
        QCOMPARE(fixedBytes.mid(0x40), trailer);
        QVERIFY(!selfRepairPlan(fixed));
        QCOMPARE(readAll(early), earlyBytes); // the source is untouched

        // PS4 signature and an early trailer: both in one copy.
        const QString both = file(QStringLiteral("both.sprx"), makeSelf(kPs4SelfMagic, 3, trailer));
        QVERIFY(selfRepairPlan(both) == std::optional<SelfRepairPlan>(SelfRepairPlan{true, 0x3D, 3}));
        const QString bothFixed = QDir(d).filePath(QStringLiteral("out/both.sprx"));
        QVERIFY(writeSelfRepairCopy(both, bothFixed, *selfRepairPlan(both), CancellationToken()).ok());
        QCOMPARE(readAll(bothFixed).left(4), kPs5SelfMagic);
        QVERIFY(!selfRepairPlan(bothFixed));
        // A plan that no longer matches the file is refused.
        QVERIFY(!writeSelfRepairCopy(aligned, QDir(d).filePath(QStringLiteral("out/x.prx")), *plan, CancellationToken()).ok());

        // No trailer, not a SELF, too short.
        const QString bare = file(QStringLiteral("bare.prx"), makeSelf(kPs5SelfMagic, 0, QByteArray()));
        QVERIFY(!selfRepairPlan(bare));
        QVERIFY(!executableSdkVersion(bare));
        const QString elf = file(QStringLiteral("eboot.bin"), QByteArray("\x7F" "ELF", 4) + QByteArray(100, '\0'));
        QVERIFY(!selfRepairPlan(elf));
        QVERIFY(!executableSdkVersion(elf));
        QVERIFY(!selfRepairPlan(file(QStringLiteral("tiny.prx"), kPs4SelfMagic)));
    }

    void sdkVersionRule()
    {
        const auto parsed = [](const char* text) {
            auto r = parseParamJson(text);
            return r.ok() ? r.value() : json::Value::object();
        };
        const quint64 sdk = 0x0600000000000000ull;
        // 0 in the dump: the version of eboot.bin is written, the required version follows.
        json::Value p = parsed("{\"sdkVersion\":\"0x0000000000000000\",\"requiredSystemSoftwareVersion\":\"0x0000000000000000\"}");
        QCOMPARE(applySdkVersionRule(p, sdk).size(), 2);
        QCOMPARE(p.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0600000000000000"));
        QCOMPARE(p.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0600000000000000"));
        // Missing keys count as 0.
        p = parsed("{}");
        QCOMPARE(applySdkVersionRule(p, 0x0A50000000000000ull).size(), 2);
        QCOMPARE(p.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0A50000000000000"));
        // The dump's own SDK version stays; a lower required version is raised to it.
        p = parsed("{\"sdkVersion\":\"0x0500000000000000\",\"requiredSystemSoftwareVersion\":\"0x0400000000000000\"}");
        QCOMPARE(applySdkVersionRule(p, sdk).size(), 1);
        QCOMPARE(p.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0500000000000000"));
        QCOMPARE(p.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0500000000000000"));
        // A higher required version stays.
        p = parsed("{\"sdkVersion\":\"0x0500000000000000\",\"requiredSystemSoftwareVersion\":\"0x0900000000000000\"}");
        QVERIFY(applySdkVersionRule(p, sdk).isEmpty());
        QCOMPARE(p.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0900000000000000"));
        // Nothing known about the executable: nothing changes.
        p = parsed("{\"sdkVersion\":\"0x0000000000000000\"}");
        QVERIFY(applySdkVersionRule(p, std::nullopt).isEmpty());
        QVERIFY(applySdkVersionRule(p, quint64(0)).isEmpty());
        QCOMPARE(p.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0000000000000000"));
        // Not a number: left alone, with a note.
        p = parsed("{\"sdkVersion\":true}");
        QCOMPARE(applySdkVersionRule(p, sdk).size(), 1);
        QVERIFY(!p.value(QStringLiteral("sdkVersion")).isString());
    }

    void referenceExclusions()
    {
        const QStringList root;
        QVERIFY(baseExclusionReason(root, QStringLiteral("Entitlements.txt"), false).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral("entitlement_key.dat"), false).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("entitlements.txt"), false).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral("playgo-languages"), true).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Data")}, QStringLiteral("playgo-languages"), true).size());
        QVERIFY(baseExclusionReason(root, QStringLiteral("decrypted"), true).size());
        // <folder>/Saved/Config/<platform>/*.ini
        const QStringList cfg{QStringLiteral("Game"), QStringLiteral("Saved"), QStringLiteral("Config"), QStringLiteral("PS5")};
        QVERIFY(baseExclusionReason(cfg, QStringLiteral("GameUserSettings.INI"), false).size());
        QVERIFY(!baseExclusionReason(cfg, QStringLiteral("GameUserSettings.txt"), false).size());
        QVERIFY(baseExclusionReason(cfg + QStringList{QStringLiteral("Deep")}, QStringLiteral("x.ini"), false).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Game"), QStringLiteral("Saved"), QStringLiteral("Config")}, QStringLiteral("x.ini"), false).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Saved"), QStringLiteral("Config"), QStringLiteral("PS5")}, QStringLiteral("x.ini"), false).size());
        QVERIFY(!baseExclusionReason({QStringLiteral("Game"), QStringLiteral("Config"), QStringLiteral("PS5")}, QStringLiteral("x.ini"), false).size());
    }

    void udsArchives()
    {
        const QString id0 = QStringLiteral("NPWR12345_00");
        const QString id1 = QStringLiteral("NPWR54321_00");
        // The empty archive: four members, a valid digest, the id of npbind.dat.
        const QByteArray stub = emptyUdsUcp(id0);
        QVERIFY(checkUcp(stub).structureOk && checkUcp(stub).digestOk);
        auto members = unpackUcp(stub);
        QVERIFY(members.ok());
        QCOMPARE(int(members->size()), 4);
        QCOMPARE(members->at(0).name, QStringLiteral("enum_definition.json"));
        QCOMPARE(members->at(0).data, QByteArray("{\"schemaVersion\": \"1.1\", \"npCommunicationId\": \"NPWR12345_00\", "
                                                 "\"enumDefinitionRevision\": 1, \"enumArray\": []}"));
        QCOMPARE(members->at(1).data, QByteArray("{\"configurationId\": 54474, \"events\": [], \"nextOffset\": 0, "
                                                 "\"previousOffset\": 0, \"totalItemCount\": 0}"));
        QCOMPARE(stub.size() % 16, 0);
        QVERIFY(checkUdsUcp(stub, id0).problems.isEmpty());
        // Another game's id, a missing member, a stale digest.
        const UdsUcpVerdict other = checkUdsUcp(stub, id1);
        QVERIFY(!other.problems.isEmpty() && !other.digestOnly);
        std::vector<UcpMember> three = *members;
        three.pop_back();
        QVERIFY(!checkUdsUcp(packUcp(three), id0).problems.isEmpty());
        QByteArray stale = stub;
        stale[0x1C] = char(stale[0x1C] ^ 0x55);
        QVERIFY(checkUdsUcp(stale, id0).digestOnly);
        QVERIFY(!checkUdsUcp("garbage", id0).problems.isEmpty());
        QVERIFY(!unpackUcp(stub.left(stub.size() - 8)).ok());

        // npbind.dat
        const QByteArray npbind = makeNpbind({"NPWR12345_00", "NPWR54321_00"});
        auto ids = readNpbindIds(npbind);
        QVERIFY(ids.ok());
        QCOMPARE(ids.value(), (QStringList{id0, id1}));
        QByteArray tampered = npbind;
        tampered[0x90] = 'x';
        QVERIFY(!readNpbindIds(tampered).ok());
        QVERIFY(!readNpbindIds(makeNpbind({"NOTANID"})).ok());
        QVERIFY(!readNpbindIds(npbind.left(0x200)).ok());
        // A crafted table (with a valid SHA-1) whose entry count times entry
        // size overflows 64 bits must be refused, not walked past the file's end.
        const auto crafted = [&](quint32 entrySize, quint32 count) {
            QByteArray c = npbind;
            qToBigEndian<quint32>(entrySize, c.data() + 0x14);
            qToBigEndian<quint32>(count, c.data() + 0x1C);
            c.replace(0x80, 4, QByteArray("\x00\x20\x00\x10", 4)); // a TLV that is not an id, 0x10 bytes long
            c.replace(0x200, 20, QCryptographicHash::hash(c.left(0x200), QCryptographicHash::Sha1));
            return c;
        };
        QVERIFY(!readNpbindIds(crafted(0xFFFFFFFFu, 0xFFFFFFFFu)).ok());
        QVERIFY(!readNpbindIds(crafted(0x80000000u, 0x80000000u)).ok());
        QVERIFY(!readNpbindIds(crafted(0x181, 1)).ok());
        QVERIFY(readNpbindIds(crafted(0x180, 0)).ok()); // an empty list is valid

        // In a build plan: a stale digest is corrected, a missing or foreign archive is replaced.
        Env env;
        const QString out = dir(QStringLiteral("uds/out"));
        const QString d = dir(QStringLiteral("uds/dump"));
        QVERIFY(makeSimpleDump(d));
        put(d, QStringLiteral("sce_sys/uds/npbind.dat"), npbind);
        put(d, QStringLiteral("sce_sys/uds/uds00.ucp"), stale);
        const auto plan = [&](const QVariantMap& s = {}) {
            PlanOptions po;
            po.roots = {d};
            po.outputDir = out;
            return planBuild(po, FpkgSettings::from(env.values(s)), CancellationToken());
        };
        auto p = plan();
        QVERIFY(p.ok());
        const auto entry = [&](const QString& dst) -> const PlannedEntry* {
            for (const auto& e : p->entries)
                if (e.dst == dst)
                    return &e;
            return nullptr;
        };
        QVERIFY(entry(QStringLiteral("sce_sys/uds/uds00.ucp")));
        QCOMPARE(entry(QStringLiteral("sce_sys/uds/uds00.ucp"))->kind, EntryKind::RepairedUcp);
        const PlannedEntry* added = entry(QStringLiteral("sce_sys/uds/uds01.ucp"));
        QVERIFY(added);
        QCOMPARE(added->kind, EntryKind::GeneratedFile);
        QCOMPARE(added->data, emptyUdsUcp(id1));
        QVERIFY(std::any_of(p->warnings.begin(), p->warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("uds01.ucp")); }));
        // The other game's archive in slot 0 is replaced; with the setting off nothing is touched.
        put(d, QStringLiteral("sce_sys/uds/uds00.ucp"), emptyUdsUcp(id1));
        p = plan();
        QVERIFY(p.ok());
        QCOMPARE(entry(QStringLiteral("sce_sys/uds/uds00.ucp"))->kind, EntryKind::GeneratedFile);
        QCOMPARE(entry(QStringLiteral("sce_sys/uds/uds00.ucp"))->data, emptyUdsUcp(id0));
        p = plan({{keys::kRepairUcp, false}});
        QVERIFY(p.ok());
        QCOMPARE(entry(QStringLiteral("sce_sys/uds/uds00.ucp"))->kind, EntryKind::GameFile);
        QVERIFY(!entry(QStringLiteral("sce_sys/uds/uds01.ucp")));
    }

    void sourcePlayGoLayout()
    {
        const quint64 en = langBit(QStringLiteral("en-US")), fr = langBit(QStringLiteral("fr-FR"));
        const QByteArray table = buildPlgx({{en | fr, "Base"}, {fr, "French voice"}, {0, ""}}, {{1, "Main", {0, 1}}}, 0,
                                           QStringLiteral("en-US"), en | fr);
        QCOMPARE(sourcePlayGoChunkCount(table).value(), 3);
        QVERIFY(!sourcePlayGoChunkCount("plgx").ok());
        const std::vector<PlgxScenario> six(6, PlgxScenario{1, "S", {0}});
        QVERIFY(!sourcePlayGoChunkCount(buildPlgx({{en, "A"}}, six, 0, QStringLiteral("en-US"), en)).ok());

        const quint64 seed = 0x1122334455667788ull, key = 0x99AABBCCDDEEFF00ull; // a table's own seed and key
        const PlayGoFileMap map = buildFileMap({{QStringLiteral("eboot.bin"), 0},
                                                {QStringLiteral("Data/fr.pak"), 1},
                                                {QStringLiteral("sce_sys/icon0.dds"), 0},
                                                {QStringLiteral("sce_sys/keystone"), 0},
                                                {QStringLiteral("Data/missing.pak"), 1}},
                                               seed, key);
        QStringList warnings;
        auto layout = readSourcePlayGoLayout(table, map.ficm, map.hashTable, 3, &warnings);
        QVERIFY(layout.ok() && layout.value().has_value());
        const SourcePlayGoLayout& l = *layout.value();
        QCOMPARE(l.languages(), (QStringList{QStringLiteral("en-US"), QStringLiteral("fr-FR")}));
        QCOMPARE(l.chunks[0].label, QStringLiteral("Base"));
        QCOMPARE(l.chunks[1].languages, QStringList{QStringLiteral("fr-FR")});
        QVERIFY(!l.chunks[2].declared());
        QCOMPARE(l.chunkOf(QStringLiteral("data/FR.PAK")), std::optional<int>(1)); // a-z are upper-cased
        QCOMPARE(l.chunkOf(QStringLiteral("sce_sys/icon0.png")), std::optional<int>(0)); // found as .dds
        QVERIFY(!l.chunkOf(QStringLiteral("Data/new.pak")));
        QVERIFY(l.scenarios.has_value());
        QCOMPARE(l.scenarios->at(0).label, QStringLiteral("Main"));
        QCOMPARE(l.scenarios->at(0).chunks, (std::vector<int>{0, 1}));
        QVERIFY(playGoPathHash(QStringLiteral("eboot.bin"), seed, key) != playGoPathHash(QStringLiteral("eboot.bin"), seed + 1, key));
        QCOMPARE(playGoPathHash(QStringLiteral("eboot.bin"), kTestPlayGoSeed, kTestPlayGoKey), ps5FlatPathHash(QStringLiteral("eboot.bin")));
        // Values of the reference toolkit's playgo_path_hash (UTF-8, only a-z upper-cased), also for
        // non-ASCII paths and the empty path.
        {
            const quint64 s = 0x1122334455667788ull, k = 0x99AABBCCDDEEFF00ull;
            QCOMPARE(playGoPathHash(QStringLiteral("sce_sys/icon0.png"), s, k), 0xa4910ede1a4dd5adull);
            QCOMPARE(playGoPathHash(QString::fromUtf8("Data/caf\xC3\xA9/\xC3\xA0" "b\xC3\xA7.pak"), s, k), 0xd468033b0041c89full);
            QCOMPARE(playGoPathHash(QString::fromUtf8("\xE4\xB8\xAD\xE6\x96\x87/\xE3\x83\x87\xE3\x83\xBC\xE3\x82\xBF.bin"), s, k),
                     0x36134346cee784c7ull);
            QCOMPARE(playGoPathHash(QString(), s, k), 0xc3dff46cd7de42deull);
        }

        // Swapped files, a chunk that does not exist, unsorted hashes, every file in chunk 0.
        QVERIFY(errorOf(readSourcePlayGoLayout(table, map.hashTable, map.ficm, 3, nullptr)).message.contains(QStringLiteral("misnamed")));
        QVERIFY(!readSourcePlayGoLayout(table, map.ficm, map.hashTable, 1, nullptr).ok());
        QVERIFY(!readSourcePlayGoLayout(table, buildFicm({0, 1}), buildFlt({9, 3}), 3, nullptr).ok());
        const PlayGoFileMap flat = buildFileMap({{QStringLiteral("eboot.bin"), 0}, {QStringLiteral("a.pak"), 0}});
        auto none = readSourcePlayGoLayout(table, flat.ficm, flat.hashTable, 3, nullptr);
        QVERIFY(none.ok() && !none.value().has_value());

        // The plan: the dump's chunks, every file with its chunk, no payload for the undeclared chunk.
        PlayGoInputs in;
        in.useSourceTable = true;
        in.chunkDat = table;
        in.ficm = map.ficm;
        in.hashTable = map.hashTable;
        in.sourceScenario = QByteArray(
            "{\"chunkSupportedLanguages\":[\"en-US\"],\"scenarioCount\":1,\"scenarioDefaultId\":0,"
            "\"scenarioDefaultLanguage\":\"en-US\",\"scenarios\":[{\"id\":0,\"type\":\"playmode\",\"en-US\":{\"title\":\"x\"}}]}");
        in.files = {{QStringLiteral("sce_sys/playgo-scenario.json"), 1}, {QStringLiteral("eboot.bin"), 10},
                    {QStringLiteral("Data/fr.pak"), 0}, {QStringLiteral("Data/new.pak"), 5}};
        auto p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->layout, PlayGoLayout::SourceTable);
        QCOMPARE(int(p->chunkInfo.chunks.size()), 2); // chunk 2 has neither a name nor a language
        QCOMPARE(p->chunkInfo.attrs.front().second, QStringLiteral("3"));
        QCOMPARE(p->chunkInfo.chunksAttrs.front().second, QStringLiteral("en-US fr-FR"));
        QCOMPARE(p->chunkInfo.chunks[1].attrs.back().second, QStringLiteral("fr-FR"));
        QCOMPARE(p->chunkInfo.scenarios.front().text, QStringLiteral("0-2"));
        QCOMPARE(p->chunkInfo.scenarios.front().attrs.back().second, QStringLiteral("Main")); // the table's name
        QCOMPARE(p->fileChunk(QStringLiteral("Data/fr.pak")), std::optional<int>(1));
        QCOMPARE(p->fileChunk(QStringLiteral("Data/new.pak")), std::optional<int>(0));
        // The French chunk holds only an empty file: it gets the placeholder; chunk 2 gets none.
        QCOMPARE(int(p->payloads.size()), 1);
        QVERIFY(p->payloads[0].filler);
        QCOMPARE(p->payloads[0].chunk, 1);
        // The scenario file names the languages of the chunks.
        QVERIFY(p->scenarioBytes.contains("\"fr-FR\""));
        // A file the dump lacks, and one it has but the map does not name.
        QVERIFY(std::any_of(p->warnings.begin(), p->warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("lacks")); }));
        QVERIFY(std::any_of(p->warnings.begin(), p->warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("Data/new.pak")); }));

        // No file map: the dump's chunk count, generated chunks.
        in.ficm.reset();
        p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->layout, PlayGoLayout::Script);
        QCOMPARE(p->chunkInfo.attrs.front().second, QStringLiteral("3"));
        QCOMPARE(p->payloads[0].chunk, 1); // the one language goes to chunk 1, chunk 0 keeps the game data
        // A damaged table: a warning and the setting's count.
        in.chunkDat = QByteArray("plgx-broken");
        in.chunkCount = 7;
        p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->chunkInfo.attrs.front().second, QStringLiteral("7"));
        QVERIFY(!p->warnings.isEmpty());
        // A one-chunk dump keeps its one chunk.
        const QByteArray one = buildPlgx({{en, "Only"}}, {{1, "Main", {0}}}, 0, QStringLiteral("en-US"), en);
        const PlayGoFileMap oneMap = buildFileMap({{QStringLiteral("eboot.bin"), 0}});
        in.chunkDat = one;
        in.ficm = oneMap.ficm;
        in.hashTable = oneMap.hashTable;
        p = planPlayGo(in);
        QVERIFY(p.ok());
        QCOMPARE(p->layout, PlayGoLayout::SourceTable);
        QCOMPARE(int(p->chunkInfo.chunks.size()), 1);
        QVERIFY(p->payloads.empty());
        QCOMPARE(p->chunkInfo.scenarios.front().text, QStringLiteral("0"));
    }

    void selfAndSdkInPlan()
    {
        Env env;
        const QString out = dir(QStringLiteral("selfplan/out"));
        const QString d = dir(QStringLiteral("selfplan/dump"));
        QVERIFY(makeSimpleDump(d));
        const QByteArray trailer = sceVersionRecord("libc:", 0x0600003800000001ull);
        put(d, QStringLiteral("eboot.bin"), makeSelf(kPs5SelfMagic, 7, trailer));
        const auto plan = [&](const QVariantMap& s = {}) {
            PlanOptions po;
            po.roots = {d};
            po.outputDir = out;
            return planBuild(po, FpkgSettings::from(env.values(s)), CancellationToken());
        };
        auto p = plan();
        QVERIFY(p.ok());
        QCOMPARE(p->executableSdk, std::optional<quint64>(0x0600000000000000ull));
        // The dump's param.json has no SDK version: the one of eboot.bin is written.
        QCOMPARE(p->param.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0600000000000000"));
        QCOMPARE(p->param.value(QStringLiteral("requiredSystemSoftwareVersion")).toString(), QStringLiteral("0x0600000000000000"));
        bool repaired = false;
        for (const auto& e : p->entries)
            if (e.dst == u"eboot.bin")
                repaired = e.kind == EntryKind::RepairedSelf && e.selfPlan && e.selfPlan->padding == 7 && !e.selfPlan->rewriteMagic;
        QVERIFY(repaired);
        // Off: the file goes in as it is, with a warning; the SDK version is still read.
        p = plan({{keys::kRepairSelf, false}});
        QVERIFY(p.ok());
        for (const auto& e : p->entries)
            if (e.dst == u"eboot.bin")
                QCOMPARE(e.kind, EntryKind::GameFile);
        QVERIFY(std::any_of(p->warnings.begin(), p->warnings.end(), [](const QString& w) { return w.contains(QStringLiteral("version trailer")); }));
        QCOMPARE(p->param.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0600000000000000"));

        // "Lower the required firmware" (on by default) never leaves the
        // required version below sdkVersion: lowered to the firmware of
        // sdkVersion, then raised to sdkVersion itself.
        const auto withParam = [&](const QString& versions) {
            return put(d, QStringLiteral("sce_sys/param.json"),
                       QStringLiteral("{\"contentId\":\"%1\",\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":0,"
                                      "%2,\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"T\"}}}")
                           .arg(kCid, versions).toUtf8());
        };
        const QString req = QStringLiteral("requiredSystemSoftwareVersion");
        QVERIFY(withParam(QStringLiteral("\"sdkVersion\":\"0x0600000000080001\",\"requiredSystemSoftwareVersion\":\"0x0700000000000000\"")));
        p = plan();
        QVERIFY(p.ok());
        QCOMPARE(p->param.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0600000000080001"));
        QCOMPARE(p->param.value(req).toString(), QStringLiteral("0x0600000000080001"));
        QVERIFY(p->paramBytes.contains("\"requiredSystemSoftwareVersion\": \"0x0600000000080001\""));
        // Off: the required version stays as the dump has it.
        p = plan({{keys::kLowerRequiredFirmware, false}});
        QVERIFY(p.ok());
        QCOMPARE(p->param.value(req).toString(), QStringLiteral("0x0700000000000000"));
        // sdkVersion 0: the version of eboot.bin, and the required version lowered to it.
        QVERIFY(withParam(QStringLiteral("\"sdkVersion\":\"0x0000000000000000\",\"requiredSystemSoftwareVersion\":\"0x0700000000000000\"")));
        p = plan();
        QVERIFY(p.ok());
        QCOMPARE(p->param.value(QStringLiteral("sdkVersion")).toString(), QStringLiteral("0x0600000000000000"));
        QCOMPARE(p->param.value(req).toString(), QStringLiteral("0x0600000000000000"));
        // Without an executable SDK version the lowering stays as before (nothing to compare with).
        QVERIFY(put(d, QStringLiteral("eboot.bin"), QByteArray("\x7F" "ELF", 4) + QByteArray(1000, '\0')));
        QVERIFY(withParam(QStringLiteral("\"sdkVersion\":\"0x0600000000080001\",\"requiredSystemSoftwareVersion\":\"0x0700000000000000\"")));
        p = plan();
        QVERIFY(p.ok());
        QVERIFY(!p->executableSdk);
        QCOMPARE(p->param.value(req).toString(), QStringLiteral("0x0600000000000000"));
    }

    // Writes what this build would hand to Sony's publisher for the folder named by FW_FPKG_COMPARE_DUMP
    // into FW_FPKG_COMPARE_OUT: project.gp5, param.json, playgo-scenario.json and plan.log. It is the
    // counterpart of the reference toolkit's create-gp5-from-folder.py for a side-by-side comparison
    // (tests/data/fpkg/compare_with_reference.py). FW_FPKG_COMPARE_MODE=script turns off everything the
    // reference script does not do itself (junk and leftover rules, empty folders, placeholders, the
    // param.json extras), so the two outputs can be compared entry by entry.
    void projectForComparison()
    {
        const QString dump = qEnvironmentVariable("FW_FPKG_COMPARE_DUMP");
        const QString out = qEnvironmentVariable("FW_FPKG_COMPARE_OUT");
        if (dump.isEmpty() || out.isEmpty())
            QSKIP("Set FW_FPKG_COMPARE_DUMP and FW_FPKG_COMPARE_OUT to write a project for comparison.");
        QVariantMap settings;
        if (qEnvironmentVariable("FW_FPKG_COMPARE_MODE") == u"script")
            settings = {{keys::kClearVersionFileUri, false}, {keys::kLowerRequiredFirmware, false},
                        {keys::kRemoveDumpLeftovers, false}, {keys::kRemoveAmprLeftovers, false},
                        {keys::kKeepEmptyFolders, false},    {keys::kKeepDlcEmulator, true},
                        {keys::kFillEmptyChunks, false}};
        Env env;
        const FpkgSettings s = FpkgSettings::from(env.values(settings));
        PlanOptions po;
        po.roots = {dump};
        po.outputDir = out;
        po.haveDds2png = true;
        auto plan = planBuild(po, s, CancellationToken());
        QVERIFY2(plan.ok(), qPrintable(plan.ok() ? QString() : plan.error().toLogString()));
        QVERIFY(QDir().mkpath(out));
        QVERIFY(put(out, QStringLiteral("project.gp5"), writeGp5(projectFromPlan(plan.value(), s, nullptr))));
        QVERIFY(put(out, QStringLiteral("param.json"), plan->paramBytes));
        QVERIFY(put(out, QStringLiteral("playgo-scenario.json"), plan->playgo.scenarioBytes));
        QStringList lines = plan->log;
        for (const QString& n : std::as_const(plan->paramNotes))
            lines << QStringLiteral("param: ") + n;
        for (const QString& w : std::as_const(plan->warnings))
            lines << QStringLiteral("warning: ") + w;
        for (const PlannedEntry& e : plan->entries)
            if (e.kind == EntryKind::GeneratedFile)
                QVERIFY(put(out, QStringLiteral("generated/") + e.dst, e.data));
        QVERIFY(put(out, QStringLiteral("plan.log"), lines.join(u'\n').toUtf8()));
    }

    // ---- tool output ----------------------------------------------------------------------------------
    void outputParserCountsBarAcrossSplits()
    {
        const QByteArray stream = QByteArray("[Info] Creating an image...\r\n|____|____|____|\r\n0        20        40\r\n")
            + QByteArray(51, '=')
            + "\r\n[Error] boom\n[Warn] The version of the SDK toolchain is invalid or missing\n[Warn] real problem\n"
              "random text\n[Info] key=value done\r[Error] second\n[Error] third\n[Error] fourth";
        for (int seed = 0; seed < 20; ++seed) {
            QList<ToolLine> lines;
            int steps = 0, calls = 0;
            PubCmdOutputParser p([&](const ToolLine& l) { lines << l; },
                                 [&](int s) {
                                     QVERIFY(s == steps + 1);
                                     steps = s;
                                     ++calls;
                                 });
            QRandomGenerator rng{quint32(seed)};
            qsizetype i = 0;
            while (i < stream.size()) {
                const qsizetype n = seed == 0 ? 1 : qsizetype(rng.bounded(1, 40));
                p.feed(stream.mid(i, n));
                i += n;
            }
            p.finish();
            QCOMPARE(steps, 51);
            QCOMPARE(calls, 51);
            QVERIFY(p.sawBar());
            QStringList texts;
            for (const auto& l : lines)
                if (l.kind != LineKind::Dropped)
                    texts << l.text;
            QCOMPARE(texts, (QStringList{QStringLiteral("Creating an image..."), QStringLiteral("boom"),
                                         QStringLiteral("The version of the SDK toolchain is invalid or missing"),
                                         QStringLiteral("real problem"), QStringLiteral("key=value done"),
                                         QStringLiteral("second"), QStringLiteral("third"), QStringLiteral("fourth")}));
            QCOMPARE(lines[2].kind, LineKind::Info);    // routine warning
            QCOMPARE(lines[3].kind, LineKind::Warning);
        }
        QCOMPARE(classifyToolLine(QStringLiteral("wine: something")).kind, LineKind::Warning);
        QCOMPARE(classifyToolLine(QStringLiteral("0009:err:module")).kind, LineKind::Warning);
        QCOMPARE(classifyToolLine(QStringLiteral("[Debug] x")).kind, LineKind::Info);
        QCOMPARE(classifyToolLine(QStringLiteral("hello")).kind, LineKind::Dropped);
        QVERIFY(isRoutineWarning(QStringLiteral("Process finished with warning(s)")));

        ToolRunResult r;
        r.exitCode = 0;
        r.errors = {QStringLiteral("Format of the png file is not valid (sce_sys/pic2.png)"), QStringLiteral("b"),
                    QStringLiteral("c"), QStringLiteral("d")};
        QVERIFY(!r.ok());
        QVERIFY(r.failureText().contains(QStringLiteral("8-bit RGBA")));
        QVERIFY(!r.failureText().contains(QStringLiteral(" d")));
        ToolRunResult crash;
        crash.exitCode = int(0xC0000135u);
        crash.crashed = true;
        QVERIFY(crash.failureText().contains(QStringLiteral("Visual C++")));
        QVERIFY(exitCodeMeansMissingRuntime(int(0xC000007Bu)));
        QVERIFY(exitCodeHint(int(0xC000007Bu)).contains(QStringLiteral("architecture")));
        QVERIFY(exitCodeHint(3).isEmpty());
        QCOMPARE(formatElapsed(3723456), QStringLiteral("01:02:03.4560000"));

        QCOMPARE(imgCreateArgs(QStringLiteral("p.gp5"), QStringLiteral("o.pkg"), 4, QStringLiteral("b.pkg")),
                 (QStringList{QStringLiteral("img_create"), QStringLiteral("--oformat"), QStringLiteral("nwonly"),
                              QStringLiteral("--compression_level"), QStringLiteral("4"), QStringLiteral("--ref_pkg_path"),
                              QStringLiteral("b.pkg"), QStringLiteral("p.gp5"), QStringLiteral("o.pkg")}));
        QCOMPARE(imgVerifyArgs(kDefaultPasscode, false, QStringLiteral("x.pkg")).join(u' '),
                 QStringLiteral("img_verify --passcode %1 --format_check on --integrity_check off --no_progress_bar x.pkg").arg(kDefaultPasscode));
        QCOMPARE(imgExtractArgs(kDefaultPasscode, QStringLiteral("x.pkg"), QStringLiteral("d")).join(u' '),
                 QStringLiteral("img_extract --passcode %1 --no_progress_bar x.pkg d").arg(kDefaultPasscode));
        QCOMPARE(dds2pngArgs(QStringLiteral("a.dds"), QStringLiteral("a.png"), true).last(), QStringLiteral("--preserve-alpha"));
    }

    void headerCheck()
    {
        const QString d = dir(QStringLiteral("hdr"));
        const auto check = [&](const QByteArray& bytes) {
            put(d, QStringLiteral("p.pkg"), bytes);
            return checkPackageHeader(QDir(d).filePath(QStringLiteral("p.pkg")));
        };
        QVERIFY(check(fakePackage(true, true)).ok);
        HeaderCheck stock = check(fakePackage(true, false));
        QVERIFY(!stock.ok);
        QVERIFY(stock.hasFih);
        QVERIFY(stock.summary().contains(QStringLiteral("marker")));
        QVERIFY(check(fakePackage(true, true, 13, 1)).summary().contains(QStringLiteral("signed")));
        QVERIFY(check(fakePackage(true, true, 12)).summary().contains(QStringLiteral("mode 12")));
        QVERIFY(check(fakePackage(true, true, 13, 0, 0x1F00)).summary().contains(QStringLiteral("outside")));
        QVERIFY(check(fakePackage(true, true, 13, 0, 0x1000, 4000)).summary().contains(QStringLiteral("4000 bytes")));
        QVERIFY(!check(fakePackage(false, false)).hasFih);
        QVERIFY(!checkPackageHeader(QDir(d).filePath(QStringLiteral("missing.pkg"))).ok);
    }

    void conflictPolicies()
    {
        const QString d = dir(QStringLiteral("conflict"));
        const QString final = QDir(d).filePath(QStringLiteral("x.pkg"));
        const auto partial = [&](const QByteArray& data) {
            put(d, QStringLiteral("x.partial.pkg"), data);
            return QDir(d).filePath(QStringLiteral("x.partial.pkg"));
        };
        QStringList notes;
        QVERIFY(placeOutput(partial("1"), final, OutputConflict::KeepBoth, notes).ok());
        QVERIFY(notes.isEmpty());
        QVERIFY(placeOutput(partial("2"), final, OutputConflict::KeepBoth, notes).ok());
        QCOMPARE(readAll(QDir(d).filePath(QStringLiteral("x (1).pkg"))), QByteArray("1"));
        QCOMPARE(readAll(final), QByteArray("2"));
        QVERIFY(placeOutput(partial("3"), final, OutputConflict::KeepBoth, notes).ok());
        QCOMPARE(readAll(QDir(d).filePath(QStringLiteral("x (2).pkg"))), QByteArray("2"));
        QCOMPARE(notes.size(), 2);
        QVERIFY(placeOutput(partial("4"), final, OutputConflict::Overwrite, notes).ok());
        QCOMPARE(readAll(final), QByteArray("4"));
        QCOMPARE(QDir(d).entryList(QDir::Files).size(), 3); // x.pkg, x (1).pkg, x (2).pkg: nothing set aside is left
        const QString p5 = partial("5");
        const Status fail = placeOutput(p5, final, OutputConflict::Fail, notes);
        QCOMPARE(errorOf(fail).code, ErrorCode::AlreadyExists);
        QCOMPARE(readAll(final), QByteArray("4"));
        QCOMPARE(keepBothName(QDir(d).filePath(QStringLiteral("y.remastered.pkg"))), QDir(d).filePath(QStringLiteral("y (1).remastered.pkg")));
        // A failed rename restores the file that was set aside.
        QVERIFY(!placeOutput(QDir(d).filePath(QStringLiteral("missing.partial.pkg")), final, OutputConflict::Overwrite, notes).ok());
        QCOMPARE(readAll(final), QByteArray("4"));
    }

    // An update and its .remastered.pkg are placed as one step: every existing
    // file is set aside first, a failure anywhere undoes all of it, and the new
    // packages (hours of packing) are kept under another name, never deleted.
    void placementIsAllOrNothing()
    {
        const QString d = dir(QStringLiteral("placeall"));
        const auto at = [&](const char* name) { return QDir(d).filePath(QString::fromLatin1(name)); };
        const QString upd = at("UPDATE_x.pkg"), full = at("x.remastered.pkg");
        const QString pUpd = at("x.partial.pkg"), pFull = at("x.partial.pkg.remastered.pkg");
        const QString keptUpd = at("UPDATE_x (1).pkg"), keptFull = at("x (1).remastered.pkg");
        const std::vector<OutputMove> moves{{pUpd, upd}, {pFull, full}};
        const auto reset = [&] {
            QDir(d).removeRecursively();
            QDir().mkpath(d);
            put(d, QStringLiteral("UPDATE_x.pkg"), "old update");
            put(d, QStringLiteral("x.remastered.pkg"), "old full");
            put(d, QStringLiteral("x.partial.pkg"), "new update");
            put(d, QStringLiteral("x.partial.pkg.remastered.pkg"), "new full");
        };
        // A rename that fails for one source (and target, when given), as for
        // a file another program holds open on Windows.
        const auto failing = [](const QString& badFrom, const QString& badTo) {
            return RenameFn([=](const QString& from, const QString& to) {
                if (from == badFrom && (badTo.isEmpty() || to == badTo))
                    return false;
                return QFile::rename(from, to);
            });
        };
        const auto files = [&] { return QDir(d).entryList(QDir::Files, QDir::Name); };

        // The existing .remastered.pkg cannot be set aside (the update's could):
        // both old files are back, both new packages are kept and named.
        for (const OutputConflict policy : {OutputConflict::Overwrite, OutputConflict::KeepBoth}) {
            reset();
            QStringList notes, kept;
            const Status st = placeOutputs(moves, policy, notes, &kept, failing(full, {}));
            QVERIFY(!st.ok());
            QCOMPARE(readAll(upd), QByteArray("old update"));
            QCOMPARE(readAll(full), QByteArray("old full"));
            QCOMPARE(kept, (QStringList{keptUpd, keptFull}));
            QCOMPARE(readAll(keptUpd), QByteArray("new update"));
            QCOMPARE(readAll(keptFull), QByteArray("new full"));
            QVERIFY2(errorOf(st).message.contains(QDir::toNativeSeparators(keptUpd)), qPrintable(errorOf(st).message));
            QVERIFY(errorOf(st).message.contains(QDir::toNativeSeparators(keptFull)));
            QVERIFY(notes.isEmpty());
            QCOMPARE(files().size(), 4); // nothing set aside is left over
        }

        // The update took its name, then the .remastered.pkg could not: the
        // update is rolled back too, so old and new are never mixed.
        reset();
        {
            QStringList notes, kept;
            const Status st = placeOutputs(moves, OutputConflict::Overwrite, notes, &kept, failing(pFull, full));
            QVERIFY(!st.ok());
            // Not an I/O error the queue would retry: the new packages are kept.
            QCOMPARE(errorOf(st).code, ErrorCode::PermissionDenied);
            QCOMPARE(readAll(upd), QByteArray("old update"));
            QCOMPARE(readAll(full), QByteArray("old full"));
            QCOMPARE(kept, (QStringList{keptUpd, keptFull}));
            QCOMPARE(readAll(keptUpd), QByteArray("new update"));
            QCOMPARE(readAll(keptFull), QByteArray("new full"));
            QCOMPARE(files().size(), 4);
        }

        // Nothing can be renamed at all: the packages stay under their partial names.
        reset();
        {
            QStringList notes, kept;
            const Status st = placeOutputs(moves, OutputConflict::Overwrite, notes, &kept,
                                           [](const QString&, const QString&) { return false; });
            QVERIFY(!st.ok());
            QCOMPARE(kept, (QStringList{pUpd, pFull}));
            QCOMPARE(readAll(pUpd), QByteArray("new update"));
            QCOMPARE(readAll(pFull), QByteArray("new full"));
            QCOMPARE(readAll(upd), QByteArray("old update"));
            QVERIFY(errorOf(st).message.contains(QDir::toNativeSeparators(pUpd)));
        }

        // A new file appearing at a final name under "Fail" stops the step,
        // keeps the existing file and still keeps the new packages.
        reset();
        {
            QStringList notes, kept;
            const Status st = placeOutputs(moves, OutputConflict::Fail, notes, &kept);
            QCOMPARE(errorOf(st).code, ErrorCode::AlreadyExists);
            QCOMPARE(readAll(upd), QByteArray("old update"));
            QCOMPARE(kept, (QStringList{keptUpd, keptFull}));
        }

        // Success: both replaced, or both old ones renamed.
        reset();
        {
            QStringList notes;
            QVERIFY(placeOutputs(moves, OutputConflict::Overwrite, notes).ok());
            QCOMPARE(readAll(upd), QByteArray("new update"));
            QCOMPARE(readAll(full), QByteArray("new full"));
            QCOMPARE(files(), (QStringList{QStringLiteral("UPDATE_x.pkg"), QStringLiteral("x.remastered.pkg")}));
            QCOMPARE(notes.size(), 2);
        }
        reset();
        {
            QStringList notes;
            QVERIFY(placeOutputs(moves, OutputConflict::KeepBoth, notes).ok());
            QCOMPARE(readAll(upd), QByteArray("new update"));
            QCOMPARE(readAll(keptUpd), QByteArray("old update"));
            QCOMPARE(readAll(keptFull), QByteArray("old full"));
            QCOMPARE(files().size(), 4);
            QCOMPARE(notes.size(), 2);
        }

        // "Keep both" gives the pair one number, also when only one of the
        // two names has older copies: "UPDATE_x (2).pkg" belongs to "x (2).remastered.pkg".
        reset();
        put(d, QStringLiteral("UPDATE_x (1).pkg"), "older update");
        {
            QStringList notes;
            QVERIFY(placeOutputs(moves, OutputConflict::KeepBoth, notes).ok());
            QCOMPARE(readAll(at("UPDATE_x (1).pkg")), QByteArray("older update"));
            QCOMPARE(readAll(at("UPDATE_x (2).pkg")), QByteArray("old update"));
            QCOMPARE(readAll(at("x (2).remastered.pkg")), QByteArray("old full"));
            QVERIFY(!QFileInfo::exists(keptFull));
        }

        // "Overwrite" with the old files kept until the caller's checks are
        // over: put back (the new pair moves to one numbered name) ...
        reset();
        {
            QStringList notes;
            std::vector<ReplacedOutput> replaced;
            QVERIFY(placeOutputs(moves, OutputConflict::Overwrite, notes, nullptr, {}, &replaced).ok());
            QVERIFY(notes.isEmpty());
            QCOMPARE(int(replaced.size()), 2);
            QCOMPARE(readAll(upd), QByteArray("new update"));
            QCOMPARE(readAll(replaced[0].aside), QByteArray("old update"));
            QStringList placed{upd, full};
            restoreReplaced(replaced, placed, notes);
            QCOMPARE(placed, (QStringList{keptUpd, keptFull}));
            QCOMPARE(readAll(upd), QByteArray("old update"));
            QCOMPARE(readAll(full), QByteArray("old full"));
            QCOMPARE(readAll(keptUpd), QByteArray("new update"));
            QCOMPARE(readAll(keptFull), QByteArray("new full"));
            QCOMPARE(files().size(), 4);
            QCOMPARE(notes.size(), 3);
        }
        // ... or deleted.
        reset();
        {
            QStringList notes;
            std::vector<ReplacedOutput> replaced;
            QVERIFY(placeOutputs(moves, OutputConflict::Overwrite, notes, nullptr, {}, &replaced).ok());
            QCOMPARE(files().size(), 4);
            discardReplaced(replaced, notes);
            QCOMPARE(files(), (QStringList{QStringLiteral("UPDATE_x.pkg"), QStringLiteral("x.remastered.pkg")}));
            QCOMPARE(notes.size(), 2);
        }
    }

    // ---- settings, toolchain, stagers ---------------------------------------------------------------
    void settingsAndLegacyKeys()
    {
        Env env;
        QStringList checked;
        for (const auto* d : env.schema->all()) {
            if (!d->key.startsWith(QStringLiteral("fpkg.")))
                continue;
            checked << d->key;
            QVERIFY2(env.schema->normalize(d->key, d->defaultValue).ok(), qPrintable(d->key));
            QVERIFY2(!d->description.isEmpty(), qPrintable(d->key));
            if (!d->enabledWhenKey.isEmpty())
                QVERIFY2(env.schema->contains(d->enabledWhenKey), qPrintable(d->key));
            if (!d->dependencyId.isEmpty()) {
                const auto ids = env.deps.ids();
                QVERIFY2(std::find(ids.begin(), ids.end(), d->dependencyId) != ids.end(), qPrintable(d->key));
            }
        }
        // The loop saw the module's settings (not an empty set under another prefix).
        QVERIFY2(checked.size() >= 20, qPrintable(checked.join(u' ')));
        for (const QString& key : {keys::kPubToolsPath, keys::kPasscode, keys::kPlayGoChunkCount, keys::kCompressionLevel})
            QVERIFY2(checked.contains(key), qPrintable(key));
        QVERIFY(!env.schema->normalize(keys::kPasscode, QStringLiteral("short")).ok());
        QVERIFY(!env.schema->normalize(keys::kPasscode, QString(31, u'0') + QChar(0xE9)).ok());
        QVERIFY(env.schema->normalize(keys::kPlayGoChunkCount, 800).ok());
        QVERIFY(!env.schema->normalize(keys::kPlayGoChunkCount, 801).ok());
        QVERIFY(!env.schema->normalize(keys::kCompressionLevel, QStringLiteral("10")).ok());

        const auto& legacy = env.schema->legacyKeys();
        const auto conv = legacy.at(QStringLiteral("fpkg_compression")).convert;
        QCOMPARE(conv(QStringLiteral("Tool default"))->toString(), QStringLiteral("default"));
        QCOMPARE(conv(QStringLiteral("Fast (2)"))->toString(), QStringLiteral("2"));
        QCOMPARE(conv(QStringLiteral("Standard (4)"))->toString(), QStringLiteral("4"));
        QCOMPARE(conv(QStringLiteral("Smallest (7)"))->toString(), QStringLiteral("7"));
        QCOMPARE(conv(QStringLiteral("Maximum (9)"))->toString(), QStringLiteral("9"));
        QVERIFY(!conv(QStringLiteral("Ultra (12)")));
        QCOMPARE(legacy.at(QStringLiteral("fpkg_tool_verify")).convert(false)->toString(), QStringLiteral("headerOnly"));
        QCOMPARE(legacy.at(QStringLiteral("fpkg_pubtools_path")).key, keys::kPubToolsPath);
        QCOMPARE(legacy.at(QStringLiteral("fpkg_chunk_count")).key, keys::kPlayGoChunkCount);
        QCOMPARE(legacy.at(QStringLiteral("fpkg_keep_project")).key, keys::kKeepIntermediate);
        // The old robocopy thread count (1 by default) is not a CPU thread count: importing it
        // would pin every build to one core.
        QVERIFY(legacy.count(QStringLiteral("adv_threads")) == 0);

        const FpkgSettings def = FpkgSettings::from(env.values());
        QVERIFY(!def.compressionLevel);
        QCOMPARE(def.passcode, kDefaultPasscode);
        QCOMPARE(def.outputConflict, OutputConflict::KeepBoth);
        QCOMPARE(def.postVerify, PostVerify::ToolFull);
        QCOMPARE(def.playGoChunkCount, 100);
        QVERIFY(def.repairUcp && def.useSourcePlayGoTable && def.repairSelf && def.fillEmptyChunks);
        QCOMPARE(def.cpuCoreLimit, 0);
        const FpkgSettings custom = FpkgSettings::from(env.values({{keys::kCompressionLevel, QStringLiteral("-4")},
                                                                   {general::keys::kVerifyAfterBuild, false},
                                                                   {general::keys::kWorkerThreads, 1},
                                                                   {keys::kOutputConflict, QStringLiteral("overwrite")}}));
        QCOMPARE(custom.compressionLevel, std::optional<int>(-4));
        QCOMPARE(custom.postVerify, PostVerify::HeaderOnly);
        QCOMPARE(custom.outputConflict, OutputConflict::Overwrite);
        if (QThread::idealThreadCount() > 1)
            QCOMPARE(custom.cpuCoreLimit, 1);
        QCOMPARE(env.jobs.kinds(), (QStringList{QStringLiteral("fpkg.addon"), QStringLiteral("fpkg.backport"),
                                                QStringLiteral("fpkg.build"), QStringLiteral("fpkg.extract"),
                                                QStringLiteral("fpkg.verify"), QStringLiteral("tools.wine.download")}));
    }

    // A private build ships the owner's toolkit as <app>/tools/fpkg-toolkit;
    // it is used only when nothing is configured. <app> is the folder of the
    // running program and cannot be redirected, and nothing may be planted
    // next to the real test programs (they share one folder, and a leftover
    // would be found by every later run). So a copy of this program in the
    // temporary folder runs the checks: there <app> is a folder of its own.
    void bundledToolkitIsTheLastFallback()
    {
        const char* const appVariable = "FW_TEST_BUNDLED_APP_DIR";
        if (!qEnvironmentVariableIsSet(appVariable)) {
            const QString app = dir(QStringLiteral("bundled-app"));
            const QString self = QCoreApplication::applicationFilePath();
            const QString copy = QDir(app).filePath(QFileInfo(self).fileName());
            QVERIFY(QFile::copy(self, copy));
            QProcess child;
            QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
            environment.insert(QString::fromLatin1(appVariable), app);
            child.setProcessEnvironment(environment);
            child.setProcessChannelMode(QProcess::MergedChannels);
            // The copy writes its result to a file (its standard output is not always a pipe that can be read).
            const QString result = QDir(app).filePath(QStringLiteral("result.txt"));
            child.start(copy, {QStringLiteral("-o"), result + QStringLiteral(",txt"), QStringLiteral("bundledToolkitIsTheLastFallback")});
            if (!child.waitForStarted(60000))
                QSKIP(qPrintable(QStringLiteral("A copy of the test program cannot be started from the temporary folder (%1).")
                                     .arg(child.errorString())));
            if (!child.waitForFinished(300000)) {
                child.kill();
                child.waitForFinished(10000);
                QFAIL("The copy of the test program did not finish.");
            }
            const QByteArray output = child.readAll() + readAll(result);
            // 0xC0000135: the copy does not find the libraries the original has next to it.
            if (child.exitCode() == int(0xC0000135u))
                QSKIP("A copy of the test program does not start outside its build folder (a library is missing).");
            QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0, output.constData());
            QVERIFY2(output.contains("PASS   : TstFpkgRules::bundledToolkitIsTheLastFallback()"), output.constData());
            return;
        }

        // In the copy. Nothing is written unless this really is the folder made for it.
        const QString app = qEnvironmentVariable(appVariable);
        QVERIFY2(QFileInfo(QCoreApplication::applicationDirPath()) == QFileInfo(app),
                 qPrintable(QCoreApplication::applicationDirPath()));
        const QString bundled = bundledToolkitDir();
        QVERIFY2(QFileInfo(bundled) == QFileInfo(QDir(app).filePath(QStringLiteral("tools/fpkg-toolkit"))), qPrintable(bundled));
        QVERIFY(!QFileInfo::exists(bundled));
        QVERIFY(!locatePubTools(QString(), QString()).ok());
        QVERIFY(put(bundled, QStringLiteral("toolchain/prospero-pub-cmd.exe"), "exe"));
        QVERIFY(put(bundled, QStringLiteral("prospero-dds2png.exe"), "exe"));
        const PubToolchain t = locatePubTools(QString(), QString());
        QVERIFY2(t.ok(), qPrintable(t.problems.join(u' ')));
        QCOMPARE(QDir::cleanPath(t.toolkitRoot), QDir::cleanPath(bundled));
        QCOMPARE(QFileInfo(locateDds2png(t, QString())).fileName(), kDds2pngExeName);
        // A configured path still wins (and a wrong one is reported, not replaced).
        QVERIFY(!locatePubTools(dir(QStringLiteral("elsewhere")), QString()).ok());
        QVERIFY(QDir(bundled).removeRecursively());
        QVERIFY(!locatePubTools(QString(), QString()).ok());
    }

    // Links of a process that no longer runs are removed from the alias
    // folder; a link of a running process, a real folder with such a name and
    // the folder a removed link pointed to are left alone.
    void staleAliasLinksAreSweptButNeverRealFolders()
    {
        const QString d = dir(QStringLiteral("aliases"));
        if (!isAsciiPath(d))
            QSKIP("The temporary folder itself has a non-ASCII path: no link can be made in it.");
        const QString target = QDir(d).filePath(QStringLiteral("Game é"));
        QVERIFY(put(target, QStringLiteral("eboot.bin"), "game data"));
        const QString base = QDir(d).filePath(AsciiAliases::aliasFolderName());
        QVERIFY(QDir().mkpath(base));
        // Process ids are multiples of four on Windows and far below this
        // value everywhere: no process has this one.
        const qint64 noSuchProcess = 0x7FFFFFF1;
        QVERIFY(!processIsRunning(noSuchProcess));
        const QString dead = QDir(base).filePath(QStringLiteral("a%1-00aa11-src").arg(noSuchProcess, 0, 16));
        const QString live = QDir(base).filePath(QStringLiteral("a%1-00bb22-src").arg(QCoreApplication::applicationPid(), 0, 16));
        const QString realFolder = QDir(base).filePath(QStringLiteral("a%1-00cc33-out").arg(noSuchProcess, 0, 16));
        JunctionGuard deadGuard(dead), liveGuard(live); // whatever happens below, no link outlives the test
        const Status linked = createDirectoryJunction(dead, target);
        if (!linked.ok())
            QSKIP(qPrintable(QStringLiteral("No folder link can be made in the temporary folder (%1).").arg(linked.error().message)));
        QVERIFY(createDirectoryJunction(live, target).ok());
        QVERIFY(put(realFolder, QStringLiteral("keep.txt"), "a user's file"));
        QVERIFY(put(base, QStringLiteral("notes.txt"), "not a link"));

        QCOMPARE(AsciiAliases::sweepStale(base), 1);
        QVERIFY(!QFileInfo::exists(dead) && !isLinkOrReparsePoint(dead));
        QVERIFY(isLinkOrReparsePoint(live));
        QCOMPARE(readAll(QDir(realFolder).filePath(QStringLiteral("keep.txt"))), QByteArray("a user's file"));
        QVERIFY(QFileInfo::exists(QDir(base).filePath(QStringLiteral("notes.txt"))));
        QCOMPARE(readAll(QDir(target).filePath(QStringLiteral("eboot.bin"))), QByteArray("game data"));
        QCOMPARE(AsciiAliases::sweepStale(base), 0);

        // An alias object makes its link here, maps paths under it, and removes it again.
        QString link;
        {
            AsciiAliases aliases({d}, {target});
            auto mapped = aliases.map(target, QStringLiteral("src"));
            QVERIFY2(mapped.ok(), qPrintable(errorOf(mapped).toLogString()));
            link = mapped.value();
            QVERIFY(isAsciiPath(link));
            QVERIFY(link.startsWith(base));
            QCOMPARE(aliases.links(), QStringList{link});
            QCOMPARE(aliases.toToolPath(QDir(target).filePath(QStringLiteral("eboot.bin"))),
                     QDir::toNativeSeparators(link + QStringLiteral("/eboot.bin")));
            QCOMPARE(readAll(link + QStringLiteral("/eboot.bin")), QByteArray("game data"));
            // An ASCII folder needs no link; a base inside a forbidden folder is never used.
            QCOMPARE(aliases.map(d, QStringLiteral("x")).value(), QDir::cleanPath(d));
            AsciiAliases inside({d}, {d});
            QCOMPARE(errorOf(inside.map(target, QStringLiteral("src"))).code, ErrorCode::Unsupported);
        }
        QVERIFY(!QFileInfo::exists(link) && !isLinkOrReparsePoint(link));
        QCOMPARE(readAll(QDir(target).filePath(QStringLiteral("eboot.bin"))), QByteArray("game data"));
        QVERIFY(removeDirectoryJunction(live).ok());
        QCOMPARE(readAll(QDir(target).filePath(QStringLiteral("eboot.bin"))), QByteArray("game data"));
    }

    void toolchainLookup()
    {
        const QString root = dir(QStringLiteral("tk"));
        QVERIFY(!locatePubTools(QString(), QString()).ok());
        QVERIFY(!locatePubTools(QDir(root).filePath(QStringLiteral("nope")), QString()).ok());
        put(root, QStringLiteral("toolchain/prospero-pub-cmd.exe"), "exe");
        PubToolchain t = locatePubTools(root, QString());
        QVERIFY(t.ok());
        QCOMPARE(QFileInfo(t.exe).fileName(), kPubCmdExeName);
        QCOMPARE(QDir::cleanPath(t.toolkitRoot), QDir::cleanPath(root));
        QCOMPARE(t.warnings.size(), 2); // no libScePubTools.dll, no ext folder
        put(root, QStringLiteral("toolchain/libScePubTools.dll"), "");
        QDir().mkpath(QDir(root).filePath(QStringLiteral("toolchain/ext")));
        put(root, QStringLiteral("toolchain/patch-manifest.json"), "{\"profile\":\"test-profile\"}");
        t = locatePubTools(QDir(root).filePath(QStringLiteral("toolchain/prospero-pub-cmd.exe")), QString());
        QVERIFY(t.warnings.isEmpty());
        QCOMPARE(t.profile, QStringLiteral("test-profile"));
        QVERIFY(locatePubTools(QString(), QDir(root).filePath(QStringLiteral("toolchain"))).ok()); // environment fallback
        put(root, QStringLiteral("bin2/other.exe"), "exe");
        QVERIFY(!locatePubTools(QDir(root).filePath(QStringLiteral("bin2/other.exe")), QString()).ok());
        QVERIFY(locateDds2png(t, QString()).isEmpty());
        put(root, QStringLiteral("prospero-dds2png.exe"), "exe");
        QCOMPARE(QFileInfo(locateDds2png(t, QString())).fileName(), kDds2pngExeName);
        QVERIFY(locateDds2png(t, QDir(root).filePath(QStringLiteral("missing.exe"))).isEmpty());
#ifdef Q_OS_WIN
        // The three runtime libraries count as present next to the tool as well as in the system folder.
        const QStringList runtime{QStringLiteral("msvcp140.dll"), QStringLiteral("vcruntime140.dll"), QStringLiteral("vcruntime140_1.dll")};
        for (const QString& name : missingVcRuntimeDlls(dir(QStringLiteral("no-runtime"))))
            QVERIFY2(runtime.contains(name), qPrintable(name));
        const QString withRuntime = dir(QStringLiteral("with-runtime"));
        for (const QString& name : runtime)
            QVERIFY(put(withRuntime, name, "dll"));
        QCOMPARE(missingVcRuntimeDlls(withRuntime), QStringList());
#else
        QVERIFY(missingVcRuntimeDlls(QString()).isEmpty());
#endif
        Env env;
        const auto ready = env.deps.probe(QStringLiteral("sony.pubcmd"), env.values({{keys::kPubToolsPath, root}}));
        QCOMPARE(ready.status, DependencyStatus::Ready);
        QCOMPARE(env.deps.probe(QStringLiteral("sony.dds2png"), env.values({{keys::kPubToolsPath, root}})).status, DependencyStatus::Ready);
        const auto missing = env.deps.probe(QStringLiteral("sony.pubcmd"), env.values({{keys::kPubToolsPath, QDir(root).filePath(QStringLiteral("x"))}}));
        QVERIFY(missing.status != DependencyStatus::Ready);
        QVERIFY(!missing.howToFix.isEmpty());
    }

    // The Settings > Tools row shows the toolkit's problems and warnings in
    // the interface language; the build jobs keep the English texts (their
    // errors are English like every engine message). Whether the VC++ runtime
    // is missing is a flag, not a word in the text.
    void pubToolsRowIsInTheInterfaceLanguage()
    {
        const QString res = dir(QStringLiteral("tools-language"));
        const QJsonObject strings{
            {QStringLiteral("Expected %1, but %2 was chosen."), QStringLiteral("Erwartet: %1, gewählt: %2.")},
            {QStringLiteral("libScePubTools.dll was not found next to %1; the tool may not start."),
             QStringLiteral("libScePubTools.dll fehlt neben %1.")},
            {QStringLiteral("%1 was not found at %2 (%3). Choose your own copy in Settings > Tools."),
             QStringLiteral("%1 fehlt in %2 (%3).")},
            {QStringLiteral("Settings > Tools"), QStringLiteral("Einstellungen > Tools")},
            {QStringLiteral("Choose your own prospero-pub-cmd.exe in Settings > Tools. The app does not include or download Sony "
                            "software."),
             QStringLiteral("Wähle deine eigene prospero-pub-cmd.exe in Einstellungen > Tools.")}};
        QVERIFY(put(res, QStringLiteral("de.json"),
                    QJsonDocument(QJsonObject{{QStringLiteral("code"), QStringLiteral("de")},
                                              {QStringLiteral("name"), QStringLiteral("Deutsch")},
                                              {QStringLiteral("englishName"), QStringLiteral("German")},
                                              {QStringLiteral("strings"), strings}})
                        .toJson()));
        i18n::configure(res, {});
        const auto english = qScopeGuard([] {
            i18n::load(QStringLiteral("en"));
            i18n::configure({}, {});
        });
        QVERIFY(i18n::load(QStringLiteral("de")));

        const QString root = dir(QStringLiteral("tk-language"));
        QVERIFY(put(root, QStringLiteral("toolchain/prospero-pub-cmd.exe"), "exe"));
        QDir().mkpath(QDir(root).filePath(QStringLiteral("toolchain/ext")));
        QVERIFY(put(root, QStringLiteral("toolchain/other.exe"), "exe"));
        Env env;
        // A warning (no libScePubTools.dll): the tool is ready, the row says why it may not start.
        const PubToolchain warned = locatePubTools(root, QString());
        QVERIFY(warned.ok());
        QVERIFY(!warned.runtimeMissing);
        QCOMPARE(warned.warnings, QStringList{QStringLiteral("libScePubTools.dll was not found next to prospero-pub-cmd.exe; the tool may not start.")});
        const auto ready = env.deps.probe(QStringLiteral("sony.pubcmd"), env.values({{keys::kPubToolsPath, root}}));
        QCOMPARE(ready.status, DependencyStatus::Ready);
        QCOMPARE(ready.detail, QStringLiteral("libScePubTools.dll fehlt neben prospero-pub-cmd.exe."));
        // A problem: the job's text stays English, the row is German.
        const QString other = QDir(root).filePath(QStringLiteral("toolchain/other.exe"));
        const PubToolchain wrong = locatePubTools(other, QString());
        QVERIFY(!wrong.ok());
        QVERIFY(!wrong.runtimeMissing);
        QCOMPARE(wrong.problems, QStringList{QStringLiteral("Expected prospero-pub-cmd.exe, but other.exe was chosen.")});
        const auto error = env.deps.probe(QStringLiteral("sony.pubcmd"), env.values({{keys::kPubToolsPath, other}}));
        QCOMPARE(error.status, DependencyStatus::Error);
        QCOMPARE(error.detail, QStringLiteral("Erwartet: prospero-pub-cmd.exe, gewählt: other.exe."));
        QCOMPARE(error.howToFix, QStringLiteral("Wähle deine eigene prospero-pub-cmd.exe in Einstellungen > Tools."));
        const QString nowhere = QDir(root).filePath(QStringLiteral("nowhere"));
        const auto missing = env.deps.probe(QStringLiteral("sony.pubcmd"), env.values({{keys::kPubToolsPath, nowhere}}));
        QCOMPARE(missing.status, DependencyStatus::Missing);
        // The place is in the interface language too; the job's text keeps it English.
        const QString nowhereShown = QDir::toNativeSeparators(nowhere);
        QCOMPARE(missing.detail, QStringLiteral("prospero-pub-cmd.exe fehlt in %1 (Einstellungen > Tools).").arg(nowhereShown));
        const PubToolchain notThere = locatePubTools(nowhere, QString());
        QCOMPARE(notThere.problems,
                 QStringList{QStringLiteral("prospero-pub-cmd.exe was not found at %1 (Settings > Tools). Choose your own copy "
                                            "in Settings > Tools.")
                                 .arg(nowhereShown)});
        // The environment variable is a name, spelt as it is in every language.
        const PubToolchain fromEnv = locatePubTools(QString(), nowhere);
        QCOMPARE(fromEnv.shownProblems,
                 QStringList{QStringLiteral("prospero-pub-cmd.exe fehlt in %1 (%2).").arg(nowhereShown, kPubToolsEnvVar)});
        QCOMPARE(fromEnv.problems.size(), 1);
        QVERIFY(fromEnv.problems.first().contains(QStringLiteral("(%1)").arg(kPubToolsEnvVar)));
    }

    void sourceStagersAndAppRoot()
    {
        unregisterSourceStagers();
        QVERIFY(!sourceStagerFor(QStringLiteral("game.exfat")));
        registerSourceStager(std::make_shared<FakeStager>());
        QVERIFY(sourceStagerFor(QStringLiteral("C:/x/GAME.EXFAT")));
        QVERIFY(!sourceStagerFor(QStringLiteral("game.ffpkg")));
        unregisterSourceStagers();

        const QString d = dir(QStringLiteral("approot"));
        QDir().mkpath(QDir(d).filePath(QStringLiteral("a/b/PPSA01234-app/sce_sys")));
        QDir().mkpath(QDir(d).filePath(QStringLiteral("z/sce_sys_not")));
        QCOMPARE(QDir::cleanPath(findAppRoot(d, 3)), QDir::cleanPath(QDir(d).filePath(QStringLiteral("a/b/PPSA01234-app"))));
        QVERIFY(findAppRoot(d, 2).isEmpty());
        const QString g = dir(QStringLiteral("g"));
        QDir().mkpath(QDir(g).filePath(QStringLiteral("Game")));
        QCOMPARE(defaultOutputFolder(QDir(g).filePath(QStringLiteral("Game")), QString()), QDir(g).filePath(QStringLiteral("Game-pkg")));
        QCOMPARE(defaultOutputFolder(QDir(g).filePath(QStringLiteral("img.exfat")), QString()), QDir(g).filePath(QStringLiteral("img-pkg")));
        QCOMPARE(defaultOutputFolder(QDir(g).filePath(QStringLiteral("Game")), d), QFileInfo(d).absoluteFilePath());
    }
    // GitHub #95: a DLC folder is walked in place as a root folder of the game.
    void scannerMountsAFolderAsARootFolder()
    {
        const QString game = dir(QStringLiteral("mount/game"));
        const QString dlc = dir(QStringLiteral("mount/dlc"));
        QVERIFY(put(game, QStringLiteral("sce_sys/param.json"), "{}"));
        QVERIFY(put(game, QStringLiteral("zzz.bin"), "z"));
        QVERIFY(put(dlc, QStringLiteral("sce_sys/param.json"), "{}"));
        QVERIFY(put(dlc, QStringLiteral("sce_sys/about/x.sprx"), "x")); // only the game's own sce_sys/about is the SDK's
        QVERIFY(put(dlc, QStringLiteral("Thumbs.db"), "junk"));
        QVERIFY(put(dlc, QStringLiteral("data/a.pak"), "a"));
        ScanOptions so;
        so.mounts.emplace_back(QStringLiteral("addcont3"), dlc);
        auto r = scanSource({game}, so, {});
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().message));
        QStringList rels;
        for (const ScannedFile& f : r->files)
            rels << f.rel;
        // In walk order, as if the folder were the game's addcont3.
        QCOMPARE(rels, (QStringList{QStringLiteral("addcont3/data/a.pak"), QStringLiteral("addcont3/sce_sys/about/x.sprx"),
                                    QStringLiteral("addcont3/sce_sys/param.json"), QStringLiteral("sce_sys/param.json"),
                                    QStringLiteral("zzz.bin")}));
        QCOMPARE(QDir::cleanPath(r->findFile(QStringLiteral("addcont3/data/a.pak"))->absPath),
                 QDir::cleanPath(QDir(dlc).filePath(QStringLiteral("data/a.pak"))));
        QVERIFY(r->hasFileUnder(QStringLiteral("addcont3")));
        QVERIFY(std::any_of(r->excluded.begin(), r->excluded.end(),
                            [](const ExcludedEntry& e) { return e.rel == u"addcont3/Thumbs.db"; }));
        // A name the game already has (any letter case) is refused; a missing folder too.
        QVERIFY(QDir().mkpath(QDir(game).filePath(QStringLiteral("AddCont3"))));
        QCOMPARE(errorOf(scanSource({game}, so, {})).code, ErrorCode::AlreadyExists);
        so.mounts = {{QStringLiteral("addcont4"), QDir(dlc).filePath(QStringLiteral("nope"))}};
        QCOMPARE(errorOf(scanSource({game}, so, {})).code, ErrorCode::NotFound);
    }

    void dlcEmuIniEntriesAreAppended()
    {
        DlcMount m;
        m.contentId = QStringLiteral("UP0000-PPSA01234_00-DLCALPHA00000001");
        m.mountFolder = QStringLiteral("addcont0");
        const QByteArray entry = "[PSAC]\r\ncontent_id=UP0000-PPSA01234_00-DLCALPHA00000001\r\ndownload_status=INSTALLED\r\n"
                                 "mount_point=/app0/addcont0\r\n";
        QCOMPARE(dlcEmuIniWith({}, {m}), entry);
        QCOMPARE(dlcEmuIniWith("\r\n", {m}), QByteArray("\r\n") + entry); // only blank space before
        // The game's bytes are kept (comments too); a missing last line end is added.
        QCOMPARE(dlcEmuIniWith("# mine\r\n[PSAC]\r\ncontent_id=X", {m}),
                 QByteArray("# mine\r\n[PSAC]\r\ncontent_id=X\r\n\r\n") + entry);
        QCOMPARE(dlcEmuIniWith("[PSAC]\r\ncontent_id=X\r\n\r\n", {m}), QByteArray("[PSAC]\r\ncontent_id=X\r\n\r\n") + entry);
        QCOMPARE(dlcEmuIniWith("[PSAC]\r\ncontent_id=X\r\n", {}), QByteArray("[PSAC]\r\ncontent_id=X\r\n"));
        // What the app's DLC emulator parser reads back.
        const DlcEmuIni back = parseDlcEmuIni(dlcEmuIniWith("[PSAC]\ncontent_id=UP0000-PPSA01234_00-GAMEOWNENTRY0001\n", {m}));
        QCOMPARE(back.entries.size(), size_t(2));
        QCOMPARE(back.entries[1].contentId, m.contentId);
        QCOMPARE(back.entries[1].mountFolder(), QStringLiteral("addcont0"));
        QCOMPARE(back.entries[1].downloadStatus, QStringLiteral("INSTALLED"));
    }
};

QTEST_GUILESS_MAIN(TstFpkgRules)
#include "tst_fpkg_rules.moc"
