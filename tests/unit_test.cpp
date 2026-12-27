// Tests of single functions. Run them with: make test
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "control.h"
#include "events.h"
#include "ipc.h"
#include "sandbox.h"

#include <algorithm>
#include <csignal>
#include <fstream>

namespace {

const std::string kFolder = "/Users/om/saferun-test/project";

// A line in the format of eslogger, with only the fields that we read.
std::string line_with(const std::string& event) {
    return R"({"time":"t","global_seq_num":1,"process":{"audit_token":{"pid":50},"group_id":40,)"
           R"("executable":{"path":"/bin/x"}},"event":)" + event + "}";
}
const std::string kFile = R"({"path":"/p/a","stat":{"st_mode":33188}})";
const std::string kDir = R"({"path":"/p","stat":{"st_mode":16877}})";

}  // namespace

TEST_CASE("recorded lines from eslogger") {
    std::ifstream file("tests/samples/events.jsonl");
    REQUIRE(file.good());
    std::vector<FileEvent> events;
    std::string line;
    while (std::getline(file, line)) {
        for (const FileEvent& event : parse_event(line)) events.push_back(event);
    }
    // The three "close" lines: only one of them says that the file was modified.
    REQUIRE(events.size() == 5);
    CHECK(events[0].action == Action::create);
    CHECK(events[0].path == kFolder + "/b.txt");
    CHECK(events[0].pid == 34514);
    CHECK(events[0].group == 34514);
    CHECK(events[0].program == "/bin/zsh");
    CHECK(events[1].action == Action::change);
    CHECK(events[2].action == Action::read);
    CHECK(events[2].program == "/bin/cat");
    CHECK(events[3].action == Action::rename);
    CHECK(events[3].new_path == kFolder + "/c.txt");
    CHECK(events[4].action == Action::remove);
    CHECK_FALSE(events[4].is_folder);
}

TEST_CASE("open: reading, writing, or both") {
    auto open = [](int flags) {
        return parse_event(line_with(R"({"open":{"fflag":)" + std::to_string(flags) + R"(,"file":)" + kFile + "}}"));
    };
    REQUIRE(open(1).size() == 1);
    CHECK(open(1)[0].action == Action::read);
    REQUIRE(open(2).size() == 1);
    CHECK(open(2)[0].action == Action::change);
    CHECK(open(3).size() == 2);
    CHECK(open(17825793)[0].action == Action::read);   // extra bits, seen in a real recording
}

// Not recorded yet. These follow Apple's header file ESMessage.h.
TEST_CASE("events that follow the header file") {
    auto clone = parse_event(line_with(R"({"clone":{"source":)" + kFile + R"(,"target_dir":)" + kDir + R"(,"target_name":"b"}})"));
    REQUIRE(clone.size() == 2);
    CHECK(clone[0].action == Action::read);
    CHECK(clone[1].action == Action::create);
    CHECK(clone[1].path == "/p/b");
    auto fork = parse_event(line_with(R"({"fork":{"child":{"audit_token":{"pid":51}}}})"));
    REQUIRE(fork.size() == 1);
    CHECK(fork[0].child == 51);
    CHECK(parse_event(line_with(R"({"truncate":{"target":)" + kFile + "}}"))[0].action == Action::change);
}

TEST_CASE("strange lines give an error and don't crash") {
    CHECK_THROWS(parse_event(""));
    CHECK_THROWS(parse_event("{}"));
    CHECK_THROWS(parse_event(R"({"event":{"unlink":)"));
    CHECK_THROWS(parse_event(line_with(R"({"unlink":{}})")));
    CHECK(parse_event(line_with(R"({"something_new":{}})")).empty());
}

TEST_CASE("exec is never requested, because it contains the environment") {
    const auto& names = event_names();
    CHECK(std::find(names.begin(), names.end(), "exec") == names.end());
}

TEST_CASE("bytes become lines, however they arrive") {
    const std::string text = "one\ntwo\n\nthree\nunfinished";
    for (size_t size = 1; size <= text.size(); size++) {
        LineReader reader;
        std::vector<std::string> lines;
        for (size_t at = 0; at < text.size(); at += size) {
            std::string part = text.substr(at, size);
            reader.add(part.data(), part.size());
            while (auto line = reader.next()) lines.push_back(*line);
        }
        CHECK(lines == std::vector<std::string>{"one", "two", "", "three"});
        reader.add("!\n", 2);
        CHECK(reader.next() == "unfinished!");
    }
}

TEST_CASE("dangerous process groups are refused") {
    // Signal 0 only checks and sends nothing. So this is safe even if the check is broken.
    CHECK_FALSE(signal_group(1, 0));
    CHECK_FALSE(signal_group(0, 0));
    CHECK_FALSE(signal_group(-5, 0));
    StepStart start;
    for (pid_t group : {-1, 0, 1}) {
        start.group = group;
        CHECK_THROWS(start_from_message(to_message(start)));
    }
    start.group = 4567;
    CHECK(start_from_message(to_message(start)).group == 4567);
}

TEST_CASE("lines about blocked files in the kernel's log") {
    auto path = [](const std::string& message) {
        auto blocked = parse_blocked(R"({"eventMessage":")" + message + R"("})");
        return blocked ? std::to_string(blocked->pid) + " " + blocked->path : "nothing";
    };
    CHECK(path("Sandbox: rm(45530) deny(1) file-write-unlink /Users/om/a.txt") == "45530 /Users/om/a.txt");
    CHECK(path("Sandbox: ln(7) deny(1) file-link /p/a (1) deny(2) b") == "7 /p/a (1) deny(2) b");
    CHECK(path("Sandbox: My App (x)(12) deny(1) file-write-create /p") == "12 /p");
    CHECK(path("Sandbox: x(1) deny(1) file-read-data /p") == "nothing");
    CHECK(path("Sandbox: x(1) deny(1) mach-lookup com.apple.x") == "nothing");
    CHECK(path("3 duplicate reports for Sandbox: rm(1) deny(1) file-write-unlink /p") == "nothing");
    CHECK(path("Sandbox: ") == "nothing");
    CHECK_FALSE(parse_blocked("Filtering the log data using ..."));
}

TEST_CASE("the lock: our own folder comes last, because the last rule wins") {
    std::string rules = lock_rules(2);
    CHECK(rules.find("ALLOWED1") != std::string::npos);
    CHECK(rules.find("ALLOWED2") == std::string::npos);
    CHECK(rules.rfind("(allow ") < rules.find("(deny file-write* (subpath (param \"DATA\")))"));
    // A path never becomes a part of the rules, whatever it contains.
    std::string strange = "/p/\") (allow file-write*) (\"";
    auto command = locked_command({"ls"}, {strange, "/data", {strange}});
    CHECK(command[2] == lock_rules(1));
}

TEST_CASE("the automatic pause") {
    using std::chrono::milliseconds;
    DeleteLimit::clock::time_point now{};
    SUBCASE("more than 10 in one second") {
        DeleteLimit limit(10, 25);
        for (int i = 0; i < 10; i++) CHECK_FALSE(limit.add(now += milliseconds(10)));
        CHECK(limit.add(now += milliseconds(10)));
    }
    SUBCASE("slowly, but more than 25 in one step") {
        DeleteLimit limit(10, 25);
        for (int i = 0; i < 25; i++) CHECK_FALSE(limit.add(now += milliseconds(500)));
        CHECK(limit.add(now += milliseconds(500)));
    }
    SUBCASE("never again after the user allowed it") {
        DeleteLimit limit(1, 1);
        limit.allow();
        for (int i = 0; i < 100; i++) CHECK_FALSE(limit.add(now));
    }
}
