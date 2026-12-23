// The window side of PS5 Backport GUI 0.3.6 in app/backport/BackportCore: the
// settings file shared with that program (console, saved consoles, fpkg-cli),
// game packages (.pkg), the SDK read from eboot.bin, the ledger's states, the
// preflight rules, the library list and the support ZIP. The expected texts
// and results are what that program's own modules give for the same input.
// Synthetic files only; the user's real settings and ledger are never touched.

#include "app/backport/BackportCore.h"
#include "app/backport/BackportHost.h"
#include "core/Zip.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

#include <memory>

using namespace fw::bp;

namespace {

bool writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// The program writes the file with the system's line ends.
QByteArray systemLines(QByteArray text)
{
#ifdef Q_OS_WIN
    text.replace("\n", "\r\n");
#endif
    return text;
}

QString sha(const QByteArray& data) { return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex()); }

// JSON as a literal, with ' for each " in it.
QByteArray json(const char* text) { return QByteArray(text).replace('\'', '"'); }

const QByteArray kGameParam = json("{\n"
    " 'contentId': 'UP0000-PPSA01234_00-GAME000000000000',\n"
    " 'titleId': 'PPSA01234',\n"
    " 'contentVersion': '01.002.003',\n"
    " 'applicationCategoryType': 0,\n"
    " 'sdkVersion': '0x0900000000000000',\n"
    " 'requiredSystemSoftwareVersion': '0x0940000000000000',\n"
    " 'localizedParameters': {'defaultLanguage': 'en-US', 'en-US': {'titleName': 'Test Game'}}\n"
    "}");

struct Package {
    QByteArray magic = "\x7f" "FIH";
    bool isSigned = false, plaintext = true;
    QByteArray param = {};
    qsizetype size = 20000, paramAt = 8000;
    QByteArray bytes() const
    {
        QByteArray b(size, '\0');
        b.replace(0, 4, magic);
        b[5] = isSigned ? 1 : 0;
        qToLittleEndian<quint64>(0x1000, b.data() + 0x20);
        for (int i = 0; i < 32; ++i)
            b[0x30 + i] = char(i);
        if (plaintext)
            b.replace(0x1370, 16, "PPRPLAIN-NOAUTH!");
        b.replace(paramAt, param.size(), param);
        return b;
    }
};

// A PS5 eboot.bin that declares SDK `major`.00 (BCD; its SCE_PROCESS_PARAM segment).
QByteArray ebootWithSdk(quint8 major)
{
    QByteArray b(0x400, '\0');
    b.replace(0, 6, QByteArray("\x7f" "ELF\x02\x01", 6));
    qToLittleEndian<quint64>(0x40, b.data() + 0x20); // e_phoff
    qToLittleEndian<quint16>(0x38, b.data() + 0x36); // e_phentsize
    qToLittleEndian<quint16>(1, b.data() + 0x38);    // e_phnum
    qToLittleEndian<quint32>(0x61000001, b.data() + 0x40);
    qToLittleEndian<quint64>(0x200, b.data() + 0x48);
    qToLittleEndian<quint64>(0x50, b.data() + 0x60);
    qToLittleEndian<quint64>(0x50, b.data() + 0x68);
    qToLittleEndian<quint32>(0x50, b.data() + 0x200);
    b.replace(0x208, 4, "ORBI");
    qToLittleEndian<quint32>(quint32(major) << 24, b.data() + 0x214);
    return b;
}

} // namespace

class TestBackportCore536 : public QObject {
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> m_root;

    QString at(const QString& rel) const { return QDir(m_root->path()).filePath(rel); }
    QString settingsFile() const { return at(QStringLiteral("cfg/settings.json")); }

private slots:
    void init()
    {
        m_root = std::make_unique<QTemporaryDir>();
        QVERIFY(m_root->isValid());
        qputenv("D97BETA_CONFIG_DIR", QDir::toNativeSeparators(at(QStringLiteral("cfg"))).toUtf8());
        qputenv("D97BETA_DATA_DIR", QDir::toNativeSeparators(at(QStringLiteral("data"))).toUtf8());
        qputenv("D97BETA_ENGINE_HOME", QDir::toNativeSeparators(at(QStringLiteral("home"))).toUtf8());
        qunsetenv("D97_FPKG_CLI");
        qunsetenv("FW_FPKG_CLI");
        QVERIFY(QDir().mkpath(at(QStringLiteral("cfg"))));
        QVERIFY(folders().settingsPath.startsWith(QDir::fromNativeSeparators(m_root->path()), Qt::CaseInsensitive));
    }

    // ---- settings ----------------------------------------------------------

    void newSettingsFileIsWhatTheProgramWrites()
    {
        Settings s;
        s.consoleFw = QStringLiteral("5");
        s.consoleModel = QStringLiteral("pro");
        s.consoleName = QStringLiteral("  Living   room ");
        s.consoles = {{QStringLiteral("Living room"), QStringLiteral("5.00"), QStringLiteral("pro")}};
        s.fpkgCli = QStringLiteral(" D:\\t\\fpkg-cli.exe ");
        s.updatePkg = true;
        QString error;
        QVERIFY2(saveSettings(s, AllSettingsKeys, &error), qPrintable(error));
        QCOMPARE(readFile(settingsFile()), systemLines(json("{\n"
            " 'schema': 1,\n"
            " 'scan_roots': [],\n"
            " 'output_dir': '',\n"
            " 'backup_dir': '',\n"
            " 'scan_depth': 6,\n"
            " 'klog_ip': '',\n"
            " 'klog_port': 3232,\n"
            " 'klog_reconnect_ms': 1000,\n"
            " 'klog_max_lines': 5000,\n"
            " 'geometry': '',\n"
            " 'console_fw': '5.00',\n"
            " 'console_model': 'pro',\n"
            " 'console_name': 'Living room',\n"
            " 'consoles': [\n"
            "  {\n"
            "   'name': 'Living room',\n"
            "   'firmware': '5.00',\n"
            "   'model': 'pro'\n"
            "  }\n"
            " ],\n"
            " 'fpkg_cli': 'D:\\\\t\\\\fpkg-cli.exe',\n"
            " 'update_pkg': true\n"
            "}")));
        SettingsFile state = SettingsFile::Missing;
        const Settings back = loadSettings(&state);
        QCOMPARE(state, SettingsFile::Ok);
        QCOMPARE(back.consoleFw, QStringLiteral("5.00"));
        QCOMPARE(back.consoleModel, QStringLiteral("pro"));
        QCOMPARE(back.consoleName, QStringLiteral("Living room"));
        QCOMPARE(back.consoles, s.consoles);
        QCOMPARE(back.fpkgCli, QStringLiteral("D:\\t\\fpkg-cli.exe"));
        QVERIFY(back.updatePkg);
    }

    // A save changes the asked keys and nothing else: not the order of the
    // keys, the spelling of a number, or a key only a newer version knows.
    void saveChangesOnlyTheAskedKeys()
    {
        QVERIFY(writeFile(settingsFile(), (json("{'future': {'b': 5.0, 'a': [12345678901234567890123, null]}, 'schema': 7,\n"
            " 'scan_depth': 3, 'klog_ip': '192.168.0.2', 'output_dir': 'D:\\\\out', 'text': '\\u00e9 \\ud83d\\ude00\\u0001'}"))));
        Settings s;
        s.updatePkg = true;
        s.outputDir = QStringLiteral("E:\\other");
        s.consoleFw = QStringLiteral("9.00");
        QVERIFY(saveSettings(s, PackagesKey, nullptr));
        QCOMPARE(readFile(settingsFile()), systemLines(json("{\n"
            " 'schema': 7,\n"
            " 'scan_roots': [],\n"
            " 'output_dir': 'D:\\\\out',\n"
            " 'backup_dir': '',\n"
            " 'scan_depth': 3,\n"
            " 'klog_ip': '192.168.0.2',\n"
            " 'klog_port': 3232,\n"
            " 'klog_reconnect_ms': 1000,\n"
            " 'klog_max_lines': 5000,\n"
            " 'geometry': '',\n"
            " 'console_fw': '',\n"
            " 'console_model': '',\n"
            " 'console_name': '',\n"
            " 'consoles': [],\n"
            " 'fpkg_cli': '',\n"
            " 'update_pkg': true,\n"
            " 'future': {\n"
            "  'b': 5.0,\n"
            "  'a': [\n"
            "   12345678901234567890123,\n"
            "   null\n"
            "  ]\n"
            " },\n"
            " 'text': '") + "\xC3\xA9 \xF0\x9F\x98\x80\\u0001\"\n}"));
        QVERIFY(saveSettings(s, ConsoleKey, nullptr));
        QCOMPARE(loadSettings().consoleFw, QStringLiteral("9.00"));
        QCOMPARE(loadSettings().outputDir, QStringLiteral("D:\\out"));
        QVERIFY(loadSettings().updatePkg);
    }

    void oldFileLosesTheRetiredKeysOnly()
    {
        QVERIFY(writeFile(settingsFile(), json("{'scan_depth': 4, 'pro_fix': true, 'pssr2': true, 'mine': 1}")));
        QVERIFY(saveSettings(Settings(), PackagesKey, nullptr));
        const QJsonObject o = QJsonDocument::fromJson(readFile(settingsFile())).object();
        QCOMPARE(o.value(QStringLiteral("schema")).toInt(), 1);
        QCOMPARE(o.value(QStringLiteral("scan_depth")).toInt(), 4);
        QCOMPARE(o.value(QStringLiteral("mine")).toInt(), 1);
        QVERIFY(!o.contains(QStringLiteral("pro_fix")) && !o.contains(QStringLiteral("pssr2")));
    }

    // One value of the wrong type never costs the user the others.
    void eachKeyIsCheckedOnItsOwn()
    {
        QVERIFY(writeFile(settingsFile(), json("{'scan_roots': ['', 3, 'D:\\\\a'], 'output_dir': 5, 'backup_dir': 'D:\\\\b', 'scan_depth': 5.0,\n"
            "            'console_fw': 'abc', 'console_model': 'PRO', 'console_name': [], 'fpkg_cli': null, 'update_pkg': 1,\n"
            "            'consoles': [{'name': 'A', 'firmware': '9', 'model': 'slim'}, {'firmware': '9.00', 'name': ' A ', 'model': 'slim'},\n"
            "                         {'name': 'no firmware'}, 5, {'firmware': '4.51', 'model': 'weird', 'name': 7}]}")));
        SettingsFile state = SettingsFile::Missing;
        const Settings s = loadSettings(&state);
        QCOMPARE(state, SettingsFile::Ok);
        QCOMPARE(s.scanRoots, QStringList{QStringLiteral("D:\\a")});
        QCOMPARE(s.outputDir, QString());
        QCOMPARE(s.backupDir, QStringLiteral("D:\\b"));
        QCOMPARE(s.scanDepth, 6);
        QVERIFY(s.consoleFw.isEmpty() && s.consoleModel.isEmpty() && s.consoleName.isEmpty() && s.fpkgCli.isEmpty() && !s.updatePkg);
        const QList<Console> expected = {{QStringLiteral("A"), QStringLiteral("9.00"), QStringLiteral("slim")},
                                         {QString(), QStringLiteral("4.51"), QString()}};
        QCOMPARE(s.consoles, expected);

        QVERIFY(writeFile(settingsFile(), json("{'scan_depth': 99999999999999999999999}")));
        QCOMPARE(loadSettings().scanDepth, 12);
        QVERIFY(writeFile(settingsFile(), json("{'scan_depth': -4}")));
        QCOMPARE(loadSettings().scanDepth, 1);
    }

    void consolesAreCappedAndCleaned()
    {
        Settings s;
        for (int i = 0; i < 20; ++i)
            s.consoles << Console{QString::number(i), QStringLiteral("%1.00").arg(i % 12 + 1), QString()};
        QVERIFY(saveSettings(s, ConsoleKey, nullptr));
        QCOMPARE(loadSettings().consoles.size(), kMaxConsoles);
        // The name is cut in characters: 40 of them, never half of one.
        const QString smile = QString::fromUcs4(U"\U0001F600");
        const auto c = cleanConsole({smile.repeated(50), QStringLiteral("9"), {}});
        QVERIFY(c);
        QCOMPARE(c->name, smile.repeated(kMaxConsoleName));
        QVERIFY(!cleanConsole({QStringLiteral("x"), QString(), {}}));
    }

    void consoleLabels()
    {
        const QString dot = QStringLiteral(" \u00b7 ");
        QCOMPARE(consoleLabel({QStringLiteral("Den"), QStringLiteral("9.00"), QStringLiteral("pro")}),
                 QStringLiteral("Den") + dot + QStringLiteral("FW 9.00") + dot + QStringLiteral("PS5 Pro"));
        QCOMPARE(consoleLabel({QString(), QStringLiteral("4.03"), QString()}), QStringLiteral("FW 4.03") + dot + QStringLiteral("Model not set"));
        QCOMPARE(consoleModelText(QStringLiteral("ps5")), QStringLiteral("PS5 (original)"));
        QCOMPARE(consoleModelText(QStringLiteral("slim")), QStringLiteral("PS5 Slim"));
    }

    void damagedSettingsFileIsKeptBeside_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::newRow("cut short") << (json("{'scan_roots': ['D:"));
        QTest::newRow("a list") << QByteArray("[1, 2]");
        QTest::newRow("not UTF-8") << QByteArray("{\"a\": \"\xff\"}");
        QTest::newRow("nested too deeply") << (json("{'a': ")) + QByteArray(300, '[') + QByteArray(300, ']') + "}";
    }
    void damagedSettingsFileIsKeptBeside()
    {
        QFETCH(QByteArray, bytes);
        QVERIFY(writeFile(settingsFile(), bytes));
        SettingsFile state = SettingsFile::Missing;
        QString error;
        Settings s = loadSettings(&state, &error);
        QCOMPARE(state, SettingsFile::Damaged);
        QCOMPARE(settingsProblem(state, error),
                 QStringLiteral("The settings file (%1) is damaged (not the expected JSON), so this run uses the default settings. When settings "
                                "are next saved it is kept beside the new one as settings.json.damaged-<time>: your folders may still be "
                                "readable in it.")
                     .arg(QDir::toNativeSeparators(folders().settingsPath)));
        QCOMPARE(readFile(settingsFile()), bytes); // reading changes nothing
        s.outputDir = QStringLiteral("D:\\out");
        QVERIFY2(saveSettings(s, ScanDepthKey, &error), qPrintable(error));
        QCOMPARE(loadSettings(&state).outputDir, QStringLiteral("D:\\out")); // every key was written: there was nothing to merge into
        QCOMPARE(state, SettingsFile::Ok);
        const QStringList kept = QDir(at(QStringLiteral("cfg"))).entryList({QStringLiteral("settings.json.damaged-*")}, QDir::Files);
        QCOMPARE(kept.size(), 1);
        QCOMPARE(readFile(at(QStringLiteral("cfg/") + kept.first())), bytes);
    }

    void unreadableSettingsFileIsNeverReplaced()
    {
        // A folder in its place: there, and not readable as a file.
        QVERIFY(QDir().mkpath(settingsFile() + QStringLiteral("/inside")));
        SettingsFile state = SettingsFile::Missing;
        QString error;
        (void)loadSettings(&state, &error);
        QCOMPARE(state, SettingsFile::Unreadable);
        QVERIFY(!error.isEmpty());
        QVERIFY(settingsProblem(state, error).endsWith(QStringLiteral("nothing is saved over it until it can be read again.")));
        QString why;
        QVERIFY(!saveSettings(Settings(), AllSettingsKeys, &why));
        QVERIFY2(why.contains(QStringLiteral("it was left as it is")), qPrintable(why));
        QVERIFY(QFileInfo(settingsFile() + QStringLiteral("/inside")).isDir());
        QVERIFY(settingsProblem(SettingsFile::Ok, {}).isEmpty() && settingsProblem(SettingsFile::Missing, {}).isEmpty());
    }

    // ---- game packages -----------------------------------------------------

    void packageProblems_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QString>("problem");
        const Package game{.param = kGameParam};
        QTest::newRow("game") << game.bytes() << QStringLiteral("fih") << QString();
        QTest::newRow("retail") << Package{.isSigned = true, .plaintext = false}.bytes() << QStringLiteral("fih")
                                << QStringLiteral("x.pkg is a retail (signed, encrypted) package. Retail packages cannot be read on a PC; only fake "
                                                  "packages (FPKG, made from a dump) can be used. Dump the game from a console instead.");
        QTest::newRow("delta") << Package{.magic = "\x7f" "LIH"}.bytes() << QStringLiteral("lih")
                               << QStringLiteral("x.pkg is an update (delta) package: it only holds what changed and cannot be read on its own. "
                                                 "Use the game's full package.");
        QTest::newRow("PS4") << Package{.magic = "\x7f" "CNT"}.bytes() << QStringLiteral("ps4")
                             << QStringLiteral("x.pkg is a PS4 package. This program backports PS5 games.");
        QTest::newRow("other") << Package{.magic = "PK\x03\x04"}.bytes() << QStringLiteral("unknown")
                               << QStringLiteral("x.pkg is not a PS5 package (no FIH header).");
        QTest::newRow("cut") << game.bytes().left(4095) << QStringLiteral("small") << QStringLiteral("x.pkg is not a PS5 package (no FIH header).");
        QTest::newRow("empty") << QByteArray() << QStringLiteral("small") << QStringLiteral("x.pkg is not a PS5 package (no FIH header).");
    }
    void packageProblems()
    {
        QFETCH(QByteArray, bytes);
        QFETCH(QString, kind);
        QFETCH(QString, problem);
        const QString path = at(QStringLiteral("x.pkg"));
        QVERIFY(writeFile(path, bytes));
        QVERIFY(isPackagePath(path));
        const PackageHeader h = readPackageHeader(path);
        QCOMPARE(h.kind, kind);
        QCOMPARE(h.size, qint64(bytes.size()));
        QCOMPARE(packageProblem(path), problem);
        if (problem.isEmpty()) {
            QVERIFY(h.plaintext && !h.isSigned);
            QCOMPARE(h.digest, bytes.mid(0x30, 32));
        }
    }

    void packagePaths()
    {
        QVERIFY(writeFile(at(QStringLiteral("A.PKG")), "x"));
        QVERIFY(QDir().mkpath(at(QStringLiteral("folder.pkg"))));
        QVERIFY(isPackagePath(at(QStringLiteral("A.PKG"))));
        QVERIFY(!isPackagePath(at(QStringLiteral("folder.pkg"))));
        QVERIFY(!isPackagePath(at(QStringLiteral("none.pkg"))));
        QCOMPARE(readPackageHeader(at(QStringLiteral("none.pkg"))).kind, QStringLiteral("unreadable"));
        QVERIFY(packageProblem(at(QStringLiteral("none.pkg"))).startsWith(QStringLiteral("none.pkg could not be read (")));
    }

    void packageRow()
    {
        const QString path = at(QStringLiteral("g/Some name.pkg"));
        QVERIFY(writeFile(path, Package{.param = kGameParam}.bytes()));
        const Game g = readGame(path, {});
        QVERIFY(g.isPackage);
        QCOMPARE(g.titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(g.title, QStringLiteral("Test Game"));
        QCOMPARE(g.version, QStringLiteral("01.002.003"));
        QCOMPARE(g.sdk, QStringLiteral("9.00"));
        QCOMPARE(g.fw, QStringLiteral("9.40"));
        QVERIFY(g.error.isEmpty());
        QCOMPARE(g.notes, QStringList{QStringLiteral("Game package (.pkg): the build takes out only the files it needs (needs fpkg-cli)")});
        QVERIFY(!ebootCanRaise(g));
        Game copy = g;
        QVERIFY(!liftSdkFromEboot(copy));

        // Nothing to read inside: the file's name says what it can.
        const QString bare = at(QStringLiteral("g/Moon Game PPSA55555 01.000.001.pkg"));
        QVERIFY(writeFile(bare, Package{.plaintext = false, .param = kGameParam}.bytes()));
        const Game b = readGame(bare, {});
        QCOMPARE(b.titleId, QStringLiteral("PPSA55555"));
        QCOMPARE(b.title, QStringLiteral("Moon Game"));
        QCOMPARE(b.notes.size(), 2);
        QCOMPARE(b.notes.first(), QStringLiteral("Its details cannot be read without unpacking it; the build reads them from the package"));

        const QString retail = at(QStringLiteral("g/retail.pkg"));
        QVERIFY(writeFile(retail, Package{.isSigned = true}.bytes()));
        QVERIFY(readGame(retail, {}).error.startsWith(QStringLiteral("retail.pkg is a retail")));
    }

    // The search looks at the file's end in blocks; an object that lies across
    // the edge of two of them is found, and a crafted tail of braces ends.
    void paramJsonAcrossBlocks()
    {
        constexpr qsizetype block = 8 << 20;
        const qsizetype key = kGameParam.indexOf("\"contentId\"");
        for (const qsizetype shift : {qsizetype(-5), qsizetype(0), qsizetype(40)}) {
            const QString path = at(QStringLiteral("s%1.pkg").arg(shift));
            const qsizetype size = block + 200000, edge = size - block;
            QVERIFY(writeFile(path, Package{.param = kGameParam, .size = size, .paramAt = edge - key + shift}.bytes()));
            QCOMPARE(packageParamJson(path).value(QStringLiteral("titleId")).toString(), QStringLiteral("PPSA01234"));
        }
        QByteArray braces = Package{.size = 400000}.bytes();
        for (qsizetype i = 0x2000; i < braces.size() - 20; i += 20)
            braces.replace(i, 20, "{{{{{{{{{\"contentId\"");
        QVERIFY(writeFile(at(QStringLiteral("braces.pkg")), braces));
        QVERIFY(packageParamJson(at(QStringLiteral("braces.pkg"))).isEmpty());
    }

    void scanFindsPackages()
    {
        auto put = [this](const char* name, const QByteArray& data) { return writeFile(at(QLatin1String(name)), data); };
        QVERIFY(put("lib/game.pkg", Package{.param = kGameParam}.bytes()));
        QVERIFY(put("lib/addon.pkg", Package{.param = json("{'contentId': 'x', 'contentVersion': '01.000.000'}")}.bytes()));
        QVERIFY(put("lib/ps4.pkg", Package{.magic = "\x7f" "CNT"}.bytes()));
        QVERIFY(put("lib/retail.pkg", Package{.isSigned = true}.bytes()));
        QVERIFY(put("lib/folder/eboot.bin", "x"));
        QVERIFY(put("lib/folder/inside.pkg", Package{.param = kGameParam}.bytes()));
        const auto names = [](const QStringList& paths) {
            QStringList out;
            for (const QString& p : paths)
                out << QFileInfo(p).fileName();
            return out;
        };
        const QString lib = at(QStringLiteral("lib"));
        QCOMPARE(names(discoverGames({lib}, 6, {})), (QStringList{QStringLiteral("folder"), QStringLiteral("game.pkg"), QStringLiteral("retail.pkg")}));
        // A package added on its own is listed whatever it is (its row says why
        // it cannot be built), once, and not from an excluded folder.
        const QString ps4 = lib + QStringLiteral("/ps4.pkg");
        QCOMPARE(names(discoverGames({ps4, ps4}, 6, {})), QStringList{QStringLiteral("ps4.pkg")});
        QVERIFY(discoverGames({ps4}, 6, {lib}).isEmpty());
    }

    void fpkgCliIsLocated()
    {
#ifdef Q_OS_WIN
        const QString cli = QStringLiteral("fpkg-cli.exe");
#else
        const QString cli = QStringLiteral("fpkg-cli");
#endif
        const QString help = QStringLiteral(" fpkg-cli is the command-line program of PSVIETHOA FPKG Builder (fpkg-cli.exe in its fpkg-cli "
                                            "folder). This program does not include it: choose your own copy under Game packages (.pkg) in the Backport settings, or in Settings > Tools.");
        QString why;
        QVERIFY(locateFpkgCli({}, &why).isEmpty());
        QCOMPARE(why, cli + QStringLiteral(" is not set.") + help);
        const QString none = QDir::toNativeSeparators(at(QStringLiteral("none")));
        QVERIFY(locateFpkgCli(none, &why).isEmpty());
        QCOMPARE(why, QStringLiteral("%1 was not found at %2 (Backport settings).").arg(cli, none) + help);

        const QString program = at(QStringLiteral("tool/fpkg-cli/") + cli), native = QDir::toNativeSeparators(program);
        QVERIFY(writeFile(program, "small"));
        QVERIFY(locateFpkgCli(at(QStringLiteral("tool")), &why).isEmpty());
        QCOMPARE(why, native + QStringLiteral(" is too small to be the self-contained fpkg-cli program (Backport settings)."));
        QVERIFY(writeFile(program, QByteArray(1 << 20, '\0')));
#ifndef Q_OS_WIN
        QVERIFY(locateFpkgCli(program, &why).isEmpty());
        QCOMPARE(why, native + QStringLiteral(" is not marked as executable (chmod +x) (Backport settings)."));
        QVERIFY(QFile::setPermissions(program, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
#endif
        for (const QString& setting : {program, at(QStringLiteral("tool")), QStringLiteral(" \"%1\" ").arg(at(QStringLiteral("tool/fpkg-cli")))}) {
            QCOMPARE(locateFpkgCli(setting, &why), native);
            QVERIFY(why.isEmpty());
        }
        const QString other = at(QStringLiteral("other.exe"));
        QVERIFY(writeFile(other, QByteArray(1 << 20, '\0')));
        QVERIFY(locateFpkgCli(other, &why).isEmpty());
        QCOMPARE(why, QStringLiteral("Expected %1, but other.exe was chosen (Backport settings).").arg(cli));
        // The setting goes first, then the environment variables.
        qputenv("FW_FPKG_CLI", program.toUtf8());
        QCOMPARE(locateFpkgCli(none, nullptr), native);
    }

    // ---- SDK from eboot.bin ------------------------------------------------

    void sdkIsLiftedFromEboot()
    {
        const QString folder = at(QStringLiteral("PPSA01234-app0"));
        QVERIFY(writeFile(folder + QStringLiteral("/sce_sys/param.json"), json("{'titleId': 'PPSA01234', 'sdkVersion': '0x0100000000000000'}")));
        QVERIFY(writeFile(folder + QStringLiteral("/eboot.bin"), ebootWithSdk(0x10)));
        Game g = readGame(folder, {});
        QCOMPARE(g.sdk, QStringLiteral("1.00"));
        QVERIFY(ebootCanRaise(g));
        const qsizetype notes = g.notes.size();
        QVERIFY(liftSdkFromEboot(g));
        QCOMPARE(g.sdk, QStringLiteral("10.00"));
        QCOMPARE(g.notes.size(), notes + 1);
        QCOMPARE(g.notes.last(), QStringLiteral("param.json says SDK 1.00, but eboot.bin is built for SDK 10.00; using eboot.bin"));
        QVERIFY(!ebootCanRaise(g)); // asked once
        QVERIFY(!liftSdkFromEboot(g));

        // Never lowered, and left alone when eboot.bin says nothing.
        for (const QByteArray& eboot : {ebootWithSdk(1), ebootWithSdk(0x99), QByteArray("junk")}) {
            QVERIFY(writeFile(folder + QStringLiteral("/eboot.bin"), eboot));
            Game low = readGame(folder, {});
            QVERIFY(!liftSdkFromEboot(low));
            QCOMPARE(low.sdk, QStringLiteral("1.00"));
        }
    }

    // ---- ledger ------------------------------------------------------------

    void ledgerStates_data()
    {
        QTest::addColumn<QString>("recorded");
        QTest::addColumn<QString>("journal"); // its state; "-": no journal file
        QTest::addColumn<QByteArray>("eboot");
        QTest::addColumn<QString>("state"); // "" : nothing applied
        const QString applied = QStringLiteral("APPLIED"), preparing = QStringLiteral("PREPARING"), running = QStringLiteral("IN_PROGRESS");
        QTest::newRow("applied") << applied << applied << QByteArray("new") << applied;
        QTest::newRow("game copied back") << applied << applied << QByteArray("old") << QString();
        QTest::newRow("no journal, applied") << applied << QStringLiteral("-") << QByteArray("new") << applied;
        QTest::newRow("no journal, copied back") << applied << QStringLiteral("-") << QByteArray("old") << QString();
        QTest::newRow("restore started") << applied << QStringLiteral("RESTORING") << QByteArray("old") << QStringLiteral("RESTORING");
        QTest::newRow("restored") << applied << QStringLiteral("RESTORED") << QByteArray("new") << QString();
        QTest::newRow("preparing, nothing written") << running << preparing << QByteArray("old") << QString();
        QTest::newRow("preparing, files written") << running << preparing << QByteArray("new") << running;
    }
    void ledgerStates()
    {
        QFETCH(QString, recorded);
        QFETCH(QString, journal);
        QFETCH(QByteArray, eboot);
        QFETCH(QString, state);
        const QString game = at(QStringLiteral("game")), file = at(QStringLiteral("backup/journal.json"));
        QVERIFY(writeFile(game + QStringLiteral("/eboot.bin"), eboot));
        const QJsonObject op{{QStringLiteral("rel"), QStringLiteral("EBOOT.bin")}, {QStringLiteral("action"), QStringLiteral("replaced")},
                             {QStringLiteral("new_sha256"), sha("new")}, {QStringLiteral("original_sha256"), sha("old")}};
        if (journal != QLatin1String("-"))
            QVERIFY(writeFile(file, QJsonDocument(QJsonObject{{QStringLiteral("game_dir"), game}, {QStringLiteral("state"), journal},
                                                              {QStringLiteral("ops"), QJsonArray{op}}, {QStringLiteral("created_dirs"), QJsonArray()}})
                                        .toJson()));
        const QJsonObject row{{QStringLiteral("game_dir"), game}, {QStringLiteral("state"), recorded}, {QStringLiteral("journal"), file},
                              {QStringLiteral("files"), QJsonObject{{QStringLiteral("eboot.bin"), sha("new")}}}};
        QVERIFY(writeFile(folders().ledgerPath, QJsonDocument(QJsonObject{{QStringLiteral("applied"), QJsonArray{row, 5}}}).toJson()));
        QString problem;
        const QJsonArray ledger = readLedger(&problem);
        QVERIFY(problem.isEmpty());
        QCOMPARE(ledger.size(), 1);
        QCOMPARE(activeLedgerRecord(game, ledger, true).value(QStringLiteral("state")).toString(), state);
        QCOMPARE(readGame(game, ledger).appliedRecord.value(QStringLiteral("state")).toString(), state);
    }

    void ledgerThatCannotBeReadIsSaid()
    {
        QString problem = QStringLiteral("x");
        QVERIFY(readLedger(&problem).isEmpty());
        QVERIFY(problem.isEmpty()); // no record yet
        QVERIFY(QDir().mkpath(folders().ledgerPath)); // there, and not readable
        QVERIFY(readLedger(&problem).isEmpty());
        QVERIFY2(problem.startsWith(QStringLiteral("The record of applied backports (")) && problem.contains(QStringLiteral("cannot be read right now")),
                 qPrintable(problem));
        QVERIFY(QDir().rmdir(folders().ledgerPath));
        QVERIFY(writeFile(folders().ledgerPath, "{\"applied\": [")); // damaged: the program starts a new one
        QVERIFY(readLedger(&problem).isEmpty());
        QVERIFY(problem.isEmpty());
    }

    // ---- preflight ---------------------------------------------------------

    void preflightAcceptsPackages()
    {
        const QString out = at(QStringLiteral("out")), bak = at(QStringLiteral("bak"));
        const QString game = at(QStringLiteral("game.pkg")), ps4 = at(QStringLiteral("ps4.pkg"));
        QVERIFY(writeFile(game, Package{.param = kGameParam}.bytes()));
        QVERIFY(writeFile(ps4, Package{.magic = "\x7f" "CNT"}.bytes()));
        QString why;
        QVERIFY(locateFpkgCli({}, &why).isEmpty());
        QCOMPARE(preflight(out, bak, {game, ps4}).errors.mid(0, 2),
                 (QStringList{ps4 + QStringLiteral(" is a PS4 package. This program backports PS5 games."),
                              QStringLiteral("Ticked game packages (.pkg) are read with fpkg-cli. ") + why}));
#ifdef Q_OS_WIN
        const QString program = at(QStringLiteral("fpkg-cli.exe"));
#else
        const QString program = at(QStringLiteral("fpkg-cli"));
#endif
        QVERIFY(writeFile(program, QByteArray(1 << 20, '\0')));
        QVERIFY(QFile::setPermissions(program, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const Preflight ok = preflight(out, bak, {game}, nullptr, program);
        QVERIFY2(ok.errors.isEmpty(), qPrintable(ok.errors.join(u'\n')));
    }

    // A refused folder does not hide what is wrong with the games.
    void preflightReportsFoldersAndGames()
    {
        const QString gone = at(QStringLiteral("gone"));
        QCOMPARE(preflight({}, {}, {gone}).errors,
                 (QStringList{QStringLiteral("Backport output folder is not set."), QStringLiteral("Originals backup folder is not set."),
                              gone + QStringLiteral(" is no longer a game folder (no eboot.bin).")}));
#ifdef Q_OS_WIN
        QCOMPARE(preflight(QStringLiteral("\\out"), QStringLiteral("C:bak"), {}).errors,
                 (QStringList{QStringLiteral("Backport output folder must be a full path: \\out"),
                              QStringLiteral("Originals backup folder must be a full path: C:bak")}));
#endif
    }

    // ---- libraries ---------------------------------------------------------

    void libraryListIsPinned()
    {
        QStringList list;
        for (const Variant& v : variants()) {
            QVERIFY(v.sha256.startsWith(v.id));
            list << QStringLiteral("%1 %2 %3 %4").arg(v.id, v.kind).arg(v.size).arg(v.sha256);
        }
        QCOMPARE(list, (QStringList{
                           QStringLiteral("82484486 ampr 218678 8248448608f36d8c937c77bd35b9b5b037b14d781544a14a39491a9bf88bc83b"),
                           QStringLiteral("0aadd31d ampr 303878 0aadd31dbe72c080d18f710fac6faf79d8fc99546c2d622f8d12cadae94a1e37"),
                           QStringLiteral("2feef6a2 ampr 325296 2feef6a2ed2d4a12b4f60a0d29b62bca003b9bce31f2702a008a9d68a93eac83"),
                           QStringLiteral("a0f20f40 playgo 11590 a0f20f40107713523ba1a3a0281fb7c4e238b2b5d3fda9354119352d9393d2f0"),
                           QStringLiteral("f5fdb0ed playgo 18150 f5fdb0ed6cc7413e6dcac79a62e0efd8cfbae04cca0bf932e7a741aed850d213"),
                       }));
    }

    // ---- support ZIP -------------------------------------------------------

    void redaction_data()
    {
        QTest::addColumn<QByteArray>("text");
        QTest::addColumn<QByteArray>("expected");
        auto row = [](const char* name, const char* text, const char* expected) { QTest::newRow(name) << QByteArray(text) << QByteArray(expected); };
        row("home, JSON forms", "C:/Users/Jo/x C:\\\\Users\\\\Jo\\\\y /c/Users/Jo/z file:///C:/Users/Jo/w C:/Users/John/v",
#ifdef Q_OS_WIN
            "~/x ~\\\\y ~/z file:///~/w C:/Users/<user>/v");
#else // a home folder is never written with backslashes there: another account's path, hidden as one
            "~/x C:\\\\Users\\\\<user>\\\\y ~/z file:///~/w C:/Users/<user>/v");
#endif
        row("other accounts", "D:\\Users\\Jane Doe\\x \"C:\\Users\\Jane Doe\" C:\\Users\\Jane is here C:\\Users\\Public\\y",
            "D:\\Users\\<user>\\x \"C:\\Users\\<user>\" C:\\Users\\<user> is here C:\\Users\\Public\\y");
        row("Unix accounts", "/home/joe/x /Users/Shared/y /user/home/1000 /media/pam/usb/z", "/home/<user>/x /Users/Shared/y /user/home/1000 /media/<user>/usb/z");
        row("shares", "\\\\nas\\games\\x \\\\nas\\users\\bob\\y \\\\\?\\C:\\z file://nas/share/w", "\\\\<host>\\<share>\\x \\\\<host>\\<share>\\<user>\\y \\\\\?\\C:\\z file://<host>/<share>/w");
        row("addresses and versions", "192.168.1.5:21 127.0.0.1 engine version: 5.3.2.0 to 86.12.33.4 fe80::1:2 ::1 00:1A:2B:3C:4D:5E 12:34:56",
            "<IP address>:21 127.0.0.1 engine version: 5.3.2.0 to <IP address> <IP address> ::1 <MAC address> 12:34:56");
    }
    void redaction()
    {
        QFETCH(QByteArray, text);
        QFETCH(QByteArray, expected);
        const QString home = QStringLiteral("C:/Users/Jo");
        QCOMPARE(redactSupportText(text, home), expected);
        // The same text as UTF-16, with its mark and without one.
        const QString s = QString::fromUtf8(text), e = QString::fromUtf8(expected);
        auto utf16 = [](const QString& t) {
            QByteArray b;
            for (const QChar c : t) {
                b += char(c.unicode() & 0xff);
                b += char(c.unicode() >> 8);
            }
            return b;
        };
        QCOMPARE(redactSupportFile(utf16(s), home), utf16(e));
        QCOMPARE(redactSupportFile("\xff\xfe" + utf16(s), home), "\xff\xfe" + utf16(e));
    }

    void supportZipHoldsWhatItSays()
    {
        const QString home = QDir::toNativeSeparators(QDir::homePath());
        QVERIFY(writeFile(settingsFile(), json("{'klog_ip': '192.168.7.7', 'scan_depth': 4}")));
        QVERIFY(ensureFolders());
        const QString run = folders().runsDir + QStringLiteral("/run1");
        QVERIFY(writeFile(run + QStringLiteral("/activity.log"), home.toUtf8() + " 192.168.7.7\n"));
        const QByteArray binary = QByteArray(4, '\0') + "192.168.7.7";
        QVERIFY(writeFile(run + QStringLiteral("/core.bin"), binary));
        SupportRequest request;
        request.note = QStringLiteral("it stopped in ") + home;
        request.destDir = at(QStringLiteral("zips"));
        request.outputDir = at(QStringLiteral("out"));

        const std::vector<SupportItem> items = supportPreview(request);
        QVERIFY(!QFileInfo::exists(request.destDir)); // nothing is written yet
        QStringList names, raw;
        for (const SupportItem& i : items) {
            names << i.name;
            if (i.raw)
                raw << i.name;
        }
        QCOMPARE(names, (QStringList{QStringLiteral("contents.txt"), QStringLiteral("SYSTEM.json"), QStringLiteral("config/settings.json"),
                                     QStringLiteral("logs/runs/run1/activity.log"), QStringLiteral("logs/runs/run1/core.bin")}));
        QCOMPARE(raw, QStringList{QStringLiteral("logs/runs/run1/core.bin")});
        const QString question = supportPreviewText(items);
        QVERIFY2(question.startsWith(QStringLiteral("The ZIP will hold 5 files, about 0.0 MB before packing")), qPrintable(question));
        QVERIFY(question.contains(QStringLiteral("1 file goes in as it is (not text, so nothing in it is replaced):\n  logs/runs/run1/core.bin")));
        QVERIFY(question.endsWith(QStringLiteral("\n\nSave the ZIP?")));

        const QString first = makeSupportZip(request), second = makeSupportZip(request);
        QVERIFY2(!first.startsWith(u'!') && !second.startsWith(u'!'), qPrintable(first + second));
        QVERIFY(first != second);
        QCOMPARE(QDir(request.destDir).entryList(QDir::Files).size(), 2); // and no .part file
        fw::zip::Reader zip;
        QVERIFY(zip.open(first).ok() && zip.extractAll(at(QStringLiteral("un")), {}).ok());
        QDirIterator it(at(QStringLiteral("un")), QDir::Files, QDirIterator::Subdirectories);
        int files = 0;
        while (it.hasNext()) {
            const QString path = it.next();
            const QByteArray bytes = readFile(path);
            ++files;
            if (path.endsWith(QLatin1String("core.bin"))) {
                QCOMPARE(bytes, binary);
                continue;
            }
            QVERIFY2(!bytes.contains("192.168.7.7"), qPrintable(path));
            QVERIFY2(!bytes.contains(home.toUtf8()), qPrintable(path));
        }
        QCOMPARE(files, 5);
        QCOMPARE(readFile(at(QStringLiteral("un/logs/runs/run1/activity.log"))), QByteArray("~ <IP address>\n"));
        QVERIFY(!readFile(at(QStringLiteral("un/config/settings.json"))).contains("klog_ip"));
        QVERIFY(readFile(at(QStringLiteral("un/contents.txt"))).contains("Files (5):"));
    }
};

QTEST_GUILESS_MAIN(TestBackportCore536)
#include "tst_backport_core536.moc"
