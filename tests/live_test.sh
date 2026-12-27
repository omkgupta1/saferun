#!/bin/bash
# Tests the live view with the real eslogger. It needs two windows of the Terminal app.
#
#   window 1:  SAFERUN_HOME=~/saferun-test/live build/saferun watch
#   window 2:  bash tests/live_test.sh
#
# It uses its own data folder and changes files only inside ~/saferun-test.

SAFERUN="$(cd "$(dirname "$0")/.." && pwd)/build/saferun"
source "$(dirname "$0")/safe_test_dir.sh"
export SAFERUN_HOME="$HOME/saferun-test/live"   # the same folder as in window 1
[ -x "$SAFERUN" ] || { echo "Build SafeRun first: make"; exit 1; }
[ -S "$SAFERUN_HOME/watch.sock" ] || { echo "Start the live view in window 1 first:"; echo "  SAFERUN_HOME=~/saferun-test/live build/saferun watch"; exit 1; }

problems=0
report() { if [ "$1" = 0 ]; then echo "ok    $2"; else echo "FAIL  $2"; problems=$((problems + 1)); fi; }
last_log() { ls -dt "$SAFERUN_HOME"/projects/project-*/steps/* | head -1; }

echo "1. Short commands: is the first file always seen? (50 tries)"
echo "price=100" > config.txt
missed=0
for i in $(seq 50); do
  "$SAFERUN" run -- cat config.txt > /dev/null 2>&1
  grep -q '"action":"read".*config.txt' "$(last_log)/events.jsonl" || missed=$((missed + 1))
done
report "$missed" "missed $missed of 50"

echo "2. 500 files, changed in different ways: does the log have all of them?"
"$SAFERUN" run -- bash -c '
  mkdir many; for i in $(seq 400); do echo x > "many/$i"; done
  for i in $(seq 50); do cp "many/$i" "many/copy-$i"; done
  for i in $(seq 50); do ln "many/$i" "many/link-$i"; done
  chmod 600 many/1; mv many/2 many/renamed; python3 -c "import os; os.truncate(\"many/3\", 0)"' 2> "$T/out"
tail -2 "$T/out"
grep -q '"watched": true' "$(last_log)/meta.json" && ! grep -q 'missing in the live view' "$T/out"
report $? "every changed file was seen"

echo "3. A fast delete of 2000 files: how many are gone before the automatic pause?"
mkdir fast; for i in $(seq 2000); do echo x > "fast/$i"; done
"$SAFERUN" run -- rm -r fast 2> "$T/out" &
sleep 3
left=$(ls fast 2>/dev/null | wc -l | tr -d ' ')
echo "      $((2000 - left)) of 2000 files were deleted"
[ "$left" = 0 ] || echo "      >>> Press c in window 1 to continue"
wait
"$SAFERUN" undo | tail -1
[ "$(ls fast | wc -l | tr -d ' ')" = 2000 ]; report $? "undo brought all 2000 back"

echo "4. A slow delete: try the keys yourself."
echo "      >>> In window 1: it pauses by itself. Press c, then p, then k."
mkdir slow; for i in $(seq 60); do echo x > "slow/$i"; done
"$SAFERUN" run -- bash -c 'for f in slow/*; do rm "$f"; sleep 0.3; done' 2> "$T/out"
[ $? = 137 ]; report $? "the step was killed with k"
"$SAFERUN" undo | tail -1
[ "$(ls slow | wc -l | tr -d ' ')" = 60 ]; report $? "undo brought all 60 back"

echo "5. A file outside the project: is it blocked, and does the live view know it?"
echo important > "$T/outside/keep.txt"
missed=0
for i in $(seq 20); do
  "$SAFERUN" run -- rm -f "$T/outside/keep.txt" 2> "$T/out" < /dev/null
  grep -q "^BLOCKED .*outside/keep.txt" "$T/out" || missed=$((missed + 1))
done
[ -e "$T/outside/keep.txt" ]; report $? "the file is still there"
report "$missed" "the live view missed $missed of 20 blocked files"

echo "6. The question: try it yourself."
echo "      >>> In this window: type o and Enter, then y and Enter."
"$SAFERUN" run -- sh -c 'echo changed > "$1"' sh "$T/outside/keep.txt"
[ "$(cat "$T/outside/keep.txt")" = changed ]; report $? "\"once\" opened the file"
"$SAFERUN" undo | tail -1
[ "$(cat "$T/outside/keep.txt")" = important ]; report $? "undo brought the outside file back"

echo
echo "$problems problems. Now press q in window 1, and check that eslogger ends: pgrep -l eslogger"
