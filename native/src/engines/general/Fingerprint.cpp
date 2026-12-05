#include "engines/general/Fingerprint.h"

#include "core/FileUtil.h"
#include "engines/general/Module.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTimeZone>

namespace fw::general {

namespace fingerprint {

namespace {

// The first line of a file this app wrote: what makes it this app's to
// replace. Never change it; add what is new on a line of its own.
const QByteArray kMarker = QByteArrayLiteral("# exFAT Image Builder fingerprint");
// No fingerprint file is longer than a few lines.
constexpr qint64 kMaxSidecarBytes = 64 * 1024;
// Drives keep a file's date to 2 seconds (FAT, exFAT) or better.
constexpr qint64 kDateToleranceSecs = 2;

bool needsEscape(const QString& name)
{
    return name.contains(u'\\') || name.contains(u'\n') || name.contains(u'\r');
}

// sha256sum's escaping of a name with a backslash or a line break in it.
QString escaped(const QString& name)
{
    QString out;
    out.reserve(name.size() + 4);
    for (const QChar c : name) {
        if (c == u'\\')
            out += QStringLiteral("\\\\");
        else if (c == u'\n')
            out += QStringLiteral("\\n");
        else if (c == u'\r')
            out += QStringLiteral("\\r");
        else
            out += c;
    }
    return out;
}

QString unescaped(const QString& name)
{
    QString out;
    out.reserve(name.size());
    for (qsizetype i = 0; i < name.size(); ++i) {
        const QChar c = name[i];
        if (c == u'\\' && i + 1 < name.size()) {
            const QChar n = name[++i];
            out += n == u'n' ? QChar(u'\n') : n == u'r' ? QChar(u'\r') : n;
        } else {
            out += c;
        }
    }
    return out;
}

} // namespace

QString sidecarPath(const QString& image)
{
    return image + QStringLiteral(".sha256");
}

QByteArray format(const Record& record)
{
    QByteArray out = kMarker + '\n';
    if (record.size >= 0)
        out += "# size: " + QByteArray::number(record.size) + '\n';
    if (record.modified.isValid())
        out += "# modified: " + record.modified.toUTC().toString(Qt::ISODate).toLatin1() + '\n';
    const bool esc = needsEscape(record.fileName);
    if (esc)
        out += '\\';
    // "*": the file was read as it is (binary), the form every sha256sum accepts.
    out += record.sha256.toLower().toLatin1() + " *" + (esc ? escaped(record.fileName) : record.fileName).toUtf8() + '\n';
    return out;
}

Result<Record> parse(const QByteArray& text)
{
    static const QRegularExpression gnu(QStringLiteral("^(\\\\?)([0-9a-fA-F]{64})(?:[ \\t]+\\*?(.*))?$"));
    static const QRegularExpression bsd(QStringLiteral("^SHA256 ?\\((.*)\\) ?= ?([0-9a-fA-F]{64})$"));
    Record r;
    QString all = QString::fromUtf8(text);
    if (all.startsWith(QChar(0xFEFF)))
        all.remove(0, 1); // a byte order mark, as Windows editors and PowerShell write one
    const QStringList lines = all.split(u'\n');
    for (QString line : lines) {
        if (line.endsWith(u'\r'))
            line.chop(1);
        if (line.trimmed().isEmpty())
            continue;
        if (line.startsWith(u'#')) {
            if (line.toUtf8().startsWith(kMarker))
                r.ours = true;
            const QString body = line.mid(1).trimmed();
            if (body.startsWith(QLatin1String("size:"))) {
                bool ok = false;
                const qint64 n = body.mid(5).trimmed().toLongLong(&ok);
                if (ok && n >= 0)
                    r.size = n;
            } else if (body.startsWith(QLatin1String("modified:"))) {
                const QDateTime t = QDateTime::fromString(body.mid(9).trimmed(), Qt::ISODate);
                if (t.isValid())
                    r.modified = t.toUTC();
            }
            continue;
        }
        if (!r.sha256.isEmpty())
            continue; // the first hash is the image's
        if (const auto m = gnu.match(line); m.hasMatch()) {
            r.sha256 = m.captured(2).toLower();
            r.fileName = m.captured(1).isEmpty() ? m.captured(3) : unescaped(m.captured(3));
        } else if (const auto b = bsd.match(line.trimmed()); b.hasMatch()) {
            r.sha256 = b.captured(2).toLower();
            r.fileName = b.captured(1);
        }
    }
    if (r.sha256.isEmpty())
        return Error(ErrorCode::CorruptData, QStringLiteral("there is no SHA-256 in it"));
    return r;
}

Result<std::optional<Record>> read(const QString& image)
{
    const QString side = sidecarPath(image);
    if (!QFileInfo(side).isFile())
        return std::optional<Record>();
    QFile f(toLongPath(side));
    if (!f.open(QIODevice::ReadOnly))
        return Error(ErrorCode::IoError, QStringLiteral("it could not be opened"), f.errorString());
    if (f.size() > kMaxSidecarBytes)
        return Error(ErrorCode::CorruptData, QStringLiteral("it is not a fingerprint file"));
    FW_TRY_ASSIGN(Record r, parse(f.readAll()));
    return std::optional<Record>(std::move(r));
}

} // namespace fingerprint

namespace {

using fingerprint::Record;

QString sideName(const QString& image)
{
    return QFileInfo(fingerprint::sidecarPath(image)).fileName();
}

void warn(JobContext& ctx, JobOutcome& outcome, const QString& text)
{
    outcome.warnings << text;
    ctx.log.warn(text);
}

// A fingerprint this app wrote for bytes that are gone. True when no such
// file is left in the way (none was there, or it was removed); false when a
// file of the user's has the name.
bool removeOwnStale(const QString& image, JobContext& ctx, const QString& why)
{
    const QString side = fingerprint::sidecarPath(image);
    if (!QFileInfo::exists(side))
        return true;
    const auto old = fingerprint::read(image);
    if (!old.ok() || !old.value().has_value() || !old.value()->ours)
        return false;
    if (QFile::remove(toLongPath(side)))
        ctx.log.info(QStringLiteral("Removed %1: %2.").arg(sideName(image), why));
    return true; // ours either way: writing replaces it
}

// Reads the image and writes its fingerprint; every failure is a warning.
void writeNow(const QString& image, JobContext& ctx, JobOutcome& outcome)
{
    const QString name = sideName(image);
    const QFileInfo before(image);
    if (ctx.token.isCancelled()) {
        warn(ctx, outcome, QStringLiteral("The fingerprint %1 was not written because the job was cancelled.").arg(name));
        return;
    }
    if (ctx.progress)
        ctx.progress->beginStep(QStringLiteral("Writing fingerprint"), before.size());
    const auto hash = sha256File(image, ctx.token, ctx.progress);
    if (!hash.ok()) {
        warn(ctx, outcome,
             hash.error().isCancelled()
                 ? QStringLiteral("The fingerprint %1 was not written because the job was cancelled.").arg(name)
                 : QStringLiteral("The fingerprint %1 could not be written: %2").arg(name, hash.error().message));
        return;
    }
    Record r;
    r.sha256 = hash.value();
    r.fileName = before.fileName();
    const QFileInfo after(image);
    r.size = after.size();
    r.modified = after.lastModified(QTimeZone::UTC);
    if (const Status st = writeFileAtomic(fingerprint::sidecarPath(image), fingerprint::format(r)); !st.ok()) {
        warn(ctx, outcome, QStringLiteral("The fingerprint %1 could not be written: %2").arg(name, st.error().message));
        return;
    }
    outcome.details.insert(QStringLiteral("fingerprint"), r.sha256);
    outcome.details.insert(QStringLiteral("fingerprintFile"), fingerprint::sidecarPath(image));
    ctx.log.info(QStringLiteral("Fingerprint (SHA-256) %1, saved as %2").arg(r.sha256, name));
}

} // namespace

void writeFingerprintAfterBuild(const QString& image, JobContext& ctx, JobOutcome& outcome)
{
    const bool free = removeOwnStale(image, ctx, QStringLiteral("it was the fingerprint of the image that was replaced"));
    if (!ctx.settings.boolean(keys::kWriteFingerprint))
        return;
    if (!free) {
        warn(ctx, outcome,
             QStringLiteral("The fingerprint was not written: %1 is already there and was not written by this app.").arg(sideName(image)));
        return;
    }
    writeNow(image, ctx, outcome);
}

void refreshFingerprintAfterEdit(const QString& image, JobContext& ctx, JobOutcome& outcome)
{
    const auto old = fingerprint::read(image);
    if (!old.ok() || !old.value().has_value() || !old.value()->ours)
        return; // none, or the user's own file
    if (!ctx.settings.boolean(keys::kWriteFingerprint)) {
        removeOwnStale(image, ctx, QStringLiteral("the image was edited, so its fingerprint no longer fits"));
        return;
    }
    writeNow(image, ctx, outcome);
    // Not written (cancelled, no space): the old one must not stay beside the changed image.
    if (!outcome.details.contains(QStringLiteral("fingerprint")))
        removeOwnStale(image, ctx, QStringLiteral("the image was edited, so its fingerprint no longer fits"));
}

void removeFingerprintOfDeletedImage(const QString& image, JobContext& ctx)
{
    if (!QFileInfo::exists(image))
        removeOwnStale(image, ctx, QStringLiteral("it was the fingerprint of the image that was deleted"));
}

Status checkFingerprint(const QString& image, JobContext& ctx, JobOutcome& outcome)
{
    if (outcome.verification != Verification::Passed)
        return success();
    const QString name = sideName(image);
    const auto found = fingerprint::read(image);
    if (!found.ok()) {
        warn(ctx, outcome,
             QStringLiteral("The image was not compared with %1: %2.").arg(name, found.error().message));
        return success();
    }
    if (!found.value().has_value())
        return success();
    const Record rec = *found.value();
    const QFileInfo fi(image);
    const auto differs = [&](const QString& detail) {
        outcome.verification = Verification::Failed;
        outcome.verificationDetail = detail;
        outcome.summary = QStringLiteral("The image does not match its fingerprint.");
        outcome.details.insert(QStringLiteral("fingerprint"), QStringLiteral("mismatch"));
        ctx.log.error(detail);
        return success();
    };
    if (rec.size >= 0 && fi.size() != rec.size)
        return differs(QStringLiteral("The image is %1 bytes, and its fingerprint (%2) was made of a file of %3 bytes: it was "
                                      "cut short, changed or replaced.")
                           .arg(fi.size())
                           .arg(name)
                           .arg(rec.size));
    if (ctx.progress)
        ctx.progress->beginStep(QStringLiteral("Checking fingerprint"), fi.size());
    FW_TRY_ASSIGN(const QString hash, sha256File(image, ctx.token, ctx.progress));
    if (hash == rec.sha256) {
        if (!outcome.verificationDetail.isEmpty())
            outcome.verificationDetail += u' ';
        outcome.verificationDetail += QStringLiteral("The fingerprint (%1) matches.").arg(name);
        outcome.details.insert(QStringLiteral("fingerprint"), QStringLiteral("match"));
        ctx.log.info(QStringLiteral("Fingerprint (SHA-256) %1 matches %2").arg(hash, name));
        return success();
    }
    const QDateTime now = fi.lastModified(QTimeZone::UTC);
    const bool sameDate = rec.modified.isValid() && now.isValid() && qAbs(rec.modified.secsTo(now)) <= fingerprint::kDateToleranceSecs;
    ctx.log.error(QStringLiteral("Fingerprint: the image is %1, %2 says %3").arg(hash, name, rec.sha256));
    if (sameDate)
        return differs(QStringLiteral("The image does not match its fingerprint (%1) although its size and date are the same: "
                                      "bytes in it changed, as damage on a drive or in a copy changes them.")
                           .arg(name));
    return differs(QStringLiteral("The image does not match its fingerprint (%1): it was changed or damaged after the fingerprint "
                                  "was made. If you changed it on purpose, delete %1.")
                       .arg(name));
}

} // namespace fw::general
