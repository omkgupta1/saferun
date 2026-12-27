// Puts files back to how they were before a step.
#pragma once
#include "store.h"

#include <functional>
#include <string>

// Called for a file that was edited after the step. Returns true to undo it anyway.
using AskUser = std::function<bool(const std::string& path)>;

// Undoes the last step that changed something. Returns the exit code for the shell.
int undo_last_step(const Project& project, const AskUser& ask);

// Undoes exactly this step. Returns true if everything is as it was before it.
bool undo_step(const Project& project, int number, const AskUser& ask);
