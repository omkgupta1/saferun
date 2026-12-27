#include "watcher.h"

#include "control.h"
#include "events.h"
#include "ipc.h"
#include "sandbox.h"
#include "util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

const char* const kProbeName = "saferun-probe-";
const int kLinesPerFolder = 5;
const size_t kMaxBlocked = 200;
using clock_type = std::chrono::steady_clock;

volatile sig_atomic_t g_stop = 0;
void request_stop(int) { g_stop = 1; }

bool starts_with(const std::string& text, const std::string& start) {
    return text.compare(0, start.size(), start) == 0;
}

// The folders end with "/". The added "/" makes "/bin" itself match "/bin/" too.
bool in_any(const std::string& path, std::initializer_list<const char*> folders) {
    return std::any_of(folders.begin(), folders.end(),
                       [&](const char* folder) { return starts_with(path + "/", folder); });
}

// The screen, /dev/null and so on. They look like files, but hold nothing we could undo.
bool is_device(const std::string& path) { return in_any(path, {"/dev/"}); }

// Every program reads libraries and settings of the system. Nobody wants to see those.
bool is_system(const std::string& path) {
    return path == "/" || in_any(path, {"/usr/", "/System/", "/Library/", "/bin/", "/sbin/", "/opt/",
                                        "/private/var/", "/private/etc/", "/private/tmp/", "/Applications/"});
}

// Places where programs create and delete files all the time.
bool is_temporary(const std::string& path) {
    return in_any(path, {"/private/tmp/", "/private/var/folders/"});
}

// The number after `key`, starting to look at `from`. Moves `from` behind the key.
bool next_number(const std::string& line, const std::string& key, size_t& from, long long& number) {
    size_t found = line.find(key, from);
    if (found == std::string::npos) return false;
    from = found + key.size();
    number = strtoll(line.c_str() + from, nullptr, 10);
    return true;
}

// ------------------------------------------------------------------ one step

class WatchedStep {
public:
    WatchedStep(StepStart info, int client, const WatchOptions& options)
        : info_(std::move(info)), client_(client), limit_(options.max_deletes_per_second, options.max_deletes_per_step) {
        all_processes_.insert(info_.group);
        processes_.insert(info_.group);   // the first process has the same number as its group
        std::string path = info_.folder + "/events.jsonl";
        log_.open(path);
        if (!log_) fail("open " + path);
        printf("\nStep %d   %s\n", info_.number, printable(info_.command).c_str());
    }

    int client() const { return client_; }
    bool paused() const { return paused_; }
    pid_t group() const { return info_.group; }
    int number() const { return info_.number; }

    // A quick look at the text, before the slow work of reading the JSON. eslogger
    // reports the whole Mac, and most lines have nothing to do with this step.
    bool may_concern(const std::string& line) const {
        long long number = 0;
        size_t from = 0;
        if (next_number(line, "\"group_id\":", from, number) && number == info_.group) return true;
        if (line.find(marker_name(info_.group)) != std::string::npos) return true;
        for (from = 0; next_number(line, "\"pid\":", from, number);) {
            if (processes_.count(static_cast<pid_t>(number))) return true;
        }
        return false;
    }

    bool is_end(const FileEvent& event) const {
        return event.action == Action::create && is_marker(event.path);
    }

    void handle(const FileEvent& event) {
        // A process can leave the group, so we also remember every child.
        if (event.group != info_.group && !processes_.count(event.pid)) return;
        if (event.action == Action::fork) {
            processes_.insert(event.child);
            all_processes_.insert(event.child);
            return;
        }
        if (event.action == Action::exit) {
            processes_.erase(event.pid);   // the kernel may give this number to a new process
            return;
        }
        processes_.insert(event.pid);
        all_processes_.insert(event.pid);

        if (is_device(event.path) || (event.action == Action::read && is_system(event.path))) return;
        log_ << event_to_json(event) << '\n';
        seen_.events++;
        show(event);
        count_deletes(event);
    }

    // Was this process ever a part of the step? It may have ended already.
    bool knows_process(pid_t pid) const { return all_processes_.count(pid) > 0; }

    void add_blocked(const std::string& path) {
        if (seen_.blocked.size() >= kMaxBlocked || !blocked_.insert(path).second) return;
        seen_.blocked.push_back(path);
        if (blocked_.size() <= 10) printf("  BLOCKED %s\n", short_path(path).c_str());
        if (blocked_.size() == 11) printf("  BLOCKED more files, \"saferun run\" shows them at the end\n");
    }

    // The end needs two markers: one from eslogger, and one from the kernel's log.
    bool is_marker(const std::string& path) const { return path == info_.folder + "/" + marker_name(info_.group); }
    void end_of_blocked() { seen_.knows_blocked = true; }
    void end_of_events() { events_ended_at_ = clock_type::now(); }
    bool waiting_to_finish() const { return events_ended_at_.has_value(); }
    bool can_finish(bool log_works) const {
        if (!events_ended_at_) return false;
        // Normally this takes a few milliseconds. But a line in the log can get lost.
        return seen_.knows_blocked || !log_works || clock_type::now() - *events_ended_at_ > std::chrono::seconds(1);
    }

    void add_problem() { seen_.not_understood++; }
    void add_lost(long count) { seen_.lost += count; }

    void pause(const std::string& reason) {
        if (paused_) return;
        if (!signal_all(SIGSTOP)) return say_nothing_left();
        paused_ = true;
        show_pause(reason);
    }

    void resume() {
        if (!paused_) return;
        limit_.allow();
        paused_ = false;
        signal_all(SIGCONT);
        printf("CONTINUED step %d. It will not pause by itself again.\n", info_.number);
    }

    void kill_now() {
        paused_ = false;
        if (!signal_all(SIGKILL)) return say_nothing_left();
        printf("KILLED    step %d. Use \"saferun undo\" to bring the files back.\n", info_.number);
    }

    void finish() {
        log_.flush();
        send_line(client_, to_message(seen_));
        printf("Step %d ended. %zu read, %zu changed, %zu new, %zu renamed, %zu deleted.\n", info_.number,
               paths_[Action::read].size(), paths_[Action::change].size(), paths_[Action::create].size(),
               paths_[Action::rename].size(), paths_[Action::remove].size());
        if (seen_.lost > 0) printf("WARNING   %ld events were lost, so this list may be incomplete.\n", seen_.lost);
        if (seen_.not_understood > 0) printf("WARNING   %ld events could not be read.\n", seen_.not_understood);
    }

private:
    bool signal_all(int signal_number) {
        bool sent = signal_group(info_.group, signal_number);
        for (pid_t pid : processes_) {
            // Only processes that left the group. The others already got the signal.
            pid_t group = getpgid(pid);
            if (pid > 1 && group > 0 && group != info_.group) sent = kill(pid, signal_number) == 0 || sent;
        }
        return sent;
    }

    void show_pause(const std::string& reason) const {
        printf("PAUSED    step %d: %s\n          [c] continue   [k] kill\n", info_.number, reason.c_str());
    }

    void say_nothing_left() const { printf("Step %d: the command has already ended.\n", info_.number); }

    std::string short_path(const std::string& path) const {
        if (path == info_.root) return ".";
        if (starts_with(path, info_.root + "/")) return printable(path.substr(info_.root.size() + 1));
        return printable(path) + "   (outside the project)";
    }

    void show(const FileEvent& event) {
        if (!paths_[event.action].insert(event.path).second) return;   // already shown
        if (event.action == Action::read && event.is_folder) return;   // looking into a folder
        if (is_temporary(event.path)) return;

        const char* word = event.action == Action::read     ? "READ"
                           : event.action == Action::change ? "CHANGE"
                           : event.action == Action::create ? "NEW"
                           : event.action == Action::remove ? "DELETE"
                                                            : "RENAME";
        // With many files in one folder, show the first ones and then only the count.
        std::string folder = event.path.substr(0, event.path.rfind('/'));
        int count = ++shown_[{event.action, folder}];
        if (count <= kLinesPerFolder) {
            std::string target = event.action == Action::rename ? "  ->  " + short_path(event.new_path) : "";
            printf("  %-7s %s%s\n", word, short_path(event.path).c_str(), target.c_str());
        } else if (count == 10 || count == 100 || count == 1000 || count % 10000 == 0) {
            printf("  %-7s %s/   (%d files so far)\n", word, short_path(folder).c_str(), count);
        }
    }

    void count_deletes(const FileEvent& event) {
        if (event.action == Action::create) created_.insert(event.path);
        if (event.action == Action::rename && created_.erase(event.path)) created_.insert(event.new_path);
        if (event.action != Action::remove || event.is_folder || is_temporary(event.path)) return;
        // Deleting a file that this step made itself does no harm.
        if (created_.erase(event.path)) return;
        auto reason = limit_.add(DeleteLimit::clock::now());
        if (!reason || paused_) return;
        if (signal_all(SIGSTOP)) {
            // Processes that are paused now can't delete more. Late events may still arrive.
            paused_ = true;
            show_pause(*reason);
        } else {
            // The command was faster than its events. Say it once, not for every file.
            limit_.allow();
            printf("TOO LATE  step %d: %s, but the command has already ended.\n"
                   "          Use \"saferun undo\" to bring the files back.\n", info_.number, reason->c_str());
        }
    }

    StepStart info_;
    int client_;
    std::ofstream log_;
    std::set<pid_t> processes_;       // alive
    std::set<pid_t> all_processes_;   // alive or ended
    std::set<std::string> blocked_;
    std::optional<clock_type::time_point> events_ended_at_;
    std::map<Action, std::set<std::string>> paths_;
    std::map<std::pair<Action, std::string>, int> shown_;
    std::set<std::string> created_;
    DeleteLimit limit_;
    StepSeen seen_;
    bool paused_ = false;
};

// ------------------------------------------------------------------ the event source

// Runs a program and waits for it. Used for "sudo -v", which asks for the password.
bool run_and_wait(std::vector<const char*> args) {
    args.push_back(nullptr);
    pid_t child = fork();
    if (child < 0) fail("fork");
    if (child == 0) {
        execv(args[0], const_cast<char* const*>(args.data()));
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) fail("waitpid");
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Starts a program and returns the end of the pipe where its lines arrive.
int start_with_pipe(std::vector<const char*> args, const std::string& error_file, pid_t& child) {
    args.push_back(nullptr);
    int ends[2];
    if (pipe(ends) != 0) fail("pipe");
    fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    int errors = open(error_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int nothing = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (errors < 0 || nothing < 0) fail("open " + error_file);

    child = fork();
    if (child < 0) fail("fork");
    if (child == 0) {
        dup2(nothing, STDIN_FILENO);   // the keyboard belongs to "watch"
        dup2(ends[1], STDOUT_FILENO);
        dup2(errors, STDERR_FILENO);   // a file, because a pipe that nobody reads would fill up
        close(ends[1]);
        execv(args[0], const_cast<char* const*>(args.data()));
        dprintf(STDERR_FILENO, "cannot start %s: %s\n", args[0], strerror(errno));
        _exit(127);
    }
    close(ends[1]);   // otherwise we would never see the end of the pipe
    close(errors);
    close(nothing);
    return ends[0];
}

// Starts eslogger. Only eslogger runs as admin. SafeRun itself keeps your normal rights.
int start_source(const std::string& error_file) {
    pid_t child = 0;
    const char* test_source = getenv("SAFERUN_EVENT_SOURCE");   // tests use a fake one, without sudo
    if (test_source) return start_with_pipe({test_source}, error_file, child);

    // Full paths, so that no other program called "sudo" can be started by mistake.
    if (!run_and_wait({"/usr/bin/sudo", "-v"})) throw std::runtime_error("watching files needs admin rights");
    std::vector<const char*> args = {"/usr/bin/sudo", "-n", "/usr/bin/eslogger"};
    for (const std::string& name : event_names()) args.push_back(name.c_str());
    return start_with_pipe(args, error_file, child);
}

// ------------------------------------------------------------------ the event loop

class Watcher {
public:
    Watcher(std::string data, const WatchOptions& options) : data_(std::move(data)), options_(options) {}

    ~Watcher() {
        for (auto& client : clients_) close(client->fd);
        stop_log();
        if (listener_ >= 0) {
            close(listener_);
            unlink(watch_socket_path(data_).c_str());
        }
        // We can't signal eslogger, because it runs as admin. But when this pipe is
        // closed, its next write fails and it ends.
        if (source_ >= 0) close(source_);
        if (lock_ >= 0) close(lock_);
    }

    int run() {
        take_lock();
        std::string error_file = data_ + "/eslogger.log";
        source_ = start_source(error_file);
        log_ = start_with_pipe({"/usr/bin/log", "stream", "--style", "ndjson", "--predicate", blocked_log_filter()},
                               data_ + "/log-stream.log", log_process_);

        struct sigaction action = {};
        action.sa_handler = request_stop;   // no SA_RESTART: poll must wake up
        for (int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &action, nullptr);
        signal(SIGTSTP, SIG_IGN);           // Ctrl+Z would leave the keyboard in raw mode

        printf("Starting the live view...\n");
        if (!wait_until_live()) {
            if (g_stop) return 130;
            fprintf(stderr, "saferun: eslogger sends no events. Its message:\n%s", read_file(error_file).c_str());
            fprintf(stderr, "Is Full Disk Access on for this terminal app? "
                            "See System Settings > Privacy & Security > Full Disk Access.\n");
            return 1;
        }

        if (!log_live_) {
            stop_log();
            printf("Blocked files can't be shown, because this Mac doesn't report them. The lock still works.\n");
        }

        // Listen only now. A step that starts earlier would miss its first files.
        listener_ = listen_on(watch_socket_path(data_));
        RawKeyboard keyboard;
        keyboard_open_ = keyboard.active();
        printf("Ready. Now use \"saferun run -- <command>\" in another window.\n"
               "[p] pause   [c] continue   [k] kill   [q] quit\n");
        fflush(stdout);

        while (!g_stop && !quit_) {
            if (!wait_and_handle()) {
                fprintf(stderr, "saferun: eslogger stopped. Its message:\n%s", read_file(error_file).c_str());
                return 1;
            }
            fflush(stdout);
        }
        for (const auto& step : steps_) {
            if (step->paused()) {
                printf("Step %d is still paused. Continue it with: kill -CONT -%d\n", step->number(), step->group());
            }
        }
        printf("Live view closed.\n");
        return 0;
    }

private:
    struct Client {
        int fd;
        LineReader reader;
    };

    static std::string read_file(const std::string& path) {
        std::ifstream file(path);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }

    void take_lock() {
        std::string path = data_ + "/watch.lock";
        lock_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (lock_ < 0) fail("open " + path);
        if (flock(lock_, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EWOULDBLOCK) throw std::runtime_error("the live view is already open in another window");
            fail("flock " + path);
        }
    }

    // eslogger needs a moment to start. We create small files until we see one of
    // them in the events. This also checks that we still understand its format.
    bool wait_until_live() {
        std::vector<std::string> probes;
        std::string log_probe = data_ + "/" + kProbeName + "log";
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        auto next_probe = std::chrono::steady_clock::now();
        while (!(live_ && (log_live_ || log_ < 0)) && !g_stop && std::chrono::steady_clock::now() < end) {
            if (std::chrono::steady_clock::now() >= next_probe) {
                if (!live_) probes.push_back(create_probe());
                if (!log_live_) cause_blocked_line(log_probe);
                next_probe += std::chrono::milliseconds(300);
            }
            pollfd items[] = {{source_, POLLIN, 0}, {log_, POLLIN, 0}};
            if (poll(items, 2, 100) <= 0) continue;
            if (items[0].revents && !read_events()) return false;
            if (items[1].revents && !read_log()) stop_log();
        }
        for (const std::string& path : probes) unlink(path.c_str());
        return live_;
    }

    // eslogger hides events from its own process group, and that is our group too.
    // So a child in a group of its own creates the file.
    std::string create_probe() {
        fflush(stdout);
        std::string start = data_ + "/" + kProbeName;
        pid_t child = fork();
        if (child < 0) fail("fork");
        if (child == 0) {
            setpgid(0, 0);
            int fd = open((start + std::to_string(getpid())).c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
            _exit(fd < 0 ? 1 : 0);
        }
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        return start + std::to_string(child);
    }

    // Waits for events, a key or a message, whichever comes first.
    bool wait_and_handle() {
        std::vector<pollfd> items = {{source_, POLLIN, 0},
                                     {listener_, POLLIN, 0},
                                     {keyboard_open_ ? STDIN_FILENO : -1, POLLIN, 0},   // poll skips -1
                                     {log_, POLLIN, 0}};
        const size_t first_client = items.size();
        for (const auto& client : clients_) items.push_back({client->fd, POLLIN, 0});

        bool finishing = std::any_of(steps_.begin(), steps_.end(), [](const auto& s) { return s->waiting_to_finish(); });
        if (poll(items.data(), static_cast<nfds_t>(items.size()), finishing ? 50 : 1000) < 0) {
            if (errno == EINTR) return true;
            fail("poll");
        }
        // Keys first: "kill" must not wait behind thousands of events.
        if (items[2].revents) read_key();
        if (items[0].revents && !read_events()) return g_stop != 0;
        if (items[3].revents && !read_log()) stop_log();
        finish_steps();
        for (size_t i = first_client; i < items.size(); i++) {
            if (items[i].revents) read_client(items[i].fd);
        }
        if (items[1].revents) {
            int fd = accept(listener_, nullptr, nullptr);
            if (fd >= 0) {
                fcntl(fd, F_SETFD, FD_CLOEXEC);
                clients_.push_back(std::make_unique<Client>(Client{fd, {}}));
            }
        }
        return true;
    }

    bool read_events() {
        if (!events_.read_from(source_)) return false;
        while (auto line = events_.next()) handle_line(*line);
        return true;
    }

    void handle_line(const std::string& line) {
        check_number(line);
        if (!live_) {
            if (line.find(kProbeName) == std::string::npos) return;
            for (const FileEvent& event : parse_event(line)) {
                if (event.action == Action::create && event.path.find(kProbeName) != std::string::npos) live_ = true;
            }
            return;
        }
        for (auto& step : steps_) {
            if (!step->may_concern(line)) continue;
            try {
                for (const FileEvent& event : parse_event(line)) {
                    if (step->is_end(event)) step->end_of_events();
                    step->handle(event);
                }
            } catch (const std::exception&) {
                step->add_problem();   // one strange line must not end the live view
            }
        }
    }

    bool read_log() {
        if (!log_lines_.read_from(log_)) return false;
        while (auto line = log_lines_.next()) {
            auto blocked = parse_blocked(*line);
            if (!blocked) continue;
            if (blocked->path == data_ + "/" + kProbeName + "log") log_live_ = true;
            for (auto& step : steps_) {
                if (step->is_marker(blocked->path)) step->end_of_blocked();
            }
            if (!steps_.empty()) recent_blocked_.push_back({clock_type::now(), *blocked});
        }
        return true;
    }

    // A line in the kernel's log only has a process number. eslogger tells us which
    // step that process belongs to, and that can arrive a moment later.
    void match_blocked() {
        auto now = clock_type::now();
        for (auto item = recent_blocked_.begin(); item != recent_blocked_.end();) {
            bool done = now - item->time > std::chrono::seconds(5);
            for (auto& step : steps_) {
                if (!step->knows_process(item->file.pid)) continue;
                step->add_blocked(item->file.path);
                done = true;
            }
            item = done ? recent_blocked_.erase(item) : item + 1;
        }
    }

    void finish_steps() {
        match_blocked();
        for (size_t i = 0; i < steps_.size();) {
            if (steps_[i]->can_finish(log_live_)) {
                steps_[i]->finish();
                steps_.erase(steps_.begin() + static_cast<long>(i));
            } else {
                i++;
            }
        }
    }

    void stop_log() {
        if (log_ < 0) return;
        close(log_);
        log_ = -1;
        log_live_ = false;
        if (log_process_ > 1) {
            kill(log_process_, SIGTERM);   // it runs as us, so we may end it
            while (waitpid(log_process_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }

    // The kernel numbers all events for eslogger. A gap means that some were dropped.
    void check_number(const std::string& line) {
        long long number = 0;
        size_t from = 0;
        if (!next_number(line, "\"global_seq_num\":", from, number)) return;
        if (last_number_ >= 0 && number > last_number_ + 1) {
            for (auto& step : steps_) step->add_lost(static_cast<long>(number - last_number_ - 1));
        }
        last_number_ = number;
    }

    void read_key() {
        char key = 0;
        if (read(STDIN_FILENO, &key, 1) != 1) {
            keyboard_open_ = false;
            return;
        }
        if (key == 'q') return try_to_quit();
        if (key != 'p' && key != 'c' && key != 'k') return;
        if (steps_.empty()) printf("No step is running.\n");
        for (auto& step : steps_) {
            if (key == 'p') step->pause("you pressed p");
            if (key == 'c') step->resume();
            if (key == 'k') step->kill_now();
        }
    }

    void try_to_quit() {
        bool paused = std::any_of(steps_.begin(), steps_.end(), [](const auto& step) { return step->paused(); });
        if (paused && !asked_to_quit_) {
            asked_to_quit_ = true;
            printf("A step is paused and would stay frozen. Press c or k first, or q again to quit anyway.\n");
            return;
        }
        quit_ = true;
    }

    void read_client(int fd) {
        auto client = std::find_if(clients_.begin(), clients_.end(), [&](const auto& c) { return c->fd == fd; });
        if (client == clients_.end()) return;
        bool open = (*client)->reader.read_from(fd);
        while (auto line = (*client)->reader.next()) open = start_step(fd, *line) && open;
        if (open) return;

        // "run" has closed the connection. Normally its step has ended before.
        for (size_t i = 0; i < steps_.size();) {
            if (steps_[i]->client() != fd) {
                i++;
                continue;
            }
            printf("Step %d: \"saferun run\" is gone, no longer watching.\n", steps_[i]->number());
            steps_.erase(steps_.begin() + static_cast<long>(i));
        }
        close(fd);
        clients_.erase(client);
    }

    bool start_step(int fd, const std::string& line) {
        try {
            StepStart start = start_from_message(line);
            if (!starts_with(start.folder, data_ + "/projects/")) throw std::runtime_error("not a step folder");
            steps_.push_back(std::make_unique<WatchedStep>(start, fd, options_));
            asked_to_quit_ = false;
            // Only now: the group is stored, so no event of this step can be missed.
            return send_line(fd, "ready");
        } catch (const std::exception& error) {
            printf("Ignored a wrong message: %s\n", printable(error.what()).c_str());
            return false;
        }
    }

    std::string data_;
    WatchOptions options_;
    int lock_ = -1;
    int source_ = -1;
    int listener_ = -1;
    bool keyboard_open_ = false;
    bool live_ = false;
    bool quit_ = false;
    bool asked_to_quit_ = false;
    long long last_number_ = -1;
    LineReader events_;
    struct RecentBlocked {
        clock_type::time_point time;
        BlockedFile file;
    };
    int log_ = -1;               // the kernel's log, with the lines about blocked files
    pid_t log_process_ = 0;
    bool log_live_ = false;
    LineReader log_lines_;
    std::deque<RecentBlocked> recent_blocked_;
    std::vector<std::unique_ptr<WatchedStep>> steps_;
    std::vector<std::unique_ptr<Client>> clients_;
};

}  // namespace

std::string watch_socket_path(const std::string& data_folder) { return data_folder + "/watch.sock"; }

int watch(const std::string& data_folder, const WatchOptions& options) {
    return Watcher(data_folder, options).run();
}
