// Turns one line from eslogger into the file actions we care about.
#pragma once
#include <set>
#include <string>
#include <sys/types.h>
#include <vector>

enum class Action { read, change, create, remove, rename, fork, exit };

struct FileEvent {
    Action action = Action::read;
    std::string path;
    std::string new_path;     // only for rename
    bool is_folder = false;
    std::string time;
    pid_t pid = 0;
    pid_t group = 0;
    pid_t child = 0;          // only for fork
    std::string program;
};

// The events we ask eslogger for. "exec" must never be in this list: it contains
// the environment of the process, and that can hold passwords and API keys.
const std::vector<std::string>& event_names();

// One line can mean no action (a file closed without changes) or two (a clone
// reads one file and creates another). Throws if a field is missing.
std::vector<FileEvent> parse_event(const std::string& line);

const char* action_name(Action action);

// One line for events.jsonl.
std::string event_to_json(const FileEvent& event);

// The paths that events.jsonl says were changed, created, removed or renamed.
struct LoggedPaths {
    std::set<std::string> changed;
    std::set<std::string> renamed;
    bool covers(const std::string& path) const;   // the path, or a folder above it was renamed
};
LoggedPaths read_event_log(const std::string& file);
