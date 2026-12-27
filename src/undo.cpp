#include "undo.h"

#include "diff.h"
#include "snapshot.h"
#include "util.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool is_folder(const Entry* entry) { return entry && entry->kind == EntryKind::folder; }

std::string parent_of(const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? "" : path.substr(0, slash);
}

// Does the file work of one undo. A problem with one file doesn't stop the
// others: it is reported, and the undo goes on.
class Restorer {
public:
    Restorer(std::string root, const Tree& before, const Tree& now, std::string trash)
        : root_(std::move(root)), before_(before), now_(now), trash_(std::move(trash)) {}

    void restore(const std::vector<std::string>& paths) {
        for (const std::string& path : paths) open_changed_folder(path);
        for (const std::string& path : paths) remove_new_file(path);
        // Backwards: "a/b" comes before "a", so a folder is empty when we reach it.
        for (auto path = paths.rbegin(); path != paths.rend(); ++path) remove_new_folder(*path);
        for (const std::string& path : paths) put_back(path);
        set_folder_permissions();
    }

    int problems() const { return problems_; }

private:
    std::string full(const std::string& path) const { return path.empty() ? root_ : root_ + "/" + path; }

    void problem(const std::string& path, const std::string& reason) {
        fprintf(stderr, "  PROBLEM   %s: %s\n", printable(path).c_str(), reason.c_str());
        problems_++;
    }

    // If a folder in the path is now a symbolic link, writing "inside" it would
    // change files in another place, maybe outside the project.
    bool path_stays_inside(const std::string& path) {
        for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) {
            struct stat info;
            std::string folder = path.substr(0, slash);
            if (lstat(full(folder).c_str(), &info) != 0) return errno == ENOENT;
            if (!S_ISDIR(info.st_mode)) {
                problem(path, folder + " is not a real folder any more");
                return false;
            }
        }
        return true;
    }

    // We can only add or remove names in a folder that we may write to. The old
    // permissions are remembered and set again at the end.
    void make_writable(const std::string& folder) {
        struct stat info;
        if (lstat(full(folder).c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return;
        if ((info.st_mode & 0700) == 0700) return;
        if (chmod(full(folder).c_str(), (info.st_mode & 0777) | 0700) != 0) return;   // the next call will report it
        folder_modes_.try_emplace(folder, info.st_mode & 0777);
    }

    // The step changed the permissions of this folder.
    void open_changed_folder(const std::string& path) {
        if (!is_folder(before_.find(path)) || !is_folder(now_.find(path)) || !path_stays_inside(path)) return;
        folder_modes_[path] = before_.find(path)->mode;
        if (chmod(full(path).c_str(), before_.find(path)->mode | 0700) != 0) problem(path, strerror(errno));
    }

    // Must the thing that is there now go away before the old one can come back?
    bool must_be_removed(const std::string& path) const {
        const Entry* old = before_.find(path);
        const Entry* current = now_.find(path);
        return current && (!old || is_folder(old) != is_folder(current));
    }

    // Files go to the trash folder and are not deleted, in case the undo was a mistake.
    void remove_new_file(const std::string& path) {
        if (!must_be_removed(path) || is_folder(now_.find(path)) || !path_stays_inside(path)) return;
        make_writable(parent_of(path));
        std::string target = trash_ + "/" + path;
        std::error_code error;
        std::filesystem::create_directories(std::filesystem::path(target).parent_path(), error);
        if (error) return problem(path, error.message());
        if (rename(full(path).c_str(), target.c_str()) == 0) return;
        // rename can't move a file to another disk. Copy it there, then remove it here.
        if (errno == EXDEV && clone_file(full(path), target) && unlink(full(path).c_str()) == 0) return;
        problem(path, strerror(errno));
    }

    void remove_new_folder(const std::string& path) {
        if (!must_be_removed(path) || !is_folder(now_.find(path)) || !path_stays_inside(path)) return;
        make_writable(parent_of(path));
        if (rmdir(full(path).c_str()) == 0) return;
        if (errno == ENOTEMPTY) {   // rmdir never deletes a folder that has something in it
            printf("  KEPT      %s/   it has other files in it\n", printable(path).c_str());
        } else {
            problem(path, strerror(errno));
        }
    }

    bool make_parents(const std::string& path) {
        for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) {
            std::string folder = path.substr(0, slash);
            if (mkdir(full(folder).c_str(), 0755) != 0 && errno != EEXIST) {
                problem(path, strerror(errno));
                return false;
            }
        }
        return true;
    }

    void put_back(const std::string& path) {
        const Entry* old = before_.find(path);
        if (!old || !path_stays_inside(path) || !make_parents(path)) return;
        make_writable(parent_of(path));

        if (old->kind == EntryKind::folder) {
            if (mkdir(full(path).c_str(), 0700) != 0 && errno != EEXIST) return problem(path, strerror(errno));
            folder_modes_[path] = old->mode;
            return;
        }
        // Build the file under another name and then rename it. rename is atomic:
        // everyone sees the full old file or the full new file, never half of one.
        std::string parent = parent_of(path);
        std::string temporary = full(parent) + "/.saferun-" + std::to_string(getpid()) + "-" +
                                std::to_string(counter_++) + ".tmp";
        if (!clone_file(before_.root + "/" + path, temporary)) return problem(path, strerror(errno));
        if (rename(temporary.c_str(), full(path).c_str()) != 0) {
            int error = errno;
            unlink(temporary.c_str());
            problem(path, strerror(error));
        }
    }

    // Last, and the deepest folders first: a read-only folder can't be filled.
    void set_folder_permissions() {
        for (auto item = folder_modes_.rbegin(); item != folder_modes_.rend(); ++item) {
            struct stat info;
            if (!path_stays_inside(item->first)) continue;
            if (lstat(full(item->first).c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) continue;
            if (chmod(full(item->first).c_str(), item->second) != 0) problem(item->first, strerror(errno));
        }
    }

    std::string root_;
    const Tree& before_;
    const Tree& now_;
    std::string trash_;
    std::map<std::string, mode_t> folder_modes_;
    int problems_ = 0;
    int counter_ = 0;
};

// SafeRun was stopped before it could save "after". No later step has changed these
// places through SafeRun, so a copy of them as they are now takes its place.
void finish_step(const Project& project, Step& step) {
    printf("Step %d did not finish. Using the files as they are now as its result.\n", step.number);
    for (size_t i = 0; i < step.places.size(); i++) {
        std::string after = copy_folder_of(project, step, i, "after");
        if (std::filesystem::exists(after)) continue;
        step.places[i].after_not_saved = save_copy(step.places[i].root, after, step.places[i].only);
    }
    step.state = "done";
    step.ended_at = time_now();
    save_step(project, step);
}

// Was this path edited after the step ended?
bool edited_later(const Tree& before, const Tree& after, const Tree& now, const std::string& path) {
    const Entry* current = now.find(path);
    // Putting back a folder that exists again changes nothing in it.
    if (is_folder(before.find(path)) && !after.find(path) && is_folder(current)) return false;
    // A new folder is only removed if it is empty, so nothing can be lost.
    if (!before.find(path) && is_folder(after.find(path)) && is_folder(current)) return false;
    if (after.is_unreadable(path)) return !now.is_unreadable(path);
    return !same(after, now, path);
}

// What to do in one place.
struct Plan {
    Tree before;
    Tree now;
    std::vector<std::string> paths;
};

struct Result {
    bool changed_nothing = false;   // the step itself had no changes
    int kept = 0;
    int problems = 0;
};

// Decides which paths of one place are put back. Changes no files.
Plan plan_place(const Project& project, const Step& step, size_t place, const AskUser& ask, Result& result) {
    PlaceDiff diff = compare_place(project, step, place);
    Plan plan;
    plan.now = scan(step.places[place].root, step.places[place].only);
    if (!diff.changes.empty()) result.changed_nothing = false;

    for (const Change& change : diff.changes) {
        std::string shown = shown_path(step, place, change.path);
        if (change.kind == ChangeKind::unknown) {
            printf("  UNKNOWN   %s   there is no saved copy\n", shown.c_str());
            result.kept++;
        } else if (same(diff.before, plan.now, change.path) && !plan.now.is_unreadable(change.path)) {
            continue;   // it is already as it was before the step
        } else if (edited_later(diff.before, diff.after, plan.now, change.path) && !ask(shown)) {
            printf("  KEPT      %s   you changed it after step %d\n", shown.c_str(), step.number);
            result.kept++;
        } else {
            plan.paths.push_back(change.path);
        }
    }
    plan.before = std::move(diff.before);
    return plan;
}

// The caller holds the exclusive lock.
Result undo_one(const Project& project, Step& step, const AskUser& ask) {
    if (step.state != "done") finish_step(project, step);

    // First decide everything, then change files.
    Result result;
    result.changed_nothing = true;
    std::vector<Plan> plans;
    size_t count = 0;
    for (size_t i = 0; i < step.places.size(); i++) {
        plans.push_back(plan_place(project, step, i, ask, result));
        count += plans.back().paths.size();
    }
    if (result.changed_nothing) return result;
    if (count == 0) {
        printf("Step %d: nothing to put back.\n", step.number);
        return result;
    }

    // An undo is a step too. So it can be undone, and nothing it overwrites is lost.
    Step undo = create_step(project, "undo", {});
    undo.undoes = step.number;
    undo.places = step.places;
    for (size_t i = 0; i < undo.places.size(); i++) {
        SavedPlace& place = undo.places[i];
        if (i > 0) make_copy_folder(project, undo, i);
        place.after_not_saved.clear();
        place.before_not_saved = save_copy(place.root, copy_folder_of(project, undo, i, "before"), place.only);
    }
    save_step(project, undo);

    std::string trash = project.data + "/trash/" + std::to_string(undo.number);
    for (size_t i = 0; i < plans.size(); i++) {
        Restorer restorer(step.places[i].root, plans[i].before, plans[i].now,
                          i == 0 ? trash : trash + "-outside-" + std::to_string(i));
        restorer.restore(plans[i].paths);
        result.problems += restorer.problems();
    }

    for (size_t i = 0; i < undo.places.size(); i++) {
        SavedPlace& place = undo.places[i];
        place.after_not_saved = save_copy(place.root, copy_folder_of(project, undo, i, "after"), place.only);
    }
    undo.exit_code = result.problems == 0 ? 0 : 1;
    undo.ended_at = time_now();
    undo.state = "done";
    save_step(project, undo);

    printf("Undid step %d: %zu paths, %d kept, %d problems. This undo is step %d.\n", step.number, count,
           result.kept, result.problems, undo.number);
    return result;
}

bool can_be_undone(const Project& project, const Step& step) {
    return step.state != "not started" && std::filesystem::exists(copy_folder_of(project, step, 0, "before"));
}

}  // namespace

int undo_last_step(const Project& project, const AskUser& ask) {
    ProjectLock lock(project, ProjectLock::Mode::exclusive);
    std::vector<Step> steps = load_steps(project);
    for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
        if (!can_be_undone(project, *step)) continue;
        Result result = undo_one(project, *step, ask);
        if (!result.changed_nothing) return result.problems == 0 ? 0 : 1;
        printf("Step %d changed nothing, going one step back.\n", step->number);
    }
    printf("There is no step to undo.\n");
    return 0;
}

bool undo_step(const Project& project, int number, const AskUser& ask) {
    ProjectLock lock(project, ProjectLock::Mode::exclusive);
    for (Step& step : load_steps(project)) {
        if (step.number != number) continue;
        if (!can_be_undone(project, step)) return false;
        Result result = undo_one(project, step, ask);
        return result.kept == 0 && result.problems == 0;
    }
    return false;
}
