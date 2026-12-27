// Reads the command line and calls the right part of SafeRun.
#include "runner.h"
#include "snapshot.h"
#include "store.h"
#include "undo.h"
#include "util.h"

#include <cstdio>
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
    RunResult result = run_command(command);
    step.exit_code = result.exit_code;
    step.process_group = result.process_group;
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
        print_help(stderr);
        return kSafeRunError;
    } catch (const std::exception& error) {
        fprintf(stderr, "saferun: %s\n", error.what());
        return kSafeRunError;
    }
}
