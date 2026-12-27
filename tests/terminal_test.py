# Checks keyboard input, Ctrl+C and Ctrl+Z in a simulated terminal (a "pty").
# phase1_test.sh starts it inside a safe test folder.
import os
import pty
import select
import signal
import sys
import time

SAFERUN = sys.argv[1]


def start(*command):
    pid, terminal = pty.fork()
    if pid == 0:
        # bash makes background jobs ignore Ctrl+C, and a child inherits that.
        # A real terminal starts with the default, so set it back here.
        signal.signal(signal.SIGINT, signal.SIG_DFL)
        os.execv(SAFERUN, [SAFERUN, "run", "--", *command])
    return pid, terminal


def read_until(terminal, text, seconds=15):
    output = b""
    end = time.time() + seconds
    while text not in output:
        ready, _, _ = select.select([terminal], [], [], max(0, end - time.time()))
        if not ready:
            sys.exit(f"waited for {text!r}, but only saw {output!r}")
        try:
            part = os.read(terminal, 4096)
        except OSError:
            part = b""
        if not part:   # macOS says in two different ways that the program has ended
            sys.exit(f"the program ended before {text!r}: {output!r}")
        output += part
    return output


def exit_code(pid, terminal):
    read_until(terminal, b"changes.")
    _, status = os.waitpid(pid, 0)
    return os.waitstatus_to_exitcode(status)


# The command can read what we type. Ctrl+D ends the input.
pid, terminal = start("sh", "-c", "read line; echo got-$line")
os.write(terminal, b"hello\n")
read_until(terminal, b"got-hello")
assert exit_code(pid, terminal) == 0

# Ctrl+C stops the command. SafeRun stays alive and still saves the step.
pid, terminal = start("sh", "-c", "echo ready; sleep 30")
read_until(terminal, b"ready\r\n")
time.sleep(0.3)   # let sh start sleep first, or sleep can miss the signal
os.write(terminal, b"\x03")
assert exit_code(pid, terminal) == 130

# Ctrl+Z pauses the command and SafeRun. SIGCONT, which "fg" sends, wakes both.
pid, terminal = start("sh", "-c", "echo ready; sleep 1; echo woke-up")
read_until(terminal, b"ready\r\n")
os.write(terminal, b"\x1a")
_, status = os.waitpid(pid, os.WUNTRACED)
assert os.WIFSTOPPED(status), "SafeRun did not stop"
os.kill(pid, signal.SIGCONT)
read_until(terminal, b"woke-up")
assert exit_code(pid, terminal) == 0
print("terminal works")
