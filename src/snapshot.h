// Copies a folder with APFS clones, and compares two folders.
#pragma once
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <vector>

enum class EntryKind { file, folder, link };

struct Entry {
    EntryKind kind = EntryKind::file;
    mode_t mode = 0;
    off_t size = 0;
    timespec modified = {};
    std::string link_target;
};

// Everything inside a folder. The keys are paths relative to that folder.
struct Tree {
    std::string root;
    std::map<std::string, Entry> entries;   // sorted, so a folder comes before its content
    std::set<std::string> unreadable;       // we have no permission to look inside these

    const Entry* find(const std::string& path) const;
    bool is_unreadable(const std::string& path) const;   // the path, or a folder above it
};

enum class ChangeKind { created, changed, deleted, unknown };

struct Change {
    ChangeKind kind;
    std::string path;
};

// Copies the folder `from` to the new folder `to`. Returns the paths that could
// not be read. Throws if the copy fails for another reason, such as a full disk.
// If `only` is given, just that one name inside `from` is copied, if it exists.
std::vector<std::string> save_copy(const std::string& from, const std::string& to, const std::string& only = "");

// Clones one file or symbolic link. `to` must not exist. Returns false and sets errno.
bool clone_file(const std::string& from, const std::string& to);

Tree scan(const std::string& root, const std::string& only = "");

// True if both are missing, or both exist with the same kind, permissions and content.
bool same(const Tree& a, const Tree& b, const std::string& path);

std::vector<Change> compare(const Tree& before, const Tree& after);
