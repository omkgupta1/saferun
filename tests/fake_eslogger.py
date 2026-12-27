#!/usr/bin/env python3
# Stands in for eslogger in the tests, so they don't need sudo.
#
# The test commands write what they do into the file $FAKE_EVENTS, one per line:
#     <kind>|<pid>|<group>|<path>|<new path, or the child's pid for fork>
# This program turns each line into an event. It also reports the small files that
# SafeRun creates itself (probes and markers), as the real eslogger would.
import glob
import json
import os
import re
import sys
import time

home = os.environ["SAFERUN_HOME"]
events_file = os.environ["FAKE_EVENTS"]
open(events_file, "a").close()
source = open(events_file)
number = 0
seen = set()


def send(kind, pid, group, details):
    global number
    number += 1
    event = {"time": "t", "global_seq_num": number, "event": {kind: details},
             "process": {"audit_token": {"pid": pid}, "group_id": group, "executable": {"path": "/bin/test"}}}
    data = (json.dumps(event, separators=(",", ":")) + "\n").encode()
    # In two pieces, because a pipe doesn't keep lines together.
    for part in (data[:40], data[40:]):
        os.write(1, part)


def file(path, mode=0o100644):
    return {"path": path, "stat": {"st_mode": mode}}


def forward():
    global number
    for line in source.read().splitlines():
        kind, pid, group, path, extra = (line + "||||").split("|")[:5]
        if kind == "lose":
            number += int(pid)
            continue
        if kind == "wait":   # the real events can be late too
            time.sleep(float(pid))
            continue
        if kind == "stop":
            sys.exit("the fake source stopped")
        details = {
            "open": {"fflag": 1, "file": file(path)},
            "write": {"fflag": 2, "file": file(path)},
            "create": {"destination": {"existing_file": file(path)}},
            "unlink": {"target": file(path)},
            "rename": {"source": file(path), "destination": {"existing_file": file(extra)}},
            "fork": {"child": {"audit_token": {"pid": int(extra or 0)}}},
            "exit": {"stat": 0},
            "broken": {},
        }[kind]
        send({"write": "open", "broken": "unlink"}.get(kind, kind), int(pid), int(group), details)


while os.getppid() != 1:
    markers = [p for pattern in ("saferun-probe-*", "projects/*/steps/*/end-of-group-*")
               for p in glob.glob(os.path.join(home, pattern)) if p not in seen]
    forward()   # after looking for markers: everything before a marker must come first
    for path in markers:
        seen.add(path)
        owner = int(re.search(r"\d+$", path).group()) if "probe" in path else 99999
        send("create", owner, owner, {"destination": {"existing_file": file(os.path.realpath(path))}})
    time.sleep(0.005)
