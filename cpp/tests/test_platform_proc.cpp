// Process identity and the tree (proc.hpp): the pure parsers on fixed text, then the live calls against this
// process and short-lived children (tests/platform_child.cpp) started through platform_process.
#include "sub0platform/testing/check.hpp"
#include "sub0platform/proc.hpp"
#include "sub0platform/process.hpp"

#include <algorithm>
#include <fstream>
#include <thread>

using namespace sub0platform;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

int main()
{
    {   // /proc/PID/stat: the command name may hold spaces and ')' -- fields are read after the LAST ')'
        const std::string text = "4242 (odd ) name) S 17 4242 4242 0 -1 4194560 100 0 0 0 1 2 0 0 20 0 1 0 987654 1000 200 18446744073709551615";
        const auto st = parseProcStat(text);
        CHECK(st.has_value());
        if (st) { CHECK_EQ(st->state, 'S'); CHECK_EQ(st->parent, ProcessId{17}); CHECK_EQ(st->start, std::uint64_t{987654}); }
        CHECK(!parseProcStat("").has_value());
        CHECK(!parseProcStat("12 (name) S 1 2 3").has_value());   // cut short before starttime
        CHECK(!parseProcStat("12 no-parenthesis S 1").has_value());
    }
    {   // /proc/PID/cmdline: NUL-separated, a trailing NUL ends the last argument
        using namespace std::string_literals;
        CHECK((parseCmdline("prog\0serve\0--port\0""8080\0"s) == std::vector<std::string>{"prog", "serve", "--port", "8080"}));
        CHECK((parseCmdline("a\0\0b"s) == std::vector<std::string>{"a", "", "b"}));   // an empty argument in the middle is kept
        CHECK(parseCmdline("").empty());
    }
    {   // this process: its program, id, start stamp and command line
        const fs::path self = selfExecutable();
        CHECK(!self.empty() && fs::exists(self) && self.filename().string().find("test_platform_proc") != std::string::npos);
        const ProcessId me = currentProcess();
        CHECK(me > 0);
        const auto start = processStart(me);
        CHECK(start.has_value());
        if (start) { CHECK(isAlive(me, *start)); CHECK(!isAlive(me, *start + 1)); }   // a different stamp is a different process
        const auto args = commandLine(me);
        CHECK(args.has_value() && !args->empty() && args->front().find("test_platform_proc") != std::string::npos);
        CHECK(!processStart(0x7ffffff0).has_value());
        CHECK(!commandLine(0x7ffffff0).has_value());
    }
    {   // descendants: a child and its grandchild; once reaped, the child is gone and its stamp no longer answers
        const auto dir = makeTempDir("platform-proc");
        const std::string child = SUB0PLATFORM_CHILD;
        auto c = spawn(ProcessSpec{.argv = {child, "tree", "gc.pid", child}, .cwd = dir});
        CHECK(c.has_value());
        if (c) {
            ProcessId grandchild = 0;
            for (int i = 0; i < 250 && grandchild == 0; ++i) { std::this_thread::sleep_for(20ms); std::ifstream(dir / "gc.pid") >> grandchild; }
            const auto tree = descendants(currentProcess());
            CHECK(std::ranges::find(tree, c->id()) != tree.end());
            CHECK(grandchild > 0 && std::ranges::find(tree, grandchild) != tree.end());
            const auto stamp = processStart(c->id());
            CHECK(stamp.has_value());
            CHECK(terminateProcess(grandchild));
            CHECK(c->wait(5000ms).has_value());   // the child's wait returns once the grandchild is gone, then the child exits
            if (stamp) CHECK(!isAlive(c->id(), *stamp));
            CHECK(!terminateProcess(0));
        }
        ::removeTree(dir);   // check.hpp's, which retries; platform::removeTree is also in scope
    }
    {   // the environment is inherited by children started afterwards
        setEnvironment("SUB0PLATFORM_PROC_TEST", "yes");
        auto r = runCaptured(ProcessSpec{.argv = {SUB0PLATFORM_CHILD, "env", "SUB0PLATFORM_PROC_TEST"}});
        CHECK(r.has_value() && r->output == "yes");
        unsetEnvironment("SUB0PLATFORM_PROC_TEST");
        CHECK(!getEnvironment("SUB0PLATFORM_PROC_TEST").has_value());
    }
    {   // getEnvironment reads what setEnvironment and unsetEnvironment leave: a value, an empty value (present, not absent), and nothing once unset
        const std::string name = "SUB0PLATFORM_PROC_GET";
        unsetEnvironment(name);
        CHECK(!getEnvironment(name).has_value());
        setEnvironment(name, "value");
        CHECK(getEnvironment(name) == std::optional<std::string>{"value"});
        setEnvironment(name, "");
        CHECK(getEnvironment(name) == std::optional<std::string>{""});
        const std::string longValue(1000, 'v');   // longer than the first buffer the Windows read tries
        setEnvironment(name, longValue);
        CHECK(getEnvironment(name) == std::optional<std::string>{longValue});
        unsetEnvironment(name);
        CHECK(!getEnvironment(name).has_value());
    }
    {   // the process facts are read from the text of /proc/PID/status and stat; a name with spaces and parentheses does not shift the session
        const auto facts = parseProcessFacts("Name:\ta b) c\nPid:\t42\nPPid:\t7\nUid:\t1000\t1000\nVmRSS:\t  2048 kB\nThreads:\t3\n", "42 (a b) c) S 7 42 40 0 -1");
        CHECK(facts && facts->id == 42 && facts->parent == 7 && facts->user == 1000 && facts->threads == 3 && facts->residentMiB == 2 && facts->session == 40 && facts->name == "a b) c");
        CHECK(!parseProcessFacts("Name:\tx\n", "1 (x) S 0 1 1"));
        CHECK(!parseProcessFacts("Pid:\t1\nThreads:\t1\n", "no parenthesis"));
    }
#ifdef __linux__
    {   // the two kinds of context switch are counted apart: each sleep of this (the main) thread is a wait it chose
        constexpr std::uint64_t kSleeps = 20;
        const auto before = processUsage(currentProcess());
        for (std::uint64_t i = 0; i < kSleeps; ++i) std::this_thread::sleep_for(1ms);
        const auto after = processUsage(currentProcess());
        CHECK(before && after && before->voluntarySwitches && after->voluntarySwitches && before->involuntarySwitches && after->involuntarySwitches);
        if (before && after && before->voluntarySwitches && after->voluntarySwitches) CHECK_GE(*after->voluntarySwitches - *before->voluntarySwitches, kSleeps);
    }
    {   // the table holds this process, with threads and a user
        bool self = false;
        for (const ProcessFacts& p : processTable()) self = self || (p.id == currentProcess() && p.threads >= 1 && p.user == currentUser());
        CHECK(self);
    }
#endif
    return finish();
}
