#include "host/host_hooks.h"
#include "runtime/log_files.h"
#include "standalone/diagnostics/session_header.h"
#include "test_check.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

constexpr char readyEvent[] = "fixture_event=ready";

void CheckLogLocation(HANDLE log, const std::filesystem::path& expected, bool diagnostics = true) {
    CHECK(log != INVALID_HANDLE_VALUE);
    if (diagnostics) {
        shared_engine::standalone::WriteDiagnosticHeader(log, nullptr);
        shared_engine::WriteLogLine(log, readyEvent, true);
    }
    CHECK(CloseHandle(log));
    CHECK(std::filesystem::is_regular_file(expected));
}

std::string ReadLog(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file.is_open());
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void CheckDiagnosticHeader(const std::string& log) {
    CHECK(log.rfind("diagnostic_session schema=1 started_utc=", 0) == 0);
    const auto pidText = std::to_string(GetCurrentProcessId());
    CHECK(log.find("Z pid=" + pidText + " dll_sha256=") != std::string::npos);
    const auto hashField = log.find("dll_sha256=");
    CHECK(hashField != std::string::npos);
    const auto digestStart = hashField + sizeof("dll_sha256=") - 1;
    const auto digest = log.substr(digestStart, 64);
    CHECK(digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(log.compare(digestStart + digest.size(), 2, "\r\n") == 0);
    CHECK(log.find("\r\ndiagnostic_os ") != std::string::npos);
    CHECK(log.find("\r\ndiagnostic_cpu ") != std::string::npos);
    CHECK(log.find("\r\ndiagnostic_ram ") != std::string::npos);
    CHECK(log.find("\r\ndiagnostic_gpu ") != std::string::npos);
    const auto event = log.find("\r\nfixture_event=ready utc=");
    CHECK(event != std::string::npos);
    const auto timestamp = event + sizeof("\r\nfixture_event=ready utc=") - 1;
    CHECK(log.size() == timestamp + 26);
    CHECK(log[timestamp + 10] == 'T');
    CHECK(log.compare(timestamp + 23, 3, "Z\r\n") == 0);
}

void CheckLogRetention(const std::filesystem::path& directory) {
    namespace fs = std::filesystem;
    CHECK(fs::create_directory(directory));
    const auto now = fs::file_time_type::clock::now();
    auto seed = [&](const fs::path& name, int age) {
        const auto path = directory / name;
        CHECK(std::ofstream(path).good());
        fs::last_write_time(path, now - std::chrono::minutes(age));
    };
    const auto protectedNames = {
        L"shared-engine-crash-1-0123456789abcdef.log", L"shared-engine-notes.log",
        L"shared-engine-perf-notes.log", L"shared-engine-1.log",
        L"shared-engine-01-0123456789abcdef.log", L"shared-engine-4294967296-0123456789abcdef.log",
        L"shared-engine-perf-1-0123456789abcdeg.log", L"shared-engine-1-0123456789abcde.log",
        L"shared-engine-1-0123456789abcdef.log.cab"
    };
    for (auto name : protectedNames) seed(name, 100);
    auto filename = [](const wchar_t* prefix, int id) {
        return prefix + std::to_wstring(id) + L"-0123456789abcdef.log";
    };
    constexpr auto journal = L"shared-engine-";
    constexpr auto perf = L"shared-engine-perf-";
    for (int id = 1; id <= 10; ++id) {
        seed(filename(journal, id), id);
        seed(filename(perf, id), id + 10);
    }
    auto open = [&](const wchar_t* format) {
        CheckLogLocation(shared_engine::OpenProcessLogInDirectory(directory.native(), format),
                         shared_engine::FormatProcessLogPath(directory.native(), format), false);
    };
    open(L"shared-engine-%lu-%016llx.log");
    CHECK(!fs::exists(directory / filename(journal, 10)));
    CHECK(fs::exists(directory / filename(perf, 10)));
    open(L"shared-engine-perf-%lu-%016llx.log");
    CHECK(!fs::exists(directory / filename(perf, 10)));
    for (int id = 1; id <= 9; ++id) {
        CHECK(fs::exists(directory / filename(journal, id)));
        CHECK(fs::exists(directory / filename(perf, id)));
    }
    for (auto name : protectedNames) CHECK(fs::exists(directory / name));
    fs::remove_all(directory);
}

} // namespace

int main() {
    wchar_t executable[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    CHECK(length > 0 && length < MAX_PATH);
    const auto parent = std::filesystem::path(executable).parent_path();
    const auto pid = std::to_wstring(GetCurrentProcessId());
    const auto suffix = pid + L"-" + std::to_wstring(GetTickCount64());
    const auto directoryName = L"log-path-test-" + suffix;
    const auto directory = parent / directoryName;
    const auto journal = directory / (L"shared-engine-" + pid + L".log");
    const auto performance = directory / (L"shared-engine-perf-" + pid + L".log");

    CHECK(!std::filesystem::exists(directory));
    const auto openedDirectory = shared_engine::OpenLogDirectory(nullptr, directoryName.c_str());
    CHECK(!openedDirectory.empty());
    CheckLogLocation(shared_engine::OpenProcessLogInDirectory(openedDirectory, L"shared-engine-%lu.log"), journal);
    CheckLogLocation(shared_engine::OpenProcessLogInDirectory(openedDirectory, L"shared-engine-perf-%lu.log"), performance);
    CHECK(shared_engine::LogPathInDirectory(L"\\\\server\\share\\rendu", L"session.log")
          == L"\\\\?\\UNC\\server\\share\\rendu\\session.log");
    const auto journalContents = ReadLog(journal);
    const auto performanceContents = ReadLog(performance);
    CheckDiagnosticHeader(journalContents);
    CheckDiagnosticHeader(performanceContents);
    CHECK(journalContents.substr(0, journalContents.find(readyEvent))
          == performanceContents.substr(0, performanceContents.find(readyEvent)));
    CHECK(!std::filesystem::exists(parent / journal.filename()));
    CHECK(!std::filesystem::exists(parent / performance.filename()));

    const auto legacyFormat = L"log-path-legacy-" + suffix + L"-%lu.log";
    const auto legacyName = L"log-path-legacy-" + suffix + L"-" + pid + L".log";
    const auto legacy = parent / legacyName;
    CheckLogLocation(shared_engine::OpenProcessLog(nullptr, shared_engine::HostConfig{}, legacyFormat.c_str()),
                     legacy, false);
    CHECK(std::filesystem::file_size(legacy) == 0);
    CHECK(shared_engine::OpenLogDirectory(nullptr, legacyName.c_str()).empty());

    {
        HANDLE file = CreateFileW(legacy.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(file != INVALID_HANDLE_VALUE);
        shared_engine::LogSample sample(file, false);
        std::string expected;
        // Full block, automatic rollover, oversized line, final partial block.
        for (const auto lineLength : {767, 767, 767, 767, 767, 767, 767, 6000, 3}) {
            std::string line(lineLength, 'x');
            sample.Append(line.c_str());
            expected += line + "\r\n";
        }
        sample.Flush();
        sample.Flush();
        CHECK(CloseHandle(file));
        CHECK(ReadLog(legacy) == expected);
    }

    CheckLogRetention(directory / L"retention");
    CHECK(std::filesystem::remove(legacy));
    CHECK(std::filesystem::remove(journal));
    CHECK(std::filesystem::remove(performance));
    CHECK(std::filesystem::remove(directory));
}
