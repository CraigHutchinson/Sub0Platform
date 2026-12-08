// What both backends of process.hpp share: which specs can be started at all.
#include "sub0platform/process.hpp"

#include "util.hpp"

namespace sub0platform::detail {

std::optional<std::string> specFault(const ProcessSpec& spec)
{
    const auto holdsNul = [](const auto& s) { return s.find(typename std::decay_t<decltype(s)>::value_type{}) != s.npos; };
    const auto badName = [&](const std::string& name) { return name.empty() || holdsNul(name) || name.find('=') != std::string::npos; };
    const auto badFile = [&](const auto& stream) {
        const auto* file = std::get_if<ToFile>(&stream);
        return file && holdsNul(file->path.native());
    };
    if (spec.argv.empty() || spec.argv.front().empty()) return "no program was named";
    for (const auto& a : spec.argv)
        if (holdsNul(a)) return "an argument holds a NUL byte";
    for (const auto& [name, value] : spec.environment.set)
        if (badName(name) || holdsNul(value)) return "an environment variable has a bad name or holds a NUL byte";
    for (const auto& name : spec.environment.unset)
        if (badName(name)) return "an environment variable has a bad name";
    if (!spec.eventPipeVariable.empty() && badName(spec.eventPipeVariable)) return "the event pipe's variable has a bad name";
    if (holdsNul(spec.cwd.native()) || badFile(spec.stdoutTo) || badFile(spec.stderrTo)) return "a path holds a NUL byte";
    return std::nullopt;
}

}  // namespace sub0platform::detail
