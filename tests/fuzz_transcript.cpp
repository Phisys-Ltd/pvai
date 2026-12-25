// libFuzzer target for the reader of Claude Code's transcripts: files another
// program writes, read by the daemon.
#include "transcript.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace {

struct TempFile {
    char path[64] = "/tmp/pvai-fuzz-XXXXXX";
    TempFile()
    {
        const int fd = ::mkstemp(path);
        if (fd < 0)
            std::abort();
        ::close(fd);
    }
    ~TempFile() { ::unlink(path); }
    void write(const char *data, std::size_t size, const char *mode) const
    {
        std::FILE *file = std::fopen(path, mode);
        if (!file || std::fwrite(data, 1, size, file) != size)
            std::abort();
        std::fclose(file);
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    static const TempFile file;
    const char *text = reinterpret_cast<const char *>(data);
    // In two writes, as a file that grows: the cut may fall inside a line.
    const std::size_t half = size / 2;
    file.write(text, half, "wb");
    pvai::TranscriptTail tail;
    tail.follow(file.path);
    pvai::json entries = pvai::json::array();
    for (auto &entry : tail.poll())
        entries.push_back(std::move(entry));
    file.write(text + half, size - half, "ab");
    for (auto &entry : tail.poll())
        entries.push_back(std::move(entry));
    pvai::capHistoryResults(entries, 4096);
    (void)tail.turnRunningNow();
    (void)tail.turnRunningSeen();
    (void)pvai::turnRunning(file.path);
    (void)pvai::lastPromptSpoken(file.path);
    return 0;
}
