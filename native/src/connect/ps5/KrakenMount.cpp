#include "connect/ps5/KrakenMount.h"

#include "connect/ps5/ConsoleBackup.h"
#include "connect/ps5/MountConfig.h"
#include "core/Tr.h"

#include <QHash>
#include <QRegularExpression>

#include <algorithm>

namespace fw::ps5::kraken {

namespace {

// The code part of a line (a # outside quotes starts a comment); `open` is
// set when a quoted text is still open at the end of the line.
QString codePart(const QString& line, bool* open)
{
    QChar quote;
    bool escaped = false;
    for (qsizetype i = 0; i < line.size(); ++i) {
        const QChar c = line.at(i);
        if (!quote.isNull()) {
            if (quote == u'"' && escaped)
                escaped = false;
            else if (quote == u'"' && c == u'\\')
                escaped = true;
            else if (c == quote)
                quote = QChar();
            continue;
        }
        if (c == u'"' || c == u'\'')
            quote = c;
        else if (c == u'#') {
            *open = false;
            return line.left(i);
        }
    }
    *open = !quote.isNull();
    return line;
}

// True when `code` has a ] outside quotes.
bool closesArray(const QString& code)
{
    QChar quote;
    bool escaped = false;
    for (const QChar c : code) {
        if (!quote.isNull()) {
            if (quote == u'"' && escaped)
                escaped = false;
            else if (quote == u'"' && c == u'\\')
                escaped = true;
            else if (c == quote)
                quote = QChar();
            continue;
        }
        if (c == u'"' || c == u'\'')
            quote = c;
        else if (c == u']')
            return true;
    }
    return false;
}

// One quoted text at `pos` (" with \ escapes, or ' taken as it is); `pos`
// ends after the closing quote. False when it is not closed.
bool readQuoted(const QString& s, qsizetype& pos, QString* out)
{
    const QChar quote = s.at(pos);
    QString text;
    for (qsizetype i = pos + 1; i < s.size(); ++i) {
        const QChar c = s.at(i);
        if (quote == u'"' && c == u'\\' && i + 1 < s.size()) {
            const QChar n = s.at(++i);
            text += n == u'n' ? QChar(u'\n') : n == u't' ? QChar(u'\t') : n;
            continue;
        }
        if (c == quote) {
            pos = i + 1;
            *out = text;
            return true;
        }
        text += c;
    }
    return false;
}

void skipSpaces(const QString& s, qsizetype& pos)
{
    while (pos < s.size() && s.at(pos).isSpace())
        ++pos;
}

enum class ValueError { None, Unclosed, Bad };

ValueError readValue(const QString& v, ConfigEntry& e)
{
    static const QRegularExpression integer(QStringLiteral("^[+-]?[0-9]+$"));
    if (v == u"true" || v == u"false") {
        e.type = ValueType::Bool;
        e.text = v;
        return ValueError::None;
    }
    if (integer.match(v).hasMatch()) {
        e.type = ValueType::Integer;
        e.text = v;
        return ValueError::None;
    }
    if (v.startsWith(u'"') || v.startsWith(u'\'')) {
        qsizetype pos = 0;
        if (!readQuoted(v, pos, &e.text))
            return ValueError::Unclosed;
        e.type = ValueType::String;
        skipSpaces(v, pos);
        return pos == v.size() ? ValueError::None : ValueError::Bad;
    }
    if (v.startsWith(u'[')) {
        e.type = ValueType::StringArray;
        qsizetype pos = 1;
        while (true) {
            skipSpaces(v, pos);
            if (pos >= v.size())
                return ValueError::Unclosed;
            if (v.at(pos) == u']') {
                ++pos;
                skipSpaces(v, pos);
                return pos == v.size() ? ValueError::None : ValueError::Bad;
            }
            if (v.at(pos) != u'"' && v.at(pos) != u'\'')
                return ValueError::Bad;
            QString item;
            if (!readQuoted(v, pos, &item))
                return ValueError::Unclosed;
            e.items << item;
            skipSpaces(v, pos);
            if (pos < v.size() && v.at(pos) == u',')
                ++pos;
            else if (pos < v.size() && v.at(pos) != u']')
                return ValueError::Bad;
        }
    }
    return ValueError::Bad;
}

enum class Expect { Any, Bool, Integer, StringArray };

// The types the documentation states (a default or "= array"); the other
// keys are not checked.
Expect expectedType(const QString& key)
{
    static const QHash<QString, Expect> types = {
        {QStringLiteral("scanpath"), Expect::StringArray},
        {QStringLiteral("inject_ampr"), Expect::Bool},
        {QStringLiteral("ampr_installed"), Expect::Bool},
        {QStringLiteral("add_emulators"), Expect::Bool},
        {QStringLiteral("auto_remove_missing"), Expect::Bool},
        {QStringLiteral("scan_interval_seconds"), Expect::Integer},
        {QStringLiteral("stability_wait_seconds"), Expect::Integer},
        {QStringLiteral("auto_remove_delay_seconds"), Expect::Integer},
        {QStringLiteral("low_space_gb"), Expect::Integer},
        {QStringLiteral("fan_target"), Expect::Integer},
    };
    return types.value(key, Expect::Any);
}

bool missing(const Error& e, const FtpClient& c)
{
    return e.code == ErrorCode::NotFound && c.isConnected();
}

} // namespace

bool ParsedConfig::hasErrors() const
{
    return std::any_of(problems.begin(), problems.end(), [](const ConfigProblem& p) { return p.error; });
}

int ParsedConfig::warningCount() const
{
    return int(std::count_if(problems.begin(), problems.end(), [](const ConfigProblem& p) { return !p.error; }));
}

const ConfigEntry* ParsedConfig::find(const QString& key) const
{
    for (const ConfigEntry& e : entries)
        if (e.key == key)
            return &e;
    return nullptr;
}

const QStringList& knownConfigKeys()
{
    static const QStringList keys = {
        QStringLiteral("scanpath"), QStringLiteral("exclude"), QStringLiteral("inject_ampr"), QStringLiteral("ampr_installed"),
        QStringLiteral("ampr_installed_on"), QStringLiteral("ampr_installed_off"), QStringLiteral("install_delete_source"),
        QStringLiteral("add_emulators"), QStringLiteral("playgo_off"), QStringLiteral("overlay_off"), QStringLiteral("ampr_off"),
        QStringLiteral("ampr_auto_update"), QStringLiteral("backports"), QStringLiteral("scan_interval_seconds"),
        QStringLiteral("stability_wait_seconds"), QStringLiteral("low_space_gb"), QStringLiteral("auto_remove_missing"),
        QStringLiteral("auto_remove_delay_seconds"), QStringLiteral("notify"), QStringLiteral("log"), QStringLiteral("debug"),
        QStringLiteral("ui_theme"), QStringLiteral("ui_scheme"), QStringLiteral("ui_sidebar_collapsed"), QStringLiteral("ui_lang"),
        QStringLiteral("fan_on"), QStringLiteral("fan_target"), QStringLiteral("fan_scope"), QStringLiteral("fan_reapply"),
        QStringLiteral("fan_restore_exit"), QStringLiteral("fan_restore_stop"), QStringLiteral("fan_per_game"),
        QStringLiteral("fan_games"),
    };
    return keys;
}

ParsedConfig parseConfig(const QString& textIn)
{
    static const QRegularExpression keyName(QStringLiteral("^[A-Za-z0-9_-]+$"));
    ParsedConfig out;
    QString text = textIn;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    const QStringList lines = text.split(u'\n');
    QHash<QString, int> seen;
    auto problem = [&](int line, const QString& message, bool error) { out.problems.push_back({line, message, error}); };
    for (int i = 0; i < lines.size(); ++i) {
        const int lineNo = i + 1;
        bool open = false;
        const QString code = codePart(lines.at(i), &open).trimmed();
        if (code.isEmpty())
            continue;
        if (code.startsWith(u'[')) {
            problem(lineNo, FW_TR("Line %1: sections such as %2 are not part of Kraken Mount's settings file.").arg(lineNo).arg(code), true);
            continue;
        }
        const qsizetype eq = code.indexOf(u'=');
        if (eq <= 0) {
            problem(lineNo, FW_TR("Line %1: \"%2\" is not a setting (key = value).").arg(lineNo).arg(code), true);
            continue;
        }
        ConfigEntry e;
        e.key = code.left(eq).trimmed();
        e.line = lineNo;
        if (!keyName.match(e.key).hasMatch()) {
            problem(lineNo, FW_TR("Line %1: \"%2\" is not a valid setting name.").arg(lineNo).arg(e.key), true);
            continue;
        }
        QString value = code.mid(eq + 1).trimmed();
        // A list may go on over the next lines until its ].
        if (value.startsWith(u'[') && !open) {
            while (!closesArray(value) && i + 1 < lines.size()) {
                bool more = false;
                value += u' ' + codePart(lines.at(++i), &more).trimmed();
                if (more)
                    break;
            }
        }
        switch (readValue(value, e)) {
        case ValueError::Unclosed:
            problem(lineNo, value.startsWith(u'[') ? FW_TR("Line %1: the list of %2 is not closed with ].").arg(lineNo).arg(e.key)
                                                   : FW_TR("Line %1: the text of %2 has no closing quote.").arg(lineNo).arg(e.key),
                    true);
            continue;
        case ValueError::Bad:
            problem(lineNo, FW_TR("Line %1: the value of %2 is not text in quotes, true or false, a whole number or a list of texts.")
                                .arg(lineNo)
                                .arg(e.key),
                    true);
            continue;
        case ValueError::None: break;
        }
        if (const auto first = seen.constFind(e.key); first != seen.constEnd()) {
            problem(lineNo, FW_TR("Line %1: %2 is set again (line %3 sets it first).").arg(lineNo).arg(e.key).arg(first.value()), true);
            continue;
        }
        seen.insert(e.key, lineNo);
        if (!knownConfigKeys().contains(e.key)) {
            problem(lineNo, FW_TR("Line %1: %2 is not one of Kraken Mount's documented settings; it may be ignored.").arg(lineNo).arg(e.key),
                    false);
        } else {
            switch (expectedType(e.key)) {
            case Expect::Bool:
                if (e.type != ValueType::Bool)
                    problem(lineNo, FW_TR("Line %1: %2 should be true or false.").arg(lineNo).arg(e.key), false);
                break;
            case Expect::Integer:
                if (e.type != ValueType::Integer)
                    problem(lineNo, FW_TR("Line %1: %2 should be a whole number.").arg(lineNo).arg(e.key), false);
                break;
            case Expect::StringArray:
                if (e.type != ValueType::StringArray)
                    problem(lineNo, FW_TR("Line %1: %2 should be a list of folders, such as [\"/data/homebrew\"].").arg(lineNo).arg(e.key),
                            false);
                break;
            case Expect::Any: break;
            }
        }
        out.entries.push_back(e);
    }
    return out;
}

Result<ConfigFile> loadConfig(FtpClient& c, const CancellationToken& token)
{
    ConfigFile f;
    auto bytes = c.download(kConfigPath, token, kMaxConfigBytes);
    if (!bytes.ok()) {
        if (missing(bytes.error(), c))
            return f;
        return bytes.takeError();
    }
    f.exists = true;
    f.text = decodeConfigText(bytes.value());
    return f;
}

Result<QString> saveConfig(FtpClient& c, const QString& text, const QString& backupDir, const std::optional<QString>& expected,
                           const CancellationToken& token)
{
    if (parseConfig(text).hasErrors())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("config.toml has errors; nothing was sent to the console."));
    if (expected) {
        FW_TRY_ASSIGN(ConfigFile now, loadConfig(c, token));
        if (now.text != *expected)
            return Error(ErrorCode::AlreadyExists,
                         QStringLiteral("%1 changed on the console since it was loaded (Kraken Mount's web page may have saved "
                                        "it). Load it again, then make your changes.")
                             .arg(kConfigPath));
    }
    (void)c.mkdirs(kDataDir); // best effort: Kraken Mount makes it at its first start
    FW_TRY_ASSIGN(QString backup, backupRemoteFile(c, kConfigPath, backupDir, token));
    const QByteArray bytes = encodeConfigText(text);
    FW_TRY(c.uploadReplace(kConfigPath, bytes, QStringLiteral(".new"), token));
    FW_TRY_ASSIGN(QByteArray back, c.download(kConfigPath, token, kMaxConfigBytes));
    if (back != bytes)
        return Error(ErrorCode::CorruptData,
                     QStringLiteral("%1 on the console is not what was sent (%2 bytes read back, %3 sent).")
                         .arg(kConfigPath)
                         .arg(back.size())
                         .arg(bytes.size()));
    return backup;
}

Result<std::optional<QByteArray>> readSlotRuntime(FtpClient& c, const CancellationToken& token)
{
    auto bytes = c.download(kSlotRuntimePath, token, kMaxRuntimeBytes);
    if (!bytes.ok()) {
        if (missing(bytes.error(), c))
            return std::optional<QByteArray>();
        return bytes.takeError();
    }
    return std::optional<QByteArray>(bytes.value());
}

Result<QString> writeSlotRuntime(FtpClient& c, const QByteArray& sprx, const QString& backupDir, const CancellationToken& token)
{
    if (sprx.isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("There is no runtime to send."));
    FW_TRY(c.mkdirs(kAmprSlot));
    FW_TRY_ASSIGN(QString backup, backupRemoteFile(c, kSlotRuntimePath, backupDir, token));
    FW_TRY(c.uploadReplace(kSlotRuntimePath, sprx, QStringLiteral(".uploading"), token));
    FW_TRY_ASSIGN(QByteArray back, c.download(kSlotRuntimePath, token, kMaxRuntimeBytes));
    if (back != sprx)
        return Error(ErrorCode::CorruptData,
                     QStringLiteral("%1 on the console is not what was sent (%2 bytes read back, %3 sent).")
                         .arg(kSlotRuntimePath)
                         .arg(back.size())
                         .arg(sprx.size()));
    return backup;
}

InstalledMounters findInstalledMounters(FtpClient& c)
{
    InstalledMounters m;
    m.kraken = c.isDirectory(kDataDir);
    m.shadowMount = c.isConnected() && c.isDirectory(kShadowMountDir);
    return m;
}

} // namespace fw::ps5::kraken
