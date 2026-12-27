// Starts a command, waits for it, and reports how it ended.
#pragma once
#include <functional>
#include <string>
#include <sys/types.h>
#include <vector>

struct RunResult {
    int exit_code = 0;         // 128 + signal number if a signal ended the command
    pid_t process_group = 0;
    bool still_running = false;   // the command ended, but a process it started did not
};

// `before_start` is called when the process group exists, but before the command
// does anything. So the live view can get ready first. It must not throw.
RunResult run_command(const std::vector<std::string>& command,
                      const std::function<void(pid_t group)>& before_start = {});
