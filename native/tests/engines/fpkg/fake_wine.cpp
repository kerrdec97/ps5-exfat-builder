// Stand-in for Wine (wine and wineserver) used by the FPKG tests on Linux and
// macOS. Our own small program; it does not run Windows programs. Plain C++17.
//
// As "wine" (any name without "wineserver"):
//   --version                 prints "wine-9.0 (fake)".
//   wineboot.exe --init       needs WINEPREFIX; after FAKE_WINE_BOOT_MS (default
//                             300) ms writes <WINEPREFIX>/system.reg.
//                             FAKE_WINE_BOOT=fail: prints a wine: line, exit 1.
//   <program> [args...]       needs WINEPREFIX with system.reg, WINEDEBUG=-all
//                             and WINEDLLOVERRIDES as the app sets them; no
//                             argument and neither TEMP nor TMP may be a POSIX
//                             absolute path (the app hands Z: paths). Then it
//                             replaces itself (execv) with <program>.native
//                             when that exists, else <program>, with argv[0] =
//                             <program> and the arguments unchanged, the way
//                             Wine hands them to a Windows program.
//   FAKE_WINE_MODE=failline   prints "wine: could not load kernel32.dll" on
//                             stderr and exits 0 instead of running anything.
// As "wineserver": -k and -w are accepted.
// FAKE_WINE_LOG=<file>: one line per call ("boot <prefix>", "run <argv...>"
// tab-separated, "kill <prefix>", "wait <prefix>", "version").
// A check that fails prints "wine: <why>" on stderr and exits 53.

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

std::string env(const char* name)
{
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

void logLine(const std::string& line)
{
    const std::string path = env("FAKE_WINE_LOG");
    if (path.empty())
        return;
    std::ofstream f(path, std::ios::app | std::ios::binary);
    f << line << "\n";
}

int refuse(const std::string& why)
{
    std::fprintf(stderr, "wine: %s\n", why.c_str());
    std::fflush(stderr);
    return 53;
}

} // namespace

int main(int argc, char** argv)
{
    std::vector<std::string> args(argv, argv + argc);
    const std::string self = args.empty() ? std::string() : fs::path(args[0]).filename().string();
    const std::string prefix = env("WINEPREFIX");

    if (self.find("wineserver") != std::string::npos) {
        if (args.size() >= 2 && args[1] == "-k") {
            logLine("kill " + prefix);
            return 0;
        }
        if (args.size() >= 2 && args[1] == "-w") {
            logLine("wait " + prefix);
            return 0;
        }
        return 1;
    }
    if (args.size() >= 2 && args[1] == "--version") {
        logLine("version");
        std::printf("wine-9.0 (fake)\n");
        return 0;
    }
    if (prefix.empty())
        return refuse("WINEPREFIX is not set");
    if (args.size() >= 2 && (args[1] == "wineboot.exe" || args[1] == "wineboot")) {
        logLine("boot " + prefix);
        if (env("FAKE_WINE_BOOT") == "fail") {
            refuse("could not create the prefix (fake)");
            return 1;
        }
        const std::string ms = env("FAKE_WINE_BOOT_MS");
        std::this_thread::sleep_for(std::chrono::milliseconds(ms.empty() ? 300 : std::atoi(ms.c_str())));
        std::error_code ec;
        fs::create_directories(prefix, ec);
        std::ofstream(fs::path(prefix) / "system.reg") << "WINE REGISTRY Version 2\n";
        return 0;
    }
    if (args.size() < 2)
        return refuse("no program");
    std::error_code ec;
    if (!fs::is_regular_file(fs::path(prefix) / "system.reg", ec))
        return refuse("the prefix " + prefix + " was not created first");
    if (env("WINEDEBUG") != "-all")
        return refuse("WINEDEBUG is not -all");
    if (env("WINEDLLOVERRIDES") != "mscoree,mshtml=;winemenubuilder.exe=d")
        return refuse("WINEDLLOVERRIDES is not set as expected");
    for (size_t i = 2; i < args.size(); ++i)
        if (!args[i].empty() && args[i][0] == '/')
            return refuse("argument " + std::to_string(i - 1) + " is a POSIX path: " + args[i]);
    for (const char* v : {"TEMP", "TMP"}) {
        const std::string t = env(v);
        if (!t.empty() && t[0] == '/')
            return refuse(std::string(v) + " is a POSIX path: " + t);
    }
    std::string line = "run";
    for (size_t i = 1; i < args.size(); ++i)
        line += "\t" + args[i];
    logLine(line);
    if (env("FAKE_WINE_MODE") == "failline") {
        std::fprintf(stderr, "wine: could not load kernel32.dll, status c0000135\n");
        return 0;
    }
#ifdef _WIN32
    return refuse("the fake wine runs programs on Linux and macOS only");
#else
    std::string target = args[1] + ".native";
    if (!fs::is_regular_file(target, ec))
        target = args[1];
    std::vector<char*> argvOut;
    for (size_t i = 1; i < args.size(); ++i)
        argvOut.push_back(const_cast<char*>(args[i].c_str()));
    argvOut.push_back(nullptr);
    ::execv(target.c_str(), argvOut.data());
    return refuse("could not start " + target + ": " + std::strerror(errno));
#endif
}
