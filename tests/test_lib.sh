# Shared by the test scripts. Each one defines its tests as functions, puts their
# names into ALL_TESTS, and calls: run_all "$@"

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

# Runs the tests you name, or all of them.
run_all() {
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
}
