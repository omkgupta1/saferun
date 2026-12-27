// Pause, continue and kill, the automatic pause, and single key presses.
#pragma once
#include <chrono>
#include <deque>
#include <optional>
#include <string>
#include <sys/types.h>
#include <termios.h>

// Sends a signal to every process in a group. Refuses 0, 1 and negative numbers:
// kill(-1, ...) would signal every process of this user.
bool signal_group(pid_t group, int signal_number);

// Counts deleted files and says when it is time to pause.
class DeleteLimit {
public:
    using clock = std::chrono::steady_clock;
    DeleteLimit(int per_second, int per_step) : per_second_(per_second), per_step_(per_step) {}

    std::optional<std::string> add(clock::time_point now);   // the reason, if we must pause
    void allow() { allowed_ = true; }                        // the user looked at it and said continue

private:
    int per_second_;
    int per_step_;
    int total_ = 0;
    bool allowed_ = false;
    std::deque<clock::time_point> last_second_;
};

// Normally the terminal waits for Enter and shows what you type. While this
// object exists, each key arrives at once and isn't shown.
class RawKeyboard {
public:
    RawKeyboard();
    ~RawKeyboard();
    RawKeyboard(const RawKeyboard&) = delete;
    RawKeyboard& operator=(const RawKeyboard&) = delete;
    bool active() const { return active_; }

private:
    bool active_ = false;
    termios old_ = {};
};
