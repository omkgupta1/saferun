#include "snapshot.h"

#include "util.h"

#include <cerrno>
#include <climits>
#include <copyfile.h>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <optional>
#include <unistd.h>

namespace {

std::string join(const std::string& folder, const std::string& name) {
    return folder.empty() ? name : folder + "/" + name;
}

bool no_permission(int error) { return error == EACCES || error == EPERM; }

// The names in a folder, or nothing if it can't be opened (errno says why).
// All names are read first, so only one folder is open at a time.
std::optional<std::vector<std::string>> list_names(const std::string& folder) {
    DIR* dir = opendir(folder.c_str());
    if (!dir) return std::nullopt;
    std::vector<std::string> names;
    while (dirent* item = readdir(dir)) {
        std::string name = item->d_name;
        if (name != "." && name != "..") names.push_back(name);
    }
    closedir(dir);
    return names;
}

void copy_folder(const std::string& from, const std::string& to, const std::string& path,
                 std::vector<std::string>& not_saved, const std::string& only = "") {
    std::string source = path.empty() ? from : from + "/" + path;
    std::string target = path.empty() ? to : to + "/" + path;

    auto names = only.empty() ? list_names(source) : std::vector<std::string>{only};
    if (!names) {
        if (errno == ENOENT && !path.empty()) return;   // it was deleted while we were copying
        if (!no_permission(errno)) fail("opendir " + source);
        not_saved.push_back(path.empty() ? "." : path);
        return;
    }
    // Writable for us at first, even if the original is read-only. Otherwise we
    // could not put anything into it. The real permissions are copied at the end.
    if (mkdir(target.c_str(), 0700) != 0) fail("mkdir " + target);

    for (const std::string& name : *names) {
        std::string child = join(path, name);
        struct stat info;
        // lstat looks at a symbolic link itself. stat would follow it.
        if (lstat((from + "/" + child).c_str(), &info) != 0) {
            if (errno == ENOENT) continue;
            if (!no_permission(errno)) fail("lstat " + child);
            not_saved.push_back(child);
        } else if (S_ISDIR(info.st_mode)) {
            copy_folder(from, to, child, not_saved);
        } else if (S_ISREG(info.st_mode) || S_ISLNK(info.st_mode)) {
            if (clone_file(from + "/" + child, to + "/" + child) || errno == ENOENT) continue;
            if (!no_permission(errno)) fail("copyfile " + child);
            not_saved.push_back(child);
        }
        // Sockets and pipes hold no data on disk, so there is nothing to save.
    }

    // The top folder gets no access rules (ACLs). Folders such as ~/Documents have the
    // rule "nobody may delete or rename this", and we still have to rename our copy.
    if (path.empty() || copyfile(source.c_str(), target.c_str(), nullptr, COPYFILE_METADATA) != 0) {
        // Some extended attributes are protected. The permissions are what we need most.
        struct stat info;
        if (lstat(source.c_str(), &info) != 0) return;
        if (chmod(target.c_str(), info.st_mode & 0777) != 0) fail("chmod " + target);
    }
}

std::string read_link(const std::string& path) {
    char buffer[PATH_MAX];
    ssize_t length = readlink(path.c_str(), buffer, sizeof buffer);
    if (length < 0) fail("readlink " + path);
    return std::string(buffer, static_cast<size_t>(length));
}

void scan_folder(Tree& tree, const std::string& path, const std::string& only = "") {
    auto names = only.empty() ? list_names(path.empty() ? tree.root : tree.root + "/" + path)
                              : std::vector<std::string>{only};
    if (!names) {
        if (errno == ENOENT && !path.empty()) return;
        if (path.empty() || !no_permission(errno)) fail("opendir " + tree.root + "/" + path);
        tree.unreadable.insert(path);
        return;
    }
    for (const std::string& name : *names) {
        std::string child = join(path, name);
        std::string full = tree.root + "/" + child;
        struct stat info;
        if (lstat(full.c_str(), &info) != 0) {
            if (errno == ENOENT) continue;
            if (!no_permission(errno)) fail("lstat " + full);
            tree.unreadable.insert(child);
            continue;
        }
        Entry entry;
        entry.mode = info.st_mode & 0777;
        entry.size = info.st_size;
        entry.modified = info.st_mtimespec;
        if (S_ISDIR(info.st_mode)) {
            entry.kind = EntryKind::folder;
        } else if (S_ISLNK(info.st_mode)) {
            entry.kind = EntryKind::link;
            entry.link_target = read_link(full);
        } else if (S_ISREG(info.st_mode)) {
            entry.kind = EntryKind::file;
            if (access(full.c_str(), R_OK) != 0) tree.unreadable.insert(child);
        } else {
            continue;
        }
        tree.entries[child] = entry;
        if (entry.kind == EntryKind::folder) scan_folder(tree, child);
    }
}

bool same_bytes(const std::string& a, const std::string& b) {
    std::ifstream file_a(a, std::ios::binary), file_b(b, std::ios::binary);
    if (!file_a || !file_b) return false;
    std::vector<char> part_a(1 << 16), part_b(1 << 16);
    while (true) {
        file_a.read(part_a.data(), static_cast<std::streamsize>(part_a.size()));
        file_b.read(part_b.data(), static_cast<std::streamsize>(part_b.size()));
        if (file_a.bad() || file_b.bad() || file_a.gcount() != file_b.gcount()) return false;
        if (file_a.gcount() == 0) return true;
        if (memcmp(part_a.data(), part_b.data(), static_cast<size_t>(file_a.gcount())) != 0) return false;
    }
}

}  // namespace

const Entry* Tree::find(const std::string& path) const {
    auto found = entries.find(path);
    return found == entries.end() ? nullptr : &found->second;
}

bool Tree::is_unreadable(const std::string& path) const {
    if (unreadable.empty()) return false;
    if (unreadable.count(path)) return true;
    for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) {
        if (unreadable.count(path.substr(0, slash))) return true;
    }
    return false;
}

bool clone_file(const std::string& from, const std::string& to) {
    // COPYFILE_CLONE shares the data if the disk can do that, and copies it if not.
    // It also copies a symbolic link as a link.
    return copyfile(from.c_str(), to.c_str(), nullptr, COPYFILE_CLONE | COPYFILE_ACL) == 0;
}

std::vector<std::string> save_copy(const std::string& from, const std::string& to, const std::string& only) {
    // Copy under another name first. If "before" or "after" exists, it is complete.
    std::string partial = to + ".partial";
    struct stat info;
    while (lstat(partial.c_str(), &info) == 0) partial += "x";   // left over from a crash

    std::vector<std::string> not_saved;
    copy_folder(from, partial, "", not_saved, only);
    if (!not_saved.empty() && not_saved[0] == ".") {
        errno = EACCES;
        fail("opendir " + from);
    }
    if (rename(partial.c_str(), to.c_str()) != 0) fail("rename " + partial);
    return not_saved;
}

Tree scan(const std::string& root, const std::string& only) {
    Tree tree;
    tree.root = root;
    scan_folder(tree, "", only);
    return tree;
}

bool same(const Tree& a, const Tree& b, const std::string& path) {
    const Entry* x = a.find(path);
    const Entry* y = b.find(path);
    if (!x || !y) return x == y;
    if (x->kind != y->kind) return false;
    if (x->kind == EntryKind::link) return x->link_target == y->link_target;
    if (x->mode != y->mode) return false;
    if (x->kind == EntryKind::folder) return true;
    if (x->size != y->size) return false;
    // Same size and same time: unchanged. This avoids reading every file.
    if (x->modified.tv_sec == y->modified.tv_sec && x->modified.tv_nsec == y->modified.tv_nsec) return true;
    return same_bytes(a.root + "/" + path, b.root + "/" + path);
}

std::vector<Change> compare(const Tree& before, const Tree& after) {
    std::set<std::string> paths;
    for (const auto& item : before.entries) paths.insert(item.first);
    for (const auto& item : after.entries) paths.insert(item.first);
    paths.insert(before.unreadable.begin(), before.unreadable.end());
    paths.insert(after.unreadable.begin(), after.unreadable.end());

    std::vector<Change> changes;
    for (const std::string& path : paths) {
        if (before.is_unreadable(path)) {
            changes.push_back({ChangeKind::unknown, path});   // no old copy to compare with
        } else if (after.is_unreadable(path)) {
            changes.push_back({before.find(path) ? ChangeKind::changed : ChangeKind::created, path});
        } else if (!same(before, after, path)) {
            ChangeKind kind = !before.find(path)  ? ChangeKind::created
                              : !after.find(path) ? ChangeKind::deleted
                                                  : ChangeKind::changed;
            changes.push_back({kind, path});
        }
    }
    return changes;
}
