// The lock: a command may change files only in the places we allow.
#pragma once
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

struct LockedPlaces {
    std::string project;
    std::string data;                   // SafeRun's own folder. It always stays locked
    std::vector<std::string> allowed;   // outside files and folders that the user allowed
};

// The rules for the kernel. Paths are not in this text. They are passed as
// parameters, so a strange folder name can't change the meaning of a rule.
std::string lock_rules(size_t allowed_count);

// The command that starts `command` inside the lock. All its children inherit it.
std::vector<std::string> locked_command(const std::vector<std::string>& command, const LockedPlaces& places);

// 0 if the program can be started, or the exit code that a shell would use:
// 127 if there is no such program, 126 if it may not be started.
int program_problem(const std::string& name);

// One "blocked" line from the log of the kernel.
struct BlockedFile {
    pid_t pid = 0;
    std::string path;
};
const char* blocked_log_filter();
std::optional<BlockedFile> parse_blocked(const std::string& log_line);

// Tries to write to `path` inside a full lock. That always fails, and so the
// kernel writes a line with this path into its log. We use it as a marker.
void cause_blocked_line(const std::string& path);
