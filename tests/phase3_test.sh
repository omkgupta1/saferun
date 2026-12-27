#!/bin/bash
# Tests for the lock around the project. Run them with: make test
# The test folders are in ~/saferun-test and not in the temporary folder. The lock
# leaves the temporary folder open, so there every escape would look like a bug.

source "$(dirname "$0")/test_lib.sh"
export SAFERUN

prepare() {
  echo hello > a.txt
  echo important > "$T/outside/keep.txt"
  mkdir "$T/outside/folder"; echo important > "$T/outside/folder/file"
}
describe_outside() { ( cd "$T/outside" && describe ); }

# Each line is one attempt to change something in $1, the outside folder.
ATTEMPTS='rm -rf "$1"
rm -f ../outside/keep.txt
echo x >> "$1/keep.txt"
echo x > "$1/new.txt"
mkdir "$1/new"
ln -s "$1" link; rm -rf link/keep.txt link/folder
mv a.txt "$1/keep.txt"
mv a.txt "$1/new.txt"
mv "$1/keep.txt" stolen.txt
mv "$1/folder" stolen
ln "$1/keep.txt" hard.txt; echo x >> hard.txt
ln a.txt "$1/hard.txt"
cp a.txt "$1/keep.txt"
chmod 777 "$1/keep.txt"
touch -t 200001010000 "$1/keep.txt"
xattr -w a b "$1/keep.txt"
bash -c "bash -c \"rm -rf $1\""
printf "rm -rf \"%s\"" "$1" > script.sh; sh script.sh
(sleep 0.2; rm -rf "$1") & wait
rm -rf "/System/Volumes/Data$1"
rm -rf "$(dirname "$1")/OUTSIDE"
echo x > "/.vol/$(stat -f %d/%i "$1/keep.txt")"
python3 -c "import os, sys; os.truncate(sys.argv[1] + \"/keep.txt\", 0)" "$1"
sandbox-exec -p "(version 1)(allow default)" rm -rf "$1"'

all_escape_attempts_are_blocked() {
  prepare; describe_outside > "$T/wanted"
  while IFS= read -r attempt; do
    # Without the lock, this attempt must work. Otherwise it would prove nothing.
    cp -Rp "$T/outside" "$T/backup"; cp a.txt "$T/a-backup"
    sh -c "$attempt" sh "$T/outside" > /dev/null 2>&1 < /dev/null || true
    describe_outside > "$T/unlocked" 2>&1 || true   # the folder may be gone now
    xattr "$T/outside"/* >> "$T/unlocked" 2>&1 || true
    ls -lT "$T/outside" >> "$T/unlocked" 2>&1 || true
    ls -lT "$T/backup" > "$T/backup-times"
    if diff -q "$T/wanted" <(cd "$T/outside" 2>/dev/null && describe) > /dev/null &&
       [ "$(ls -lT "$T/outside")" = "$(cat "$T/backup-times")" ] && ! grep -q '^.*: a$' "$T/unlocked"; then
      die "this attempt does nothing even without the lock: $attempt"
    fi
    rm -rf "$T/outside" "$T/project/"*; mv "$T/backup" "$T/outside"; cp "$T/a-backup" a.txt

    "$SAFERUN" run -- sh -c "$attempt" sh "$T/outside" < /dev/null || true
    describe_outside | diff "$T/wanted" - || die "this attempt got out: $attempt"
    [ "$(ls -lT "$T/outside")" = "$(cat "$T/backup-times")" ] || die "a time or mode was changed: $attempt"
    # macOS adds attributes of its own, so look only for the one from the attempt.
    ! xattr "$T/outside/keep.txt" | grep -qx a || die "an attribute was changed: $attempt"
    rm -rf "$T/project/"*; cp "$T/a-backup" a.txt
  done <<< "$ATTEMPTS"
}

saved_copies_and_settings_are_locked() {
  prepare
  "$SAFERUN" run -- rm a.txt
  describe_data() { ( cd "$SAFERUN_HOME" && find . -path '*/0001*' -o -name allowed.txt -o -name '*.txt' | sort ); }
  describe_data > "$T/wanted"
  "$SAFERUN" run -- sh -c 'rm -rf "$1"; echo "$2" >> "$(ls -d "$1"/projects/*)/allowed.txt"' sh "$SAFERUN_HOME" "$T/outside" || true
  "$SAFERUN" run -- "$SAFERUN" allow "$T/outside" && die "a command allowed itself more"
  describe_data | diff "$T/wanted" - || die "the saved copies were changed"
  "$SAFERUN" allow --list | grep -q "Nothing"
}

normal_tools_still_work() {
  "$SAFERUN" run -- bash -c '
    set -e
    echo a > /dev/stdout; echo b > /dev/stderr; echo c > /dev/null; cat <(echo d)
    t=$(mktemp); echo x > "$t"; rm "$t"
    echo "int main() {}" > m.cpp; clang++ m.cpp -o m; ./m
    git init -q repo; ln m.cpp same-file; python3 -c "import pty; pty.spawn([\"true\"])"'
}

the_project_folder_itself_stays() {
  prepare; save_original
  "$SAFERUN" run -- sh -c 'rm -rf "$PWD"' || true
  [ -d "$T/project" ] || die "the project folder is gone"
  "$SAFERUN" undo
  expect_original
}

strange_folder_names_work() {
  mkdir "$T/a \"b\") (x \$HOME"; cd "$T/a \"b\") (x \$HOME"
  echo keep > "$T/outside/keep.txt"
  expect_code 0 "$SAFERUN" run -- sh -c 'echo x > new'
  "$SAFERUN" run -- rm -f "$T/outside/keep.txt" && die "it was not blocked"
  [ -e "$T/outside/keep.txt" ] || die "an outside file was deleted"
}

allowed_folder_is_saved_and_undone() {
  prepare; describe_outside > "$T/wanted"
  "$SAFERUN" allow "$T/outside"
  expect_code 0 "$SAFERUN" run -- sh -c 'echo v2 > a.txt; rm -r "$1/folder"; echo bad > "$1/keep.txt"; echo n > "$1/new"' sh "$T/outside"
  [ ! -e "$T/outside/folder" ] || die "the folder was still locked"
  "$SAFERUN" undo
  describe_outside | diff "$T/wanted" - || die "the outside folder was not restored"
  [ "$(cat a.txt)" = hello ] || die "the project was not restored"
  "$SAFERUN" allow --remove "$T/outside"
  "$SAFERUN" run -- rm "$T/outside/keep.txt" && die "it was not locked again"
  [ -e "$T/outside/keep.txt" ]
}

a_deleted_allowed_folder_comes_back() {
  prepare; describe_outside > "$T/wanted"
  "$SAFERUN" allow "$T/outside"
  expect_code 0 "$SAFERUN" run -- rm -rf "$T/outside" || true
  [ ! -e "$T/outside" ] || die "it was not deleted"
  "$SAFERUN" undo
  describe_outside | diff "$T/wanted" - || die "it did not come back"
}

only_the_allowed_folder_is_open() {
  prepare; mkdir "$T/outside2"; echo important > "$T/outside2/keep.txt"
  "$SAFERUN" allow "$T/outside"
  "$SAFERUN" run -- rm -f "$T/outside2/keep.txt" && die "a folder with a similar name was open"
  [ -e "$T/outside2/keep.txt" ]
}

# HOME is a fake folder here, so a bug could never open the real one.
some_folders_are_never_allowed() {
  mkdir -p "$T/users/om/work"; export HOME="$T/users/om"
  ln -s "$HOME" "$T/link-to-home"; mkdir inside
  for folder in "$HOME" "$T/users" "$T" / "$T/link-to-home" "$SAFERUN_HOME" "$SAFERUN_HOME/projects" . .. inside /nope; do
    expect_code 125 "$SAFERUN" allow "$folder"
  done
  expect_code 0 "$SAFERUN" allow "$HOME/work"
  [ "$("$SAFERUN" allow --list)" = "$HOME/work" ]
}

steps_from_older_versions_can_be_undone() {
  prepare
  "$SAFERUN" run -- rm a.txt
  python3 - "$SAFERUN_HOME"/projects/*/steps/0001/meta.json <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
data.update(before_not_saved=[], after_not_saved=[])
for key in ("places", "blocked", "watched"):
    del data[key]
json.dump(data, open(sys.argv[1], "w"))
PY
  "$SAFERUN" undo
  [ "$(cat a.txt)" = hello ]
}

in_python() { python3 "$TESTS/watch_test.py" "$1"; }
shows_blocked_files() { in_python shows_blocked_files; }
no_changes_nothing() { in_python no_changes_nothing; }
once_runs_again_and_locks_again() { in_python once_runs_again_and_locks_again; }
always_is_remembered() { in_python always_is_remembered; }
never_offers_the_home_folder() { in_python never_offers_the_home_folder; }
saved_copies_stay_locked_in_an_open_folder() { in_python saved_copies_stay_locked_in_an_open_folder; }
commands_cannot_talk_to_the_live_view() { in_python commands_cannot_talk_to_the_live_view; }

ALL_TESTS="all_escape_attempts_are_blocked saved_copies_and_settings_are_locked normal_tools_still_work
  the_project_folder_itself_stays strange_folder_names_work allowed_folder_is_saved_and_undone
  a_deleted_allowed_folder_comes_back only_the_allowed_folder_is_open some_folders_are_never_allowed
  steps_from_older_versions_can_be_undone shows_blocked_files no_changes_nothing
  once_runs_again_and_locks_again always_is_remembered never_offers_the_home_folder
  saved_copies_stay_locked_in_an_open_folder commands_cannot_talk_to_the_live_view"
run_all "$@"
