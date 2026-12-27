#include "ipc.h"

#include "sandbox.h"
#include "util.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using nlohmann::json;

namespace {

const int kReadyTimeout = 3000;   // milliseconds
const int kSeenTimeout = 5000;

sockaddr_un address_for(const std::string& path) {
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof address.sun_path) {   // only 104 bytes on macOS
        throw std::runtime_error("the socket path is too long: " + path);
    }
    memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return address;
}

int new_socket() {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) fail("socket");
    fcntl(fd, F_SETFD, FD_CLOEXEC);   // the command must not inherit it
    return fd;
}

// Without this, writing to a program that is gone would end us with SIGPIPE.
void no_sigpipe(int fd) {
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
}

std::string dump(const json& data) { return data.dump(-1, ' ', false, json::error_handler_t::replace); }

}  // namespace

void LineReader::add(const char* bytes, size_t count) { waiting_.append(bytes, count); }

bool LineReader::read_from(int fd) {
    char buffer[1 << 16];
    while (true) {
        ssize_t count = read(fd, buffer, sizeof buffer);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        add(buffer, static_cast<size_t>(count));
        return true;
    }
}

std::optional<std::string> LineReader::next() {
    size_t end = waiting_.find('\n', searched_);
    if (end == std::string::npos) {
        waiting_.erase(0, start_);   // keep only the unfinished line
        start_ = 0;
        searched_ = waiting_.size();
        return std::nullopt;
    }
    std::string line = waiting_.substr(start_, end - start_);
    start_ = searched_ = end + 1;
    return line;
}

int listen_on(const std::string& path) {
    sockaddr_un address = address_for(path);
    int fd = new_socket();
    // A socket file stays on disk after a crash, and bind fails if it exists. The
    // caller holds the lock of "watch", so nobody is using an old one.
    unlink(path.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) fail("bind " + path);
    if (chmod(path.c_str(), 0600) != 0) fail("chmod " + path);
    if (listen(fd, 16) != 0) fail("listen " + path);
    return fd;
}

bool send_line(int fd, const std::string& line) {
    no_sigpipe(fd);
    std::string text = line + "\n";
    size_t done = 0;
    while (done < text.size()) {
        ssize_t count = write(fd, text.data() + done, text.size() - done);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return false;
        done += static_cast<size_t>(count);
    }
    return true;
}

std::string to_message(const StepStart& start) {
    return dump({{"type", "start"}, {"step", start.number}, {"group", start.group},
                 {"root", start.root}, {"folder", start.folder}, {"command", start.command}});
}

StepStart start_from_message(const std::string& line) {
    json data = json::parse(line);
    if (data.at("type") != "start") throw std::runtime_error("unknown message");
    StepStart start;
    start.number = data.at("step").get<int>();
    start.group = data.at("group").get<pid_t>();
    start.root = data.at("root").get<std::string>();
    start.folder = data.at("folder").get<std::string>();
    start.command = data.at("command").get<std::string>();
    // We will send signals to this group. 0 and 1 have special meanings for kill().
    if (start.group <= 1) throw std::runtime_error("not a valid process group");
    return start;
}

std::string to_message(const StepSeen& seen) {
    return dump({{"type", "seen"}, {"events", seen.events}, {"lost", seen.lost},
                 {"not_understood", seen.not_understood}, {"knows_blocked", seen.knows_blocked},
                 {"blocked", seen.blocked}});
}

std::string marker_name(pid_t group) { return "end-of-group-" + std::to_string(group); }

WatchConnection::WatchConnection(const std::string& socket_path) {
    sockaddr_un address = address_for(socket_path);
    int fd = new_socket();
    // This fails if "watch" isn't running. That is fine: "run" works without it.
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
        close(fd);
        return;
    }
    fd_ = fd;
}

WatchConnection::~WatchConnection() {
    if (fd_ >= 0) close(fd_);
}

std::optional<std::string> WatchConnection::wait_for_line(int milliseconds) {
    using clock = std::chrono::steady_clock;
    auto end = clock::now() + std::chrono::milliseconds(milliseconds);
    while (true) {
        if (auto line = reader_.next()) return line;
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - clock::now()).count();
        if (left <= 0) return std::nullopt;
        pollfd item = {fd_, POLLIN, 0};
        int ready = poll(&item, 1, static_cast<int>(left));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || !reader_.read_from(fd_)) return std::nullopt;
    }
}

bool WatchConnection::start(const StepStart& start) {
    start_ = start;
    return connected() && send_line(fd_, to_message(start)) && wait_for_line(kReadyTimeout) == "ready";
}

std::optional<StepSeen> WatchConnection::finish() {
    std::string marker = start_.folder + "/" + marker_name(start_.group);
    // Two logs, so two markers with the same name: a blocked attempt to create the
    // file ends the list of blocked files, and really creating it ends the events.
    cause_blocked_line(marker);
    int fd = open(marker.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return std::nullopt;
    close(fd);
    auto line = wait_for_line(kSeenTimeout);
    unlink(marker.c_str());
    if (!line) return std::nullopt;
    json data = json::parse(*line, nullptr, false);
    if (data.is_discarded() || data.value("type", "") != "seen") return std::nullopt;
    StepSeen seen;
    seen.events = data.value("events", 0L);
    seen.lost = data.value("lost", 0L);
    seen.not_understood = data.value("not_understood", 0L);
    seen.knows_blocked = data.value("knows_blocked", false);
    seen.blocked = data.value("blocked", std::vector<std::string>());
    return seen;
}
