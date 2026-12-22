// proc.hpp, the part every operating system shares: the pure parsers of /proc text (tested on fixed input everywhere).
#include <charconv>
#include <algorithm>
#include "sub0platform/proc.hpp"

#include <sstream>

namespace sub0platform {

std::optional<ProcStat> parseProcStat(std::string_view text)
{
    const auto close = text.rfind(')');
    if (close == std::string_view::npos || close + 2 >= text.size()) return std::nullopt;
    std::istringstream rest{std::string(text.substr(close + 2))};
    // after comm: state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime cutime cstime priority nice threads itrealvalue starttime
    ProcStat st;
    std::string skip;
    if (!(rest >> st.state >> st.parent)) return std::nullopt;
    for (int i = 0; i < 17; ++i)
        if (!(rest >> skip)) return std::nullopt;
    if (!(rest >> st.start)) return std::nullopt;
    return st;
}

std::vector<std::string> parseCmdline(std::string_view text)
{
    std::vector<std::string> args;
    std::size_t at = 0;
    while (at < text.size()) {
        const auto nul = text.find('\0', at);
        const auto end = nul == std::string_view::npos ? text.size() : nul;
        args.emplace_back(text.substr(at, end - at));
        at = end + 1;
    }
    return args;
}

std::optional<ProcessFacts> parseProcessFacts(std::string_view status, std::string_view stat)
{
    ProcessFacts facts;
    bool hasId = false, hasThreads = false;
    for (std::size_t from = 0; from < status.size();) {
        const std::size_t end = std::min(status.find('\n', from), status.size());
        const std::string_view line = status.substr(from, end - from);
        from = end + 1;
        const auto number = [&](std::string_view key) {
            std::size_t at = key.size();
            while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) ++at;
            std::uint64_t value = 0;
            std::from_chars(line.data() + at, line.data() + line.size(), value);
            return value;
        };
        if (line.starts_with("Name:")) {
            std::size_t at = 5;
            while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) ++at;
            facts.name = std::string{line.substr(at)};
        } else if (line.starts_with("Pid:")) { facts.id = static_cast<ProcessId>(number("Pid:")); hasId = true; }
        else if (line.starts_with("PPid:")) facts.parent = static_cast<ProcessId>(number("PPid:"));
        else if (line.starts_with("Uid:")) facts.user = number("Uid:");
        else if (line.starts_with("Threads:")) { facts.threads = number("Threads:"); hasThreads = true; }
        else if (line.starts_with("VmRSS:")) facts.residentMiB = number("VmRSS:") / 1024;
    }
    // stat: "pid (name) state ppid pgrp session ..."; the name may hold spaces and parentheses, so fields are read after the last ')'
    const std::size_t close = stat.rfind(')');
    if (!hasId || !hasThreads || close == std::string_view::npos) return std::nullopt;
    std::size_t at = close + 1;
    std::string_view field;
    for (int n = 0; n < 4; ++n) {   // state, ppid, pgrp, session
        while (at < stat.size() && stat[at] == ' ') ++at;
        const std::size_t end = std::min(stat.find(' ', at), stat.size());
        field = stat.substr(at, end - at);
        at = end;
    }
    std::uint64_t session = 0;
    if (std::from_chars(field.data(), field.data() + field.size(), session).ec != std::errc{}) return std::nullopt;
    facts.session = static_cast<ProcessId>(session);
    return facts;
}

}  // namespace sub0platform
