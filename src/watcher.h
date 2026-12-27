// The live view: shows what a step does, and lets you pause or kill it.
#pragma once
#include <string>

struct WatchOptions {
    int max_deletes_per_second = 10;
    int max_deletes_per_step = 25;
};

std::string watch_socket_path(const std::string& data_folder);

// Runs until the user quits. Returns the exit code for the shell.
int watch(const std::string& data_folder, const WatchOptions& options);
