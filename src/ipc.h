// Messages between "saferun run" and "saferun watch", through a Unix domain socket.
#pragma once
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

// A pipe or socket carries bytes, not lines. This collects the bytes and gives
// back whole lines. An unfinished line waits here for the rest.
class LineReader {
public:
    bool read_from(int fd);              // one read(). False when the other side has closed
    void add(const char* bytes, size_t count);
    std::optional<std::string> next();   // nothing if there is no whole line yet

private:
    std::string waiting_;
    size_t start_ = 0;      // everything before this was already given back
    size_t searched_ = 0;   // no newline before this, so don't look there again
};

int listen_on(const std::string& path);   // throws if it can't
bool send_line(int fd, const std::string& line);

struct StepStart {
    int number = 0;
    pid_t group = 0;
    std::string root;
    std::string folder;    // the folder of the step, for events.jsonl
    std::string command;
};
std::string to_message(const StepStart& start);
StepStart start_from_message(const std::string& line);   // throws if it isn't valid

struct StepSeen {
    long events = 0;
    long lost = 0;             // gaps in the numbers that eslogger gives its events
    long not_understood = 0;   // lines that didn't look as expected
    bool knows_blocked = false;          // false if the kernel's log can't be read
    std::vector<std::string> blocked;    // outside files that the lock protected
};
std::string to_message(const StepSeen& seen);

// An empty file that "run" creates when the command has ended. When "watch" sees
// the event for it, every earlier event has arrived too.
std::string marker_name(pid_t group);

// The side of "saferun run".
class WatchConnection {
public:
    explicit WatchConnection(const std::string& socket_path);
    ~WatchConnection();
    WatchConnection(const WatchConnection&) = delete;
    WatchConnection& operator=(const WatchConnection&) = delete;

    bool connected() const { return fd_ >= 0; }
    bool start(const StepStart& start);   // true when "watch" is ready for this step
    std::optional<StepSeen> finish();     // nothing if "watch" didn't answer in time

private:
    std::optional<std::string> wait_for_line(int milliseconds);

    int fd_ = -1;
    LineReader reader_;
    StepStart start_;
};
