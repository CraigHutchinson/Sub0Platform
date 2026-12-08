// The POSIX implementation of process.hpp: posix_spawnp for every child (glibc reports a failed exec as the spawn's own error), a pipe
// and poll for capture, waitpid for the end. The Win32 sibling is process_win32.cpp (CreateProcessW and a Job object per group).
#include "sub0platform/process.hpp"
#include "sub0platform/file.hpp"

#include "posix_util.hpp"
#include "util.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <ctime>
#include <thread>

extern char** environ;

namespace sub0platform {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

PlatformError errorOf(std::string operation, int code) { return posix::sysError(std::move(operation), code); }
ExitStatus statusOf(int raw) { return posix::exitStatusOf(raw); }

/// Owns the posix_spawn attribute objects for one start.
struct SpawnSetup
{
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attr{};
    SpawnSetup() { posix_spawn_file_actions_init(&actions); posix_spawnattr_init(&attr); }
    ~SpawnSetup() { posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attr); }
    SpawnSetup(const SpawnSetup&) = delete;
    SpawnSetup& operator=(const SpawnSetup&) = delete;
};

/// One pipe, both ends close-on-exec and lifted to 10 or above, so a dup2 onto 0 to 3 never meets itself (a dup2 onto the same number would
/// keep close-on-exec) and no earlier action overwrites a later one's source. Closes what it holds.
struct ChildPipe
{
    int read = -1, write = -1;
    ChildPipe() = default;
    ChildPipe(const ChildPipe&) = delete;
    ChildPipe& operator=(const ChildPipe&) = delete;
    ~ChildPipe() { closeWrite(); closeRead(); }
    bool open()
    {
        int fds[2];
        if (::pipe2(fds, O_CLOEXEC) != 0) return false;
        read = ::fcntl(fds[0], F_DUPFD_CLOEXEC, 10);
        write = ::fcntl(fds[1], F_DUPFD_CLOEXEC, 10);
        const int error = errno;
        ::close(fds[0]);
        ::close(fds[1]);
        errno = error;
        return read >= 0 && write >= 0;
    }
    void closeRead() { if (read >= 0) ::close(read); read = -1; }
    void closeWrite() { if (write >= 0) ::close(write); write = -1; }
    int takeWrite() { const int w = write; write = -1; return w; }
    Pipe takeRead() { const int r = read; read = -1; return r >= 0 ? Pipe{r} : Pipe{}; }
};

/// The pipes of one start: the parent keeps the write end of `in` and the read ends of the others.
struct Pipes
{
    ChildPipe in, out, err, events;
};

/// "NAME=value" entries: the caller's (or none), less what is unset, with what is set.
std::vector<std::string> environmentOf(const ChildEnvironment& wanted)
{
    std::vector<std::string> entries;
    if (wanted.inherit)
        for (char** e = environ; e && *e; ++e) entries.emplace_back(*e);
    const auto drop = [&](const std::string& name) {
        std::erase_if(entries, [&](const std::string& e) { return e.size() > name.size() && e[name.size()] == '=' && e.starts_with(name); });
    };
    for (const auto& name : wanted.unset) drop(name);
    for (const auto& [name, value] : wanted.set) {
        drop(name);
        entries.push_back(name + "=" + value);
    }
    return entries;
}

/// Starts `spec` with stdout and stderr as `out` and `err` say. A string or Piped stdinFrom gets `pipes.in`, which the caller writes.
std::expected<Child, PlatformError> start(const ProcessSpec& spec, const OutputStream& out, const ErrorStream& err, Pipes& pipes)
{
    if (const auto fault = detail::specFault(spec)) return std::unexpected(PlatformError{"start a process", EINVAL, "cannot start a process: " + *fault});
    const std::string& program = spec.argv.front();
    const std::string what = "start '" + program + "'" + (spec.cwd.empty() ? std::string{} : " in " + spec.cwd.string());
    const bool pipedInput = std::holds_alternative<std::string>(spec.stdinFrom) || std::holds_alternative<Piped>(spec.stdinFrom);
    if ((pipedInput && !pipes.in.open()) || (std::holds_alternative<Piped>(out) && !pipes.out.open()) || (std::holds_alternative<Piped>(err) && !pipes.err.open()))
        return std::unexpected(errorOf("create the pipes for " + what, errno));
    if (!spec.eventPipeVariable.empty() && !pipes.events.open()) return std::unexpected(errorOf("create the event pipe for " + what, errno));
    SpawnSetup s;
    if (!spec.cwd.empty() && posix_spawn_file_actions_addchdir_np(&s.actions, spec.cwd.c_str()) != 0) return std::unexpected(errorOf(what, errno));
    const auto toFile = [&](int fd, const ToFile& file) {
        const int flags = O_WRONLY | O_CREAT | (file.append ? O_APPEND : O_TRUNC);
        posix_spawn_file_actions_addopen(&s.actions, fd, file.path.c_str(), flags, static_cast<mode_t>(file.perms));
    };
    if (std::holds_alternative<NullDevice>(spec.stdinFrom)) posix_spawn_file_actions_addopen(&s.actions, 0, "/dev/null", O_RDONLY, 0);
    else if (pipedInput) posix_spawn_file_actions_adddup2(&s.actions, pipes.in.read, 0);
    if (std::holds_alternative<NullDevice>(out)) posix_spawn_file_actions_addopen(&s.actions, 1, "/dev/null", O_WRONLY, 0);
    else if (std::holds_alternative<Piped>(out)) posix_spawn_file_actions_adddup2(&s.actions, pipes.out.write, 1);
    else if (const auto* file = std::get_if<ToFile>(&out)) toFile(1, *file);
    // stderr after stdout, so WithStdout copies what stdout has become.
    if (std::holds_alternative<NullDevice>(err)) posix_spawn_file_actions_addopen(&s.actions, 2, "/dev/null", O_WRONLY, 0);
    else if (std::holds_alternative<Piped>(err)) posix_spawn_file_actions_adddup2(&s.actions, pipes.err.write, 2);
    else if (const auto* file = std::get_if<ToFile>(&err)) toFile(2, *file);
    else if (std::holds_alternative<WithStdout>(err)) posix_spawn_file_actions_adddup2(&s.actions, 1, 2);
    // Only the standard streams cross (and the event pipe, as descriptor 3): no pipe, socket or lock of ours leaks into a child.
    if (pipes.events.write >= 0) posix_spawn_file_actions_adddup2(&s.actions, pipes.events.write, 3);
    posix_spawn_file_actions_addclosefrom_np(&s.actions, pipes.events.write >= 0 ? 4 : 3);

    // A clean start: no blocked signals (a caller may block some for its own loop) and default SIGPIPE (an ignored one survives exec).
    sigset_t none, defaults;
    sigemptyset(&none);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_setsigmask(&s.attr, &none);
    posix_spawnattr_setsigdefault(&s.attr, &defaults);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
    if (spec.newSession) flags |= POSIX_SPAWN_SETSID;
    posix_spawnattr_setflags(&s.attr, flags);

    std::vector<char*> argv;
    argv.reserve(spec.argv.size() + 1);
    for (const auto& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ChildEnvironment wanted = spec.environment;
    if (!spec.eventPipeVariable.empty()) wanted.set.emplace_back(spec.eventPipeVariable, "3");
    std::vector<std::string> envStrings = environmentOf(wanted);
    std::vector<char*> envp;
    envp.reserve(envStrings.size() + 1);
    for (auto& e : envStrings) envp.push_back(e.data());
    envp.push_back(nullptr);
    pid_t pid = 0;
    if (const int rc = posix_spawnp(&pid, program.c_str(), &s.actions, &s.attr, argv.data(), envp.data()); rc != 0) return std::unexpected(errorOf(what, rc));
    // Raising oom_score_adj needs no privilege. Set from here, just after the start: posix_spawn runs no code of ours in the child.
    if (spec.memoryVictimScore > 0)
        if (const int fd = ::open(("/proc/" + std::to_string(pid) + "/oom_score_adj").c_str(), O_WRONLY | O_CLOEXEC); fd >= 0) {
            const std::string v = std::to_string(std::min(spec.memoryVictimScore, 1000));
            (void)!::write(fd, v.data(), v.size());
            ::close(fd);
        }
    pipes.in.closeRead();   // the child holds its own copies: each pipe ends when every writer, or reader, is gone
    pipes.out.closeWrite();
    pipes.err.closeWrite();
    pipes.events.closeWrite();
    return Child{pid, spec.newSession};
}

/// write(2) to a pipe whose reader may be gone, without the SIGPIPE that would end this process: the signal is held back in this thread and the one
/// this write raised is taken off again, so the process's own handling of SIGPIPE is untouched.
ssize_t writeQuietly(int fd, const char* data, std::size_t size)
{
    sigset_t pipeSignal, before, pending;
    sigemptyset(&pipeSignal);
    sigaddset(&pipeSignal, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipeSignal, &before);
    sigpending(&pending);
    const bool alreadyPending = sigismember(&pending, SIGPIPE) == 1;
    const ssize_t written = ::write(fd, data, size);
    const int error = errno;
    // A short write raises it too, when the reader goes part of the way through.
    if (!alreadyPending && (written < 0 ? error == EPIPE : static_cast<std::size_t>(written) < size)) {
        const timespec now{};
        while (sigtimedwait(&pipeSignal, nullptr, &now) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &before, nullptr);
    errno = error;
    return written;
}

}  // namespace

PipeWriter& PipeWriter::operator=(PipeWriter&& o) noexcept
{
    if (this != &o) {
        close();
        native_ = o.native_;
        event_ = o.event_;
        o.native_ = o.event_ = -1;
    }
    return *this;
}

void PipeWriter::close()
{
    if (native_ != -1) ::close(static_cast<int>(native_));
    native_ = -1;
}

std::expected<void, PlatformError> PipeWriter::write(std::string_view data, std::optional<std::chrono::milliseconds> timeout)
{
    if (native_ == -1) return std::unexpected(PlatformError{"write to a child's input", EBADF, "cannot write to a child's input: the pipe is not open"});
    const int fd = static_cast<int>(native_);
    const detail::Deadline deadline{timeout};
    const auto fail = [&](int code) {
        close();
        return std::unexpected(errorOf("write to a child's input", code));
    };
    while (!data.empty()) {
        const ssize_t n = writeQuietly(fd, data.data(), data.size());
        if (n >= 0) { data.remove_prefix(static_cast<std::size_t>(n)); continue; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN) return fail(errno);
        pollfd p{fd, POLLOUT, 0};
        const int ready = ::poll(&p, 1, static_cast<int>(deadline.msLeft()));
        if (ready < 0 && errno != EINTR) return fail(errno);
        if (ready == 0) return fail(ETIMEDOUT);
    }
    return {};
}

Pipe& Pipe::operator=(Pipe&& o) noexcept
{
    if (this != &o) {
        if (native_ != -1) ::close(static_cast<int>(native_));
        native_ = o.native_;
        o.native_ = -1;
    }
    return *this;
}

Pipe::~Pipe()
{
    if (native_ != -1) ::close(static_cast<int>(native_));
}

std::expected<std::optional<std::size_t>, PlatformError> Pipe::readSome(char* buffer, std::size_t size, std::optional<std::chrono::milliseconds> timeout)
{
    if (native_ == -1) return std::unexpected(PlatformError{"read", EBADF, "cannot read: the pipe is not open"});
    const int fd = static_cast<int>(native_);
    const detail::Deadline deadline{timeout};
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        const int ready = ::poll(&p, 1, static_cast<int>(deadline.msLeft()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return std::unexpected(errorOf("wait on a pipe", errno));
        if (ready == 0) return std::optional<std::size_t>{};
        const ssize_t n = ::read(fd, buffer, size);
        if (n >= 0) return std::optional<std::size_t>{static_cast<std::size_t>(n)};
        if (errno != EINTR && errno != EAGAIN) return std::unexpected(errorOf("read a pipe", errno));
    }
}

std::expected<void, PlatformError> writeToInherited(std::string_view handleText, std::string_view data)
{
    int fd = -1;
    const auto [end, ec] = std::from_chars(handleText.data(), handleText.data() + handleText.size(), fd);
    if (ec != std::errc{} || end != handleText.data() + handleText.size() || fd < 0)
        return std::unexpected(PlatformError{"write to an inherited pipe", EBADF, "cannot write to an inherited pipe: '" + std::string{handleText} + "' names none"});
    return writeAll(fd, data);   // platform_file: the one loop that writes all of it, retrying interrupted writes
}

Child::Child(Child&& o) noexcept
    : id_(o.id_), leadsGroup_(o.leadsGroup_), status_(o.status_), handle_(o.handle_), group_(o.group_), endedBy_(o.endedBy_), stdin_(std::move(o.stdin_)),
      stdout_(std::move(o.stdout_)), stderr_(std::move(o.stderr_)), events_(std::move(o.events_))
{
    o.id_ = 0;
}

Child::~Child() = default;

Child& Child::operator=(Child&& o) noexcept
{
    if (this != &o) {
        id_ = o.id_;
        leadsGroup_ = o.leadsGroup_;
        status_ = o.status_;
        handle_ = o.handle_;   // unused on POSIX: a pid is the whole handle
        group_ = o.group_;
        endedBy_ = o.endedBy_;
        stdin_ = std::move(o.stdin_);
        stdout_ = std::move(o.stdout_);
        stderr_ = std::move(o.stderr_);
        events_ = std::move(o.events_);
        o.id_ = 0;
    }
    return *this;
}

void Child::attachPipes(PipeWriter in, Pipe out, Pipe err, Pipe events)
{
    stdin_ = std::move(in);
    stdout_ = std::move(out);
    stderr_ = std::move(err);
    events_ = std::move(events);
}

void Child::reapOrphans()
{
    int raw = 0;
    pid_t p;
    while ((p = ::waitpid(-1, &raw, WNOHANG)) > 0 || (p < 0 && errno == EINTR))
        if (p == static_cast<pid_t>(id_) && !status_) status_ = statusOf(raw);
}

std::optional<ExitStatus> Child::wait(std::optional<std::chrono::milliseconds> timeout)
{
    if (status_ || id_ <= 0) return status_;
    const pid_t pid = static_cast<pid_t>(id_);
    int raw = 0;
    if (!timeout) {
        pid_t r;
        while ((r = ::waitpid(pid, &raw, 0)) < 0 && errno == EINTR) {}
        status_ = r == pid ? statusOf(raw) : ExitStatus{};   // ECHILD: not ours or already reaped; how it ended is unknown
        return status_;
    }
    const auto deadline = Clock::now() + *timeout;
    auto pause = std::chrono::milliseconds(1);
    for (;;) {
        const pid_t r = ::waitpid(pid, &raw, WNOHANG);
        if (r == pid) return status_ = statusOf(raw);
        if (r < 0 && errno != EINTR) return status_ = ExitStatus{};
        if (Clock::now() >= deadline) return std::nullopt;
        std::this_thread::sleep_for(pause);
        pause = std::min(pause * 2, std::chrono::milliseconds(20));
    }
}

bool Child::terminate()
{
    if (id_ <= 0 || (status_ && !leadsGroup_)) return false;   // a group may outlive its reaped leader
    return ::kill(static_cast<pid_t>(leadsGroup_ ? -id_ : id_), SIGTERM) == 0;
}

bool Child::kill()
{
    if (id_ <= 0 || (status_ && !leadsGroup_)) return false;   // a group may outlive its reaped leader
    return ::kill(static_cast<pid_t>(leadsGroup_ ? -id_ : id_), SIGKILL) == 0;
}

std::expected<Child, PlatformError> spawn(const ProcessSpec& spec)
{
    if (std::holds_alternative<std::string>(spec.stdinFrom))
        return std::unexpected(PlatformError{"start a process", EINVAL, "cannot start a process: nothing would feed its input; use runCaptured"});
    Pipes pipes;
    auto child = start(spec, spec.stdoutTo, spec.stderrTo, pipes);
    if (!child) return child;
    // Non-blocking, so a write can keep to its timeout. It is a description of its own: the child's end stays blocking.
    if (pipes.in.write >= 0 && ::fcntl(pipes.in.write, F_SETFL, O_NONBLOCK) != 0) {
        const auto error = errorOf("prepare the input of '" + spec.argv.front() + "'", errno);
        child->kill();
        (void)child->wait();
        return std::unexpected(error);
    }
    const int input = pipes.in.takeWrite();
    child->attachPipes(input >= 0 ? PipeWriter{input} : PipeWriter{}, pipes.out.takeRead(), pipes.err.takeRead(), pipes.events.takeRead());
    return child;
}

std::expected<Captured, PlatformError> runCaptured(const ProcessSpec& spec, const CaptureOptions& options)
{
    if (std::holds_alternative<Piped>(spec.stdinFrom))
        return std::unexpected(PlatformError{"capture output", EINVAL, "cannot capture output: nobody would write the piped input; give the bytes, or use spawn"});
    if (!std::holds_alternative<Unset>(spec.stdoutTo) && !std::holds_alternative<Piped>(spec.stdoutTo))
        return std::unexpected(PlatformError{"capture output", EINVAL, "cannot capture output: the process spec sends stdout elsewhere"});
    Pipes pipes;
    auto child = start(spec, Piped{}, std::holds_alternative<Unset>(spec.stderrTo) ? ErrorStream{WithStdout{}} : spec.stderrTo, pipes);
    if (!child) return std::unexpected(child.error());
    const detail::EndOnThrow endOnThrow{*child};
    pipes.events.closeRead();   // nobody here reads events: a child that writes some must not wait for it

    std::string_view input;
    if (const auto* bytes = std::get_if<std::string>(&spec.stdinFrom)) input = *bytes;
    if (input.empty()) pipes.in.closeWrite();
    else if (::fcntl(pipes.in.write, F_SETFL, O_NONBLOCK) != 0) {
        const auto error = errorOf("feed '" + spec.argv.front() + "'", errno);
        child->kill();
        (void)child->wait();
        return std::unexpected(error);
    }

    Captured c;
    detail::OutputTail output{c.output, c.truncated, options.maxBytes}, errors{c.errorOutput, c.errorTruncated, options.maxBytes};
    const detail::Deadline deadline{options.timeout};
    char buf[1 << 16];
    const auto drain = [&](ChildPipe& pipe, detail::OutputTail& into) {
        const ssize_t n = ::read(pipe.read, buf, sizeof buf);
        if (n > 0) into.append(buf, static_cast<std::size_t>(n));
        else if (n == 0 || errno != EINTR) pipe.closeRead();   // every writer closed it: the child (and whatever it started) is done writing
    };
    // The input and the outputs are served by one wait, so a child may fill either output before it reads, or read all of its input before it writes.
    while (pipes.out.read >= 0 || pipes.err.read >= 0 || pipes.in.write >= 0) {
        if (deadline.passed()) { c.timedOut = true; break; }
        const bool outputsOpen = pipes.out.read >= 0 || pipes.err.read >= 0;
        // Only input left: once the child has ended, whatever else still holds the pipe is not the one it was for.
        if (!outputsOpen && child->wait(std::chrono::milliseconds(0))) break;
        pollfd p[3] = {{pipes.out.read, POLLIN, 0}, {pipes.err.read, POLLIN, 0}, {pipes.in.write, POLLOUT, 0}};   // poll skips a closed one (-1)
        const int ready = ::poll(p, 3, static_cast<int>(deadline.msLeft(outputsOpen ? -1 : 20, outputsOpen ? 60'000 : 20)));
        if (ready < 0 && errno != EINTR) break;
        if (ready <= 0) continue;
        if (p[2].revents != 0) {
            const ssize_t n = writeQuietly(pipes.in.write, input.data(), input.size());
            if (n > 0) input.remove_prefix(static_cast<std::size_t>(n));
            if (input.empty() || (n < 0 && errno != EINTR && errno != EAGAIN)) pipes.in.closeWrite();   // all given, or it stopped reading
        }
        if (p[0].revents != 0) drain(pipes.out, output);
        if (p[1].revents != 0) drain(pipes.err, errors);
    }
    pipes.in.closeWrite();
    pipes.out.closeRead();   // before waiting: a child still writing must see its reader gone
    pipes.err.closeRead();
    output.trim();
    errors.trim();
    if (!c.timedOut && !deadline.none()) {
        if (auto s = child->wait(deadline.left())) { c.status = *s; return c; }
        c.timedOut = true;   // it closed its output but kept running past the deadline
    }
    if (c.timedOut) child->kill();
    c.status = child->wait().value_or(ExitStatus{});
    return c;
}

}  // namespace sub0platform
