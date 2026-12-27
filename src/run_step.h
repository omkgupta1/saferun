// One step from start to end: save, lock, run, compare, and ask about blocked files.
#pragma once
#include "undo.h"

#include <string>
#include <vector>

// Returns the exit code for the shell.
int run_step(const std::vector<std::string>& command, const AskUser& ask_edited);

const int kSafeRunError = 125;   // SafeRun's own problems. Commands rarely use this number

std::string command_text(const Step& step);
