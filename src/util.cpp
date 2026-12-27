#include "util.h"

#include <cerrno>
#include <cstring>
#include <stdexcept>

void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + strerror(errno));
}

std::string printable(const std::string& text) {
    std::string result;
    for (unsigned char c : text) {
        result += (c < 32 || c == 127) ? '?' : static_cast<char>(c);
    }
    return result;
}
