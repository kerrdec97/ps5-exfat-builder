#include "core/DriveKind.h"

#include "core/FileUtil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>

#include <atomic>

#ifdef Q_OS_WIN
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#ifdef Q_OS_LINUX
#include <sys/sysmacros.h>
#endif
#endif

namespace fw {

namespace {

std::atomic<int> g_override{-1};

QString nearestExisting(const QString& path)
{
    QString p = QFileInfo(path).absoluteFilePath();
    while (!p.isEmpty() && !QFileInfo::exists(p)) {
        const QString up = QFileInfo(p).absolutePath();
        if (up == p)
            return {};
        p = up;
    }
    return p;
}

#ifdef Q_OS_WIN

// A handle to the volume that holds `path`, opened with no access rights:
// enough to ask it questions, and allowed for every user.
struct Volume {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Volume(const QString& path)
    {
        // A network folder has no volume here; asking would wait for its host.
        if (path.startsWith(u"//") || path.startsWith(u"\\\\"))
            return;
        const std::wstring native = QDir::toNativeSeparators(nearestExisting(path)).toStdWString();
        wchar_t mount[MAX_PATH + 1] = {};
        wchar_t volume[64] = {};
        if (native.empty() || !GetVolumePathNameW(native.c_str(), mount, MAX_PATH)
            || !GetVolumeNameForVolumeMountPointW(mount, volume, 64)) // fails for network folders
            return;
        std::wstring device = volume;
        if (!device.empty() && device.back() == L'\\')
            device.pop_back();
        h = CreateFileW(device.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    ~Volume()
    {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
    Volume(const Volume&) = delete;
    Volume& operator=(const Volume&) = delete;
};

#elif defined(Q_OS_LINUX)

// /sys/dev/block/<major>:<minor> of the block device behind `path`. btrfs and
// others give files a device number of their own: then the mounted device's.
QString sysBlockDevice(const QString& path)
{
    const QString p = nearestExisting(path);
    struct stat st = {};
    if (p.isEmpty() || ::stat(QFile::encodeName(p).constData(), &st) != 0)
        return {};
    const auto sys = [](dev_t d) {
        const QString s = QStringLiteral("/sys/dev/block/%1:%2").arg(major(d)).arg(minor(d));
        return QFileInfo::exists(s) ? QFileInfo(s).canonicalFilePath() : QString();
    };
    if (const QString s = sys(st.st_dev); !s.isEmpty())
        return s;
    if (::stat(QStorageInfo(p).device().constData(), &st) == 0 && S_ISBLK(st.st_mode))
        return sys(st.st_rdev);
    return {};
}

// The whole drive's folder: a partition's own has no "queue".
QString sysWholeDrive(const QString& path)
{
    const QString dev = sysBlockDevice(path);
    if (dev.isEmpty())
        return {};
    if (QFileInfo::exists(dev + QStringLiteral("/queue")))
        return dev;
    const QString up = QFileInfo(dev).absolutePath();
    return QFileInfo::exists(up + QStringLiteral("/queue")) ? up : QString();
}

#endif

} // namespace

DriveKind driveKind(const QString& path)
{
    if (const int o = g_override.load(); o >= 0)
        return DriveKind(o);
#ifdef Q_OS_WIN
    const Volume v(path);
    if (v.h == INVALID_HANDLE_VALUE)
        return DriveKind::Unknown;
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek = {};
    DWORD got = 0;
    if (!DeviceIoControl(v.h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &seek, sizeof(seek), &got, nullptr)
        || got < sizeof(seek))
        return DriveKind::Unknown;
    return seek.IncursSeekPenalty ? DriveKind::HardDisk : DriveKind::SolidState;
#elif defined(Q_OS_LINUX)
    const QString drive = sysWholeDrive(path);
    if (drive.isEmpty())
        return DriveKind::Unknown;
    QFile f(drive + QStringLiteral("/queue/rotational"));
    if (!f.open(QIODevice::ReadOnly))
        return DriveKind::Unknown;
    const QByteArray v = f.readAll().trimmed();
    return v == "0" ? DriveKind::SolidState : v == "1" ? DriveKind::HardDisk : DriveKind::Unknown;
#elif defined(Q_OS_MACOS) && defined(__aarch64__)
    // Every Mac with Apple silicon starts from its built-in SSD; other drives
    // are not asked.
    struct stat here = {}, system = {};
    const QString p = nearestExisting(path);
    if (!p.isEmpty() && ::stat(QFile::encodeName(p).constData(), &here) == 0
        && ::stat("/System/Volumes/Data", &system) == 0 && here.st_dev == system.st_dev)
        return DriveKind::SolidState;
    return DriveKind::Unknown;
#else
    Q_UNUSED(path);
    return DriveKind::Unknown;
#endif
}

QString driveKindName(DriveKind kind)
{
    switch (kind) {
    case DriveKind::SolidState: return QStringLiteral("SSD");
    case DriveKind::HardDisk: return QStringLiteral("hard disk");
    case DriveKind::Unknown: break;
    }
    return QStringLiteral("unknown");
}

QString physicalDriveId(const QString& path)
{
#ifdef Q_OS_WIN
    const Volume v(path);
    if (v.h == INVALID_HANDLE_VALUE)
        return {};
    STORAGE_DEVICE_NUMBER n = {};
    DWORD got = 0;
    if (!DeviceIoControl(v.h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &n, sizeof(n), &got, nullptr) || got < sizeof(n))
        return {};
    return QStringLiteral("%1:%2").arg(n.DeviceType).arg(n.DeviceNumber);
#elif defined(Q_OS_LINUX)
    return sysWholeDrive(path);
#else
    struct stat st = {};
    const QString p = nearestExisting(path);
    if (p.isEmpty() || ::stat(QFile::encodeName(p).constData(), &st) != 0)
        return {};
    return QString::number(qulonglong(st.st_dev));
#endif
}

bool isExternalDrive(const QString& path)
{
#ifdef Q_OS_WIN
    const Volume v(path);
    if (v.h == INVALID_HANDLE_VALUE)
        return false;
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    STORAGE_DEVICE_DESCRIPTOR d = {}; // the strings after it are not needed
    DWORD got = 0;
    if (!DeviceIoControl(v.h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &d, sizeof(d), &got, nullptr) || got < sizeof(d))
        return false;
    return d.RemovableMedia || d.BusType == BusTypeUsb || d.BusType == BusType1394 || d.BusType == BusTypeSd || d.BusType == BusTypeMmc;
#elif defined(Q_OS_LINUX)
    const QString drive = sysWholeDrive(path);
    if (drive.isEmpty())
        return false;
    QFile f(drive + QStringLiteral("/removable"));
    return drive.contains(QStringLiteral("/usb")) || drive.contains(QStringLiteral("/mmc"))
        || (f.open(QIODevice::ReadOnly) && f.readAll().trimmed() == "1");
#elif defined(Q_OS_MACOS)
    // Drives other than the system's appear here; network folders do too.
    const QStorageInfo at(nearestExisting(path));
    return at.rootPath().startsWith(QStringLiteral("/Volumes/")) && at.device().startsWith("/dev/");
#else
    Q_UNUSED(path);
    return false;
#endif
}

void overrideDriveKindForTests(DriveKind kind) { g_override = int(kind); }
void clearDriveKindOverride() { g_override = -1; }

} // namespace fw
