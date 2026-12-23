#include "log_files.h"
#include "host/host_hooks.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace shared_engine {
namespace {

constexpr std::size_t MaximumPathCharacters = 32767;
constexpr std::size_t MaxRetainedProcessLogs = 10;

struct LogEntryInfo {
    std::wstring path;
    ULONGLONG lastWriteTime;
};

std::wstring ExtendedPath(std::wstring path) {
    // The host executable and Windows policy may both use legacy path limits.
    if (path.compare(0, 4, L"\\\\?\\") != 0 && path.compare(0, 4, L"\\\\.\\") != 0) {
        if (path.compare(0, 2, L"\\\\") == 0) {
            path.replace(0, 2, L"\\\\?\\UNC\\");
        } else if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') {
            path.insert(0, L"\\\\?\\");
        }
    }
    if (path.size() >= MaximumPathCharacters) return {};
    return path;
}

// A wildcard search also returns other log categories and user-created files.
// Only accept the canonical decimal DWORD and lowercase creation time we emit.
bool MatchesProcessLog(std::wstring_view name, std::wstring_view prefix) noexcept {
    if (name.substr(0, prefix.size()) != prefix) return false;
    name.remove_prefix(prefix.size());
    const auto separator = name.find(L'-');
    if (separator == 0 || separator > 10 || name.front() == L'0') return false;
    const auto pid = name.substr(0, separator);
    if (pid.find_first_not_of(L"0123456789") != std::wstring_view::npos
        || (pid.size() == 10 && pid > L"4294967295")) return false;
    name.remove_prefix(separator + 1);
    return name.size() == 20 && name.substr(16) == L".log"
        && name.substr(0, 16).find_first_not_of(L"0123456789abcdef") == std::wstring_view::npos;
}

void PruneOldProcessLogs(std::wstring_view directory, const wchar_t* filenameFormat, std::wstring_view activePath) noexcept {
    if (!filenameFormat || directory.empty()) return;
    try {
        const std::wstring_view fmt(filenameFormat);
        const auto percentPos = fmt.find(L'%');
        if (percentPos == std::wstring_view::npos || percentPos == 0) return;
        if (fmt.substr(percentPos) != L"%lu-%016llx.log") return;
        const auto prefix = fmt.substr(0, percentPos);
        const auto pattern = LogPathInDirectory(directory, std::wstring(prefix) + L"*.log");
        if (pattern.empty()) return;

        const auto activeSep = activePath.find_last_of(L'\\');
        const std::wstring activeName(activeSep == std::wstring_view::npos ? activePath : activePath.substr(activeSep + 1));

        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW(pattern.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) return;

        std::vector<LogEntryInfo> others;
        do {
            if ((data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) continue;
            const std::wstring_view name(data.cFileName);
            if (!MatchesProcessLog(name, prefix)) continue;
            if (_wcsicmp(data.cFileName, activeName.c_str()) == 0) continue;
            auto fullPath = LogPathInDirectory(directory, name);
            if (fullPath.empty()) continue;
            const ULONGLONG writeTime = (static_cast<ULONGLONG>(data.ftLastWriteTime.dwHighDateTime) << 32)
                | data.ftLastWriteTime.dwLowDateTime;
            others.push_back({std::move(fullPath), writeTime});
        } while (FindNextFileW(find, &data));
        FindClose(find);

        // Keep MaxRetainedProcessLogs including the currently opened log file.
        const std::size_t keepOthers = MaxRetainedProcessLogs > 0 ? MaxRetainedProcessLogs - 1 : 0;
        if (others.size() <= keepOthers) return;
        std::sort(others.begin(), others.end(), [](const LogEntryInfo& a, const LogEntryInfo& b) {
            return a.lastWriteTime > b.lastWriteTime;
        });
        for (std::size_t i = keepOthers; i < others.size(); ++i) {
            // Silently skip logs still held open by another active process.
            DeleteFileW(others[i].path.c_str());
        }
    } catch (...) {
    }
}

} // namespace

std::wstring LogModulePath(HMODULE module) noexcept {
    try {
        std::wstring path(MAX_PATH, L'\0');
        for (;;) {
            const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
            if (length == 0) return {};
            if (length < path.size()) {
                path.resize(length);
                return ExtendedPath(std::move(path));
            }
            if (path.size() == MaximumPathCharacters) return {};
            const auto grown = path.size() * 2;
            path.resize(grown < MaximumPathCharacters ? grown : MaximumPathCharacters);
        }
    } catch (...) {
        return {};
    }
}

std::wstring LogPathInDirectory(std::wstring_view directory, std::wstring_view name) noexcept {
    if (directory.empty() || name.empty()) return {};
    try {
        std::wstring path(directory);
        if (path.back() != L'\\') path += L'\\';
        path += name;
        return ExtendedPath(std::move(path));
    } catch (...) {
        return {};
    }
}

std::wstring CreateLogDirectory(std::wstring_view parent, std::wstring_view name) noexcept {
    auto path = LogPathInDirectory(parent, name);
    if (path.empty()) return {};
    if (CreateDirectoryW(path.c_str(), nullptr)) return path;
    if (GetLastError() != ERROR_ALREADY_EXISTS) return {};
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES
        || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0
        || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return {};
    }
    return path;
}

std::wstring OpenLogDirectory(HMODULE module, const wchar_t* directoryName) noexcept {
    auto path = LogModulePath(module);
    const auto separator = path.find_last_of(L'\\');
    if (separator == std::wstring::npos) return {};
    path.resize(separator + 1);
    if (!directoryName || !*directoryName) return path;
    return CreateLogDirectory(path, directoryName);
}

std::wstring FormatProcessLogPath(std::wstring_view directory, const wchar_t* filenameFormat) noexcept {
    static const ULONGLONG started = [] {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
            GetSystemTimeAsFileTime(&creation);
        }
        return (static_cast<ULONGLONG>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
    }();
    wchar_t filename[MAX_PATH]{};
    if (_snwprintf_s(filename, MAX_PATH, _TRUNCATE, filenameFormat, GetCurrentProcessId(), started) < 0) {
        return {};
    }
    return LogPathInDirectory(directory, filename);
}

HANDLE OpenProcessLogInDirectory(std::wstring_view directory, const wchar_t* filenameFormat) noexcept {
    if (directory.empty()) return INVALID_HANDLE_VALUE;
    const std::wstring dirPath(directory);
    const DWORD dirAttr = GetFileAttributesW(dirPath.c_str());
    if (dirAttr == INVALID_FILE_ATTRIBUTES
        || (dirAttr & FILE_ATTRIBUTE_DIRECTORY) == 0
        || (dirAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return INVALID_HANDLE_VALUE;
    }
    const auto path = FormatProcessLogPath(directory, filenameFormat);
    if (path.empty()) return INVALID_HANDLE_VALUE;
    const HANDLE handle = CreateFileW(path.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)
        || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0
        || info.nNumberOfLinks != 1) {
        CloseHandle(handle);
        return INVALID_HANDLE_VALUE;
    }
    PruneOldProcessLogs(directory, filenameFormat, path);
    return handle;
}

HANDLE OpenProcessLog(HMODULE module, const HostConfig& config, const wchar_t* filenameFormat) noexcept {
    if (config.openProcessLog) return config.openProcessLog(module, filenameFormat);
    return OpenProcessLogInDirectory(OpenLogDirectory(module, nullptr), filenameFormat);
}

static std::size_t FormatEnding(char (&ending)[48], bool timestamp) noexcept {
    if (timestamp) {
        SYSTEMTIME now{};
        GetSystemTime(&now);
        _snprintf_s(ending, sizeof(ending), _TRUNCATE, " utc=%04u-%02u-%02uT%02u:%02u:%02u.%03uZ\r\n",
                    static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
                    static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
                    static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond),
                    static_cast<unsigned>(now.wMilliseconds));
    } else {
        std::memcpy(ending, "\r\n", 3);
    }
    return std::strlen(ending);
}

LogSample::LogSample(HANDLE log, bool timestamp) noexcept
    : log_(log), endingLength_(FormatEnding(ending_, timestamp)) {}

void LogSample::Append(const char* line) noexcept {
    const auto length = std::strlen(line);
    if (length + endingLength_ > sizeof(bytes_) - size_) {
        Flush();
        if (length + endingLength_ > sizeof(bytes_)) {
            WriteLogLine(log_, line, endingLength_ > 2);
            return;
        }
    }
    std::memcpy(bytes_ + size_, line, length);
    size_ += length;
    std::memcpy(bytes_ + size_, ending_, endingLength_);
    size_ += endingLength_;
}

void LogSample::Flush() noexcept {
    DWORD written = 0;
    if (size_ && log_ != INVALID_HANDLE_VALUE)
        WriteFile(log_, bytes_, static_cast<DWORD>(size_), &written, nullptr);
    size_ = 0;
}

void WriteLogLine(HANDLE log, const char* message, bool timestamp) noexcept {
    if (log == INVALID_HANDLE_VALUE || !message) return;
    char ending[48];
    const auto endingLength = FormatEnding(ending, timestamp);
    const std::size_t length = std::strlen(message);
    char line[1024];
    DWORD written = 0;
    if (length <= sizeof(line) - endingLength) {
        std::memcpy(line, message, length);
        std::memcpy(line + length, ending, endingLength);
        WriteFile(log, line, static_cast<DWORD>(length + endingLength), &written, nullptr);
    } else if (length <= MAXDWORD && WriteFile(log, message, static_cast<DWORD>(length), &written, nullptr)) {
        WriteFile(log, ending, static_cast<DWORD>(endingLength), &written, nullptr);
    }
}

} // namespace shared_engine
