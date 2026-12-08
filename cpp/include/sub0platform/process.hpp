#pragma once
/// @file process.hpp
/// Starting and waiting for child processes: the one launcher of the program. Arguments are a vector, never a shell
/// string. Every child gets only its own standard streams (and the event pipe when asked for): descriptors and handles
/// the caller holds are never inherited. `spawn` starts a child; `runCaptured` runs one to its end, feeding its input
/// and collecting its output; a child held open for a conversation is spawned with piped streams. On Windows that holds for what starts here: other code in the same program that starts a
/// child letting it inherit every inheritable handle can, at that moment, give it this child's end of a pipe, which then
/// stays open as long as that other child runs.

#include "sub0platform/error.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace sub0platform {

/// A process id as the system numbers it (a pid on POSIX), widened so the type is the same on every platform.
using ProcessId = std::int64_t;

/// The read end of a pipe from a child: its stdout, its stderr or its event channel (Piped, ProcessSpec::eventPipeVariable). Move-only; closes
/// on destruction. One reader at a time: reads block the calling thread, so a pipe is read on a thread of its own or with a timeout.
class Pipe
{
public:
    Pipe() = default;
    /// For the implementation: wraps a native read end (a descriptor on POSIX, a HANDLE on Windows).
    explicit Pipe(std::intptr_t native) : native_(native) {}
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    Pipe(Pipe&& o) noexcept : native_(o.native_) { o.native_ = -1; }
    Pipe& operator=(Pipe&& o) noexcept;
    ~Pipe();

    [[nodiscard]] bool isOpen() const { return native_ != -1; }
    /// Read what is available, waiting up to `timeout` (none: as long as it takes). nullopt when nothing came in time; 0 when every writer has
    /// closed it (the child and whatever inherited it).
    [[nodiscard]] std::expected<std::optional<std::size_t>, PlatformError> readSome(char* buffer, std::size_t size,
                                                                                    std::optional<std::chrono::milliseconds> timeout = std::nullopt);

private:
    std::intptr_t native_ = -1;
};

/// The write end of the pipe to a child's stdin (Piped), for a child that is given its input over its life. Move-only. Closing it, or destroying it,
/// is the end of the child's input. One writer at a time.
class PipeWriter
{
public:
    PipeWriter() = default;
    /// For the implementation: wraps a native write end (a descriptor on POSIX; a HANDLE on Windows, with the event of its writes).
    explicit PipeWriter(std::intptr_t native, std::intptr_t event = -1) : native_(native), event_(event) {}
    PipeWriter(const PipeWriter&) = delete;
    PipeWriter& operator=(const PipeWriter&) = delete;
    PipeWriter(PipeWriter&& o) noexcept : native_(o.native_), event_(o.event_) { o.native_ = o.event_ = -1; }
    PipeWriter& operator=(PipeWriter&& o) noexcept;
    ~PipeWriter() { close(); }

    [[nodiscard]] bool isOpen() const { return native_ != -1; }
    /// Writes all of `data`, waiting while the child has not made room, up to `timeout` in all (none: as long as it takes). An error when the child
    /// no longer reads (it ended or closed its input; no SIGPIPE is raised here) or when the time ran out. A failed write closes the pipe, because
    /// part of the data may have arrived. A child that answers while it is still being written to stops when its output pipe is full, and then
    /// neither side moves: read between writes, or write on a thread of its own.
    [[nodiscard]] std::expected<void, PlatformError> write(std::string_view data, std::optional<std::chrono::milliseconds> timeout = std::nullopt);
    void close();

private:
    std::intptr_t native_ = -1;
    std::intptr_t event_ = -1;
};

/// A standard stream's setting when the caller states none: the caller's own stream under `spawn`; under `runCaptured`, stdout is captured and
/// stderr goes with it.
struct Unset
{
};
/// The caller's own stream. Where the caller has none (a Windows program without a console), the null device.
struct Inherit
{
};
/// The null device: reads end at once, writes are dropped.
struct NullDevice
{
};
/// A pipe to or from the caller: Child::takeStdin, takeStdout and takeStderr after `spawn`; Captured after `runCaptured` (outputs only).
struct Piped
{
};
/// A file. A relative path is opened from the child's working directory on POSIX and from the caller's on Windows, so pass an absolute one with `cwd`.
struct ToFile
{
    std::filesystem::path path{};
    bool append = false;     ///< append instead of truncating
    std::filesystem::perms perms = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::group_read |
                                   std::filesystem::perms::others_read;   ///< permissions of the file when it is created (POSIX)
};
/// stderr only: wherever stdout goes, interleaved in the order written. Use it for one file or pipe that takes both.
struct WithStdout
{
};

/// Where a child reads its standard input from. A string is the input itself, any bytes: `runCaptured` feeds it through a pipe while it collects
/// the output, so neither side waits on the other; a child that stops reading or ends early is not an error and raises no SIGPIPE here (how it
/// ended says whether it did its work). `spawn` refuses a string, because nothing would feed it, and takes Piped for input written over the child's
/// life (Child::takeStdin), which `runCaptured` refuses.
using InputStream = std::variant<NullDevice, Inherit, Piped, std::string>;
using OutputStream = std::variant<Unset, Inherit, NullDevice, Piped, ToFile>;
using ErrorStream = std::variant<Unset, Inherit, NullDevice, Piped, ToFile, WithStdout>;

/// A child's environment. Names compare as the system compares them (Windows: without regard to case).
struct ChildEnvironment
{
    bool inherit = true;                                     ///< start from the caller's environment; false: from nothing
    std::vector<std::pair<std::string, std::string>> set{};  ///< name and value, added or replaced; a name given twice takes the last value
    std::vector<std::string> unset{};                        ///< names left out of what is inherited; a name also in `set` is set
};

/// What to start and how it is connected. Strings are UTF-8. A program name, argument, variable or path holding a NUL byte is refused (a process
/// cannot be given one), as is an empty variable name or one holding '='.
struct ProcessSpec
{
    /// argv[0] is the program: a path, or a bare name searched in the caller's PATH. Windows: a bare name without an extension means ".exe", and
    /// only PATH's absolute directories are searched, never the current directory or this program's own. A batch file (.cmd, .bat) is parsed by
    /// cmd.exe, whose rules differ: never pass one untrusted arguments.
    std::vector<std::string> argv{};
    std::filesystem::path cwd{};                 ///< the child's working directory; empty: the caller's
    InputStream stdinFrom{};                     ///< default: the null device
    OutputStream stdoutTo{};
    ErrorStream stderrTo{};
    ChildEnvironment environment{};              ///< default: the caller's, unchanged
    bool newSession = false;                     ///< the child leads its own session and process group: detached from the caller's terminal and
                                                 ///< signals, and Child::kill and terminate reach its whole group
    std::string eventPipeVariable{};             ///< non-empty: one more pipe, whose write end the child inherits and finds named by this
                                                 ///< environment variable (writeToInherited writes to it; Child::takeEvents reads it)
    int memoryVictimScore = 0;                   ///< POSIX: the child's oom_score_adj (1 to 1000: killed before others under memory pressure;
                                                 ///< 0 leaves it as inherited). Windows: no such preference, ignored
};

/// How a child ended.
struct ExitStatus
{
    int code = -1;           ///< the exit code when it exited, -1 when a signal ended it
    int signal = 0;          ///< the signal that ended it, 0 when it exited

    /// Whether it exited (rather than being ended by a signal).
    [[nodiscard]] bool exited() const { return signal == 0 && code >= 0; }
    /// The shell's convention: the exit code, or 128 plus the signal.
    [[nodiscard]] int shellCode() const { return signal != 0 ? 128 + signal : code; }
};

/// A started child. Move-only. Destroying it neither waits nor kills: a detached child may outlive this object and this program, and a child that
/// is never waited for is reaped by the system when this program ends.
class Child
{
public:
    Child() = default;
    /// For the implementation: wraps a started process.
    Child(ProcessId id, bool leadsGroup) : id_(id), leadsGroup_(leadsGroup) {}
    /// With the native handles a backend keeps (Windows: the process handle and, for a new session, the job object that holds its tree).
    Child(ProcessId id, bool leadsGroup, std::intptr_t handle, std::intptr_t group) : id_(id), leadsGroup_(leadsGroup), handle_(handle), group_(group) {}
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    Child(Child&& o) noexcept;
    Child& operator=(Child&& o) noexcept;
    ~Child();   ///< closes what it holds; never waits and never kills

    /// Its process id (0 for an empty handle).
    [[nodiscard]] ProcessId id() const { return id_; }
    /// Waits until it ends, or until `timeout` passes (then nullopt and it keeps running). No timeout: waits as long as it takes. A second call after
    /// it ended returns the same status.
    [[nodiscard]] std::optional<ExitStatus> wait(std::optional<std::chrono::milliseconds> timeout = std::nullopt);
    /// Asks it to stop (SIGTERM on POSIX); its whole group when it leads one. False when it is already gone.
    bool terminate();
    /// Ends it at once (SIGKILL on POSIX); its whole group when it leads one. False when it is already gone.
    bool kill();

    /// The ends of its pipes (Piped, ProcessSpec::eventPipeVariable), each handed out once; unopened when there is none. An input nobody takes is
    /// closed with this object.
    [[nodiscard]] PipeWriter takeStdin() { return std::move(stdin_); }
    [[nodiscard]] Pipe takeStdout() { return std::move(stdout_); }
    [[nodiscard]] Pipe takeStderr() { return std::move(stderr_); }
    [[nodiscard]] Pipe takeEvents() { return std::move(events_); }
    /// For the implementation: hands it its pipes.
    void attachPipes(PipeWriter in, Pipe out, Pipe err, Pipe events);

    /// Reap every ended child of this process without waiting (on POSIX a subreaper, becomeSubreaper, inherits the orphans of its tree, and they stay
    /// as zombies until reaped), keeping this child's status when it is among them. No effect on Windows, which keeps no zombies.
    void reapOrphans();

private:
    ProcessId id_ = 0;
    bool leadsGroup_ = false;
    std::optional<ExitStatus> status_;
    std::intptr_t handle_ = 0;   ///< native process handle (Windows), 0 when none
    std::intptr_t group_ = 0;    ///< native group handle (a Windows job object), 0 when none
    int endedBy_ = 0;            ///< the signal-like cause this side ended it with (15 terminate, 9 kill), where the system keeps none
    PipeWriter stdin_;
    Pipe stdout_, stderr_, events_;
};

/// Write all of `data` to the write end of an event pipe this process inherited, named by `handleText` (the value of the variable
/// ProcessSpec::eventPipeVariable named). An error when the text names nothing open.
[[nodiscard]] std::expected<void, PlatformError> writeToInherited(std::string_view handleText, std::string_view data);

/// Starts a child. The error names the program and the system's reason (a missing program, a working directory that does not exist, an output file
/// that cannot be opened). A Piped stream must be read, or a child that fills it waits.
[[nodiscard]] std::expected<Child, PlatformError> spawn(const ProcessSpec& spec);

/// How runCaptured collects the output.
struct CaptureOptions
{
    static constexpr std::size_t unlimited = static_cast<std::size_t>(-1);   ///< maxBytes: keep everything

    std::optional<std::chrono::milliseconds> timeout{}; ///< killed when it runs longer (its group when spec.newSession); none: no limit
    std::size_t maxBytes = 512 * 1024;                  ///< at most this much of each captured stream is kept: its END, where a failure is reported
};

/// What runCaptured saw.
struct Captured
{
    ExitStatus status{};          ///< how it ended (when it timed out: the kill)
    std::string output{};         ///< stdout, with stderr when that goes with it; the last maxBytes
    std::string errorOutput{};    ///< stderr when spec.stderrTo is Piped; the last maxBytes
    bool timedOut = false;        ///< the timeout passed and it was killed
    bool truncated = false;       ///< more than maxBytes were written to `output`; the start was dropped
    bool errorTruncated = false;  ///< the same for `errorOutput`
};

/// Runs a child to its end: feeds it spec.stdinFrom when that is a string, and captures stdout, so spec.stdoutTo must be Unset or Piped. stderr
/// goes with stdout unless spec.stderrTo says otherwise (Inherit: it stays the caller's; Piped: Captured::errorOutput). The output is read until
/// the child closes it; on POSIX a background process the child leaves holding it keeps this waiting until the timeout.
[[nodiscard]] std::expected<Captured, PlatformError> runCaptured(const ProcessSpec& spec, const CaptureOptions& options = {});

}  // namespace sub0platform
