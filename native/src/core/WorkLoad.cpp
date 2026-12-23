#include "core/WorkLoad.h"

#include <algorithm>
#include <atomic>
#include <cerrno>

#ifdef Q_OS_WIN
#include <windows.h>

#include <io.h>
#elif defined(Q_OS_MACOS)
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/resource.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace fw {

namespace {

thread_local int t_load = kWorkLoadMaximum;
std::atomic<qint64> g_entered[3] = {};

int clampMode(int mode) { return std::clamp(mode, kWorkLoadLowImpact, kWorkLoadMaximum); }

#ifdef Q_OS_WIN
// ThreadIoPriority (22): 0 = very low, 1 = low, 2 = normal.
using NtThreadInfoFn = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG);
using NtQueryThreadInfoFn = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

void setThreadDiskPriority(ULONG level)
{
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        if (auto fn = reinterpret_cast<NtThreadInfoFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtSetInformationThread"))))
            (void)fn(GetCurrentThread(), 22, &level, sizeof(level));
}

// False when the system does not say; `level` is then left alone.
bool threadDiskPriority(int& level)
{
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        if (auto fn = reinterpret_cast<NtQueryThreadInfoFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")))) {
            ULONG now = 2, got = 0;
            if (fn(GetCurrentThread(), 22, &now, sizeof(now), &got) == 0) {
                level = int(now);
                return true;
            }
        }
    return false;
}
#elif !defined(Q_OS_MACOS)
// ioprio_set(2): class in the top three bits (2 = best effort, 3 = idle), level below.
constexpr int kIoprioWhoProcess = 1;
int ioprioValue(int cls, int level) { return (cls << 13) | level; }
pid_t threadId() { return pid_t(::syscall(SYS_gettid)); }
#endif

// Returns what is needed to go back (on Windows `disk` too).
int enter(int mode, int& disk)
{
#ifdef Q_OS_WIN
    (void)threadDiskPriority(disk);
    const int before = GetThreadPriority(GetCurrentThread());
    if (mode == kWorkLoadLowImpact) {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    } else {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        setThreadDiskPriority(ULONG(std::min(1, disk))); // the app may have been started lower
    }
    return before;
#elif defined(Q_OS_MACOS)
    Q_UNUSED(disk);
    qos_class_t before = QOS_CLASS_DEFAULT;
    int relative = 0;
    (void)pthread_get_qos_class_np(pthread_self(), &before, &relative);
    (void)pthread_set_qos_class_self_np(mode == kWorkLoadLowImpact ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY, 0);
    (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, mode == kWorkLoadLowImpact ? IOPOL_THROTTLE : IOPOL_UTILITY);
    return int(before);
#else
    Q_UNUSED(disk);
    const pid_t tid = threadId();
    errno = 0;
    const int before = ::getpriority(PRIO_PROCESS, id_t(tid));
    (void)::setpriority(PRIO_PROCESS, id_t(tid), mode == kWorkLoadLowImpact ? 19 : 10);
    (void)::syscall(SYS_ioprio_set, kIoprioWhoProcess, tid, mode == kWorkLoadLowImpact ? ioprioValue(3, 0) : ioprioValue(2, 7));
    return before;
#endif
}

void leave(int mode, int saved, int disk)
{
#ifdef Q_OS_WIN
    if (mode == kWorkLoadLowImpact) {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    } else {
        setThreadDiskPriority(ULONG(disk));
    }
    (void)SetThreadPriority(GetCurrentThread(), saved == THREAD_PRIORITY_ERROR_RETURN ? THREAD_PRIORITY_NORMAL : saved);
#elif defined(Q_OS_MACOS)
    Q_UNUSED(mode);
    Q_UNUSED(disk);
    (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_DEFAULT);
    (void)pthread_set_qos_class_self_np(qos_class_t(saved) == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : qos_class_t(saved), 0);
#else
    // Without administrator rights the nice value cannot be lowered again:
    // these calls then fail and the thread keeps its mode until it ends (see
    // the header: such threads end with the job).
    Q_UNUSED(mode);
    Q_UNUSED(disk);
    const pid_t tid = threadId();
    (void)::syscall(SYS_ioprio_set, kIoprioWhoProcess, tid, ioprioValue(0, 0));
    (void)::setpriority(PRIO_PROCESS, id_t(tid), saved);
#endif
}

} // namespace

int workLoadFromSetting(const QString& value)
{
    if (value == u"lowImpact")
        return kWorkLoadLowImpact;
    if (value == u"balanced")
        return kWorkLoadBalanced;
    return kWorkLoadMaximum;
}

QString workLoadName(int mode)
{
    switch (clampMode(mode)) {
    case kWorkLoadLowImpact: return QStringLiteral("Low impact");
    case kWorkLoadBalanced: return QStringLiteral("Balanced");
    default: break;
    }
    return QStringLiteral("Maximum");
}

int currentWorkLoad() { return t_load; }

WorkLoadScope::WorkLoadScope(int mode) : m_previous(t_load)
{
    mode = clampMode(mode);
    // Only from Maximum into a lower mode. A thread that is in a lower mode
    // keeps it (a child job's scope inside its parent's, an engine's thread
    // inside a job's): nothing here ever raises a thread again.
    if (m_previous != kWorkLoadMaximum || mode == kWorkLoadMaximum)
        return;
    m_changed = true;
    t_load = mode;
    m_savedCpu = enter(mode, m_savedDisk);
    g_entered[mode].fetch_add(1, std::memory_order_relaxed);
}

WorkLoadScope::~WorkLoadScope()
{
    if (!m_changed)
        return;
    const int mode = t_load;
    t_load = m_previous;
    leave(mode, m_savedCpu, m_savedDisk);
}

void hintFileForWorkLoad(QFile& file)
{
#ifdef Q_OS_WIN
    const int mode = t_load;
    if (mode == kWorkLoadMaximum || !file.isOpen())
        return;
    const intptr_t h = _get_osfhandle(file.handle());
    if (h == -1)
        return;
    alignas(8) FILE_IO_PRIORITY_HINT_INFO info = {};
    info.PriorityHint = mode == kWorkLoadLowImpact ? IoPriorityHintVeryLow : IoPriorityHintLow;
    (void)SetFileInformationByHandle(reinterpret_cast<HANDLE>(h), FileIoPriorityHintInfo, &info, sizeof(info));
#else
    Q_UNUSED(file);
#endif
}

ThreadLoad currentThreadLoad()
{
    ThreadLoad t;
#ifdef Q_OS_WIN
    t.cpu = GetThreadPriority(GetCurrentThread());
    t.known = t.cpu != THREAD_PRIORITY_ERROR_RETURN;
    t.disk = 2;
    if (!threadDiskPriority(t.disk))
        t.known = false;
#elif defined(Q_OS_MACOS)
    qos_class_t cls = QOS_CLASS_UNSPECIFIED;
    int relative = 0;
    t.known = pthread_get_qos_class_np(pthread_self(), &cls, &relative) == 0;
    t.cpu = int(cls);
    t.disk = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD);
#else
    const pid_t tid = threadId();
    errno = 0;
    t.cpu = ::getpriority(PRIO_PROCESS, id_t(tid));
    t.known = errno == 0;
    const long io = ::syscall(SYS_ioprio_get, kIoprioWhoProcess, tid);
    t.disk = io < 0 ? 0 : int(io >> 13);
#endif
    return t;
}

qint64 workLoadScopesEntered(int mode) { return g_entered[clampMode(mode)].load(std::memory_order_relaxed); }

} // namespace fw
