#include "sandbox.h"

#include "util.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using nlohmann::json;

namespace {

const char* const kSandboxExec = "/usr/bin/sandbox-exec";

// Your personal temporary folder. Almost every tool needs it. We ask the system
// and not $TMPDIR, because a variable could point to any folder, even your home.
std::string temporary_folder() {
    char path[PATH_MAX];
    size_t length = confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof path);
    if (length == 0 || length > sizeof path) fail("confstr");
    return std::filesystem::canonical(path).string();   // the kernel compares real paths
}

}  // namespace

std::string lock_rules(size_t allowed_count) {
    // Block all writing first, then allow a few places. If two rules fit, the later one wins.
    std::string rules = R"((version 1)
(allow default)
(deny file-write*)
(allow file-write* (subpath (param "PROJECT")))
(allow file-write* (subpath (param "TEMP")))
; Devices, not files. Without them "echo hi > /dev/stderr" fails.
(allow file-write* (literal "/dev/null") (literal "/dev/tty") (literal "/dev/stdout") (literal "/dev/stderr"))
(allow file-write* (subpath "/dev/fd"))
; Every program opens this one when it starts.
(allow file-write* (literal "/dev/dtracehelper"))
; For programs that open a terminal of their own, such as "script" or Python's pty.
(allow file-write* (literal "/dev/ptmx") (regex #"^/dev/ttys[0-9]+$"))
)";
    for (size_t i = 0; i < allowed_count; i++) {
        rules += "(allow file-write* (subpath (param \"ALLOWED" + std::to_string(i) + "\")))\n";
    }
    rules += R"(; The project folder itself must stay, or there is no place to undo into.
(deny file-write-unlink (literal (param "PROJECT")))
; Last, so nothing above can open it: the saved copies, and the socket of "watch".
(deny file-write* (subpath (param "DATA")))
(deny network-outbound (subpath (param "DATA")))
)";
    return rules;
}

std::vector<std::string> locked_command(const std::vector<std::string>& command, const LockedPlaces& places) {
    std::vector<std::string> result = {kSandboxExec, "-p", lock_rules(places.allowed.size()),
                                       "-D", "PROJECT=" + places.project,
                                       "-D", "TEMP=" + temporary_folder(),
                                       "-D", "DATA=" + places.data};
    for (size_t i = 0; i < places.allowed.size(); i++) {
        result.push_back("-D");
        result.push_back("ALLOWED" + std::to_string(i) + "=" + places.allowed[i]);
    }
    result.push_back("--");   // what follows is the command, even if it starts with "-"
    result.insert(result.end(), command.begin(), command.end());
    return result;
}

int program_problem(const std::string& name) {
    auto check = [](const std::string& path) {
        struct stat info;
        if (stat(path.c_str(), &info) != 0) return 127;
        return S_ISREG(info.st_mode) && access(path.c_str(), X_OK) == 0 ? 0 : 126;
    };
    if (name.find('/') != std::string::npos) return check(name);
    if (name.empty()) return 127;

    const char* variable = getenv("PATH");
    std::string folders = variable ? variable : "/usr/bin:/bin";
    int problem = 127;
    for (size_t start = 0; start <= folders.size();) {
        size_t end = std::min(folders.find(':', start), folders.size());
        std::string folder = folders.substr(start, end - start);
        int found = check((folder.empty() ? "." : folder) + "/" + name);
        if (found == 0) return 0;
        problem = std::min(problem, found);
        start = end + 1;
    }
    return problem;
}

const char* blocked_log_filter() { return "sender == \"Sandbox\" AND eventMessage CONTAINS \") deny(\""; }

std::optional<BlockedFile> parse_blocked(const std::string& log_line) {
    json data = json::parse(log_line, nullptr, false);
    if (!data.is_object()) return std::nullopt;   // the first line of "log stream" is plain text
    std::string text = data.value("eventMessage", "");

    // Sandbox: rm(45530) deny(1) file-write-unlink /Users/om/notes.txt
    // Repeats look like "3 duplicate reports for Sandbox: ...". We know those already.
    if (text.compare(0, 9, "Sandbox: ") != 0) return std::nullopt;
    size_t middle = text.find(") deny(");
    if (middle == std::string::npos) return std::nullopt;
    size_t pid_start = text.rfind('(', middle);
    size_t action = text.find(") ", middle + 1);
    if (pid_start == std::string::npos || action == std::string::npos) return std::nullopt;
    size_t path = text.find(" /", action + 2);
    if (path == std::string::npos) return std::nullopt;
    std::string name = text.substr(action + 2, path - action - 2);
    if (name.compare(0, 10, "file-write") != 0 && name != "file-link") return std::nullopt;

    BlockedFile blocked;
    blocked.pid = static_cast<pid_t>(strtol(text.c_str() + pid_start + 1, nullptr, 10));
    blocked.path = text.substr(path + 1);
    return blocked;
}

void cause_blocked_line(const std::string& path) {
    pid_t child = fork();
    if (child < 0) fail("fork");
    if (child == 0) {
        int nothing = open("/dev/null", O_RDWR);
        if (nothing >= 0) {
            dup2(nothing, STDOUT_FILENO);
            dup2(nothing, STDERR_FILENO);
        }
        execl(kSandboxExec, kSandboxExec, "-p", "(version 1)(allow default)(deny file-write*)", "--",
              "/usr/bin/touch", path.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
}
