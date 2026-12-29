// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/twinax/twx1.hpp"

#include <cstring>

namespace em34xx {
namespace twx1 {

void encode(char type, const TwinaxMessage& msg, std::vector<uint8_t>& out) {
    out.push_back(uint8_t(type));
    out.push_back(uint8_t(msg.size() >> 8));
    out.push_back(uint8_t(msg.size()));
    for (const TwinaxFrame& f : msg) {
        out.push_back(f.address);
        out.push_back(f.data);
    }
}

int Reader::next(TwinaxMessage& out, std::string& error) {
    if (failed_) return -1;
    auto fail = [&](const char* why) {
        failed_ = true;
        error = why;
        return -1;
    };
    size_t at = 0;
    if (!greeted_) {
        if (buf_.size() < kGreetingLen) return 0;
        if (std::memcmp(buf_.data(), kGreeting, kGreetingLen) != 0) return fail("the peer does not speak TWX1");
        greeted_ = true;
        at = kGreetingLen;
    }
    int result = 0;
    if (buf_.size() - at >= 3) {
        if (buf_[at] != uint8_t(type_)) return fail("unexpected record type");
        const size_t count = size_t(buf_[at + 1]) << 8 | buf_[at + 2];
        if ((type_ == 'M' && count == 0) || count > kMaxFrames) return fail("bad frame count");
        if (buf_.size() - at >= 3 + 2 * count) {
            out.clear();
            for (size_t i = 0; i < count; ++i)
                out.push_back(TwinaxFrame{buf_[at + 3 + 2 * i + 1], uint8_t(buf_[at + 3 + 2 * i] & 7)});
            at += 3 + 2 * count;
            result = 1;
        }
    }
    buf_.erase(buf_.begin(), buf_.begin() + std::ptrdiff_t(at));
    return result;
}

} // namespace twx1
} // namespace em34xx
