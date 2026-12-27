// Keeps the project folders, step numbers and meta.json files in ~/.saferun.
#pragma once
#include <string>
#include <sys/types.h>
#include <vector>

struct Project {
    std::string root;   // the real path of the user's project
    std::string data;   // our folder for it: ~/.saferun/projects/<name>-<hash>
};

// A place that a step saves: the project, or an outside file or folder that the
// user allowed. The project is always the first one.
struct SavedPlace {
    std::string root;
    std::string only;   // if set, only this one name inside `root` is saved
    std::vector<std::string> before_not_saved;   // paths we had no permission to copy
    std::vector<std::string> after_not_saved;
};

struct Step {
    int number = 0;
    std::string kind;    // "run" or "undo"
    std::string state;   // "started", "done" or "not started"
    std::vector<std::string> command;
    std::string started_at;
    std::string ended_at;
    int exit_code = -1;
    pid_t process_group = 0;
    bool watched = false;   // events.jsonl has the full list of files
    int undoes = 0;         // for an undo: the number of the step it removed
    std::vector<SavedPlace> places;
    std::vector<std::string> blocked;   // outside files that the lock protected
};

// Creates ~/.saferun if needed, and returns its real path.
std::string open_data_folder();

// Uses the current folder as the project. Throws if that would be dangerous.
Project open_project();

// Holds a lock on the project while it exists. Commands may run side by side,
// but an undo needs the project for itself. The kernel releases the lock when
// the process ends, even after a crash.
class ProjectLock {
public:
    enum class Mode { shared, exclusive };
    ProjectLock(const Project& project, Mode mode);
    ~ProjectLock();
    ProjectLock(const ProjectLock&) = delete;
    ProjectLock& operator=(const ProjectLock&) = delete;

private:
    int fd_;
};

Step create_step(const Project& project, const std::string& kind,
                 const std::vector<std::string>& command);
void save_step(const Project& project, const Step& step);
std::vector<Step> load_steps(const Project& project);   // sorted by number

std::string step_folder(const Project& project, int number);
// Where the copy of a place is kept. `when` is "before" or "after".
std::string copy_folder_of(const Project& project, const Step& step, size_t place, const std::string& when);
void make_copy_folder(const Project& project, const Step& step, size_t place);   // for outside places
std::string time_now();
void write_file(const std::string& path, const std::string& text);   // all of it, or nothing
std::vector<std::string> home_folders();
// True if `inside` is `outer` or is below it. `inside` doesn't have to exist.
bool folder_contains(const std::string& outer, const std::string& inside);
void make_folder(const std::string& path);   // no error if the folder already exists
