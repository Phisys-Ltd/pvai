// Small file and encoding helpers shared by the daemon's modules.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace pvai {

// The whole file as bytes; false (and `out` empty) when it cannot be opened.
bool readWholeFile(const std::string &path, std::string &out);
// The whole file, empty when it cannot be read.
std::string readWholeFile(const std::string &path);

// A state file that holds something else than it should is kept as
// `<path>.corrupt` (replacing an older one), with one line in the log: the
// next save must not wipe what was in it.
void setAside(const std::string &path);

// Lowercase hex of `size` bytes.
std::string hexEncode(const unsigned char *data, std::size_t size);
// Only [0-9a-f] (an empty text counts as hex).
bool isLowerHex(std::string_view text);
// Exactly `length` lowercase hex digits.
bool isLowerHex(std::string_view text, std::size_t length);

} // namespace pvai
