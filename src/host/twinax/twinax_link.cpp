// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/twinax/twinax_link.hpp"

#include "util/log.hpp"
#include "util/strings.hpp"

namespace em34xx {

void ScriptTwinaxHost::from_station(const TwinaxMessage& msg) {
    std::lock_guard<std::mutex> lock(mutex_);
    LOG_INFO("twinax", "station -> host: %s", format_twinax_message(msg).c_str());
    received_.push_back(msg);
}

bool ScriptTwinaxHost::to_station(TwinaxMessage& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (outgoing_.empty()) return false;
    out = std::move(outgoing_.front());
    outgoing_.pop_front();
    ++sent_count_;
    return true;
}

void ScriptTwinaxHost::no_response() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++no_response_count_;
}

void ScriptTwinaxHost::queue(TwinaxMessage msg) {
    std::lock_guard<std::mutex> lock(mutex_);
    outgoing_.push_back(std::move(msg));
}

std::vector<TwinaxMessage> ScriptTwinaxHost::take_received() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TwinaxMessage> out;
    out.swap(received_);
    return out;
}

std::string ScriptTwinaxHost::describe() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return format("twinax: script host, %zu message(s) queued, %llu delivered, %zu response(s) unread, "
                  "%llu without response\n",
                  outgoing_.size(), (unsigned long long)sent_count_, received_.size(),
                  (unsigned long long)no_response_count_);
}

} // namespace em34xx
