// Small helpers that every other file uses.
#pragma once
#include <string>

// Throws an error that names the call that failed and adds the text for errno.
[[noreturn]] void fail(const std::string& what);

// Makes a file name or command safe to print. A name can contain control
// characters, and those could change colours or hide text in the terminal.
std::string printable(const std::string& text);
