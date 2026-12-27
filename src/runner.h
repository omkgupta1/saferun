// Starts a command, waits for it, and reports how it ended.
#pragma once
#include <string>
#include <sys/types.h>
#include <vector>

struct RunResult {
    int exit_code = 0;         // 128 + signal number if a signal ended the command
    pid_t process_group = 0;
    bool still_running = false;   // the command ended, but a process it started did not
};

RunResult run_command(const std::vector<std::string>& command);
