#pragma once
#include "kernel/yosys.h"
#include <algorithm>
#include <ostream>

namespace sigflow::rtl {
// The caller must hold YosysMutex while this guard exists.
class LogScope {
    std::ostream* stream_;
    bool throw_;
    bool stderr_;
public:
    explicit LogScope(std::ostream& stream)
        : stream_(&stream), throw_(Yosys::log_cmd_error_throw), stderr_(Yosys::log_error_stderr) {
        Yosys::log_streams.push_back(stream_);
        Yosys::log_cmd_error_throw = true;
        Yosys::log_error_stderr = false;
    }
    ~LogScope() {
        auto& streams = Yosys::log_streams;
        auto it = std::find(streams.begin(), streams.end(), stream_);
        if (it != streams.end()) streams.erase(it);
        Yosys::log_cmd_error_throw = throw_;
        Yosys::log_error_stderr = stderr_;
    }
    LogScope(const LogScope&) = delete;
    LogScope& operator=(const LogScope&) = delete;
};
}
