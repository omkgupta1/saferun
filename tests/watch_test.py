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
import termios
import time

SAFERUN = os.environ["SAFERUN"]
HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.getcwd()
os.environ["FAKE_EVENTS"] = os.path.join(os.path.dirname(PROJECT), "fake-events")
os.environ["SAFERUN_EVENT_SOURCE"] = os.path.join(HERE, "fake_eslogger.py")

# For the test commands: say KIND PATH [EXTRA]. The shell is the first process of the step.
SAY = 'say() { echo "$1|$$|$$|$PWD/$2|$3" >> "$FAKE_EVENTS"; }; '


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
            try:
                self.output += os.read(self.terminal, 65536).decode()
            except OSError:
                sys.exit(f"watch ended before {text!r}:\n{self.output}")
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


globals()[sys.argv[1]]()
