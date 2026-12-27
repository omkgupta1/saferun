#include "store.h"

#include "util.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <pwd.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::string home_from_system() {
    passwd* user = getpwuid(getuid());
    return user && user->pw_dir ? user->pw_dir : "";
}

std::string data_home() {
    const char* custom = getenv("SAFERUN_HOME");
    if (custom && *custom) return fs::absolute(custom).string();
    const char* home = getenv("HOME");
    std::string base = home && *home ? home : home_from_system();
    if (base.empty()) throw std::runtime_error("cannot find your home folder");
    return base + "/.saferun";
}

// Turns a path into a short number (FNV-1a), so that two projects with the same
// name get different folders. It isn't secret. project.txt catches a collision.
std::string short_hash(const std::string& text) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : text) hash = (hash ^ c) * 1099511628211ULL;
    char result[7];
    snprintf(result, sizeof result, "%06llx", static_cast<unsigned long long>(hash & 0xffffff));
    return result;
}

// A step folder has a name made only of digits. Returns 0 for anything else.
int step_number(const std::string& name) {
    if (name.empty() || name.size() > 9) return 0;
    if (!std::all_of(name.begin(), name.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) return 0;
    return std::stoi(name);
}

std::vector<int> step_numbers(const Project& project) {
    std::vector<int> numbers;
    for (const auto& item : fs::directory_iterator(project.data + "/steps")) {
        int number = step_number(item.path().filename().string());
        if (number > 0) numbers.push_back(number);
    }
    std::sort(numbers.begin(), numbers.end());
    return numbers;
}

}  // namespace

std::vector<std::string> home_folders() {
    std::vector<std::string> folders;
    const char* home = getenv("HOME");
    // Both, because the variable HOME can be changed.
    for (const std::string& folder : {std::string(home ? home : ""), home_from_system()}) {
        if (!folder.empty()) folders.push_back(folder);
    }
    return folders;
}

// It asks the file system if two paths are the same folder. Comparing text is not
// enough, because /Users/om and /users/OM can be the same folder on a Mac.
bool folder_contains(const std::string& outer, const std::string& inside) {
    std::error_code error;
    fs::path current = fs::weakly_canonical(inside, error);   // the part that exists becomes real
    if (error) return false;
    while (true) {
        if (current == outer || fs::equivalent(current, outer, error)) return true;
        if (current == current.parent_path()) return false;
        current = current.parent_path();
    }
}

// Writes a temporary file and renames it. A crash leaves the old file or the
// new file, never half of one.
void write_file(const std::string& path, const std::string& text) {
    // The process ID is in the name, because two SafeRuns may write the same file.
    std::string temporary = path + "." + std::to_string(getpid()) + ".tmp";
    int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) fail("open " + temporary);
    size_t done = 0;
    while (done < text.size()) {
        ssize_t count = write(fd, text.data() + done, text.size() - done);   // may write only a part
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            int error = errno;
            close(fd);
            errno = error;
            fail("write " + temporary);
        }
        done += static_cast<size_t>(count);
    }
    if (fsync(fd) != 0) {
        int error = errno;
        close(fd);
        errno = error;
        fail("fsync " + temporary);
    }
    if (close(fd) != 0) fail("close " + temporary);
    if (rename(temporary.c_str(), path.c_str()) != 0) fail("rename " + temporary);
}

void make_folder(const std::string& path) {
    if (mkdir(path.c_str(), 0700) == 0) return;
    int error = errno;
    if (error == EEXIST && fs::is_directory(path)) return;
    errno = error;
    fail("mkdir " + path);
}

std::string open_data_folder() {
    std::string data = data_home();
    make_folder(data);
    return fs::canonical(data).string();
}

Project open_project() {
    Project project;
    project.root = fs::canonical(fs::current_path()).string();

    // Check the home folder before we create or copy anything.
    for (const std::string& home : home_folders()) {
        if (folder_contains(project.root, home)) {
            throw std::runtime_error("refusing to run in " + project.root +
                                     ", because it contains your whole home folder. Go into a project folder first");
        }
    }

    std::string data = open_data_folder();
    if (folder_contains(project.root, data) || folder_contains(data, project.root)) {
        throw std::runtime_error("refusing to run in " + project.root +
                                 ", because SafeRun keeps its own data there");
    }

    make_folder(data + "/projects");
    std::string name = fs::path(project.root).filename().string();
    project.data = data + "/projects/" + name + "-" + short_hash(project.root);
    make_folder(project.data);
    make_folder(project.data + "/steps");
    make_folder(project.data + "/trash");

    std::string path_file = project.data + "/project.txt";
    if (fs::exists(path_file)) {
        std::ifstream file(path_file, std::ios::binary);
        std::string saved((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (saved != project.root) throw std::runtime_error(project.data + " belongs to another project: " + saved);
    } else {
        write_file(path_file, project.root);
    }
    return project;
}

ProjectLock::ProjectLock(const Project& project, Mode mode) {
    std::string path = project.data + "/lock";
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0) fail("open " + path);
    if (flock(fd_, (mode == Mode::shared ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
        int error = errno;
        close(fd_);
        if (error == EWOULDBLOCK) {
            throw std::runtime_error(mode == Mode::shared ? "an undo is running in this project, try again soon"
                                                          : "a step is still running in this project");
        }
        errno = error;
        fail("flock " + path);
    }
}

ProjectLock::~ProjectLock() { close(fd_); }

std::string step_folder(const Project& project, int number) {
    char name[16];
    snprintf(name, sizeof name, "%04d", number);
    return project.data + "/steps/" + name;
}

std::string copy_folder_of(const Project& project, const Step& step, size_t place, const std::string& when) {
    std::string folder = step_folder(project, step.number);
    return place == 0 ? folder + "/" + when : folder + "/outside/" + std::to_string(place) + "/" + when;
}

void make_copy_folder(const Project& project, const Step& step, size_t place) {
    make_folder(step_folder(project, step.number) + "/outside");
    make_folder(step_folder(project, step.number) + "/outside/" + std::to_string(place));
}

std::string time_now() {
    time_t now = time(nullptr);
    tm parts = {};
    gmtime_r(&now, &parts);
    char text[32];
    strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &parts);
    return text;
}

Step create_step(const Project& project, const std::string& kind, const std::vector<std::string>& command) {
    std::vector<int> numbers = step_numbers(project);
    Step step;
    step.number = numbers.empty() ? 1 : numbers.back() + 1;
    // mkdir fails if the folder exists. So if two SafeRuns want the same
    // number, only one gets it, and the other one takes the next number.
    while (mkdir(step_folder(project, step.number).c_str(), 0700) != 0) {
        if (errno != EEXIST) fail("mkdir " + step_folder(project, step.number));
        step.number++;
    }
    step.kind = kind;
    step.state = "started";
    step.command = command;
    step.started_at = time_now();
    SavedPlace place;
    place.root = project.root;
    step.places.push_back(place);
    save_step(project, step);
    return step;
}

void save_step(const Project& project, const Step& step) {
    json places = json::array();
    for (const SavedPlace& place : step.places) {
        places.push_back({{"root", place.root}, {"only", place.only},
                          {"before_not_saved", place.before_not_saved}, {"after_not_saved", place.after_not_saved}});
    }
    json data = {
        {"version", 1},
        {"step", step.number},
        {"kind", step.kind},
        {"state", step.state},
        {"command", step.command},
        {"started_at", step.started_at},
        {"ended_at", step.ended_at},
        {"exit_code", step.exit_code},
        {"process_group", step.process_group},
        {"watched", step.watched},
        {"undoes", step.undoes},
        {"places", places},
        {"blocked", step.blocked},
    };
    // A command can contain bytes that are not valid text. Replace them, don't crash.
    write_file(step_folder(project, step.number) + "/meta.json",
               data.dump(2, ' ', false, json::error_handler_t::replace) + "\n");
}

std::vector<Step> load_steps(const Project& project) {
    std::vector<Step> steps;
    for (int number : step_numbers(project)) {
        std::string path = step_folder(project, number) + "/meta.json";
        std::ifstream file(path);
        if (!file) continue;   // SafeRun was stopped before it could write the file
        try {
            json data = json::parse(file);
            Step step;
            step.number = number;
            step.kind = data.at("kind");
            step.state = data.at("state");
            step.command = data.at("command").get<std::vector<std::string>>();
            step.started_at = data.at("started_at");
            step.ended_at = data.at("ended_at");
            step.exit_code = data.at("exit_code");
            step.process_group = data.at("process_group");
            step.watched = data.value("watched", false);   // Phase 1 did not write this yet
            step.undoes = data.at("undoes");
            // Steps from Phase 1 and 2 saved only the project, and have these fields directly in `data`.
            json places = data.contains("places") ? data["places"] : json::array({data});
            for (const json& item : places) {
                SavedPlace place;
                place.root = item.value("root", project.root);
                place.only = item.value("only", "");
                place.before_not_saved = item.at("before_not_saved").get<std::vector<std::string>>();
                place.after_not_saved = item.at("after_not_saved").get<std::vector<std::string>>();
                step.places.push_back(place);
            }
            step.blocked = data.value("blocked", std::vector<std::string>());
            steps.push_back(step);
        } catch (const json::exception& error) {
            throw std::runtime_error("cannot read " + path + ": " + error.what());
        }
    }
    return steps;
}
