#!/bin/bash
# Tests for save, run and undo. Run them with: make test
# Every test gets its own new folder inside ~/saferun-test.

TESTS=$(cd "$(dirname "$0")" && pwd) || exit 1
SAFERUN=${SAFERUN:-$TESTS/../build/saferun}
[ -x "$SAFERUN" ] || { echo "Build SafeRun first: make"; exit 1; }
passed=0
failed=0

# The output of every test stays here, so you can read it later.
RESULTS="$TESTS/../build/test-results/$$"
mkdir -p "$RESULTS" || exit 1

# Runs one test function in a subshell, so its folder and settings end with it.
run_test() {
  # Not inside an "if": bash would then ignore set -e, and failed checks with it.
  ( source "$TESTS/safe_test_dir.sh"; set -e; "$1" ) > "$RESULTS/$1.out" 2>&1
  echo $? > "$RESULTS/$1.code"
}

show_result() {
  if [ "$(cat "$RESULTS/$1.code")" = 0 ]; then
    echo "ok    $1"; passed=$((passed + 1))
  else
    echo "FAIL  $1"; sed 's/^/        /' "$RESULTS/$1.out"; failed=$((failed + 1))
  fi
}

die() { echo "problem: $*"; exit 1; }

# Runs a command and checks its exit code.
expect_code() {
  local wanted=$1 code=0; shift
  "$@" || code=$?
  [ "$code" = "$wanted" ] || die "expected exit code $wanted, got $code: $*"
}

make_files() {
  echo "v1" > a.txt
  echo "price=100" > config.txt
  mkdir -p uploads/old empty
  echo "photo" > uploads/1.jpg
  echo "photo" > uploads/old/2.jpg
  echo "x" > "name with  spaces & \"quotes\" 🎉.txt"
  ln -s a.txt link
  ln -s nowhere broken-link
}

# Prints type, permissions, name and content or link target of everything here.
describe() {
  find . -print | LC_ALL=C sort | while IFS= read -r f; do
    if [ -L "$f" ]; then echo "link $f -> $(readlink "$f")"
    elif [ -d "$f" ]; then echo "folder $(stat -f %p "$f") $f"
    else echo "file $(stat -f %p "$f") $f $(shasum < "$f")"; fi
  done
}

save_original() { describe > "$T/original.txt"; }
expect_original() { describe > "$T/now.txt"; diff "$T/original.txt" "$T/now.txt" || die "not the same as before"; }

# ---------------------------------------------------------------- run

passes_on_exit_codes() {
  expect_code 0 "$SAFERUN" run -- true
  expect_code 7 "$SAFERUN" run -- sh -c 'exit 7'
  expect_code 143 "$SAFERUN" run -- sh -c 'kill -TERM $$'
  expect_code 127 "$SAFERUN" run -- no-such-program
  expect_code 125 "$SAFERUN" run --
}

keeps_standard_output_clean() {
  [ "$("$SAFERUN" run -- echo hello 2>/dev/null)" = hello ] || die "extra output"
  [ "$(echo typed | "$SAFERUN" run -- cat 2>/dev/null)" = typed ] || die "input was not passed on"
}

passes_arguments_unchanged() {
  [ "$("$SAFERUN" run -- printf '%s|' 'a  b' '$HOME' '*' 2>/dev/null)" = 'a  b|$HOME|*|' ] || die "arguments changed"
}

shows_what_changed() {
  make_files
  "$SAFERUN" run -- sh -c 'echo v2 > a.txt; rm config.txt; echo n > new.txt; touch uploads/1.jpg' 2> "$T/out"
  cat "$T/out"
  grep -q 'CHANGED *a.txt' "$T/out"
  grep -q 'DELETED *config.txt' "$T/out"
  grep -q 'NEW *new.txt' "$T/out"
  grep -q ' 3 changes' "$T/out"
}

gives_each_step_its_own_number() {
  for i in 1 2 3 4 5 6; do "$SAFERUN" run -- true & done
  wait
  [ "$(ls "$SAFERUN_HOME"/projects/*/steps | tr '\n' ' ')" = "0001 0002 0003 0004 0005 0006 " ] || die "wrong numbers"
}

data_is_private_and_has_no_environment() {
  SECRET_KEY=do-not-save "$SAFERUN" run -- true
  [ "$(stat -f %Lp "$SAFERUN_HOME")" = 700 ] || die "data folder is open to others"
  ! grep -r do-not-save "$SAFERUN_HOME" || die "environment was saved"
}

term_signal_still_saves_the_step() {
  "$SAFERUN" run -- sh -c 'echo started > started; sleep 20' &
  local pid=$!
  while [ ! -e started ]; do sleep 0.1; done
  kill -TERM "$pid"
  expect_code 143 wait "$pid"
  "$SAFERUN" list | grep -q 'exit 143'
}

warns_about_processes_left_running() {
  "$SAFERUN" run -- sh -c 'sleep 1 > /dev/null 2>&1 &' 2> "$T/out"
  grep -q 'still running' "$T/out" || die "no warning"
  "$SAFERUN" run -- sh -c 'sleep 0.1' 2> "$T/out"
  ! grep -q 'still running' "$T/out" || die "warning without a reason"
}

works_in_a_terminal() { python3 "$TESTS/terminal_test.py" "$SAFERUN"; }

# ---------------------------------------------------------------- undo

undoes_everything() {
  make_files; save_original
  "$SAFERUN" run -- sh -c '
    echo v2 > a.txt; rm -r uploads empty; mv config.txt renamed.txt; rm link broken-link *quotes*
    ln -s config.txt link; mkdir -p new/deep; echo n > new/deep/file'
  "$SAFERUN" undo
  expect_original
}

undoes_permissions() {
  make_files; save_original
  "$SAFERUN" run -- sh -c 'chmod 000 a.txt uploads/old; chmod 700 empty; chmod +x config.txt'
  "$SAFERUN" undo
  expect_original
}

undoes_read_only_folders() {
  make_files; chmod 555 uploads; save_original
  "$SAFERUN" run -- sh -c 'chmod 755 uploads; rm -r uploads; mkdir ro; echo x > ro/f; chmod 555 ro'
  "$SAFERUN" undo
  expect_original
  chmod -R u+rwx "$T"
}

undoes_a_file_that_became_a_folder() {
  make_files; save_original
  "$SAFERUN" run -- sh -c 'rm a.txt; mkdir a.txt; echo x > a.txt/x; rm -r uploads; echo f > uploads'
  "$SAFERUN" undo
  expect_original
}

undo_can_be_undone() {
  make_files
  "$SAFERUN" run -- sh -c 'echo v2 > a.txt; rm -r uploads; echo n > new.txt'
  save_original
  "$SAFERUN" undo
  [ -e uploads/1.jpg ] || die "undo did nothing"
  "$SAFERUN" undo
  expect_original
}

skips_steps_that_changed_nothing() {
  make_files; save_original
  "$SAFERUN" run -- rm a.txt
  "$SAFERUN" run -- ls
  "$SAFERUN" undo
  expect_original
}

keeps_files_you_edited_later() {
  make_files
  "$SAFERUN" run -- sh -c 'echo bad > a.txt; echo bad > config.txt; echo n > new.txt; mkdir d; echo n > d/n'
  echo "my work" > a.txt
  echo "my work" > new.txt
  echo "my work" > d/mine
  "$SAFERUN" undo < /dev/null
  [ "$(cat a.txt)" = "my work" ] || die "a.txt was overwritten"
  [ "$(cat new.txt)" = "my work" ] || die "new.txt was removed"
  [ "$(cat d/mine)" = "my work" ] || die "d/mine was removed"
  [ "$(cat config.txt)" = "price=100" ] || die "config.txt was not undone"
}

new_files_go_to_the_trash() {
  "$SAFERUN" run -- sh -c 'echo precious > new.txt'
  "$SAFERUN" undo
  [ ! -e new.txt ] || die "still there"
  [ "$(cat "$SAFERUN_HOME"/projects/*/trash/2/new.txt)" = precious ] || die "not in the trash"
}

finishes_a_step_after_a_crash() {
  make_files; save_original
  "$SAFERUN" run -- sh -c 'rm -r uploads; echo x > ready; sleep 1' &
  local pid=$!
  while [ ! -e ready ]; do sleep 0.1; done
  kill -9 "$pid"; wait "$pid" || true
  "$SAFERUN" undo
  expect_original
}

# ---------------------------------------------------------------- safety

never_follows_links_out_of_the_project() {
  echo secret > "$T/outside/keep.txt"
  mkdir d; echo inside > d/keep.txt; ln -s "$T/outside" way-out; save_original
  "$SAFERUN" run -- sh -c 'rm -r d; ln -s "$1" d' sh "$T/outside"
  [ -L "$(echo "$SAFERUN_HOME"/projects/*/steps/0001/before/way-out)" ] || die "the link was followed"
  "$SAFERUN" undo
  expect_original
  [ "$(cat "$T/outside/keep.txt")" = secret ] || die "an outside file was changed"
}

does_not_write_through_a_link_you_made_later() {
  mkdir d; echo old > d/a.txt
  "$SAFERUN" run -- rm d/a.txt
  rmdir d; ln -s "$T/outside" d
  expect_code 1 "$SAFERUN" undo
  [ -z "$(ls "$T/outside")" ] || die "undo wrote outside the project"
}

# HOME is a fake folder here, so a bug could never copy the real one.
refuses_dangerous_folders() {
  mkdir -p "$T/users/om/project"
  export HOME="$T/users/om"
  cd "$T/users/om" && expect_code 125 "$SAFERUN" run -- touch ran
  cd "$T/users" && expect_code 125 "$SAFERUN" run -- touch ran
  cd "$SAFERUN_HOME/.." && expect_code 125 "$SAFERUN" run -- touch ran
  cd "$T/users/om/project" && expect_code 125 env SAFERUN_HOME=data "$SAFERUN" run -- touch ran
  expect_code 0 "$SAFERUN" run -- true
  cd "$SAFERUN_HOME" && expect_code 125 "$SAFERUN" run -- touch ran
  [ -z "$(find "$T" -name ran)" ] || die "a command ran in a dangerous folder"
}

does_not_start_without_a_full_copy() {
  make_files; chmod 000 a.txt
  expect_code 125 "$SAFERUN" run -- touch ran
  [ ! -e ran ] || die "the command ran"
}

no_undo_while_a_step_runs() {
  "$SAFERUN" run -- sh -c 'echo x > ready; sleep 1' &
  while [ ! -e ready ]; do sleep 0.1; done
  expect_code 125 "$SAFERUN" undo
  wait
}

ALL_TESTS="passes_on_exit_codes keeps_standard_output_clean passes_arguments_unchanged shows_what_changed
  gives_each_step_its_own_number data_is_private_and_has_no_environment term_signal_still_saves_the_step
  warns_about_processes_left_running works_in_a_terminal undoes_everything undoes_permissions undoes_read_only_folders
  undoes_a_file_that_became_a_folder undo_can_be_undone skips_steps_that_changed_nothing
  keeps_files_you_edited_later new_files_go_to_the_trash finishes_a_step_after_a_crash
  never_follows_links_out_of_the_project does_not_write_through_a_link_you_made_later
  refuses_dangerous_folders does_not_start_without_a_full_copy no_undo_while_a_step_runs"

# Give test names to run only those: bash tests/phase1_test.sh undoes_everything
[ $# -gt 0 ] || set -- $ALL_TESTS

# Each test has its own folder, so they can run side by side, six at a time.
running=0
for name in "$@"; do
  run_test "$name" &
  running=$((running + 1))
  if [ "$running" = 6 ]; then wait; running=0; fi
done
wait
for name in "$@"; do show_result "$name"; done
echo "$passed passed, $failed failed"
[ "$failed" = 0 ]
