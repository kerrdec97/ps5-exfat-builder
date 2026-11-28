// Portable helper process for tests.
//   fw_test_helper print <n>                  print n numbered lines, exit 0
//   fw_test_helper exit <code>                exit with <code>
//   fw_test_helper sleep <ms> [pidfile]       sleep, then exit 0
//   fw_test_helper spawn-sleep <ms> [pidfile] start a child "sleep <ms> [pidfile]" and sleep too
//   fw_test_helper stderr                     write to stderr, exit 3
//   fw_test_helper cr                         progress-style output with \r separators
//   fw_test_helper tick <n> [file]            n steps 20 ms apart: prints "tick <i>", or with a
//                                             file appends one byte to it per step; exit 0
//   fw_test_helper spawn-tick <n> <file>      start a child "tick <n> <file>" and print n ticks too
//   fw_test_helper pipe-writer <n> <file>     n JSON progress lines 20 ms apart on stdout, as an engine
//                                             worker prints them; the first write that fails is recorded
//                                             in <file> ("write failed at <i> errno <e>"), else "all written"
//   fw_test_helper orphan <n> <file>          start "pipe-writer <n> <file>" with its stdout on a pipe,
//                                             read its first line, then exit without closing the pipe:
//                                             the writer outlives the process that read its output (an app
//                                             that exits while its engine worker still runs)
//   fw_test_helper --worker <job file>        a stand-in PS5 Backport engine worker (BackportHost's
//                                             command line). It copies the job file to fake_last_job.json
//                                             in its working folder, then by the job's "fake" key:
//                                             "tree"     write fake_worker.pid, start a child
//                                                        "sleep 120000 fake_grandchild.pid" (a direct
//                                                        child), print one engine-phase progress line
//                                                        and sleep 120 s (a build to cancel);
//                                             "stubborn" the same with SIGTERM ignored (inherited by
//                                                        the child): only SIGKILL ends them;
//                                             otherwise print a DONE result line and exit 0.
//
// With a pidfile the sleeping process writes its own process id there first,
// so a test can check that a grandchild is really gone after a cancel. The
// ticks show whether a process (and what it started) ran during a pause.

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <unistd.h>
extern char** environ;
#endif

namespace {

long ownPid()
{
#ifdef _WIN32
    return long(_getpid());
#else
    return long(getpid());
#endif
}

// Written under another name and renamed, so a reader never sees half a number.
void writePidFile(const std::string& path)
{
    const std::string part = path + ".part";
    if (std::FILE* f = std::fopen(part.c_str(), "wb")) {
        std::fprintf(f, "%ld", ownPid());
        std::fclose(f);
        std::rename(part.c_str(), path.c_str());
    }
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
        return 64;
    const std::string cmd = argv[1];
    const long arg = argc > 2 ? std::strtol(argv[2], nullptr, 10) : 0;
    const std::string pidFile = argc > 3 ? argv[3] : "";
    if (cmd == "print") {
        for (long i = 1; i <= arg; ++i)
            std::printf("line %ld\n", i);
        return 0;
    }
    if (cmd == "exit")
        return int(arg);
    if (cmd == "sleep") {
        if (!pidFile.empty())
            writePidFile(pidFile);
        std::this_thread::sleep_for(std::chrono::milliseconds(arg));
        return 0;
    }
    if (cmd == "spawn-sleep") {
        const std::string self = argv[0];
        const std::string tail = pidFile.empty() ? std::string() : " \"" + pidFile + "\"";
#ifdef _WIN32
        const std::string line = "start \"\" /B \"" + self + "\" sleep " + std::to_string(arg) + tail;
#else
        const std::string line = "\"" + self + "\" sleep " + std::to_string(arg) + tail + " &";
#endif
        const int rc = std::system(line.c_str());
        (void)rc;
        std::printf("spawned\n");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(arg));
        return 0;
    }
    if (cmd == "tick" || cmd == "spawn-tick") {
        const std::string file = argc > 3 ? argv[3] : "";
        if (cmd == "spawn-tick") {
            if (file.empty())
                return 64;
            const std::string self = argv[0];
#ifdef _WIN32
            const std::string line = "start \"\" /B \"" + self + "\" tick " + std::to_string(arg) + " \"" + file + "\"";
#else
            const std::string line = "\"" + self + "\" tick " + std::to_string(arg) + " \"" + file + "\" &";
#endif
            const int rc = std::system(line.c_str());
            (void)rc;
        }
        for (long i = 1; i <= arg; ++i) {
            if (cmd == "tick" && !file.empty()) {
                if (std::FILE* f = std::fopen(file.c_str(), "ab")) {
                    std::fputc('.', f);
                    std::fclose(f);
                }
            } else {
                std::printf("tick %ld\n", i);
                std::fflush(stdout);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return 0;
    }
    if (cmd == "pipe-writer") {
        const std::string file = argc > 3 ? argv[3] : "";
        if (file.empty())
            return 64;
#ifndef _WIN32
        std::signal(SIGPIPE, SIG_IGN); // as Python does: a failed write is an error, not a signal
#endif
        auto record = [&file](const std::string& text) {
            if (std::FILE* f = std::fopen(file.c_str(), "ab")) {
                std::fputs(text.c_str(), f);
                std::fclose(f);
            }
        };
        for (long i = 1; i <= arg; ++i) {
            errno = 0;
            const bool ok = std::printf("{\"event\":\"progress\",\"stage\":\"APPLY\",\"pct\":%ld,\"phase\":\"apply\"}\n", i) > 0
                && std::fflush(stdout) == 0;
            if (!ok) {
                record("write failed at " + std::to_string(i) + " errno " + std::to_string(errno) + "\n");
                return 0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        record("all written\n");
        return 0;
    }
    if (cmd == "orphan") {
        const std::string file = argc > 3 ? argv[3] : "";
        if (file.empty())
            return 64;
        const std::string inner = "\"" + std::string(argv[0]) + "\" pipe-writer " + std::to_string(arg) + " \"" + file + "\"";
#ifdef _WIN32
        std::FILE* p = _popen(("\"" + inner + "\"").c_str(), "r"); // cmd /c "<inner>": the outer quotes are cmd's
#else
        std::FILE* p = popen(inner.c_str(), "r");
#endif
        if (!p)
            return 66;
        char line[256];
        if (!std::fgets(line, sizeof line, p))
            return 67;
        std::printf("read %s", line);
        std::fflush(stdout);
        std::_Exit(0); // the read end goes with this process; the writer is not waited for
    }
    if (cmd == "--worker") {
        if (argc < 3)
            return 64;
        std::string job;
        if (std::FILE* f = std::fopen(argv[2], "rb")) {
            char buf[4096];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
                job.append(buf, n);
            std::fclose(f);
        }
        if (std::FILE* f = std::fopen("fake_last_job.json", "wb")) {
            std::fwrite(job.data(), 1, job.size(), f);
            std::fclose(f);
        }
        const bool tree = job.find("\"fake\":\"tree\"") != std::string::npos;
        const bool stubborn = job.find("\"fake\":\"stubborn\"") != std::string::npos;
        if (!tree && !stubborn) {
            std::printf("{\"event\":\"result\",\"status\":\"DONE\",\"headline\":\"fake worker\"}\n");
            std::fflush(stdout);
            return 0;
        }
#ifndef _WIN32
        if (stubborn)
            std::signal(SIGTERM, SIG_IGN); // an ignored signal stays ignored across exec
#endif
        writePidFile("fake_worker.pid");
        const std::string self = argv[0];
#ifdef _WIN32
        const std::string quoted = "\"" + self + "\"";
        if (_spawnl(_P_NOWAIT, self.c_str(), quoted.c_str(), "sleep", "120000", "fake_grandchild.pid", nullptr) == -1)
            return 66;
#else
        pid_t child = 0;
        char* const args[] = {const_cast<char*>(self.c_str()), const_cast<char*>("sleep"), const_cast<char*>("120000"),
                              const_cast<char*>("fake_grandchild.pid"), nullptr};
        if (posix_spawn(&child, self.c_str(), nullptr, nullptr, args, environ) != 0)
            return 66;
#endif
        std::printf("{\"event\":\"progress\",\"stage\":\"BASELINE\",\"label\":\"Baseline\",\"pct\":10,\"phase\":\"engine\"}\n");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(120000));
        return 0;
    }
    if (cmd == "stderr") {
        std::fprintf(stderr, "something failed\n");
        return 3;
    }
    if (cmd == "cr") {
        for (int i = 0; i <= 100; i += 25)
            std::printf("progress %d%%\r", i);
        std::printf("done\n");
        return 0;
    }
    return 65;
}
