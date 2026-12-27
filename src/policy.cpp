#include "policy.h"

#include "util.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace {

std::string list_file(const Project& project) { return project.data + "/allowed.txt"; }

void save_allowed(const Project& project, const std::vector<std::string>& paths) {
    std::string text;
    for (const std::string& path : paths) text += path + "\n";
    write_file(list_file(project), text);
}

bool is_below(const std::string& path, const std::string& folder) {
    return path == folder || path.compare(0, folder.size() + 1, folder + "/") == 0;
}

}  // namespace

std::string why_never_allowed(const Project& project, const std::string& path) {
    if (path.empty() || path[0] != '/' || path.find('\n') != std::string::npos) return "this is not a usable path";
    // An allowed place is saved before every step. So it must not contain everything.
    for (const std::string& home : home_folders()) {
        if (folder_contains(path, home)) return "it contains your whole home folder";
    }
    std::string data = open_data_folder();
    if (folder_contains(path, data) || folder_contains(data, path)) return "SafeRun keeps the saved copies there";
    if (folder_contains(path, project.root)) return "it contains this project";
    if (folder_contains(project.root, path)) return "it is inside the project, so it is not locked";
    return "";
}

std::vector<std::string> load_allowed(const Project& project) {
    std::vector<std::string> paths;
    std::ifstream file(list_file(project));
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty()) paths.push_back(line);
    }
    return paths;
}

void add_allowed(const Project& project, const std::string& path) {
    std::string reason = why_never_allowed(project, path);
    if (!reason.empty()) throw std::runtime_error("cannot allow " + printable(path) + ": " + reason);
    std::vector<std::string> paths = load_allowed(project);
    if (std::any_of(paths.begin(), paths.end(), [&](const auto& old) { return is_below(path, old); })) return;
    // The new folder may contain folders that are on the list already.
    paths.erase(std::remove_if(paths.begin(), paths.end(), [&](const auto& old) { return is_below(old, path); }),
                paths.end());
    paths.push_back(path);
    save_allowed(project, paths);
}

bool remove_allowed(const Project& project, const std::string& path) {
    std::vector<std::string> paths = load_allowed(project);
    auto found = std::find(paths.begin(), paths.end(), path);
    if (found == paths.end()) return false;
    paths.erase(found);
    save_allowed(project, paths);
    return true;
}

SavedPlace place_for(const std::string& path) {
    // The folder above it is the root. So we also notice when the path itself is
    // created or deleted, and a single file works the same way as a folder.
    fs::path full(path);
    SavedPlace place;
    place.root = full.parent_path().string();
    place.only = full.filename().string();
    return place;
}
