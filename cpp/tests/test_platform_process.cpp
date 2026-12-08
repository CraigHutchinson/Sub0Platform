// The one launcher (process.hpp): exit codes and signals, input from memory, capture with and without stderr, the tail kept when the output
// is long, timeouts, a missing program, the working directory, the environment, arguments as given, the PATH search, output files, group kill and no
// leaked descriptors. Children are tests/platform_child.cpp, the same program on every system.
#include "sub0platform/testing/check.hpp"
#include "sub0platform/proc.hpp"
#include "sub0platform/process.hpp"

#include <fcntl.h>
#if defined(_WIN32)
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include <atomic>
#include <csignal>
#include <fstream>
#include <sstream>
#include <thread>

using namespace sub0platform;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {
const std::string kChild = SUB0PLATFORM_CHILD;
constexpr int kKill = 9;   // SIGKILL; Windows has no such constant, but Child::kill reports the same signal there
#if defined(_WIN32)
constexpr int kCrash = 11;   // an access violation is reported as SIGSEGV
#else
constexpr int kCrash = kKill;
#endif
constexpr std::size_t kLarge = 4u << 20;   // far beyond any pipe's buffer
ProcessSpec child(std::vector<std::string> args)
{
    args.insert(args.begin(), kChild);
    return ProcessSpec{.argv = std::move(args)};
}
std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); std::stringstream ss; ss << in.rdbuf(); return ss.str(); }
/// Bytes of every value, so a lost, repeated or translated one shows.
std::string pattern(std::size_t size)
{
    std::string s(size, '\0');
    for (std::size_t i = 0; i < size; ++i) s[i] = static_cast<char>((i * 31 + i / 253) & 0xff);
    return s;
}
bool succeeded(const std::expected<Captured, PlatformError>& r) { return r && r->status.exited() && r->status.code == 0 && !r->timedOut; }
#if !defined(_WIN32)
volatile std::sig_atomic_t gBrokenPipes = 0;
void countBrokenPipe(int) { gBrokenPipes = gBrokenPipes + 1; }
#endif

/// Input from memory, fed while the output is drained.
void testInput(const fs::path& dir)
{
    {   // the bytes arrive unchanged; an empty string and the default (the null device) are both an empty input
        const std::string bytes("a\0b\r\nc\x1a" "d\n", 9);
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "cat"}, .stdinFrom = bytes});
        CHECK(succeeded(r) && r->output == bytes);
        auto empty = runCaptured(ProcessSpec{.argv = {kChild, "count"}, .stdinFrom = ""});
        CHECK(succeeded(empty) && empty->output == "0");
        auto none = runCaptured(child({"count"}));
        CHECK(succeeded(none) && none->output == "0");
    }
    {   // both directions far past a pipe's buffer at once
        const std::string bytes = pattern(kLarge);
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "cat"}, .stdinFrom = bytes}, {.timeout = 60s, .maxBytes = CaptureOptions::unlimited});
        CHECK(succeeded(r) && !r->truncated && r->output == bytes);
    }
    {   // stdout and stderr overflow while the input still waits: all three are served at once
        const std::string bytes = pattern(kLarge);
        const std::size_t flood = 1u << 20;
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "flood", std::to_string(flood)}, .stdinFrom = bytes, .stderrTo = Piped{}},
                             {.timeout = 60s, .maxBytes = CaptureOptions::unlimited});
        CHECK(succeeded(r) && r->output == std::string(flood, 'o') + bytes && r->errorOutput == std::string(flood, 'e'));
        // the same with stderr in with stdout, and each stream's own tail
        auto merged = runCaptured(ProcessSpec{.argv = {kChild, "flood", std::to_string(flood)}, .stdinFrom = bytes}, {.timeout = 60s, .maxBytes = CaptureOptions::unlimited});
        CHECK(succeeded(merged) && merged->output.size() == 2 * flood + kLarge && merged->errorOutput.empty());
        auto tails = runCaptured(ProcessSpec{.argv = {kChild, "flood", std::to_string(flood)}, .stderrTo = Piped{}}, {.timeout = 60s, .maxBytes = 100});
        CHECK(succeeded(tails) && tails->truncated && tails->errorTruncated && tails->output == std::string(100, 'o') && tails->errorOutput == std::string(100, 'e'));
    }
    {   // a child that never reads: no error, and no SIGPIPE reaches this program, which handles it as it likes
#if !defined(_WIN32)
        gBrokenPipes = 0;
        const auto before = std::signal(SIGPIPE, countBrokenPipe);
#endif
        const std::string bytes = pattern(kLarge);
        for (int i = 0; i < 20; ++i) {
            auto r = runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .stdinFrom = bytes}, {.timeout = 60s});
            CHECK(succeeded(r));
        }
        auto said = runCaptured(ProcessSpec{.argv = {kChild, "say", "started", "200"}, .stdinFrom = bytes}, {.timeout = 60s});
        CHECK(succeeded(said) && said->output == "started\n");
#if !defined(_WIN32)
        CHECK_EQ(static_cast<int>(gBrokenPipes), 0);
        sigset_t pending, blocked;
        sigpending(&pending);
        pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
        CHECK(sigismember(&pending, SIGPIPE) == 0 && sigismember(&blocked, SIGPIPE) == 0);
        std::signal(SIGPIPE, SIG_DFL);   // the default, which ends the process: a stray one would end this test
        CHECK(succeeded(runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .stdinFrom = bytes})));
        std::signal(SIGPIPE, before);
#endif
    }
    {   // the timeout still applies while input waits to be read
        const auto began = std::chrono::steady_clock::now();
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "sleep", "30000"}, .stdinFrom = pattern(kLarge)}, {.timeout = 300ms});
        CHECK(r.has_value() && r->timedOut && r->status.signal == kKill);
        CHECK(std::chrono::steady_clock::now() - began < 10s);
    }
    {   // a child that closes its output and then reads is still fed to the end
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "countlater", (dir / "count.txt").string()}, .stdinFrom = pattern(kLarge)}, {.timeout = 60s});
        CHECK(succeeded(r));
        CHECK_EQ(slurp(dir / "count.txt"), std::to_string(kLarge));
    }
    {   // what a child leaves holding its input does not hold up the run
        const auto began = std::chrono::steady_clock::now();
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "holdinput", kChild}, .stdinFrom = pattern(kLarge)}, {.timeout = 30s});
        CHECK(succeeded(r));
        CHECK(std::chrono::steady_clock::now() - began < 2500ms);
    }
    {   // runs on several threads at once do not hold each other's pipes open
        std::atomic<int> good{0};
        {
            std::vector<std::jthread> threads;
            for (int t = 0; t < 4; ++t)
                threads.emplace_back([&] {
                    const std::string bytes = pattern(1u << 18);
                    for (int i = 0; i < 8; ++i) {
                        auto r = runCaptured(ProcessSpec{.argv = {kChild, "cat"}, .stdinFrom = bytes}, {.timeout = 60s});
                        if (succeeded(r) && r->output == bytes) ++good;
                    }
                });
        }
        CHECK_EQ(good.load(), 32);
    }
}

/// A child held open in both directions: asked one thing at a time, over its life.
void testConversation()
{
    {   // a header line, then that many bytes; some answers far past a pipe's buffer; closing the input ends it
        auto c = spawn(ProcessSpec{.argv = {kChild, "serve"}, .stdinFrom = Piped{}, .stdoutTo = Piped{}});
        CHECK(c.has_value());
        if (!c) return;
        PipeWriter ask = c->takeStdin();
        Pipe answers = c->takeStdout();
        CHECK(ask.isOpen() && answers.isOpen() && !c->takeStdin().isOpen());
        std::string held;
        char buf[1 << 16];
        const auto receive = [&](std::size_t size) {   // until `held` has that much
            while (held.size() < size) {
                const auto n = answers.readSome(buf, sizeof buf);
                if (!n || !*n || **n == 0) return false;
                held.append(buf, **n);
            }
            return true;
        };
        for (int i = 0; i < 300; ++i) {
            const std::size_t size = i % 100 == 99 ? 1u << 20 : static_cast<std::size_t>(i * 7);
            CHECK(ask.write(std::to_string(size) + "\n", 30s).has_value());
            const std::string header = "blob " + std::to_string(size) + "\n";
            if (!receive(header.size() + size + 1)) { CHECK(!"the answer ended early"); break; }
            CHECK(held == header + std::string(size, 'b') + "\n");
            held.clear();
        }
        ask.close();
        CHECK(!ask.isOpen() && !ask.write("late").has_value());
        CHECK(!receive(1));   // its output ends too
        CHECK(c->wait(30s).value_or(ExitStatus{}).code == 0);
    }
    {   // writing on one thread while reading on another moves any amount both ways
        auto c = spawn(ProcessSpec{.argv = {kChild, "cat"}, .stdinFrom = Piped{}, .stdoutTo = Piped{}});
        CHECK(c.has_value());
        if (c) {
            const std::string bytes = pattern(kLarge);
            std::string got;
            bool wrote = false;
            {
                std::jthread writer([&, ask = c->takeStdin()]() mutable { wrote = ask.write(bytes, 60s).has_value(); });
                Pipe answers = c->takeStdout();
                char buf[1 << 16];
                for (;;) {
                    const auto n = answers.readSome(buf, sizeof buf);
                    if (!n || !*n || **n == 0) break;
                    got.append(buf, **n);
                }
            }
            CHECK(wrote && got == bytes);
            CHECK(c->wait(30s).value_or(ExitStatus{}).code == 0);
        }
    }
    {   // a child that has ended: writing to it is an error, never a SIGPIPE (whose default would end this test)
        auto c = spawn(ProcessSpec{.argv = {kChild, "exit", "0"}, .stdinFrom = Piped{}});
        CHECK(c.has_value());
        if (c) {
            PipeWriter ask = c->takeStdin();
            CHECK(c->wait(30s).has_value());
            const auto written = ask.write("anyone there?\n", 30s);
            CHECK(!written.has_value() && written.error().code != 0 && !ask.isOpen());
        }
    }
    {   // a child that does not read: the write gives up at its timeout
        auto c = spawn(ProcessSpec{.argv = {kChild, "sleep", "30000"}, .stdinFrom = Piped{}});
        CHECK(c.has_value());
        if (c) {
            PipeWriter ask = c->takeStdin();
            const auto began = std::chrono::steady_clock::now();
            CHECK(!ask.write(pattern(kLarge), 300ms).has_value() && !ask.isOpen());
            CHECK(std::chrono::steady_clock::now() - began < 10s);
            CHECK(c->kill() && c->wait(30s).has_value());
        }
    }
    {   // an input nobody takes ends with the Child that holds it; runCaptured has nobody to write one
        ProcessId id = 0;
        std::uint64_t stamp = 0;
        {
            auto c = spawn(ProcessSpec{.argv = {kChild, "count"}, .stdinFrom = Piped{}, .stdoutTo = NullDevice{}});
            CHECK(c.has_value());
            if (c) {
                id = c->id();
                stamp = processStart(id).value_or(0);
            }
        }
        bool ended = false;
        for (int i = 0; i < 500 && !ended; ++i) { ended = !isAlive(id, stamp); if (!ended) std::this_thread::sleep_for(20ms); }
        CHECK(ended);
        CHECK(!runCaptured(ProcessSpec{.argv = {kChild, "count"}, .stdinFrom = Piped{}}).has_value());
    }
}

/// Set and unset over the inherited environment, or a replacement of it.
void testEnvironment()
{
    setEnvironment("S0Q_KEPT", "kept");
    setEnvironment("S0Q_CHANGED", "before");
    setEnvironment("S0Q_REMOVED", "here");
    const ChildEnvironment changes{.set = {{"S0Q_CHANGED", "first"}, {"S0Q_ADDED", "d\xc3\xa9j\xc3\xa0 $x;%PATH%"}, {"S0Q_EMPTY", ""}, {"S0Q_CHANGED", "after"}},
                                   .unset = {"S0Q_REMOVED", "S0Q_NEVER_SET"}};
    const auto seen = [](const ChildEnvironment& environment, const std::string& name) {
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "envset", name}, .environment = environment});
        return succeeded(r) ? r->output : std::string("failed");
    };
    CHECK_EQ(seen(changes, "S0Q_KEPT"), std::string{"=kept"});
    CHECK_EQ(seen(changes, "S0Q_CHANGED"), std::string{"=after"});
    CHECK_EQ(seen(changes, "S0Q_REMOVED"), std::string{"unset"});
    CHECK_EQ(seen(changes, "S0Q_ADDED"), std::string{"=d\xc3\xa9j\xc3\xa0 $x;%PATH%"});
    CHECK_EQ(seen(changes, "S0Q_EMPTY"), std::string{"="});
    CHECK_EQ(getEnvironment("S0Q_CHANGED").value_or(""), std::string{"before"});   // the caller's is untouched
    CHECK_EQ(seen({.set = {{"S0Q_REMOVED", "again"}}, .unset = {"S0Q_REMOVED"}}, "S0Q_REMOVED"), std::string{"=again"});
#if defined(_WIN32)
    CHECK_EQ(seen({.unset = {"s0q_kept"}}, "S0Q_KEPT"), std::string{"unset"});   // names compare without regard to case
    CHECK_EQ(seen({.set = {{"s0q_kept", "lower"}}}, "S0Q_KEPT"), std::string{"=lower"});
#endif
    ChildEnvironment only{.inherit = false, .set = {{"S0Q_ADDED", "alone"}}};
#if defined(_WIN32)
    // The test child finds the compiler's runtime DLLs on PATH.
    only.set.emplace_back("PATH", getEnvironment("PATH").value_or(""));
    only.set.emplace_back("SystemRoot", getEnvironment("SystemRoot").value_or(""));
#endif
    CHECK_EQ(seen(only, "S0Q_ADDED"), std::string{"=alone"});
    CHECK_EQ(seen(only, "S0Q_KEPT"), std::string{"unset"});
    unsetEnvironment("S0Q_KEPT");
    unsetEnvironment("S0Q_CHANGED");
    unsetEnvironment("S0Q_REMOVED");
}

/// Arguments reach the child as given: no shell reads them, and Windows' command line is quoted so they come back.
void testArguments()
{
    const std::vector<std::string> given{"two words", "", "quo\"ted", "\"", "\\", "ends\\", "ends with space\\", "a\\\"b", "\\\\server\\share\\", "$HOME",
                                         "$(echo no)", "a;b", "%PATH%", "%", "^&|<>", "'single'", "*", "tab\there", "line\nbreak",
                                         "na\xc3\xafve \xe2\x80\x93 \xe6\x97\xa5\xe6\x9c\xac \xf0\x9f\x99\x82"};
    ProcessSpec spec = child({"args"});
    spec.argv.insert(spec.argv.end(), given.begin(), given.end());
    auto r = runCaptured(spec);
    std::string expected;
    for (const auto& a : given) expected += a + '\0';
    CHECK(succeeded(r));
    if (r) CHECK_EQ(r->output, expected);
    // what a process cannot be given is refused, not cut short
    CHECK(!runCaptured(child({"args", std::string("a\0b", 3)})).has_value());
    CHECK(!runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .environment = {.set = {{"A=B", "c"}}}}).has_value());
    CHECK(!runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .environment = {.set = {{"A", std::string("b\0c", 3)}}}}).has_value());
    CHECK(!spawn(ProcessSpec{.argv = {kChild, "exit", "0"}, .environment = {.unset = {""}}}).has_value());
}

/// A bare name is found on PATH and nowhere else.
void testPathSearch(const fs::path& dir)
{
    const fs::path bin = dir / "bin dir";
    fs::create_directories(bin);
#if defined(_WIN32)
    const fs::path copy = bin / "s0q-path-only.exe";
    const char separator = ';';
#else
    const fs::path copy = bin / "s0q-path-only";
    const char separator = ':';
#endif
    fs::copy_file(kChild, copy);
    const std::string path = getEnvironment("PATH").value_or("");
    const fs::path before = fs::current_path();
    fs::current_path(bin);
    CHECK(!runCaptured(ProcessSpec{.argv = {"s0q-path-only", "exit", "0"}}).has_value());   // the current directory is not on PATH
    fs::current_path(before);
    setEnvironment("PATH", bin.string() + separator + path);
    CHECK(succeeded(runCaptured(ProcessSpec{.argv = {"s0q-path-only", "exit", "0"}})));
#if defined(_WIN32)
    setEnvironment("PATH", "\"" + bin.string() + "\";" + path);   // a quoted entry
    CHECK(succeeded(runCaptured(ProcessSpec{.argv = {"s0q-path-only", "exit", "0"}})));
    CHECK(succeeded(runCaptured(ProcessSpec{.argv = {"s0q-path-only.exe", "exit", "0"}})));
    // the child's own PATH does not choose the program: the caller's does, as on POSIX
    CHECK(succeeded(runCaptured(ProcessSpec{.argv = {"s0q-path-only", "exit", "0"}, .environment = {.set = {{"PATH", path}}}})));
#endif
    setEnvironment("PATH", path);
}
}  // namespace

int main()
{
    {   // the exit code, and a crash as a signal (with the shell's 128 + n)
        auto r = runCaptured(child({"exit", "3"}));
        CHECK(r.has_value() && r->status.exited() && r->status.code == 3 && !r->timedOut);
        auto k = runCaptured(child({"crash"}));
        CHECK(k.has_value() && !k->status.exited() && k->status.signal == kCrash && k->status.shellCode() == 128 + kCrash);
    }
    {   // stdout and stderr together by default; stderr left out on request
        auto both = runCaptured(child({"outerr", "out", "err"}));
        CHECK(both.has_value() && both->output == "out\nerr\n");
        ProcessSpec spec = child({"outerr", "out", "err (expected on the test log: stderr is inherited here)"});
        spec.stderrTo = Inherit{};
        auto only = runCaptured(spec);
        CHECK(only.has_value() && only->output == "out\n" && only->errorOutput.empty());
        spec = child({"outerr", "out", "err"});
        spec.stderrTo = NullDevice{};
        auto quiet = runCaptured(spec);
        CHECK(quiet.has_value() && quiet->output == "out\n" && quiet->errorOutput.empty());
        spec.stderrTo = Piped{};
        auto apart = runCaptured(spec);
        CHECK(apart.has_value() && apart->output == "out\n" && apart->errorOutput == "err\n");
        spec.stderrTo = ToFile{.path = fs::absolute("test-process-err.txt")};
        auto filed = runCaptured(spec);
        CHECK(filed.has_value() && filed->output == "out\n");
        CHECK_EQ(slurp("test-process-err.txt"), std::string{"err\n"});
        fs::remove("test-process-err.txt");
    }
    {   // a long output keeps its END (where a compiler or a test runner reports the failure)
        auto r = runCaptured(child({"lines", "3000"}), {.maxBytes = 1000});
        CHECK(r.has_value() && r->truncated && r->output.size() == 1000 && r->output.ends_with("LAST\n") && r->status.code == 0);
    }
    {   // a timeout kills it, promptly
        const auto began = std::chrono::steady_clock::now();
        auto r = runCaptured(child({"say", "started", "30000"}), {.timeout = 300ms});
        CHECK(r.has_value() && r->timedOut && r->status.signal == kKill && r->output == "started\n");
        CHECK(std::chrono::steady_clock::now() - began < 10s);
    }
    {   // a program that does not exist: an error that names it, not a silent exit code
        auto r = runCaptured(ProcessSpec{.argv = {"s0q-no-such-program"}});
        CHECK(!r.has_value() && r.error().message.find("s0q-no-such-program") != std::string::npos && r.error().code != 0);
        CHECK(!spawn(ProcessSpec{}).has_value());
        auto badDir = runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .cwd = "/s0q/no/such/dir"});
        CHECK(!badDir.has_value() && badDir.error().message.find("/s0q/no/such/dir") != std::string::npos);
    }
    const fs::path dir = makeTempDir("platform");
    {   // the working directory
        auto r = runCaptured(ProcessSpec{.argv = {kChild, "pwd"}, .cwd = dir});
        std::error_code ec;
        CHECK(r.has_value() && fs::equivalent(fs::path(r->output), dir, ec));
    }
    {   // an output file: truncated, then appended; stdout and stderr both land there
        const ToFile log{.path = dir / "log.txt"}, more{.path = dir / "log.txt", .append = true};
        auto a = spawn(ProcessSpec{.argv = {kChild, "outerr", "one", "two"}, .stdoutTo = log, .stderrTo = WithStdout{}});
        CHECK(a.has_value() && a->wait().has_value());
        auto b = spawn(ProcessSpec{.argv = {kChild, "out", "three"}, .stdoutTo = more});
        CHECK(b.has_value() && b->wait().value_or(ExitStatus{}).code == 0);
        CHECK_EQ(slurp(dir / "log.txt"), std::string{"one\ntwo\nthree\n"});
        auto c = spawn(ProcessSpec{.argv = {kChild, "out", "fresh"}, .stdoutTo = log});
        CHECK(c.has_value() && c->wait().has_value());
        CHECK_EQ(slurp(dir / "log.txt"), std::string{"fresh\n"});
    }
    {   // stdout piped alone leaves stderr the caller's; merged, one pipe takes both
        const auto readAll = [](Pipe pipe) {
            std::string all;
            char buf[256];
            for (;;) {
                const auto n = pipe.readSome(buf, sizeof buf, 30s);
                if (!n || !*n || **n == 0) return all;
                all.append(buf, **n);
            }
        };
        auto alone = spawn(ProcessSpec{.argv = {kChild, "outerr", "to-out", "to-err (expected on the test log)"}, .stdoutTo = Piped{}});
        CHECK(alone.has_value());
        if (alone) {
            CHECK(!alone->takeStderr().isOpen());
            CHECK_EQ(readAll(alone->takeStdout()), std::string{"to-out\n"});
            CHECK(alone->wait(30s).has_value());
        }
        auto both = spawn(ProcessSpec{.argv = {kChild, "outerr", "to-out", "to-err"}, .stdoutTo = Piped{}, .stderrTo = WithStdout{}});
        CHECK(both.has_value());
        if (both) {
            CHECK_EQ(readAll(both->takeStdout()), std::string{"to-out\nto-err\n"});
            CHECK(both->wait(30s).has_value());
        }
        CHECK(!spawn(ProcessSpec{.argv = {kChild, "cat"}, .stdinFrom = "nobody feeds this"}).has_value());
    }
    testInput(dir);
#if !defined(_WIN32)
    std::signal(SIGPIPE, SIG_DFL);
#endif
    testConversation();
    testEnvironment();
    testArguments();
    testPathSearch(dir);
    {   // wait with a timeout returns nothing while it runs; kill ends it; a second wait gives the same status
        auto c = spawn(child({"sleep", "30000"}));
        CHECK(c.has_value());
        if (c) {
            CHECK(!c->wait(50ms).has_value());
            CHECK(c->kill());
            const auto s = c->wait(5s);
            CHECK(s.has_value() && s->signal == kKill);
            CHECK(c->wait().has_value() && c->wait()->signal == kKill);
            CHECK(!c->kill());   // already gone
        }
    }
    {   // a new session: terminate reaches the whole group (a job object on Windows), including a grandchild
        auto c = spawn(ProcessSpec{.argv = {kChild, "tree", "bg.pid", kChild}, .cwd = dir, .newSession = true});
        CHECK(c.has_value());
        if (c) {
            ProcessId bg = 0;
            for (int i = 0; i < 250 && bg == 0; ++i) { std::this_thread::sleep_for(20ms); std::ifstream(dir / "bg.pid") >> bg; }
            CHECK(bg > 1);
            const auto stamp = processStart(bg);
            CHECK(stamp.has_value());
            CHECK(c->terminate());
            CHECK(c->wait(5s).has_value());
            bool gone = !stamp;
            for (int i = 0; i < 100 && !gone; ++i) { gone = !isAlive(bg, *stamp); if (!gone) std::this_thread::sleep_for(20ms); }
            CHECK(gone);
            if (!gone) (void)terminateProcess(bg);
        }
    }
    {   // only the standard streams cross: a descriptor this program holds (inheritable) is not open in the child
        const fs::path held = dir / "held.txt";
#if defined(_WIN32)
        int fd = -1;
        (void)::_wsopen_s(&fd, held.c_str(), _O_WRONLY | _O_CREAT, _SH_DENYNO, _S_IREAD | _S_IWRITE);   // the C runtime's default: inheritable
        const std::string value = std::to_string(static_cast<long long>(::_get_osfhandle(fd)));
#else
        const int fd = ::open(held.c_str(), O_WRONLY | O_CREAT, 0600);   // not close-on-exec
        const std::string value = std::to_string(fd);
#endif
        CHECK(fd > 2);
        auto r = runCaptured(child({"held", value, held.string()}));
        CHECK(r.has_value() && r->output == "closed");
#if defined(_WIN32)
        ::_close(fd);
#else
        ::close(fd);
#endif
    }
    {   // a spec that sends stdout elsewhere cannot also be captured
        CHECK(!runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .stdoutTo = ToFile{.path = dir / "x.txt"}}).has_value());
        CHECK(!runCaptured(ProcessSpec{.argv = {kChild, "exit", "0"}, .stdoutTo = Inherit{}}).has_value());
    }
    ::removeTree(dir);   // check.hpp's, which retries; platform::removeTree is also in scope
    return finish();
}
