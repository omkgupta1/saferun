#!/bin/bash
# Two small tests that show what Git can NOT undo.
# Safe to run: everything happens inside a brand new temporary folder.
# Run it with:  bash tests/git_test.sh

set -u
T=$(mktemp -d) || exit 1
[ -d "$T" ] || exit 1

setup_git() {
  git init -q .
  git config user.email "test@example.com"
  git config user.name "test"
  git config commit.gpgsign false
}

# ---------------------------------------------------------------
echo "TEST 1: one bad command damages 6 things. What does Git bring back?"
mkdir -p "$T/home/Documents" "$T/home/shop"
cd "$T/home/shop" || exit 1
setup_git
echo "app v1"    > app.js
echo "config v1" > config.js
printf '.env\nuploads/\n' > .gitignore
git add -A && git commit -qm "first commit"

# a normal working day after that commit
echo "config v2, two hours of new work" > config.js
echo "new payment code" > payment.js
echo "DB_PASSWORD=demo" > .env
mkdir uploads
echo "photo 1" > uploads/1.jpg
echo "photo 2" > uploads/2.jpg
echo "my resume" > ../Documents/resume.txt
cp -R "$T/home" "$T/original"

# the bad command, then Git's repair
rm -rf app.js config.js payment.js .env uploads ../Documents/resume.txt
git restore .

back=0
check() {   # $1 = path, $2 = description
  if [ ! -e "$T/home/$1" ]; then
    result="LOST"
  elif diff -r "$T/home/$1" "$T/original/$1" > /dev/null; then
    result="fully back"; back=$((back + 1))
  else
    result="only the OLD version came back"
  fi
  printf '  %-38s %s\n' "$2" "$result"
}
check shop/app.js          "app.js (committed)"
check shop/config.js       "config.js (edited, not committed)"
check shop/payment.js      "payment.js (new file, not added)"
check shop/.env            ".env (ignored by Git)"
check shop/uploads         "uploads/ (ignored by Git)"
check Documents/resume.txt "resume.txt (outside the project)"
echo "  Git fully restored $back of 6"
echo

# ---------------------------------------------------------------
echo "TEST 2: commit after every step, then revert only the bad step"
mkdir -p "$T/shop2/src" "$T/shop2/uploads"
cd "$T/shop2" || exit 1
setup_git
echo "app" > src/app.txt
echo "price=100" > config.txt
for i in 1 2 3 4 5; do echo "photo $i" > "uploads/$i.jpg"; done
git add -A && git commit -qm "start"

echo "login page" > src/login.txt
git add -A && git commit -qm "step 1: add login"

rm -rf uploads
echo "price=0" > config.txt
git add -A && git commit -qm "step 2: BAD cleanup"
bad=$(git rev-parse HEAD)

mkdir dist
cat config.txt src/app.txt > dist/bundle.txt
git add -A && git commit -qm "step 3: build the site"

echo "how to run" > readme.txt
git add -A && git commit -qm "step 4: write docs"

if git revert --no-edit "$bad" > "$T/revert.log" 2>&1; then
  echo "  git revert: finished with no warning"
else
  echo "  git revert: reported a problem, see $T/revert.log"
fi
echo "  config.txt says:       $(cat config.txt)"
echo "  photos back:           $(ls uploads | wc -l | tr -d ' ') of 5"
echo "  dist/bundle.txt says:  $(head -1 dist/bundle.txt)   <- built in step 3 from the bad config"
echo
echo "Git knows what each step CHANGED. It does not know what each step READ."
echo "Test files are in: $T"
