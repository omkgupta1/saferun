#include "runner.h"

#include "util.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// A signal handler can only use simple global data, so the group is stored here.
volatile sig_atomic_t g_command_group = 0;

const int kForwarded[] = {SIGINT, SIGTERM, SIGHUP};
const int kForwardedCount = 3;

// If someone stops SafeRun, stop the command instead. SafeRun stays alive,
// so it can still save the "after" copy.
void forward_signal(int signal_number) {
    int saved_errno = errno;
    // kill(-1, ...) would signal every process of this user, so check first.
    if (g_command_group > 1) kill(-g_command_group, signal_number);
    errno = saved_errno;
}

// Returns the terminal, or -1 if there is none or SafeRun is in the background.
// /dev/tty also works when standard input is a pipe.
int open_terminal() {
    int tty = open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (tty < 0) return -1;
    if (tcgetpgrp(tty) != getpgrp()) {
        close(tty);
        return -1;
    }
    return tty;
}

// Makes a group the foreground group: it gets Ctrl+C and may read the keyboard.
// A background process that does this gets SIGTTOU, which would pause it.
// So SIGTTOU is blocked during the call.
void give_terminal(int tty, pid_t group) {
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTTOU);
    sigprocmask(SIG_BLOCK, &block, &old);
    if (tcsetpgrp(tty, group) != 0) {
        dprintf(STDERR_FILENO, "saferun: tcsetpgrp: %s\n", strerror(errno));
    }
    sigprocmask(SIG_SETMASK, &old, nullptr);
}

// Runs in the child only. It never returns.
[[noreturn]] void become_command(const std::vector<std::string>& command) {
    std::vector<char*> args;
    for (const std::string& word : command) args.push_back(const_cast<char*>(word.c_str()));
    args.push_back(nullptr);

    execvp(args[0], args.data());

    // We only get here if execvp failed. _exit, not return: otherwise two
    // copies of SafeRun would carry on.
    int error = errno;
    dprintf(STDERR_FILENO, "saferun: cannot start '%s': %s\n",
            printable(command[0]).c_str(), strerror(error));
    _exit(error == ENOENT ? 127 : 126);
}

// The child waits here until the parent writes one byte into the pipe.
void wait_for_go(int pipe_end) {
    char go = 0;
    ssize_t count;
    do {
        count = read(pipe_end, &go, 1);
    } while (count < 0 && errno == EINTR);
    if (count != 1) _exit(125);   // SafeRun is gone, so don't start the command
}

// Waits until the command has ended, and handles Ctrl+Z on the way.
int wait_for_command(pid_t child, int tty, bool& command_has_terminal) {
    int status = 0;
    while (true) {
        if (waitpid(child, &status, WUNTRACED) < 0) {
            if (errno == EINTR) continue;
            fail("waitpid");
        }
        if (!WIFSTOPPED(status)) return status;

        // SIGSTOP means someone paused the command on purpose: keep waiting.
        // Any other stop signal comes from the terminal, such as Ctrl+Z. Then
        // SafeRun must stop too, or the shell would never show its prompt.
        if (WSTOPSIG(status) == SIGSTOP || tty < 0) continue;
        if (command_has_terminal) give_terminal(tty, getpgrp());
        command_has_terminal = false;
        raise(SIGSTOP);

        // We are here again after "fg" or "bg". Only "fg" gives us the terminal.
        if (tcgetpgrp(tty) == getpgrp()) {
            give_terminal(tty, child);
            command_has_terminal = true;
        }
        if (child > 1) kill(-child, SIGCONT);
    }
}

// Is any process of this group still alive? Signal 0 sends nothing, it only checks.
bool group_is_alive(pid_t group) {
    if (group <= 1) return false;
    // After Ctrl+C the processes don't all end in the same instant. Wait up to 0.1 s.
    for (int i = 0; i < 10; i++) {
        if (kill(-group, 0) != 0 && errno == ESRCH) return false;
        usleep(10000);
    }
    return true;
}

}  // namespace

RunResult run_command(const std::vector<std::string>& command,
                      const std::function<void(pid_t group)>& before_start) {
    int go[2];
    if (pipe(go) != 0) fail("pipe");
    for (int end : go) fcntl(end, F_SETFD, FD_CLOEXEC);   // the command must not inherit it

    // Text still in the buffer would be copied by fork and printed twice.
    fflush(nullptr);

    int tty = open_terminal();

    // Hold these signals back until we know the group to forward them to.
    sigset_t forwarded, old_mask;
    sigemptyset(&forwarded);
    for (int s : kForwarded) sigaddset(&forwarded, s);
    sigprocmask(SIG_BLOCK, &forwarded, &old_mask);

    struct sigaction forward = {};
    struct sigaction old_actions[kForwardedCount];
    forward.sa_handler = forward_signal;
    sigemptyset(&forward.sa_mask);
    for (int i = 0; i < kForwardedCount; i++) {
        sigaction(kForwarded[i], &forward, &old_actions[i]);
    }

    pid_t child = fork();
    if (child == 0) {
        setpgid(0, 0);
        if (tty >= 0) give_terminal(tty, getpid());
        for (int i = 0; i < kForwardedCount; i++) {
            sigaction(kForwarded[i], &old_actions[i], nullptr);
        }
        sigprocmask(SIG_SETMASK, &old_mask, nullptr);
        close(go[1]);   // or read would never notice that the parent is gone
        wait_for_go(go[0]);
        become_command(command);
    }

    int fork_error = errno;
    int status = 0;
    bool command_has_terminal = tty >= 0;
    if (child > 0) {
        // Parent and child both do this, because we don't know who runs first.
        // It fails harmlessly if the child has already called execvp.
        setpgid(child, child);
        g_command_group = child;
        sigprocmask(SIG_SETMASK, &old_mask, nullptr);
        if (before_start) before_start(child);
        // go[0] is still open here on purpose. If the child was killed while it
        // waited, writing to a pipe without a reader would end SafeRun too.
        if (write(go[1], "g", 1) != 1) fprintf(stderr, "saferun: write: %s\n", strerror(errno));
        status = wait_for_command(child, tty, command_has_terminal);
        g_command_group = 0;
    }

    // Put everything back as it was.
    close(go[0]);
    close(go[1]);
    for (int i = 0; i < kForwardedCount; i++) {
        sigaction(kForwarded[i], &old_actions[i], nullptr);
    }
    sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    if (tty >= 0) {
        if (child > 0 && command_has_terminal) give_terminal(tty, getpgrp());
        close(tty);
    }
    if (child < 0) {
        errno = fork_error;
        fail("fork");
    }

    RunResult result;
    result.process_group = child;
    result.exit_code = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
    result.still_running = group_is_alive(child);
    return result;
}
