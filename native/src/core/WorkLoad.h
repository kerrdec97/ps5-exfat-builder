#pragma once

// How hard a job's threads may use the computer (Settings > Performance >
// Performance mode): 0 = Low impact, 1 = Balanced, 2 = Maximum.
//
// A mode is a property of each thread that works for the job. The queue puts
// the job's own thread into it (WorkLoadScope); every thread an engine starts
// takes the mode of the thread that started it:
//
//     const int load = fw::currentWorkLoad();          // in the starting thread
//     std::thread t([load] { fw::WorkLoadScope scope(load); ... });
//
// What a mode does to the calling thread:
//
//   Low impact   Windows: background mode (lowest CPU priority, very low disk
//                priority, low memory priority). Linux: nice 19 and the idle
//                disk class. macOS: background quality of service and
//                throttled disk access.
//   Balanced     Windows: below-normal CPU priority and low disk priority.
//                Linux: nice 10 and the lowest best-effort disk level.
//                macOS: utility quality of service and utility disk access.
//   Maximum      nothing is changed.
//
// On Linux a thread may lower its priority but not raise it again without
// administrator rights, so the scope cannot undo itself there: the queue runs
// a job of a lower mode on a thread of its own, which ends with the job, and
// the engines' threads end with their work too. On Linux the disk classes act
// only with a disk scheduler that knows them (BFQ); others ignore them.
//
// Child processes (Sony's publisher, fpkg-cli, the Backport engine) have their
// own switch: applyProcessPriority() in ProcessRunner.h.

#include <QFile>
#include <QString>

namespace fw {

inline constexpr int kWorkLoadLowImpact = 0;
inline constexpr int kWorkLoadBalanced = 1;
inline constexpr int kWorkLoadMaximum = 2;

// The value of performance.mode ("lowImpact" | "balanced" | "maximum") as a mode.
int workLoadFromSetting(const QString& value);
QString workLoadName(int mode); // "Low impact" / "Balanced" / "Maximum", for the log

// The mode of the calling thread (Maximum when no scope is open in it).
int currentWorkLoad();

class WorkLoadScope {
public:
    // Puts the calling thread into `mode` until the scope ends. Only a thread
    // at Maximum changes: one that is in a lower mode already keeps it.
    explicit WorkLoadScope(int mode);
    ~WorkLoadScope();
    WorkLoadScope(const WorkLoadScope&) = delete;
    WorkLoadScope& operator=(const WorkLoadScope&) = delete;

private:
    int m_previous = kWorkLoadMaximum;
    bool m_changed = false;
    int m_savedCpu = 0;  // what the platform needs to go back
    int m_savedDisk = 2; // Windows: the thread's disk priority before
};

// Windows: tells the system which disk priority the writes to `file` (an open
// file) have, write-behind from the file cache included, which a thread's own
// priority does not reach. The mode is the calling thread's. Nothing elsewhere,
// and nothing at Maximum.
void hintFileForWorkLoad(QFile& file);

// What the system says about the calling thread, for the log and the tests.
//   cpu  Windows: GetThreadPriority (0 normal, -1 below normal, -15 idle).
//        Linux: the thread's nice value. macOS: its QoS class.
//   disk Windows: 0 very low, 1 low, 2 normal. Linux: the disk class (0 none,
//        2 best effort, 3 idle). macOS: the thread's disk policy.
struct ThreadLoad {
    int cpu = 0;
    int disk = 0;
    bool known = false; // false when the system would not say
};
ThreadLoad currentThreadLoad();

// Tests: how many scopes have put a thread into `mode` since the program started.
qint64 workLoadScopesEntered(int mode);

} // namespace fw
