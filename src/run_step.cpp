#include "run_step.h"

#include "diff.h"
#include "events.h"
#include "ipc.h"
#include "policy.h"
#include "runner.h"
#include "sandbox.h"
#include "snapshot.h"
#include "store.h"
#include "util.h"
#include "watcher.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <map>
#include <unistd.h>

// SafeRun's own messages go to standard error. Standard output belongs to the
// command, so "saferun run -- ls > files.txt" gives a clean file.

namespace {

const size_t kMaxLines = 50;
const size_t kMaxQuestions = 10;

// ------------------------------------------------------------------ results

void print_changes(const Step& step, const std::vector<PlaceDiff>& diffs, size_t count) {
    size_t printed = 0;
    for (size_t place = 0; place < diffs.size(); place++) {
        for (const Change& change : diffs[place].changes) {
            if (printed++ >= kMaxLines) continue;
            const char* word = change.kind == ChangeKind::created   ? "NEW"
                               : change.kind == ChangeKind::changed ? "CHANGED"
                               : change.kind == ChangeKind::deleted ? "DELETED"
                                                                    : "UNKNOWN";
            fprintf(stderr, "  %-9s %s\n", word, shown_path(step, place, change.path).c_str());
        }
    }
    if (count > kMaxLines) fprintf(stderr, "  ... and %zu more\n", count - kMaxLines);
}

// We have two independent lists: the comparison of the two copies, and the event
// log. A file that is only in the first one was changed in a way we don't watch.
void print_unseen(const Project& project, const Step& step, const std::vector<PlaceDiff>& diffs) {
    LoggedPaths logged = read_event_log(step_folder(project, step.number) + "/events.jsonl");
    std::vector<std::string> unseen;
    for (size_t place = 0; place < diffs.size(); place++) {
        const PlaceDiff& diff = diffs[place];
        for (const Change& change : diff.changes) {
            const Entry* entry = diff.after.find(change.path);
            if (!entry) entry = diff.before.find(change.path);
            if (entry && entry->kind == EntryKind::folder) continue;
            std::string full = step.places[place].root + "/" + change.path;
            if (!logged.covers(full)) unseen.push_back(shown_path(step, place, change.path));
        }
    }
    if (unseen.empty()) return;
    fprintf(stderr, "saferun: %zu changed files are missing in the live view, for example %s\n", unseen.size(),
            unseen[0].c_str());
}

// ------------------------------------------------------------------ one run

// Saves every place. Returns false if something could not be saved.
bool save_before(const Project& project, Step& step) {
    bool complete = true;
    for (size_t i = 0; i < step.places.size(); i++) {
        SavedPlace& place = step.places[i];
        if (i > 0) make_copy_folder(project, step, i);
        place.before_not_saved = save_copy(place.root, copy_folder_of(project, step, i, "before"), place.only);
        for (const std::string& path : place.before_not_saved) {
            if (complete) fprintf(stderr, "saferun: the command was not started, because these could not be saved:\n");
            complete = false;
            fprintf(stderr, "  %s\n", shown_path(step, i, path).c_str());
        }
    }
    return complete;
}

void save_after(const Project& project, Step& step) {
    for (size_t i = 0; i < step.places.size(); i++) {
        SavedPlace& place = step.places[i];
        place.after_not_saved = save_copy(place.root, copy_folder_of(project, step, i, "after"), place.only);
    }
    step.ended_at = time_now();
    step.state = "done";
    save_step(project, step);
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

// `allowed` are the outside paths that this step may change. They are saved first.
Step run_once(const Project& project, const std::vector<std::string>& command, const std::vector<std::string>& allowed) {
    ProjectLock lock(project, ProjectLock::Mode::shared);
    Step step = create_step(project, "run", command);
    step.exit_code = kSafeRunError;
    try {
        for (const std::string& path : allowed) step.places.push_back(place_for(path));
        if (!save_before(project, step)) step.state = "not started";
    } catch (...) {
        step.state = "not started";
        save_step(project, step);
        throw;
    }
    save_step(project, step);
    if (step.state == "not started") return step;

    fprintf(stderr, "Step %d   %s\n", step.number, command_text(step).c_str());
    std::string data = open_data_folder();
    WatchConnection connection(watch_socket_path(data));
    if (!connection.connected()) fprintf(stderr, "No live view. Start it with: saferun watch\n");

    RunResult result = run_command(locked_command(command, {project.root, data, allowed}),
                                   [&](pid_t group) { connect_to_watch(project, step, connection, group); });
    step.exit_code = result.exit_code;
    step.process_group = result.process_group;
    bool knows_blocked = false;
    if (step.watched) {
        std::optional<StepSeen> seen = connection.finish();
        step.watched = seen && seen->lost == 0 && seen->not_understood == 0;
        if (!step.watched) fprintf(stderr, "saferun: the live view may have missed some files.\n");
        if (seen) step.blocked = seen->blocked;
        knows_blocked = seen && seen->knows_blocked;
    }
    save_step(project, step);

    if (result.still_running) {
        fprintf(stderr, "saferun: a process of this step is still running (process group %d). "
                        "What it changes from now on is not part of this step.\n", result.process_group);
    }

    // From here on, a problem of ours must not hide how the command ended.
    try {
        save_after(project, step);
        std::vector<PlaceDiff> diffs;
        size_t count = 0;
        for (size_t i = 0; i < step.places.size(); i++) {
            diffs.push_back(compare_place(project, step, i));
            count += diffs.back().changes.size();
        }
        print_changes(step, diffs, count);
        if (step.watched) print_unseen(project, step, diffs);
        fprintf(stderr, "Step %d ended with exit code %d. %zu changes.\n", step.number, step.exit_code, count);
        if (step.exit_code != 0 && !knows_blocked) {
            fprintf(stderr, "Files outside the project are locked. \"saferun watch\" shows if one was blocked.\n");
        }
    } catch (const std::exception& error) {
        fprintf(stderr, "saferun: the command ran, but saving its result failed: %s\n", error.what());
    }
    return step;
}

// ------------------------------------------------------------------ blocked files

// What to ask about: one file, or a folder if several files in it were blocked.
struct Question {
    std::string path;
    size_t files = 1;
};

std::vector<Question> questions_for(const Project& project, const std::vector<std::string>& blocked) {
    std::map<std::string, std::vector<std::string>> by_folder;
    for (const std::string& path : blocked) {
        by_folder[std::filesystem::path(path).parent_path().string()].push_back(path);
    }
    std::vector<Question> questions;
    for (const auto& [folder, paths] : by_folder) {
        if (paths.size() > 1 && why_never_allowed(project, folder).empty()) {
            questions.push_back({folder, paths.size()});
        } else {
            for (const std::string& path : paths) questions.push_back({path, 1});
        }
    }
    return questions;
}

char ask_letter(const std::string& text) {
    fprintf(stderr, "%s", text.c_str());
    std::string answer;
    if (!std::getline(std::cin, answer) || answer.empty()) return 'n';
    return answer[0];
}

// The folder that "always" would allow: the path itself, or the folder of a file.
std::string folder_for_always(const std::string& path) {
    std::error_code error;
    if (std::filesystem::is_directory(std::filesystem::symlink_status(path, error))) return path;
    return std::filesystem::path(path).parent_path().string();
}

// Asks about each blocked file. Returns the paths that are allowed once.
// "Always" is remembered in allowed.txt.
std::vector<std::string> ask_about_blocked(const Project& project, const Step& step, bool& always) {
    std::vector<std::string> once;
    std::vector<Question> questions = questions_for(project, step.blocked);
    bool can_ask = isatty(STDIN_FILENO) && isatty(STDERR_FILENO);
    size_t shown = 0;
    for (const Question& question : questions) {
        if (shown++ >= kMaxQuestions) {
            fprintf(stderr, "... and %zu more blocked places\n", questions.size() - kMaxQuestions);
            break;
        }
        std::string count = question.files > 1 ? "/   (" + std::to_string(question.files) + " files)" : "";
        std::string reason = why_never_allowed(project, question.path);
        fprintf(stderr, "BLOCKED   %s%s   %s\n", printable(question.path).c_str(), count.c_str(),
                reason.empty() ? "outside the project" : ("stays locked: " + reason).c_str());
        if (!can_ask || !reason.empty()) continue;

        std::string folder = folder_for_always(question.path);
        bool can_always = why_never_allowed(project, folder).empty();
        std::string text = "          [n] no   [o] once";
        if (can_always) text += "   [a] always allow " + printable(folder);
        char answer = ask_letter(text + "   > ");
        if (answer == 'o') once.push_back(question.path);
        if (answer == 'a' && can_always) {
            add_allowed(project, folder);
            always = true;
        }
    }
    if (!can_ask && !questions.empty()) {
        fprintf(stderr, "To allow a folder in this project: saferun allow <folder>\n");
    }
    return once;
}

// A path on the list could be replaced by a link to another place later.
void check_allowed(const Project& project, const std::vector<std::string>& paths) {
    for (const std::string& path : paths) {
        std::string reason = why_never_allowed(project, path);
        std::filesystem::path parent = std::filesystem::path(path).parent_path();
        if (reason.empty() && std::filesystem::weakly_canonical(parent) != parent) {
            reason = "a folder above it is now a link to another place";
        }
        if (!reason.empty()) {
            throw std::runtime_error("the allowed path " + printable(path) + " can't be used: " + reason +
                                     ". Remove it with: saferun allow --remove <folder>");
        }
    }
}

}  // namespace

std::string command_text(const Step& step) {
    if (step.kind == "undo") return "undo of step " + std::to_string(step.undoes);
    std::string text;
    for (const std::string& word : step.command) text += (text.empty() ? "" : " ") + word;
    return printable(text);
}

int run_step(const std::vector<std::string>& command, const AskUser& ask_edited) {
    // sandbox-exec has its own exit codes for this, so check it before.
    if (int problem = program_problem(command[0])) {
        fprintf(stderr, "saferun: cannot start '%s': %s\n", printable(command[0]).c_str(),
                problem == 127 ? "no such program" : "it is not a program you may run");
        return problem;
    }
    Project project = open_project();
    std::vector<std::string> once;
    while (true) {
        std::vector<std::string> allowed = load_allowed(project);
        for (const std::string& path : once) {
            bool covered = std::any_of(allowed.begin(), allowed.end(),
                                       [&](const std::string& other) { return folder_contains(other, path); });
            if (!covered) allowed.push_back(path);
        }
        check_allowed(project, allowed);
        Step step = run_once(project, command, allowed);

        // 128 and more: you or a signal ended it, so you don't want to run it again.
        if (step.blocked.empty() || step.exit_code >= 128) return step.exit_code;
        bool always = false;
        std::vector<std::string> more = ask_about_blocked(project, step, always);
        if (more.empty() && !always) return step.exit_code;

        once.insert(once.end(), more.begin(), more.end());
        if (ask_letter("Undo step " + std::to_string(step.number) + " and run it again? If it used the internet, "
                       "it may send something twice. [y/N] ") != 'y') {
            return step.exit_code;
        }
        // The step may have stopped halfway. Start again from clean files.
        if (!undo_step(project, step.number, ask_edited)) {
            fprintf(stderr, "saferun: step %d could not be undone completely, so it does not run again.\n", step.number);
            return step.exit_code;
        }
    }
}
