# Use this at the top of every test that creates, changes or deletes files:
#
#     source "$(dirname "$0")/safe_test_dir.sh"
#
# It makes a brand new folder inside ~/saferun-test, checks the path, and moves into it.
# After it runs you have:
#   $T             the new test folder
#   $T/project     the fake project (you are already inside it)
#   $T/outside     files that are outside the project
#   $SAFERUN_HOME  a separate place for SafeRun's own data, so your real data isn't touched
#
# The folder is deleted when the test ends. Run a test with KEEP=1 to look at it afterwards.

set -u

_base="$HOME/saferun-test"
mkdir -p "$_base" || exit 1
T=$(mktemp -d "$_base/run.XXXXXX") || exit 1
T=$(cd "$T" && pwd -P) || exit 1

_is_test_folder() {
  case "$1" in
    */saferun-test/run.??????) [ -d "$1" ] ;;
    *) return 1 ;;
  esac
}

if ! _is_test_folder "$T"; then
  echo "This is not a safe test folder: $T" >&2
  exit 1
fi

_cleanup() {
  if [ "${KEEP:-0}" = 1 ]; then
    echo "Test folder kept: $T"
  elif _is_test_folder "$T"; then
    cd / && rm -rf "$T"
  fi
}
trap _cleanup EXIT

export SAFERUN_HOME="$T/saferun-data"
mkdir "$T/project" "$T/outside" || exit 1
cd "$T/project" || exit 1
