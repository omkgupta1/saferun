#include "events.h"

#include <fcntl.h>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <sys/stat.h>

using nlohmann::json;

namespace {

bool is_folder(const json& file) {
    return S_ISDIR(file.at("stat").at("st_mode").get<unsigned>());
}

std::string path_of(const json& file) { return file.at("path").get<std::string>(); }

// A new name: the folder and the file name are two separate fields.
std::string join(const json& folder, const json& name) {
    std::string path = path_of(folder);
    return (path == "/" ? "" : path) + "/" + name.get<std::string>();
}

// Where a file is created or moved to: a file that exists, or a new name.
std::string destination_of(const json& details) {
    const json& destination = details.at("destination");
    if (destination.contains("existing_file")) return path_of(destination["existing_file"]);
    const json& new_path = destination.at("new_path");
    return join(new_path.at("dir"), new_path.at("filename"));
}

}  // namespace

const std::vector<std::string>& event_names() {
    static const std::vector<std::string> names = {"open",     "create", "close",    "rename", "unlink", "clone",
                                                   "copyfile", "link",   "truncate", "setmode", "fork",  "exit"};
    return names;
}

const char* action_name(Action action) {
    switch (action) {
        case Action::read: return "read";
        case Action::change: return "change";
        case Action::create: return "create";
        case Action::remove: return "delete";
        case Action::rename: return "rename";
        case Action::fork: return "fork";
        case Action::exit: return "exit";
    }
    return "unknown";
}

std::vector<FileEvent> parse_event(const std::string& line) {
    json data = json::parse(line);
    const json& process = data.at("process");

    FileEvent base;
    base.time = data.at("time").get<std::string>();
    base.pid = process.at("audit_token").at("pid").get<pid_t>();
    base.group = process.at("group_id").get<pid_t>();
    base.program = path_of(process.at("executable"));

    const json& event = data.at("event");
    if (!event.is_object() || event.empty()) throw std::runtime_error("an event without a kind");
    const std::string kind = event.begin().key();
    const json& details = event.begin().value();

    std::vector<FileEvent> result;
    auto add = [&](Action action, const std::string& path, bool folder = false) {
        FileEvent item = base;
        item.action = action;
        item.path = path;
        item.is_folder = folder;
        result.push_back(item);
    };

    if (kind == "open") {
        // Other bits can be set as well, so test each bit with &.
        int flags = details.at("fflag").get<int>();
        const json& file = details.at("file");
        if (flags & FREAD) add(Action::read, path_of(file), is_folder(file));
        if (flags & FWRITE) add(Action::change, path_of(file), is_folder(file));
    } else if (kind == "close") {
        const json& file = details.at("target");
        if (details.at("modified").get<bool>()) add(Action::change, path_of(file), is_folder(file));
    } else if (kind == "create") {
        const json& destination = details.at("destination");
        bool folder = destination.contains("existing_file") && is_folder(destination["existing_file"]);
        add(Action::create, destination_of(details), folder);
    } else if (kind == "unlink") {
        const json& file = details.at("target");
        add(Action::remove, path_of(file), is_folder(file));
    } else if (kind == "rename") {
        const json& file = details.at("source");
        add(Action::rename, path_of(file), is_folder(file));
        result.back().new_path = destination_of(details);
    } else if (kind == "clone") {
        const json& file = details.at("source");
        add(Action::read, path_of(file), is_folder(file));
        add(Action::create, join(details.at("target_dir"), details.at("target_name")), is_folder(file));
    } else if (kind == "copyfile") {
        const json& file = details.at("source");
        add(Action::read, path_of(file), is_folder(file));
        add(Action::create, join(details.at("target_dir"), details.at("target_name")), is_folder(file));
    } else if (kind == "link") {
        add(Action::create, join(details.at("target_dir"), details.at("target_filename")));
    } else if (kind == "truncate" || kind == "setmode") {
        const json& file = details.at("target");
        add(Action::change, path_of(file), is_folder(file));
    } else if (kind == "fork") {
        add(Action::fork, "");
        result.back().child = details.at("child").at("audit_token").at("pid").get<pid_t>();
    } else if (kind == "exit") {
        add(Action::exit, "");
    }
    return result;
}

std::string event_to_json(const FileEvent& event) {
    json data = {{"time", event.time}, {"action", action_name(event.action)}, {"path", event.path},
                 {"folder", event.is_folder}, {"pid", event.pid}, {"program", event.program}};
    if (event.action == Action::rename) data["new_path"] = event.new_path;
    return data.dump(-1, ' ', false, json::error_handler_t::replace);
}

bool LoggedPaths::covers(const std::string& path) const {
    if (changed.count(path)) return true;
    for (size_t end = path.size(); end != std::string::npos && end > 0; end = path.rfind('/', end - 1)) {
        if (renamed.count(path.substr(0, end))) return true;
    }
    return false;
}

LoggedPaths read_event_log(const std::string& file) {
    LoggedPaths paths;
    std::ifstream input(file);
    std::string line;
    while (std::getline(input, line)) {
        json data = json::parse(line, nullptr, false);   // false: no exception for a broken last line
        if (data.is_discarded()) continue;
        std::string action = data.value("action", "");
        if (action == "read") continue;
        std::set<std::string>& target = action == "rename" ? paths.renamed : paths.changed;
        target.insert(data.value("path", ""));
        if (action == "rename") target.insert(data.value("new_path", ""));
    }
    return paths;
}
