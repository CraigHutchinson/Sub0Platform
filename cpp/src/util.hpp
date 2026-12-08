#pragma once
/// @file util.hpp
/// Private to the platform library's backends, on every system: a deadline from an optional timeout, the one place that turns
/// "wait up to this long" into the milliseconds a system wait takes; and the one-call file replace that atomic writes end with.

#include "sub0platform/process.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

namespace sub0platform::detail {

/// Rename `from` over `to`, replacing an existing file, in one system call: rename(2), or MoveFileExW with MOVEFILE_REPLACE_EXISTING.
/// std::filesystem::rename does the same on POSIX, but libstdc++ on Windows looks up both paths' status first (two more opens per call).
/// Implemented in platform_file_posix.cpp and platform_file_win32.cpp.
[[nodiscard]] std::error_code replaceFile(const std::filesystem::path& from, const std::filesystem::path& to);

using Clock = std::chrono::steady_clock;

/// A point in time to wait until, or none (wait as long as it takes).
class Deadline
{
public:
    explicit Deadline(std::optional<std::chrono::milliseconds> timeout) : at_(timeout ? std::optional{Clock::now() + *timeout} : std::nullopt) {}

    [[nodiscard]] bool none() const { return !at_; }
    [[nodiscard]] bool passed() const { return at_ && Clock::now() >= *at_; }
    /// The time left in whole milliseconds, at least 0 and at most `cap`; `forever` when there is no deadline.
    [[nodiscard]] long long msLeft(long long forever = -1, long long cap = 1 << 30) const
    {
        if (!at_) return forever;
        return std::clamp<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(*at_ - Clock::now()).count(), 0, cap);
    }
    /// The time left as a duration (zero once it passed); nullopt when there is no deadline.
    [[nodiscard]] std::optional<std::chrono::milliseconds> left() const
    {
        if (!at_) return std::nullopt;
        return std::chrono::milliseconds(msLeft());
    }

private:
    std::optional<Clock::time_point> at_;
};

/// Why a spec cannot be started as it is (a missing program, a NUL byte, a bad variable name), or nullopt. Implemented in process.cpp.
[[nodiscard]] std::optional<std::string> specFault(const ProcessSpec& spec);

/// Ends the child and waits for it when an exception leaves the run that started it (no memory for its output), so none is left behind.
class EndOnThrow
{
public:
    explicit EndOnThrow(Child& child) : child_(child) {}
    EndOnThrow(const EndOnThrow&) = delete;
    EndOnThrow& operator=(const EndOnThrow&) = delete;
    ~EndOnThrow()
    {
        if (std::uncaught_exceptions() <= before_) return;
        child_.kill();
        (void)child_.wait();
    }

private:
    Child& child_;
    int before_ = std::uncaught_exceptions();
};

/// Keeps the last `max` bytes of a stream in `text`, noting in `truncated` that the start was dropped.
struct OutputTail
{
    std::string& text;
    bool& truncated;
    std::size_t max;

    void append(const char* data, std::size_t size)
    {
        text.append(data, size);
        if (text.size() / 2 > max) trim();   // in large steps, not on every read
    }
    void trim()
    {
        if (text.size() <= max) return;
        text.erase(0, text.size() - max);
        truncated = true;
    }
};

}  // namespace sub0platform::detail
