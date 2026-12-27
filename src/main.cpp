// Reads the command line and calls the right part of SafeRun.
#include "events.h"
#include "ipc.h"
#include "runner.h"
#include "snapshot.h"
#include "store.h"
#include "undo.h"
#include "util.h"
#include "watcher.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

// SafeRun's own problems. 125 is rarely used by commands, so you can tell them apart.
const int kSafeRunError = 125;
const size_t kMaxLines = 50;

void print_help(FILE* out) {
    fprintf(out,
            "SafeRun saves your project before a command runs, and can undo it.\n"
            "\n"
            "  saferun run -- <command>   run a command in this folder\n"
            "  saferun list               show all steps\n"
            "  saferun undo               undo the last step that changed something\n"
            "  saferun watch              show what a step does, live, and pause or kill it\n"
            "      --per-second <n>       pause after more than n deleted files in one second (10)\n"
            "      --per-step <n>         pause after more than n deleted files in one step (25)\n"
            "  saferun help               show this text\n");
}

std::string command_text(const Step& step) {
    if (step.kind == "undo") return "undo of step " + std::to_string(step.undoes);
    std::string text;
    for (const std::string& word : step.command) text += (text.empty() ? "" : " ") + word;
    return printable(text);
}

void print_changes(const std::vector<Change>& changes) {
    for (size_t i = 0; i < changes.size() && i < kMaxLines; i++) {
        const char* word = changes[i].kind == ChangeKind::created   ? "NEW"
                           : changes[i].kind == ChangeKind::changed ? "CHANGED"
                           : changes[i].kind == ChangeKind::deleted ? "DELETED"
                                                                    : "UNKNOWN";
        fprintf(stderr, "  %-9s %s\n", word, printable(changes[i].path).c_str());
    }
    if (changes.size() > kMaxLines) fprintf(stderr, "  ... and %zu more\n", changes.size() - kMaxLines);
}

// We have two independent lists: the comparison of the two copies, and the event
// log. A file that is only in the first one was changed in a way we don't watch.
void print_unseen(const Project& project, const std::string& folder, const std::vector<Change>& changes,
                  const Tree& before, const Tree& after) {
    LoggedPaths logged = read_event_log(folder + "/events.jsonl");
    std::vector<std::string> unseen;
    for (const Change& change : changes) {
        const Entry* entry = after.find(change.path) ? after.find(change.path) : before.find(change.path);
        if (entry && entry->kind == EntryKind::folder) continue;
        if (!logged.covers(project.root + "/" + change.path)) unseen.push_back(change.path);
    }
    if (unseen.empty()) return;
    fprintf(stderr, "saferun: %zu changed files are missing in the live view, for example %s\n", unseen.size(),
            printable(unseen[0]).c_str());
}

// Called while the command waits for its start. It must not throw.
void connect_to_watch(const Project& project, Step& step, WatchConnection& connection, pid_t group) {
    try {
        step.process_group = group;
        save_step(project, step);
        step.watched = connection.start(
            {step.number, group, project.root, step_folder(project, step.number), command_text(step)});
        if (!step.watched && connection.connected()) fprintf(stderr, "saferun: the live view did not answer.\n");
    } catch (const std::exception& error) {
        fprintf(stderr, "saferun: %s\n", error.what());
    }
}

// SafeRun's own messages go to standard error. Standard output belongs to the
// command, so "saferun run -- ls > files.txt" gives a clean file.
int run(const std::vector<std::string>& command) {
    Project project = open_project();
    ProjectLock lock(project, ProjectLock::Mode::shared);
    Step step = create_step(project, "run", command);
    std::string folder = step_folder(project, step.number);

    try {
        step.before_not_saved = save_copy(project.root, folder + "/before");
    } catch (...) {
        step.state = "not started";
        save_step(project, step);
        throw;
    }
    if (!step.before_not_saved.empty()) {
        // Without a full copy we could not undo everything, so don't start.
        step.state = "not started";
        save_step(project, step);
        fprintf(stderr, "saferun: the command was not started, because these could not be saved:\n");
        for (const std::string& path : step.before_not_saved) fprintf(stderr, "  %s\n", printable(path).c_str());
        return kSafeRunError;
    }

    fprintf(stderr, "Step %d   %s\n", step.number, command_text(step).c_str());
    WatchConnection connection(watch_socket_path(open_data_folder()));
    if (!connection.connected()) fprintf(stderr, "No live view. Start it with: saferun watch\n");
    RunResult result =
        run_command(command, [&](pid_t group) { connect_to_watch(project, step, connection, group); });
    step.exit_code = result.exit_code;
    step.process_group = result.process_group;
    if (step.watched) {
        std::optional<StepSeen> seen = connection.finish();
        step.watched = seen && seen->lost == 0 && seen->not_understood == 0;
        if (!step.watched) fprintf(stderr, "saferun: the live view may have missed some files.\n");
    }
    save_step(project, step);

    if (result.still_running) {
        fprintf(stderr, "saferun: a process of this step is still running (process group %d). "
                        "What it changes from now on is not part of this step.\n", result.process_group);
    }

    // From here on, a problem of ours must not hide how the command ended.
    try {
        step.after_not_saved = save_copy(project.root, folder + "/after");
        step.ended_at = time_now();
        step.state = "done";
        save_step(project, step);

        Tree before = scan(folder + "/before");
        Tree after = scan(folder + "/after");
        after.unreadable.insert(step.after_not_saved.begin(), step.after_not_saved.end());
        std::vector<Change> changes = compare(before, after);
        print_changes(changes);
        if (step.watched) print_unseen(project, folder, changes, before, after);
        fprintf(stderr, "Step %d ended with exit code %d. %zu changes.\n", step.number, step.exit_code, changes.size());
    } catch (const std::exception& error) {
        fprintf(stderr, "saferun: the command ran, but saving its result failed: %s\n", error.what());
    }
    return result.exit_code;
}

int list() {
    Project project = open_project();
    std::vector<Step> steps = load_steps(project);
    if (steps.empty()) printf("No steps yet.\n");
    for (const Step& step : steps) {
        std::string result = step.state == "done" ? "exit " + std::to_string(step.exit_code) : step.state;
        printf("%4d  %s  %-11s  %s\n", step.number, step.started_at.c_str(), result.c_str(), command_text(step).c_str());
    }
    return 0;
}

// Reads the options of "watch". Returns false if they are wrong.
bool read_watch_options(const std::vector<std::string>& args, WatchOptions& options) {
    for (size_t i = 1; i < args.size(); i += 2) {
        if (i + 1 >= args.size()) return false;
        char* end = nullptr;
        long number = strtol(args[i + 1].c_str(), &end, 10);
        if (*end != '\0' || args[i + 1].empty() || number < 0 || number > 1000000) return false;
        if (args[i] == "--per-second") options.max_deletes_per_second = static_cast<int>(number);
        else if (args[i] == "--per-step") options.max_deletes_per_step = static_cast<int>(number);
        else return false;
    }
    return true;
}

// The default is to keep the file. Without a keyboard we can't ask, so we keep it too.
bool ask_user(const std::string& path) {
    if (!isatty(STDIN_FILENO)) return false;
    printf("You changed %s after this step. Undo it anyway? [y/N] ", printable(path).c_str());
    fflush(stdout);
    std::string answer;
    return std::getline(std::cin, answer) && (answer == "y" || answer == "Y");
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (args.empty()) {
            print_help(stderr);
            return kSafeRunError;
        }
        if (args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
            print_help(stdout);
            return 0;
        }
        if (args[0] == "run") {
            size_t start = args.size() > 1 && args[1] == "--" ? 2 : 1;
            std::vector<std::string> command(args.begin() + static_cast<long>(start), args.end());
            if (!command.empty()) return run(command);
        }
        if (args[0] == "list" && args.size() == 1) return list();
        if (args[0] == "undo" && args.size() == 1) return undo_last_step(open_project(), ask_user);
        WatchOptions options;
        if (args[0] == "watch" && read_watch_options(args, options)) return watch(open_data_folder(), options);
        print_help(stderr);
        return kSafeRunError;
    } catch (const std::exception& error) {
        fprintf(stderr, "saferun: %s\n", error.what());
        return kSafeRunError;
    }
}
