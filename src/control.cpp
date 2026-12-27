#include "control.h"

#include <cerrno>
#include <csignal>
#include <unistd.h>

bool signal_group(pid_t group, int signal_number) {
    if (group <= 1) {
        errno = EINVAL;
        return false;
    }
    return kill(-group, signal_number) == 0;
}

std::optional<std::string> DeleteLimit::add(clock::time_point now) {
    total_++;
    last_second_.push_back(now);
    while (now - last_second_.front() > std::chrono::seconds(1)) last_second_.pop_front();
    if (allowed_) return std::nullopt;
    if (static_cast<int>(last_second_.size()) > per_second_) {
        return std::to_string(last_second_.size()) + " files deleted in one second, your limit is " +
               std::to_string(per_second_);
    }
    if (total_ > per_step_) {
        return std::to_string(total_) + " files deleted, your limit is " + std::to_string(per_step_);
    }
    return std::nullopt;
}

RawKeyboard::RawKeyboard() {
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &old_) != 0) return;
    termios raw = old_;
    raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);   // ISIG stays on, so Ctrl+C still works
    // Ctrl+S would freeze the output. We would then hang while printing, and "kill" too.
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    active_ = tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0;
}

RawKeyboard::~RawKeyboard() {
    if (active_) tcsetattr(STDIN_FILENO, TCSANOW, &old_);
}
