// Windows backend of file.hpp: the C runtime's descriptors (_wopen in binary, append and no-inherit mode, _write, _commit, _chsize_s)
// for appends and descriptors, GetFileAttributesExW for the modification time. The whole-file functions are in platform_file.cpp.
#include "sub0platform/file.hpp"

#include "util.hpp"
#include "win32_util.hpp"

#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <climits>

namespace sub0platform {

namespace fs = std::filesystem;

namespace {

PlatformError fromErrno(std::string operation, int code = errno) { return PlatformError{std::move(operation), code, std::generic_category().message(code)}; }

constexpr std::uint64_t kEpochTicks = 116444736000000000ULL;   // 1970-01-01 in 100 ns ticks since 1601

}  // namespace

std::optional<double> modifiedSeconds(const fs::path& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return std::nullopt;
    const std::uint64_t t = win32::ticks(a.ftLastWriteTime);
    return t < kEpochTicks ? 0.0 : static_cast<double>(t - kEpochTicks) / 1e7;
}

AppendFile::AppendFile(AppendFile&& other) noexcept : handle_(other.handle_) { other.handle_ = -1; }

AppendFile& AppendFile::operator=(AppendFile&& other) noexcept
{
    if (this != &other) {
        if (handle_ >= 0) ::_close(handle_);
        handle_ = other.handle_;
        other.handle_ = -1;
    }
    return *this;
}

AppendFile::~AppendFile()
{
    if (handle_ >= 0) ::_close(handle_);
}

std::expected<AppendFile, PlatformError> AppendFile::open(const fs::path& path, fs::perms perms)
{
    // Windows keeps only "read-only or not": a file without owner write is created read-only, the rest of `perms` has no meaning here.
    const int mode = (perms & fs::perms::owner_write) != fs::perms::none ? (_S_IREAD | _S_IWRITE) : _S_IREAD;
    int fd = -1;
    const errno_t e = ::_wsopen_s(&fd, path.c_str(), _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY | _O_NOINHERIT, _SH_DENYNO, mode);
    if (e != 0 || fd < 0) return std::unexpected(fromErrno("open " + path.string(), e));
    return AppendFile{fd};
}

std::expected<void, PlatformError> AppendFile::append(std::string_view data)
{
    if (handle_ < 0) return std::unexpected(PlatformError{"append", EBADF, "the file is not open"});
    return writeAll(handle_, data);
}

std::expected<void, PlatformError> AppendFile::sync()
{
    if (handle_ < 0) return std::unexpected(PlatformError{"sync", EBADF, "the file is not open"});
    if (::_commit(handle_) != 0) return std::unexpected(fromErrno("flush to disk"));   // FlushFileBuffers underneath
    return {};
}

std::expected<void, PlatformError> AppendFile::truncate(std::uint64_t size)
{
    if (handle_ < 0) return std::unexpected(PlatformError{"truncate", EBADF, "the file is not open"});
    if (const errno_t e = ::_chsize_s(handle_, static_cast<__int64>(size)); e != 0) return std::unexpected(fromErrno("truncate", e));
    return {};
}

FileLock& FileLock::operator=(FileLock&& other) noexcept
{
    if (this != &other) {
        if (handle_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(handle_));
        handle_ = other.handle_;
        other.handle_ = -1;
    }
    return *this;
}

FileLock::~FileLock()
{
    if (handle_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(handle_));   // closing the handle releases the lock
}

std::expected<std::optional<FileLock>, PlatformError> FileLock::tryAcquire(const fs::path& path, bool exclusive)
{
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::unexpected(win32::lastError("open " + path.string()));
    OVERLAPPED at{};
    const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (!::LockFileEx(h, flags, 0, 1, 0, &at)) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(h);
        if (err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING) return std::optional<FileLock>{};
        return std::unexpected(win32::lastError("lock " + path.string(), err));
    }
    return std::optional<FileLock>{FileLock{reinterpret_cast<std::intptr_t>(h)}};
}

std::expected<void, PlatformError> writeAll(int descriptor, std::string_view data)
{
    if (descriptor < 0) return std::unexpected(PlatformError{"write", EBADF, "invalid file descriptor"});
    const char* p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        const unsigned chunk = static_cast<unsigned>(std::min<std::size_t>(left, INT_MAX));
        const int n = ::_write(descriptor, p, chunk);
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(fromErrno("write"));
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    return {};
}

std::expected<std::size_t, PlatformError> readSome(int descriptor, char* buffer, std::size_t size)
{
    if (descriptor < 0) return std::unexpected(PlatformError{"read", EBADF, "invalid file descriptor"});
    for (;;) {
        const int n = ::_read(descriptor, buffer, static_cast<unsigned>(std::min<std::size_t>(size, INT_MAX)));
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno != EINTR) return std::unexpected(fromErrno("read"));
    }
}

const char* nullDevice() { return "NUL"; }

namespace {

/// One entry and, for a real directory, what is under it. A reparse point (a socket, a link) is removed itself, never followed or opened.
void removeEntry(const std::wstring& path, DWORD attributes, std::optional<PlatformError>& first)
{
    const auto fail = [&](const char* what) { if (!first) first = win32::lastError(std::string{what} + " " + win32::narrow(path)); };
    if (attributes & FILE_ATTRIBUTE_READONLY) ::SetFileAttributesW(path.c_str(), attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW found{};
        const HANDLE h = ::FindFirstFileW((path + L"\\*").c_str(), &found);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring_view name = found.cFileName;
                if (name != L"." && name != L"..") removeEntry(path + L"\\" + found.cFileName, found.dwFileAttributes, first);
            } while (::FindNextFileW(h, &found));
            ::FindClose(h);
        }
        if (!::RemoveDirectoryW(path.c_str())) fail("remove the directory");
    } else if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (!::RemoveDirectoryW(path.c_str())) fail("remove the link");   // a directory link or junction: the link goes, its target stays
    } else if (!::DeleteFileW(path.c_str())) {
        fail("remove");
    }
}

}  // namespace

std::expected<void, PlatformError> removeTree(const fs::path& path)
{
    const std::wstring p = path.wstring();
    const DWORD attributes = ::GetFileAttributesW(p.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return {};   // nothing there
    std::optional<PlatformError> first;
    removeEntry(p, attributes, first);
    if (first) return std::unexpected(*first);
    return {};
}

std::error_code detail::replaceFile(const fs::path& from, const fs::path& to)
{
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) return {};
    return {static_cast<int>(::GetLastError()), std::system_category()};
}

}  // namespace sub0platform
