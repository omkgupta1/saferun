#!/bin/bash
# Tests for the live view, with a fake event source. Run them with: make test
# The tests are written in Python, because they press keys in a simulated terminal.

source "$(dirname "$0")/test_lib.sh"
export SAFERUN

ALL_TESTS="works_without_watch shows_only_this_step never_misses_the_first_file
  pauses_by_itself_and_continues says_once_when_the_command_was_faster ignores_devices limits_are_settings pauses_and_kills_with_keys
  reports_lost_and_strange_events finds_changes_that_nobody_reported survives_when_run_is_killed
  says_when_the_source_stops cleans_up_when_it_ends"

for name in $ALL_TESTS; do
  eval "$name() { python3 \"\$TESTS/watch_test.py\" $name; }"
done
run_all "$@"
