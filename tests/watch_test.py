# Tests "saferun watch" in a simulated terminal, with a fake event source.
# phase2_test.sh starts each test in its own safe folder.
import json
import glob
import os
import pty
import re
import select
import signal
import subprocess
import sys
import tempfile
import termios
import time

SAFERUN = os.environ["SAFERUN"]
HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.getcwd()
OUTSIDE = os.path.join(os.path.dirname(PROJECT), "outside")
# The test commands write into this file, and they run inside the lock. So it must be
# in the temporary folder, which is the one place outside the project that stays open.
SYSTEM_TEMP = subprocess.run(["getconf", "DARWIN_USER_TEMP_DIR"], capture_output=True, text=True).stdout.strip()
TEMP = tempfile.TemporaryDirectory(dir=SYSTEM_TEMP, prefix="saferun-test-")
os.environ["FAKE_EVENTS"] = os.path.join(TEMP.name, "fake-events")
os.environ["SAFERUN_EVENT_SOURCE"] = os.path.join(HERE, "fake_eslogger.py")

# For the test commands: say KIND PATH [EXTRA]. The shell is the first process of the step.
SAY = 'say() { echo "$1|$$|$$|$PWD/$2|$3" >> "$FAKE_EVENTS"; }; '


def read_terminal(terminal):
    """Returns "" when the program has ended. macOS tells us in two different ways."""
    try:
        return os.read(terminal, 65536).decode()
    except OSError:
        return ""


class Watch:
    def __init__(self, *options):
        self.pid, self.terminal = pty.fork()
        if self.pid == 0:
            os.execv(SAFERUN, [SAFERUN, "watch", *options])
        self.output = ""
        self.wait_for("[q] quit")

    def wait_for(self, text, seconds=15):
        end = time.time() + seconds
        while text not in self.output:
            if not select.select([self.terminal], [], [], max(0, end - time.time()))[0]:
                sys.exit(f"waited for {text!r}, but only saw:\n{self.output}")
            part = read_terminal(self.terminal)
            if not part:
                sys.exit(f"watch ended before {text!r}:\n{self.output}")
            self.output += part
        return self.output

    def press(self, key):
        os.write(self.terminal, key.encode())

    def quit(self):
        self.press("q")
        self.wait_for("Live view closed.")
        return os.waitstatus_to_exitcode(os.waitpid(self.pid, 0)[1])


def start(script):
    return subprocess.Popen([SAFERUN, "run", "--", "sh", "-c", SAY + script], stderr=subprocess.PIPE, text=True)


def run(script):
    process = start(script)
    errors = process.communicate(timeout=20)[1]
    return process.returncode, errors


def last_step():
    folder = sorted(glob.glob(os.environ["SAFERUN_HOME"] + "/projects/*/steps/*"))[-1]
    log = os.path.join(folder, "events.jsonl")
    events = [json.loads(line) for line in open(log)] if os.path.exists(log) else []
    return json.load(open(folder + "/meta.json")), events


def state_of_step():
    group = last_step()[0]["process_group"]
    return subprocess.run(["ps", "-o", "stat=", "-p", str(group)], capture_output=True, text=True).stdout.strip()


def works_without_watch():
    code, errors = run("exit 4")
    assert code == 4 and "No live view" in errors, errors
    assert last_step()[0]["watched"] is False


def shows_only_this_step():
    watch = Watch()
    code, errors = run("""
        say open config.txt; echo x > new.txt; say create new.txt; say write new.txt
        echo 'unlink|77777|77777|/Users/other/file.txt|' >> "$FAKE_EVENTS"
        echo "fork|$$|$$||88888" >> "$FAKE_EVENTS"
        echo "open|88888|88888|$PWD/by-a-child-that-left-the-group|" >> "$FAKE_EVENTS"
        echo "exit|88888|88888||" >> "$FAKE_EVENTS"
        echo "open|88888|88888|$PWD/by-a-new-process-with-the-same-number|" >> "$FAKE_EVENTS"
        echo "open|$$|$$|/usr/lib/libSystem.dylib|" >> "$FAKE_EVENTS"
        echo "unlink|$$|$$|/Users/other/mine.txt|" >> "$FAKE_EVENTS" """)
    output = watch.wait_for("Step 1 ended.")
    files = output[output.index("  READ "):]   # without the first line, which shows the command itself
    assert code == 0 and "missing in the live view" not in errors, errors
    for text in ("READ    config.txt", "NEW     new.txt", "by-a-child-that-left-the-group",
                 "/Users/other/mine.txt   (outside the project)"):
        assert text in output, output
    for text in ("/Users/other/file.txt", "same-number", "libSystem"):
        assert text not in files, files
    meta, events = last_step()
    assert meta["watched"] is True
    assert [e["action"] for e in events] == ["read", "create", "change", "read", "delete"], events
    assert watch.quit() == 0


def never_misses_the_first_file():
    watch = Watch()
    for i in range(1, 16):
        _, errors = run(f"say open first-{i}")
        paths = [e["path"] for e in last_step()[1]]
        watch.wait_for(f"Step {i} ended.")   # also keeps the simulated screen from filling up
        assert paths == [f"{PROJECT}/first-{i}"], (i, paths, last_step()[0], errors)
    assert watch.quit() == 0


def pauses_by_itself_and_continues():
    watch = Watch()
    step = start('for i in 1 2 3 4 5 6 7 8 9 10 11 12; do say unlink "$i"; done; sleep 0.4; echo x > finished')
    watch.wait_for("PAUSED    step 1: 11 files deleted in one second, your limit is 10")
    time.sleep(0.6)
    assert "T" in state_of_step(), state_of_step()
    assert not os.path.exists("finished")
    watch.press("c")
    step.communicate(timeout=20)
    assert step.returncode == 0 and os.path.exists("finished")
    watch.wait_for("Step 1 ended.")
    assert watch.quit() == 0


def says_once_when_the_command_was_faster():
    watch = Watch()
    _, errors = run('echo "wait|0.5" >> "$FAKE_EVENTS"; i=0; while [ $i -lt 60 ]; do say unlink $i; i=$((i+1)); done')
    output = watch.wait_for("Step 1 ended.")
    assert output.count("TOO LATE") == 1 and "PAUSED" not in output, output
    assert "60 deleted" in output, output
    assert watch.quit() == 0


def ignores_devices():
    watch = Watch()
    run('for f in /dev/null /dev/ttys001; do echo "write|$$|$$|$f" >> "$FAKE_EVENTS"; done; '
        'echo "open|$$|$$|/bin" >> "$FAKE_EVENTS"; say open a')
    output = watch.wait_for("Step 1 ended.")
    assert "1 read, 0 changed" in output, output
    assert len(last_step()[1]) == 1, last_step()[1]
    assert watch.quit() == 0


def limits_are_settings():
    watch = Watch("--per-second", "100", "--per-step", "2")
    step = start("say create own; say unlink own; say unlink a; say unlink b; say unlink c; sleep 20")
    watch.wait_for("PAUSED    step 1: 3 files deleted, your limit is 2")   # "own" doesn't count
    watch.press("k")
    step.communicate(timeout=20)
    assert step.returncode == 137, step.returncode
    assert last_step()[0]["exit_code"] == 137 and last_step()[0]["state"] == "done"
    assert watch.quit() == 0


def pauses_and_kills_with_keys():
    watch = Watch()
    step = start("say open ready; sleep 20")
    watch.wait_for("READ    ready")
    watch.press("p")
    watch.wait_for("you pressed p")
    time.sleep(0.2)
    assert "T" in state_of_step()
    watch.press("q")
    watch.wait_for("would stay frozen")   # quitting now must not leave a frozen step behind
    watch.press("k")
    step.communicate(timeout=20)
    assert step.returncode == 137
    watch.wait_for("Step 1 ended.")
    assert watch.quit() == 0


def reports_lost_and_strange_events():
    watch = Watch()
    _, errors = run('echo "lose|3" >> "$FAKE_EVENTS"; say broken x; say open after')
    output = watch.wait_for("1 events could not be read")
    assert "3 events were lost" in output and "READ    after" in output, output
    assert "may have missed" in errors, errors
    assert last_step()[0]["watched"] is False
    assert watch.quit() == 0


def finds_changes_that_nobody_reported():
    watch = Watch()
    _, errors = run("echo x > silent.txt")
    assert "1 changed files are missing in the live view, for example silent.txt" in errors, errors
    assert watch.quit() == 0


def survives_when_run_is_killed():
    watch = Watch()
    step = start("say open ready; sleep 1")
    watch.wait_for("READ    ready")
    step.kill()
    step.wait()
    watch.wait_for("no longer watching")
    run("say open next")
    watch.wait_for("READ    next")
    assert watch.quit() == 0


def says_when_the_source_stops():
    watch = Watch()
    open(os.environ["FAKE_EVENTS"], "a").write("stop\n")
    watch.wait_for("eslogger stopped")
    watch.wait_for("the fake source stopped")
    assert os.waitstatus_to_exitcode(os.waitpid(watch.pid, 0)[1]) == 1
    assert run("exit 0")[0] == 0


def cleans_up_when_it_ends():
    watch = Watch()
    os.write(watch.terminal, b"\x13p")   # Ctrl+S must not freeze the output
    watch.wait_for("No step is running.")
    assert not termios.tcgetattr(watch.terminal)[3] & termios.ECHO
    second = subprocess.run([SAFERUN, "watch"], capture_output=True, text=True)
    assert second.returncode == 125 and "already open" in second.stderr
    os.kill(watch.pid, signal.SIGTERM)
    watch.wait_for("Live view closed.")
    assert termios.tcgetattr(watch.terminal)[3] & termios.ECHO, "the keyboard is still in raw mode"
    os.waitpid(watch.pid, 0)
    left = [n for n in os.listdir(os.environ["SAFERUN_HOME"]) if re.search(r"sock|probe", n)]
    assert not left, left


# ---------------------------------------------------------------- blocked files

# Tells the fake source about the shell, as eslogger would, and then writes outside.
WRITE = f'say open a; echo step >> a; echo changed > "{OUTSIDE}/keep.txt"'


class Run:
    """saferun run in a terminal of its own, so it can ask questions."""

    def __init__(self, script):
        self.pid, self.terminal = pty.fork()
        if self.pid == 0:
            signal.signal(signal.SIGINT, signal.SIG_DFL)
            os.execv(SAFERUN, [SAFERUN, "run", "--", "sh", "-c", SAY + script])
        self.output = ""
        self.position = 0

    def answer(self, question, key):
        """Waits for the question after the last one, then types the answer."""
        end = time.time() + 15
        while question not in self.output[self.position:]:
            if not select.select([self.terminal], [], [], max(0, end - time.time()))[0]:
                sys.exit(f"waited for {question!r}, but only saw:\n{self.output}")
            part = read_terminal(self.terminal)
            if not part:
                sys.exit(f"run ended before {question!r}:\n{self.output}")
            self.output += part
        self.position = self.output.index(question, self.position) + len(question)
        os.write(self.terminal, (key + "\n").encode())

    def end(self):
        while part := read_terminal(self.terminal):
            self.output += part
        return os.waitstatus_to_exitcode(os.waitpid(self.pid, 0)[1])


def text(path):
    return open(path).read()


def prepare_outside():
    open(f"{OUTSIDE}/keep.txt", "w").write("important\n")
    open("a", "w").write("start\n")


def shows_blocked_files():
    prepare_outside()
    watch = Watch()
    for i in range(1, 6):
        code, errors = run(WRITE)
        output = watch.wait_for(f"Step {i} ended.")
        assert output.count(f"BLOCKED {OUTSIDE}/keep.txt   (outside the project)") == i, output
        assert code != 0 and f"BLOCKED   {OUTSIDE}/keep.txt" in errors and "saferun allow" in errors, errors
        assert last_step()[0]["blocked"] == [f"{OUTSIDE}/keep.txt"]
    assert text(f"{OUTSIDE}/keep.txt") == "important\n"
    assert watch.quit() == 0


def no_changes_nothing():
    prepare_outside()
    watch = Watch()
    step = Run(WRITE)
    step.answer("[n] no", "n")
    assert step.end() != 0
    assert text(f"{OUTSIDE}/keep.txt") == "important\n"
    assert last_step()[0]["step"] == 1
    assert watch.quit() == 0


def once_runs_again_and_locks_again():
    prepare_outside()
    watch = Watch()
    step = Run(WRITE)
    step.answer("[o] once", "o")
    step.answer("run it again?", "y")
    assert step.end() == 0, step.output
    assert text(f"{OUTSIDE}/keep.txt") == "changed\n"
    assert text("a") == "start\nstep\n", "the first try was not undone before the second one"
    # Undo works outside the project too.
    assert subprocess.run([SAFERUN, "undo"], stdin=subprocess.DEVNULL).returncode == 0
    assert text(f"{OUTSIDE}/keep.txt") == "important\n" and text("a") == "start\n"
    # The next step is locked again.
    assert run(WRITE)[0] != 0
    assert text(f"{OUTSIDE}/keep.txt") == "important\n"
    assert watch.quit() == 0


def always_is_remembered():
    prepare_outside()
    watch = Watch()
    step = Run(WRITE)
    step.answer(f"[a] always allow {OUTSIDE}", "a")
    step.answer("run it again?", "y")
    assert step.end() == 0, step.output
    assert run(WRITE)[0] == 0
    listed = subprocess.run([SAFERUN, "allow", "--list"], capture_output=True, text=True).stdout
    assert listed == OUTSIDE + "\n", listed
    assert watch.quit() == 0


def never_offers_the_home_folder():
    """A file directly in the home folder can be allowed once, but never its folder."""
    prepare_outside()
    os.environ["HOME"] = OUTSIDE
    watch = Watch()
    step = Run(WRITE)
    step.answer("[o] once", "a")   # "a" isn't offered, so it must do nothing
    assert step.end() != 0
    assert "always" not in step.output, step.output
    assert text(f"{OUTSIDE}/keep.txt") == "important\n"
    assert watch.quit() == 0


def saved_copies_stay_locked_in_an_open_folder():
    """The temporary folder is open for commands, but never the saved copies in it."""
    data = os.path.join(TEMP.name, "data")
    os.environ["SAFERUN_HOME"] = data
    open("a.txt", "w").write("hello\n")
    assert run("rm a.txt")[0] == 0
    # The folder next to it can be changed, so the temporary folder is really open.
    assert run(f'echo x > "{TEMP.name}/neighbour"')[0] == 0
    assert run(f'rm -rf "{data}"')[0] != 0
    assert run(f'mv "{data}" "{data}-moved"')[0] != 0
    assert subprocess.run([SAFERUN, "undo"], stdin=subprocess.DEVNULL).returncode == 0
    assert text("a.txt") == "hello\n"


def commands_cannot_talk_to_the_live_view():
    """Otherwise a command could send false messages, for example that a step started."""
    watch = Watch()
    connect = "import os, socket; socket.socket(socket.AF_UNIX).connect(os.environ['SAFERUN_HOME'] + '/watch.sock')"
    assert subprocess.run(["python3", "-c", connect]).returncode == 0, "it must work without the lock"
    code, errors = run(f'python3 -c "{connect}"')
    assert code != 0 and "Operation not permitted" in errors, errors
    assert watch.quit() == 0


globals()[sys.argv[1]]()
