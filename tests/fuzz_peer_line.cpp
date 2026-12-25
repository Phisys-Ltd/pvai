// libFuzzer target for what a peer's line goes through before its handler
// (Conn::next, then the ref check and the type lookup of Daemon::service):
// framing, the depth limit, the JSON parse.
#include "common.h"
#include "text.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

namespace {

// A peer that sends the input and then nothing.
class Fed : public pvai::Stream {
public:
    explicit Fed(std::string_view input) : input_(input) {}
    int fd() const override { return -1; }
    long read(char *buffer, std::size_t size) override
    {
        const std::size_t n = std::min(size, input_.size());
        if (n == 0)
            return 0;
        std::memcpy(buffer, input_.data(), n);
        input_.remove_prefix(n);
        return static_cast<long>(n);
    }
    long write(const char *, std::size_t size) override { return static_cast<long>(size); }

private:
    std::string_view input_;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    pvai::Conn conn(std::make_unique<Fed>(std::string_view(reinterpret_cast<const char *>(data), size)));
    (void)conn.fill();
    pvai::json message;
    bool tooLong = false;
    while (conn.next(message, tooLong)) {
        if (message.is_object() && message.contains("ref") && message["ref"].is_structured())
            message["ref"] = nullptr;
        (void)pvai::str(message, "type");
        (void)pvai::Conn::line(message); // what goes back (a ref) must be writable
    }
    (void)conn.takeBuffered();
    return 0;
}
