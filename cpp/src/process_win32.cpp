// Windows backend of process.hpp: CreateProcessW with an explicit list of inherited handles (the Windows form of closefrom), a job object
// per new session so the whole tree can be ended, and, for capture, polled output pipes and an overlapped input pipe served by one loop. A bare
// program name is looked up here, on PATH alone: CreateProcessW's own search starts in this program's directory and the current one. Arguments are
// quoted by the rules of CommandLineToArgvW and the C runtime. A batch file (.cmd, .bat) is parsed by cmd.exe by other rules.
#include "sub0platform/process.hpp"

#include "util.hpp"
#include "win32_util.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cwchar>
#include <thread>
#include <utility>

namespace sub0platform {

namespace {

using Clock = std::chrono::steady_clock;
using win32::Handle;

constexpr DWORD kTerminateCode = 128 + 15;   // what a shell reports for SIGTERM and SIGKILL, so callers see the same codes on both systems
constexpr DWORD kKillCode = 128 + 9;

/// One argument, quoted so CommandLineToArgvW and the C runtime read it back unchanged.
std::wstring quotedArgument(const std::wstring& a)
{
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    for (auto it = a.begin();; ++it) {
        std::size_t slashes = 0;
        while (it != a.end() && *it == L'\\') { ++it; ++slashes; }
        if (it == a.end()) { out.append(slashes * 2, L'\\'); break; }
        if (*it == L'"') { out.append(slashes * 2 + 1, L'\\'); out.push_back(L'"'); }
        else { out.append(slashes, L'\\'); out.push_back(*it); }
    }
    out.push_back(L'"');
    return out;
}

/// How a child ended: the cause this side ended it with, else what its exit code says.
ExitStatus statusOf(DWORD code, int endedBy)
{
    if (endedBy != 0) return ExitStatus{-1, endedBy};
    return win32::exitStatusOf(code);
}

/// An anonymous pipe whose read end stays here (not inherited) and whose write end goes to the child.
struct ChildPipe
{
    Handle read, write;
    bool open()
    {
        HANDLE r = nullptr, w = nullptr;
        if (!::CreatePipe(&r, &w, nullptr, 1u << 16)) return false;
        read.reset(r);
        write.reset(w);
        return true;
    }
    Pipe takeRead() { return read.valid() ? Pipe{reinterpret_cast<std::intptr_t>(read.release())} : Pipe{}; }
};

/// The pipe to a child's stdin. An anonymous pipe has no write that does not block, so this one is a named pipe of one instance, opened here for
/// overlapped writes and for the child as an ordinary stream.
struct InputPipe
{
    Handle read, write;
    Handle written;   ///< the event of the write under way
    bool open()
    {
        static std::atomic<unsigned> count{0};
        const std::wstring name = L"\\\\.\\pipe\\sub0platform-input-" + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(::GetTickCount64()) + L"-" +
                                  std::to_wstring(count.fetch_add(1));
        write.reset(::CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 1u << 16, 1u << 16, 0, nullptr));
        if (!write.valid()) return false;
        read.reset(::CreateFileW(name.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        written.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        return read.valid() && written.valid();
    }
};

/// The pipes of one start: the parent keeps the write end of `in` and the read ends of the others.
struct Pipes
{
    InputPipe in;
    ChildPipe out, err, events;
};

/// Writes the input to a child without waiting for it to read: one overlapped write at a time, cancelled when this goes.
class Feeder
{
public:
    Feeder(Handle pipe, Handle written, std::string_view data) : pipe_(std::move(pipe)), data_(data), done_(std::move(written))
    {
        if (data_.empty()) pipe_.reset();   // closing it is the end of the child's input
    }
    Feeder(const Feeder&) = delete;
    Feeder& operator=(const Feeder&) = delete;
    ~Feeder() { close(); }

    [[nodiscard]] bool open() const { return pipe_.valid(); }
    [[nodiscard]] HANDLE event() const { return done_.get(); }   ///< signalled when the write under way has ended
    /// Moves on as far as it can without waiting; true when it did something.
    bool pump()
    {
        if (!pipe_.valid()) return false;
        if (!pending_) {
            overlapped_ = OVERLAPPED{};
            overlapped_.hEvent = done_.get();
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data_.size(), 1u << 16));
            if (!::WriteFile(pipe_.get(), data_.data(), want, nullptr, &overlapped_) && ::GetLastError() != ERROR_IO_PENDING) {
                close();   // it stopped reading
                return true;
            }
            pending_ = true;
        }
        DWORD written = 0;
        if (!::GetOverlappedResult(pipe_.get(), &overlapped_, &written, FALSE)) {
            if (::GetLastError() == ERROR_IO_INCOMPLETE) return false;
            pending_ = false;
            close();
            return true;
        }
        pending_ = false;
        data_.remove_prefix(written);
        if (data_.empty()) close();
        return true;
    }
    void close()
    {
        if (pending_) {   // the system still holds the buffer: cancel, then wait until it lets go
            ::CancelIoEx(pipe_.get(), &overlapped_);
            DWORD written = 0;
            ::GetOverlappedResult(pipe_.get(), &overlapped_, &written, TRUE);
            pending_ = false;
        }
        pipe_.reset();
    }

private:
    Handle pipe_;
    std::string_view data_;
    Handle done_;
    OVERLAPPED overlapped_{};
    bool pending_ = false;
};

/// A UTF-16 environment block ("NAME=value" entries, each ended by a NUL, the whole by one more), sorted without regard to case as Windows keeps it.
std::wstring environmentBlock(const ChildEnvironment& wanted)
{
    std::vector<std::wstring> entries;
    if (wanted.inherit)
        if (wchar_t* all = ::GetEnvironmentStringsW()) {
            for (const wchar_t* p = all; *p; p += std::wcslen(p) + 1) entries.emplace_back(p);
            ::FreeEnvironmentStringsW(all);
        }
    const auto drop = [&](const std::wstring& name) {
        std::erase_if(entries, [&](const std::wstring& e) {
            const std::size_t equals = e.find(L'=', 1);   // from 1: a drive's directory is a variable named "=C:"
            const std::size_t length = equals == std::wstring::npos ? e.size() : equals;
            return ::CompareStringOrdinal(e.data(), static_cast<int>(length), name.data(), static_cast<int>(name.size()), TRUE) == CSTR_EQUAL;
        });
    };
    for (const auto& name : wanted.unset) drop(win32::widen(name));
    for (const auto& [name, value] : wanted.set) {
        const std::wstring wide = win32::widen(name);
        drop(wide);
        entries.push_back(wide + L"=" + win32::widen(value));
    }
    std::ranges::sort(entries, [](const std::wstring& a, const std::wstring& b) { return ::_wcsicmp(a.c_str(), b.c_str()) < 0; });
    std::wstring block;
    for (const auto& e : entries) { block += e; block.push_back(L'\0'); }
    if (entries.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

/// The file a bare program name means: the first of PATH's absolute directories that holds it, with ".exe" added when the name has no extension.
/// Empty when none does.
std::wstring findProgram(const std::wstring& name)
{
    std::wstring all;
    for (DWORD size = ::GetEnvironmentVariableW(L"PATH", nullptr, 0); size > all.size();) {
        all.resize(size);
        size = ::GetEnvironmentVariableW(L"PATH", all.data(), static_cast<DWORD>(all.size()));
        if (size < all.size()) { all.resize(size); break; }
    }
    const std::wstring file = name.find(L'.') == std::wstring::npos ? name + L".exe" : name;
    std::wstring directory;
    bool inQuotes = false;
    for (std::size_t at = 0; at <= all.size(); ++at) {
        const wchar_t c = at < all.size() ? all[at] : L'\0';
        if (c == L'"') { inQuotes = !inQuotes; continue; }   // a quoted entry may hold ';', and the quotes are not part of the name
        if (c != L'\0' && (c != L';' || inQuotes)) { directory.push_back(c); continue; }
        const std::filesystem::path folder{std::exchange(directory, {})};
        if (!folder.is_absolute()) continue;   // "", "." and other relative entries would mean the current directory
        const std::filesystem::path candidate = folder / file;
        const DWORD attributes = ::GetFileAttributesW(candidate.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return candidate.native();
    }
    return {};
}

/// An inheritable duplicate of `h` for the child, or none when `h` is none.
Handle inheritable(HANDLE h)
{
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return Handle{};
    HANDLE dup = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &dup, 0, TRUE, DUPLICATE_SAME_ACCESS)) return Handle{};
    return Handle{dup};
}

Handle openNul(DWORD access) { return Handle{::CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr)}; }

/// Starts `spec` with stdout and stderr as `out` and `err` say. A string or Piped stdinFrom gets `pipes.in`, which the caller writes.
std::expected<Child, PlatformError> start(const ProcessSpec& spec, const OutputStream& out, const ErrorStream& err, Pipes& pipes)
{
    if (const auto fault = detail::specFault(spec))
        return std::unexpected(PlatformError{"start a process", ERROR_INVALID_PARAMETER, "cannot start a process: " + *fault});
    const std::string what = "start '" + spec.argv.front() + "'";
    std::error_code ec;
    if (!spec.cwd.empty() && !std::filesystem::is_directory(spec.cwd, ec))
        return std::unexpected(PlatformError{what, ERROR_DIRECTORY, "cannot " + what + ": the working directory " + spec.cwd.string() + " does not exist"});

    // A bare name is resolved here and named to CreateProcessW; argv[0] reaches the child as it was given. A batch file is left to the command
    // line, which is how CreateProcessW hands one to cmd.exe.
    std::wstring first = win32::widen(spec.argv.front());
    std::wstring application;
    if (first.find_first_of(L"\\/:") == std::wstring::npos) {
        application = findProgram(first);
        if (application.empty()) return std::unexpected(PlatformError{what, ERROR_FILE_NOT_FOUND, "cannot " + what + ": not found on PATH"});
        const std::wstring extension = std::filesystem::path{application}.extension().native();
        if (::_wcsicmp(extension.c_str(), L".bat") == 0 || ::_wcsicmp(extension.c_str(), L".cmd") == 0) {
            first = application;
            application.clear();
        }
    }
    std::wstring command = quotedArgument(first);
    for (std::size_t i = 1; i < spec.argv.size(); ++i) command += L" " + quotedArgument(win32::widen(spec.argv[i]));

    const bool pipedInput = std::holds_alternative<std::string>(spec.stdinFrom) || std::holds_alternative<Piped>(spec.stdinFrom);
    if ((pipedInput && !pipes.in.open()) || (std::holds_alternative<Piped>(out) && !pipes.out.open()) || (std::holds_alternative<Piped>(err) && !pipes.err.open()))
        return std::unexpected(win32::lastError("create the pipes for " + what));
    if (!spec.eventPipeVariable.empty() && !pipes.events.open()) return std::unexpected(win32::lastError("create the event pipe for " + what));

    // Each stream: an inheritable handle of the child's own. `opened` is closed on return, once the child has its copy.
    Handle cin, cout, cerr;
    std::optional<PlatformError> failed;
    const auto inherited = [](DWORD which, DWORD access) {
        Handle own = inheritable(::GetStdHandle(which));
        return own.valid() ? std::move(own) : inheritable(openNul(access).get());
    };
    const auto outputHandle = [&](const auto& stream, DWORD which, const ChildPipe& pipe) {
        if (std::holds_alternative<NullDevice>(stream)) return inheritable(openNul(GENERIC_WRITE).get());
        if (std::holds_alternative<Piped>(stream)) return inheritable(pipe.write.get());
        if (const auto* file = std::get_if<ToFile>(&stream)) {
            const Handle opened{::CreateFileW(file->path.c_str(), file->append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                              nullptr, file->append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
            if (!opened.valid()) failed = win32::lastError("open " + file->path.string() + " for " + what);
            return inheritable(opened.get());
        }
        return inherited(which, GENERIC_WRITE);
    };
    if (std::holds_alternative<NullDevice>(spec.stdinFrom)) cin = inheritable(openNul(GENERIC_READ).get());
    else if (pipedInput) cin = inheritable(pipes.in.read.get());
    else cin = inherited(STD_INPUT_HANDLE, GENERIC_READ);
    cout = outputHandle(out, STD_OUTPUT_HANDLE, pipes.out);
    const bool merged = std::holds_alternative<WithStdout>(err);
    if (!merged) cerr = outputHandle(err, STD_ERROR_HANDLE, pipes.err);
    if (failed) return std::unexpected(*failed);
    Handle cevent = inheritable(pipes.events.write.get());

    // Exactly these handles cross into the child, each once.
    std::vector<HANDLE> inherit;
    for (const Handle* h : {&cin, &cout, &cerr, &cevent})
        if (h->valid()) inherit.push_back(h->get());
    ChildEnvironment wanted = spec.environment;
    if (cevent.valid())   // an inherited handle keeps its value in the child
        wanted.set.emplace_back(spec.eventPipeVariable, std::to_string(reinterpret_cast<std::intptr_t>(cevent.get())));
    std::wstring environment = environmentBlock(wanted);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = cin.get();
    si.StartupInfo.hStdOutput = cout.get();
    si.StartupInfo.hStdError = merged ? cout.get() : cerr.get();
    std::vector<char> attributeBuffer;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT;
    if (!inherit.empty()) {
        SIZE_T size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attributeBuffer.resize(size);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
        if (!::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) ||
            !::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(), inherit.size() * sizeof(HANDLE), nullptr, nullptr))
            return std::unexpected(win32::lastError("prepare the handles for " + what));
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    if (spec.newSession) flags |= CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | CREATE_SUSPENDED;   // suspended until it is in its job
    else if (::GetConsoleCP() == 0) flags |= CREATE_NO_WINDOW;   // we have no console: a console program would open a window of its own

    PROCESS_INFORMATION pi{};
    const wchar_t* cwd = spec.cwd.empty() ? nullptr : spec.cwd.c_str();
    // A new session tries to leave the caller's job first, so it outlives a caller whose job ends its members on close.
    BOOL ok = FALSE;
    DWORD failure = 0;
    for (const DWORD extra : spec.newSession ? std::vector<DWORD>{CREATE_BREAKAWAY_FROM_JOB, 0} : std::vector<DWORD>{0}) {
        ok = ::CreateProcessW(application.empty() ? nullptr : application.c_str(), command.data(), nullptr, nullptr, inherit.empty() ? FALSE : TRUE,
                              flags | extra, environment.data(), cwd, &si.StartupInfo, &pi);
        failure = ok ? 0 : ::GetLastError();
        if (ok || failure != ERROR_ACCESS_DENIED) break;
    }
    if (si.lpAttributeList) ::DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) return std::unexpected(win32::lastError(what, failure));
    Handle thread{pi.hThread};
    Handle job;
    if (spec.newSession) {
        // No JOB_OBJECT_LIMIT_BREAKAWAY_OK: the job is the containment. A job's process that starts a new session of its own (an escapee) stays in
        // this job, so terminate and kill still reach it; on POSIX such a process is found by descendants().
        job.reset(::CreateJobObjectW(nullptr, nullptr));
        if (job.valid() && !::AssignProcessToJobObject(job.get(), pi.hProcess)) job.reset();   // no job: terminate() then ends the process alone
        ::ResumeThread(pi.hThread);
    }
    pipes.in.read.reset();     // the child holds its own copies: each pipe breaks when every writer, or reader, is gone
    pipes.out.write.reset();
    pipes.err.write.reset();
    pipes.events.write.reset();
    return Child{static_cast<ProcessId>(pi.dwProcessId), spec.newSession, reinterpret_cast<std::intptr_t>(pi.hProcess), reinterpret_cast<std::intptr_t>(job.release())};
}

void closeNative(std::intptr_t& h)
{
    if (h != 0) ::CloseHandle(reinterpret_cast<HANDLE>(h));
    h = 0;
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
    if (native_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(native_));
    if (event_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(event_));
    native_ = event_ = -1;
}

std::expected<void, PlatformError> PipeWriter::write(std::string_view data, std::optional<std::chrono::milliseconds> timeout)
{
    if (native_ == -1) return std::unexpected(PlatformError{"write to a child's input", ERROR_INVALID_HANDLE, "cannot write to a child's input: the pipe is not open"});
    const HANDLE pipe = reinterpret_cast<HANDLE>(native_);
    const HANDLE done = reinterpret_cast<HANDLE>(event_);
    const detail::Deadline deadline{timeout};
    const auto fail = [&](DWORD code) {
        close();
        return std::unexpected(win32::lastError("write to a child's input", code));
    };
    while (!data.empty()) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = done;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data.size(), 1u << 16));
        if (!::WriteFile(pipe, data.data(), want, nullptr, &overlapped) && ::GetLastError() != ERROR_IO_PENDING) return fail(::GetLastError());
        const bool late = ::WaitForSingleObject(done, static_cast<DWORD>(deadline.msLeft(INFINITE))) == WAIT_TIMEOUT;
        if (late) ::CancelIoEx(pipe, &overlapped);
        DWORD written = 0;
        // Waits: after a cancel the system still holds the buffer until it lets go.
        if (!::GetOverlappedResult(pipe, &overlapped, &written, TRUE)) return fail(late ? WAIT_TIMEOUT : ::GetLastError());
        data.remove_prefix(written);
    }
    return {};
}

Pipe& Pipe::operator=(Pipe&& o) noexcept
{
    if (this != &o) {
        if (native_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(native_));
        native_ = o.native_;
        o.native_ = -1;
    }
    return *this;
}

Pipe::~Pipe()
{
    if (native_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(native_));
}

std::expected<std::optional<std::size_t>, PlatformError> Pipe::readSome(char* buffer, std::size_t size, std::optional<std::chrono::milliseconds> timeout)
{
    if (native_ == -1) return std::unexpected(PlatformError{"read", ERROR_INVALID_HANDLE, "cannot read: the pipe is not open"});
    const HANDLE h = reinterpret_cast<HANDLE>(native_);
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30));
    if (timeout) {
        // An anonymous pipe has no overlapped reads: look until something is there, the writers are gone, or the time is up.
        const auto deadline = Clock::now() + *timeout;
        auto pause = std::chrono::milliseconds(1);
        for (;;) {
            DWORD available = 0;
            if (!::PeekNamedPipe(h, nullptr, 0, nullptr, &available, nullptr)) {
                const DWORD e = ::GetLastError();
                if (e == ERROR_BROKEN_PIPE) return std::optional<std::size_t>{0};
                return std::unexpected(win32::lastError("look into a pipe", e));
            }
            if (available > 0) break;
            if (Clock::now() >= deadline) return std::optional<std::size_t>{};
            std::this_thread::sleep_for(std::min(pause, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())));
            pause = std::min(pause * 2, std::chrono::milliseconds(20));
        }
    }
    DWORD n = 0;
    if (!::ReadFile(h, buffer, want, &n, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE) return std::optional<std::size_t>{0};
        return std::unexpected(win32::lastError("read a pipe", e));
    }
    return std::optional<std::size_t>{n};
}

std::expected<void, PlatformError> writeToInherited(std::string_view handleText, std::string_view data)
{
    long long value = 0;
    const auto [end, ec] = std::from_chars(handleText.data(), handleText.data() + handleText.size(), value);
    if (ec != std::errc{} || end != handleText.data() + handleText.size() || value <= 0)
        return std::unexpected(PlatformError{"write to an inherited pipe", ERROR_INVALID_HANDLE, "cannot write to an inherited pipe: '" + std::string{handleText} + "' names none"});
    const HANDLE h = reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(value));
    const char* p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        DWORD n = 0;
        if (!::WriteFile(h, p, static_cast<DWORD>(std::min<std::size_t>(left, 1u << 30)), &n, nullptr) || n == 0)
            return std::unexpected(win32::lastError("write to an inherited pipe"));
        p += n;
        left -= n;
    }
    return {};
}

Child::Child(Child&& o) noexcept
    : id_(o.id_), leadsGroup_(o.leadsGroup_), status_(o.status_), handle_(o.handle_), group_(o.group_), endedBy_(o.endedBy_), stdin_(std::move(o.stdin_)),
      stdout_(std::move(o.stdout_)), stderr_(std::move(o.stderr_)), events_(std::move(o.events_))
{
    o.id_ = 0;
    o.handle_ = 0;
    o.group_ = 0;
}

void Child::attachPipes(PipeWriter in, Pipe out, Pipe err, Pipe events)
{
    stdin_ = std::move(in);
    stdout_ = std::move(out);
    stderr_ = std::move(err);
    events_ = std::move(events);
}

void Child::reapOrphans() {}   // Windows keeps no zombies

Child& Child::operator=(Child&& o) noexcept
{
    if (this != &o) {
        closeNative(handle_);
        closeNative(group_);
        id_ = o.id_;
        leadsGroup_ = o.leadsGroup_;
        status_ = o.status_;
        handle_ = o.handle_;
        group_ = o.group_;
        endedBy_ = o.endedBy_;
        stdin_ = std::move(o.stdin_);
        stdout_ = std::move(o.stdout_);
        stderr_ = std::move(o.stderr_);
        events_ = std::move(o.events_);
        o.id_ = 0;
        o.handle_ = 0;
        o.group_ = 0;
    }
    return *this;
}

Child::~Child()
{
    closeNative(handle_);
    closeNative(group_);   // no kill-on-close limit: the tree of a new session lives on, as on POSIX
}

std::optional<ExitStatus> Child::wait(std::optional<std::chrono::milliseconds> timeout)
{
    if (status_ || handle_ == 0) return status_;
    const DWORD ms = timeout ? static_cast<DWORD>(std::clamp<long long>(timeout->count(), 0, INFINITE - 1)) : INFINITE;
    const DWORD r = ::WaitForSingleObject(reinterpret_cast<HANDLE>(handle_), ms);
    if (r == WAIT_TIMEOUT) return std::nullopt;
    DWORD code = 0;
    if (r != WAIT_OBJECT_0 || !::GetExitCodeProcess(reinterpret_cast<HANDLE>(handle_), &code)) return status_ = ExitStatus{};
    return status_ = statusOf(code, endedBy_);
}

bool Child::terminate()
{
    // Not graceful: Windows has no SIGTERM for a process without a console of ours. A graceful stop is a request over the caller's own channel.
    if (handle_ == 0 || (status_ && group_ == 0)) return false;   // a job may outlive its ended leader
    const bool ok = group_ != 0 ? ::TerminateJobObject(reinterpret_cast<HANDLE>(group_), kTerminateCode) : ::TerminateProcess(reinterpret_cast<HANDLE>(handle_), kTerminateCode);
    if (ok) endedBy_ = 15;
    return ok;
}

bool Child::kill()
{
    if (handle_ == 0 || (status_ && group_ == 0)) return false;   // a job may outlive its ended leader
    const bool ok = group_ != 0 ? ::TerminateJobObject(reinterpret_cast<HANDLE>(group_), kKillCode) : ::TerminateProcess(reinterpret_cast<HANDLE>(handle_), kKillCode);
    if (ok) endedBy_ = 9;
    return ok;
}

std::expected<Child, PlatformError> spawn(const ProcessSpec& spec)
{
    if (std::holds_alternative<std::string>(spec.stdinFrom))
        return std::unexpected(PlatformError{"start a process", ERROR_INVALID_PARAMETER, "cannot start a process: nothing would feed its input; use runCaptured"});
    Pipes pipes;
    auto child = start(spec, spec.stdoutTo, spec.stderrTo, pipes);
    if (!child) return child;
    PipeWriter input;
    if (pipes.in.write.valid())
        input = PipeWriter{reinterpret_cast<std::intptr_t>(pipes.in.write.release()), reinterpret_cast<std::intptr_t>(pipes.in.written.release())};
    child->attachPipes(std::move(input), pipes.out.takeRead(), pipes.err.takeRead(), pipes.events.takeRead());
    return child;
}

std::expected<Captured, PlatformError> runCaptured(const ProcessSpec& spec, const CaptureOptions& options)
{
    if (std::holds_alternative<Piped>(spec.stdinFrom))
        return std::unexpected(PlatformError{"capture output", ERROR_INVALID_PARAMETER, "cannot capture output: nobody would write the piped input; give the bytes, or use spawn"});
    if (!std::holds_alternative<Unset>(spec.stdoutTo) && !std::holds_alternative<Piped>(spec.stdoutTo))
        return std::unexpected(PlatformError{"capture output", ERROR_INVALID_PARAMETER, "cannot capture output: the process spec sends stdout elsewhere"});
    Pipes pipes;
    auto child = start(spec, Piped{}, std::holds_alternative<Unset>(spec.stderrTo) ? ErrorStream{WithStdout{}} : spec.stderrTo, pipes);
    if (!child) return std::unexpected(child.error());
    const detail::EndOnThrow endOnThrow{*child};
    pipes.events.read.reset();   // nobody here reads events: a child that writes some must not wait for it

    std::string_view input;
    if (const auto* bytes = std::get_if<std::string>(&spec.stdinFrom)) input = *bytes;
    Feeder feeder{std::move(pipes.in.write), std::move(pipes.in.written), input};

    Captured c;
    detail::OutputTail output{c.output, c.truncated, options.maxBytes}, errors{c.errorOutput, c.errorTruncated, options.maxBytes};
    const detail::Deadline deadline{options.timeout};
    char buf[1 << 16];
    const auto drain = [&](Handle& pipe, detail::OutputTail& into) {   // true when it read something or the pipe ended
        if (!pipe.valid()) return false;
        DWORD available = 0, n = 0;
        if (::PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &available, nullptr)) {
            if (available == 0) return false;
            if (::ReadFile(pipe.get(), buf, std::min<DWORD>(available, sizeof buf), &n, nullptr) && n > 0) {
                into.append(buf, n);
                return true;
            }
        }
        pipe.reset();   // broken: every writer closed it
        return true;
    };
    auto pause = std::chrono::milliseconds(1);
    bool childDone = false;
    // The input and the outputs are served by one loop, so a child may fill either output before it reads, or read all of its input before it writes.
    while (pipes.out.read.valid() || pipes.err.read.valid() || feeder.open()) {
        if (deadline.passed()) { c.timedOut = true; break; }
        bool moved = drain(pipes.out.read, output);
        moved = drain(pipes.err.read, errors) || moved;
        moved = feeder.pump() || moved;
        if (moved) { pause = std::chrono::milliseconds(1); continue; }
        // Nothing to do. Unlike a POSIX pipe, a grandchild that inherited a pipe would hold it open after the child ends; the child's end is the end.
        if (childDone) break;
        if (child->wait(std::chrono::milliseconds(0))) { childDone = true; continue; }   // one more look for what it wrote last
        if (feeder.open()) ::WaitForSingleObject(feeder.event(), static_cast<DWORD>(pause.count()));
        else std::this_thread::sleep_for(pause);
        pause = std::min(pause * 2, std::chrono::milliseconds(20));
    }
    feeder.close();
    pipes.out.read.reset();
    pipes.err.read.reset();
    output.trim();
    errors.trim();
    if (!c.timedOut && !deadline.none()) {
        if (auto s = child->wait(deadline.left())) { c.status = *s; return c; }
        c.timedOut = true;
    }
    if (c.timedOut) child->kill();
    c.status = child->wait().value_or(ExitStatus{});
    return c;
}

}  // namespace sub0platform
