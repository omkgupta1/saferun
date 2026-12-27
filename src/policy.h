// Remembers which outside folders the user always allows for a project.
#pragma once
#include "store.h"

#include <string>
#include <vector>

// Empty if this path may be allowed. Otherwise the reason why it never may.
std::string why_never_allowed(const Project& project, const std::string& path);

std::vector<std::string> load_allowed(const Project& project);
void add_allowed(const Project& project, const std::string& path);      // throws if it never may
bool remove_allowed(const Project& project, const std::string& path);   // false if it wasn't there

// An outside file or folder, as a place that a step saves.
SavedPlace place_for(const std::string& path);
