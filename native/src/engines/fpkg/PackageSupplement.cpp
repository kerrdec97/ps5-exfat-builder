#include "engines/fpkg/PackageSupplement.h"

#include "core/FileUtil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>

namespace fw::fpkg {

namespace {

constexpr qint64 kTailBytes = 128 * 1024; // the archive's directory: a few hundred bytes in practice
constexpr quint32 kEndOfCentralDirectory = 0x06054b50;
constexpr quint32 kCentralHeader = 0x02014b50;

quint16 u16(const QByteArray& b, qsizetype at)
{
    return quint16(quint8(b[at])) | quint16(quint16(quint8(b[at + 1])) << 8);
}

quint32 u32(const QByteArray& b, qsizetype at)
{
    return quint32(u16(b, at)) | (quint32(u16(b, at + 2)) << 16);
}

bool isNapsMeta(const QString& member)
{
    return QFileInfo(member).fileName().startsWith(QLatin1String("naps_meta_"), Qt::CaseInsensitive);
}

qint64 sizeOf(const QHash<QString, qint64>& sizes, const QString& fileName)
{
    for (auto it = sizes.constBegin(); it != sizes.constEnd(); ++it)
        if (QFileInfo(it.key()).fileName().compare(fileName, Qt::CaseInsensitive) == 0)
            return it.value();
    return -1;
}

} // namespace

PackageProducer classifySupplement(const QStringList& members, const QHash<QString, qint64>& sizes)
{
    if (members.isEmpty())
        return PackageProducer::Unknown;
    if (std::none_of(members.cbegin(), members.cend(), isNapsMeta))
        return PackageProducer::NoNapsMetadata;
    const bool scenario = std::any_of(members.cbegin(), members.cend(), [](const QString& m) {
        return QFileInfo(m).fileName().compare(QLatin1String("playgo-scenario.json"), Qt::CaseInsensitive) == 0;
    });
    const qint64 meta300 = sizeOf(sizes, QStringLiteral("naps_meta_300.dat"));
    if (meta300 == 72 && scenario)
        return PackageProducer::PublishingTools;
    if (meta300 == 48 && !scenario)
        return PackageProducer::LibProsperoPkg;
    return PackageProducer::Unknown;
}

Result<PackageSupplement> readPackageSupplement(const QString& path)
{
    QFile f(toLongPath(path));
    if (!f.open(QIODevice::ReadOnly))
        return Error(ErrorCode::IoError, QStringLiteral("Could not open %1.").arg(QDir::toNativeSeparators(path)), f.errorString());
    const qint64 size = f.size();
    const qint64 start = std::max<qint64>(0, size - kTailBytes);
    if (!f.seek(start))
        return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(QDir::toNativeSeparators(path)), f.errorString());
    const QByteArray tail = f.read(size - start);
    if (tail.size() != size - start)
        return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(QDir::toNativeSeparators(path)), f.errorString());

    PackageSupplement s;
    // The end-of-directory record is 22 bytes plus a comment of up to 64 KiB:
    // the last one whose comment ends exactly at the end of the file.
    qsizetype eocd = -1;
    for (qsizetype at = tail.size() - 22; at >= 0 && tail.size() - at <= 22 + 0xFFFF; --at) {
        if (u32(tail, at) == kEndOfCentralDirectory && at + 22 + u16(tail, at + 20) == tail.size()) {
            eocd = at;
            break;
        }
    }
    if (eocd < 0)
        return s;
    const quint16 entries = u16(tail, eocd + 10);
    const quint32 dirSize = u32(tail, eocd + 12);
    // The directory sits right before its end record (offsets inside the
    // record count from the archive's start, which is not the file's).
    const qsizetype dir = eocd - qsizetype(dirSize);
    if (dir < 0)
        return s;
    qsizetype at = dir;
    QStringList members;
    QHash<QString, qint64> sizes;
    for (quint16 i = 0; i < entries; ++i) {
        if (at + 46 > eocd || u32(tail, at) != kCentralHeader)
            return s; // not a directory this reader understands: Unknown
        const quint32 uncompressed = u32(tail, at + 24);
        const quint16 nameLength = u16(tail, at + 28);
        const quint16 extraLength = u16(tail, at + 30);
        const quint16 commentLength = u16(tail, at + 32);
        if (at + 46 + nameLength > eocd)
            return s;
        const QString name = QString::fromUtf8(tail.mid(at + 46, nameLength));
        members << name;
        sizes.insert(name, qint64(uncompressed));
        at += 46 + nameLength + extraLength + commentLength;
    }
    s.found = true;
    s.members = members;
    s.sizes = sizes;
    s.producer = classifySupplement(members, sizes);
    return s;
}

QString updateBaseProblem(PackageProducer producer, const QString& basePackage)
{
    const QString name = QFileInfo(basePackage).fileName();
    switch (producer) {
    case PackageProducer::LibProsperoPkg:
        return QStringLiteral("%1 was not built with Sony's Publishing Tools: its install metadata was written by the "
                              "LibProsperoPkg engine (PSVIETHOA FPKG Builder's built-in engine, fpkg-gui and tools "
                              "based on them). The Publishing Tools can only build an update against a package they "
                              "built themselves, and would stop with \"NAPS metadata missing\" after packing everything. "
                              "Rebuild the base with the Publishing Tools (Build image › FPKG), or build a full "
                              "package instead of an update.")
            .arg(name);
    case PackageProducer::NoNapsMetadata:
        return QStringLiteral("%1 has no NAPS metadata in its install metadata (it was probably repacked by another "
                              "tool). The Publishing Tools cannot build an update against it and would stop with "
                              "\"NAPS metadata missing\" after packing everything. Use a base package built with the "
                              "Publishing Tools, or build a full package instead of an update.")
            .arg(name);
    case PackageProducer::PublishingTools:
    case PackageProducer::Unknown:
        break;
    }
    return {};
}

} // namespace fw::fpkg
