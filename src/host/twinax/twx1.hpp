// SPDX-License-Identifier: GPL-3.0-or-later
// TWX1, the Twinax line over a byte stream (docs/twinax-link.md): the
// records both ends exchange, without the sockets. The terminal's end is
// host/remote; the same codec serves the other end, a simulated controller
// or a gateway to a real cable, so that such a program needs nothing of the
// emulator but this file and machine/twinax_port.hpp.
//
//   greeting, both ways   "TWX1\n"
//   controller -> terminal  'M' count(2, big-endian) count x (address, data)
//   terminal -> controller  'R' count(2, big-endian) count x (address, data)
#pragma once

#include "machine/twinax_port.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace em34xx {
namespace twx1 {

constexpr char kGreeting[] = "TWX1\n";
constexpr size_t kGreetingLen = 5;
constexpr size_t kMaxFrames = 8192;   // an M carries 1..kMaxFrames; an R 0..kMaxFrames

// One record, `type` 'M' or 'R', appended to `out`.
void encode(char type, const TwinaxMessage& msg, std::vector<uint8_t>& out);

// Takes the bytes of one direction as they arrive and hands out whole
// records. The greeting comes first; anything else there, an unknown record
// type or a bad count is an error that ends the link.
class Reader {
public:
    // `type`: the record type this direction carries ('M' or 'R').
    explicit Reader(char type) : type_(type) {}
    void feed(const uint8_t* data, size_t len) { buf_.insert(buf_.end(), data, data + len); }
    // 1: a record in `out`; 0: not complete yet; -1: an error (`error` says
    // which; the reader stays failed).
    int next(TwinaxMessage& out, std::string& error);
    bool greeted() const { return greeted_; }
    void reset() {
        buf_.clear();
        greeted_ = failed_ = false;
    }

private:
    char type_;
    std::vector<uint8_t> buf_;
    bool greeted_ = false;
    bool failed_ = false;
};

} // namespace twx1
} // namespace em34xx
