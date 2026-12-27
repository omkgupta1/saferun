// Reads the command line and calls the right part of SafeRun.
#include "policy.h"
#include "run_step.h"
#include "snapshot.h"
#include "store.h"
#include "undo.h"
#include "util.h"
#include "watcher.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void print_help(FILE* out) {
    fprintf(out,
            "SafeRun saves your project before a command runs, locks everything outside it, and can undo it.\n"
            "\n"
            "  saferun run -- <command>   run a command in this folder\n"
            "  saferun list               show all steps\n"
            "  saferun undo               undo the last step that changed something\n"
            "  saferun watch              show what a step does, live, and pause or kill it\n"
            "      --per-second <n>       pause after more than n deleted files in one second (10)\n"
            "      --per-step <n>         pause after more than n deleted files in one step (25)\n"
            "  saferun allow <folder>     let commands of this project change an outside folder too\n"
            "  saferun allow --list\n"
            "  saferun allow --remove <folder>\n"
            "  saferun help               show this text\n");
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

// An allowed folder is copied twice in every step, so a very big one is slow.
const size_t kManyFiles = 10000;

int allow(const std::vector<std::string>& args) {
    Project project = open_project();
    if (args.size() == 2 && args[1] == "--list") {
        std::vector<std::string> paths = load_allowed(project);
        if (paths.empty()) printf("Nothing outside this project is allowed.\n");
        for (const std::string& path : paths) printf("%s\n", printable(path).c_str());
        return 0;
    }
    if (args.size() == 3 && args[1] == "--remove") {
        std::string path = std::filesystem::weakly_canonical(args[2]).string();
        if (!remove_allowed(project, path) && !remove_allowed(project, args[2])) {
            throw std::runtime_error(printable(path) + " is not on the list");
        }
        printf("Locked again: %s\n", printable(path).c_str());
        return 0;
    }
    if (args.size() != 2 || args[1].empty() || args[1][0] == '-') {
        print_help(stderr);
        return kSafeRunError;
    }

    std::string path = std::filesystem::canonical(args[1]).string();   // throws if it doesn't exist
    if (!std::filesystem::is_directory(path)) throw std::runtime_error(printable(path) + " is not a folder");
    std::string reason = why_never_allowed(project, path);   // before we count the files of a whole disk
    if (!reason.empty()) throw std::runtime_error("cannot allow " + printable(path) + ": " + reason);
    size_t files = scan(path).entries.size();
    if (files > kManyFiles) {
        printf("%s has %zu files. They are copied before and after every step. Allow it? [y/N] ",
               printable(path).c_str(), files);
        fflush(stdout);
        std::string answer;
        if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y")) return 1;
    }
    add_allowed(project, path);
    printf("Allowed: %s   It is saved before every step.\n", printable(path).c_str());
    return 0;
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
            if (!command.empty()) return run_step(command, ask_user);
        }
        if (args[0] == "list" && args.size() == 1) return list();
        if (args[0] == "allow") return allow(args);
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
