#include "diff.h"

#include "util.h"

PlaceDiff compare_place(const Project& project, const Step& step, size_t place) {
    const SavedPlace& saved = step.places.at(place);
    PlaceDiff diff;
    diff.before = scan(copy_folder_of(project, step, place, "before"));
    diff.after = scan(copy_folder_of(project, step, place, "after"));
    // The copies have no trace of files that we couldn't read. meta.json does.
    diff.before.unreadable.insert(saved.before_not_saved.begin(), saved.before_not_saved.end());
    diff.after.unreadable.insert(saved.after_not_saved.begin(), saved.after_not_saved.end());
    diff.changes = compare(diff.before, diff.after);
    return diff;
}

std::string shown_path(const Step& step, size_t place, const std::string& path) {
    return printable(place == 0 ? path : step.places.at(place).root + "/" + path);
}
