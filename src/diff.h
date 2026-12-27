// Answers: which files did a step change?
#pragma once
#include "snapshot.h"
#include "store.h"

#include <string>
#include <vector>

struct PlaceDiff {
    Tree before;
    Tree after;
    std::vector<Change> changes;
};
PlaceDiff compare_place(const Project& project, const Step& step, size_t place);

// How we show a path: short inside the project, and full for an outside place.
std::string shown_path(const Step& step, size_t place, const std::string& path);
