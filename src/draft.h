// Draft: what the owner has typed into Claude's prompt, from the keys alone.
#pragma once

#include <algorithm>
#include <chrono>
#include <string>

namespace pvai {

// A rough idea of whether the owner has unsent text in Claude's prompt, from
// their keys alone: characters add, Backspace takes one away, Return, Ctrl+C
// and Ctrl+U empty it. Keys that fill the prompt with text we cannot count
// (history, Tab completion, a paste) leave it non-empty until it is emptied.
// Wrong towards "non-empty" only delays a prompt; the app shows why.
class Draft {
public:
    using Clock = std::chrono::steady_clock;

    // An Esc at the end of a read stays pending: the rest of a key sequence
    // may come in the next read. It is a key of its own when nothing follows
    // within kEscWait (decided at the next read: either way it adds nothing).
    void feed(const char *data, std::size_t n, Clock::time_point now = Clock::now())
    {
        if (sequence_ == "\x1b" && now - escAt_ >= kEscWait)
            sequence_.clear();
        for (std::size_t i = 0; i < n; ++i)
            feed(static_cast<unsigned char>(data[i]));
        if (sequence_ == "\x1b")
            escAt_ = now;
    }
    bool dirty() const { return count_ > 0; }

private:
    static constexpr std::chrono::milliseconds kEscWait{50};
    static constexpr int kUnknown = 1 << 20;

    void feed(unsigned char c)
    {
        if (!sequence_.empty()) {
            sequence_ += static_cast<char>(c);
            sequenceStep();
            return;
        }
        if (inPaste_) {
            if (c == 0x1b)
                sequence_ = "\x1b";
            else
                count_ = kUnknown;
            return;
        }
        switch (c) {
        case 0x1b: sequence_ = "\x1b"; return;
        case '\r': case '\n': case 0x03: case 0x15: count_ = 0; return;
        case 0x7f: case 0x08: count_ = std::max(0, count_ - 1); return;
        case '\t': count_ = kUnknown; return;
        default:
            if (c >= 0x20 && (c & 0xC0) != 0x80)
                ++count_;
        }
    }

    void sequenceStep()
    {
        const std::string &q = sequence_;
        if (q.size() == 2 && q[1] == '\r') { // Meta+Return: a newline in the prompt
            ++count_;
        } else if (q.size() == 2 && q[1] != '[' && q[1] != 'O') {
            // Esc then a key: the key counts on its own
            const unsigned char key = static_cast<unsigned char>(q[1]);
            sequence_.clear();
            feed(key);
            return;
        } else if (q.size() < 3 || static_cast<unsigned char>(q.back()) < 0x40 || static_cast<unsigned char>(q.back()) > 0x7e) {
            if (q.size() < 16)
                return; // not finished
        } else if (q == "\x1b[200~") {
            inPaste_ = true;
        } else if (q == "\x1b[201~") {
            inPaste_ = false;
        } else if (!inPaste_ && (q == "\x1b[A" || q == "\x1b[B" || q == "\x1bOA" || q == "\x1bOB")) {
            count_ = kUnknown; // history
        }
        sequence_.clear();
    }

    int count_ = 0;
    bool inPaste_ = false;
    std::string sequence_;
    Clock::time_point escAt_{};
};

} // namespace pvai
