#include "files.h"

#include <fstream>
#include <sstream>

namespace pvai {

bool readWholeFile(const std::string &path, std::string &out)
{
    out.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream all;
    all << in.rdbuf();
    out = all.str();
    return true;
}

std::string readWholeFile(const std::string &path)
{
    std::string out;
    readWholeFile(path, out);
    return out;
}

std::string hexEncode(const unsigned char *data, std::size_t size)
{
    static const char hex[] = "0123456789abcdef";
    std::string text;
    text.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        text += hex[data[i] >> 4];
        text += hex[data[i] & 15];
    }
    return text;
}

bool isLowerHex(std::string_view text)
{
    for (const char c : text)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    return true;
}

bool isLowerHex(std::string_view text, std::size_t length)
{
    return text.size() == length && isLowerHex(text);
}

} // namespace pvai
