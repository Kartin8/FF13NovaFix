#include "diagnostics/log.h"

#include "settings/ini_value.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <string>

namespace novafix {
namespace {

constexpr std::size_t kMaximumLineBytes = 1200u;

wchar_t g_logPath[1024] = L"NovaFix.log";
HANDLE g_logFile = INVALID_HANDLE_VALUE;
SRWLOCK g_logLock = SRWLOCK_INIT;
std::atomic<LogLevel> g_logLevel{LogLevel::Info};

const char* LevelName(LogLevel level) {
    switch (level) {
    case LogLevel::Error: return "ERROR";
    case LogLevel::Warning: return "WARNING";
    case LogLevel::Info: return "INFO";
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Off: return "OFF";
    }
    return "UNKNOWN";
}

bool Enabled(LogLevel level) {
    const LogLevel configured = g_logLevel.load(std::memory_order_relaxed);
    return configured != LogLevel::Off &&
           static_cast<unsigned>(level) <= static_cast<unsigned>(configured);
}

LogLevel ParseLevel(const wchar_t* text) {
    if (!text) return LogLevel::Info;
    while (std::iswspace(*text)) ++text;

    wchar_t value[32]{};
    size_t length{};
    while (text[length] && !std::iswspace(text[length]) &&
           length + 1 < std::size(value)) {
        value[length] = text[length];
        ++length;
    }
    value[length] = L'\0';

    if (_wcsicmp(value, L"Off") == 0 || wcscmp(value, L"0") == 0) {
        return LogLevel::Off;
    }
    if (_wcsicmp(value, L"Error") == 0 || wcscmp(value, L"1") == 0) {
        return LogLevel::Error;
    }
    if (_wcsicmp(value, L"Warning") == 0 || wcscmp(value, L"2") == 0) {
        return LogLevel::Warning;
    }
    if (_wcsicmp(value, L"Info") == 0 || wcscmp(value, L"3") == 0) {
        return LogLevel::Info;
    }
    if (_wcsicmp(value, L"Debug") == 0 || wcscmp(value, L"4") == 0) {
        return LogLevel::Debug;
    }
    return LogLevel::Info;
}

const wchar_t* IniValue(LogLevel level) {
    switch (level) {
    case LogLevel::Off: return L"Off";
    case LogLevel::Error: return L"Error";
    case LogLevel::Warning: return L"Warning";
    case LogLevel::Info: return L"Info";
    case LogLevel::Debug: return L"Debug";
    }
    return L"Info";
}

void WriteLineLocked(const char* bytes, DWORD length) {
    if (g_logFile == INVALID_HANDLE_VALUE) {
        g_logFile = CreateFileW(
            g_logPath, FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_logFile == INVALID_HANDLE_VALUE) return;
    }
    while (length != 0u) {
        DWORD written{};
        if (!WriteFile(g_logFile, bytes, length, &written, nullptr) ||
            written == 0u) {
            return;
        }
        bytes += written;
        length -= written;
    }
}

void WriteFormatted(LogLevel level, const char* format, va_list args) {
    if (!Enabled(level)) return;

    char line[1024]{};
    vsnprintf_s(line, sizeof(line), _TRUNCATE, format, args);

    SYSTEMTIME time{};
    GetLocalTime(&time);
    char output[kMaximumLineBytes]{};
    const int length = _snprintf_s(
        output, sizeof(output), _TRUNCATE,
        "[%02u:%02u:%02u.%03u][%lu][%s] %s\r\n",
        time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
        GetCurrentThreadId(), LevelName(level), line);
    if (length <= 0) return;

    AcquireSRWLockExclusive(&g_logLock);
    WriteLineLocked(output, static_cast<DWORD>(length));
    ReleaseSRWLockExclusive(&g_logLock);
}

} // namespace

std::atomic_bool g_debugLogActive{false};

void SetLogModuleHandle(void* module) {
    wchar_t modulePath[1024]{};
    const DWORD length = GetModuleFileNameW(
        static_cast<HMODULE>(module), modulePath,
        static_cast<DWORD>(std::size(modulePath)));
    if (length == 0u || length >= std::size(modulePath)) return;

    wchar_t* separator = std::wcsrchr(modulePath, L'\\');
    wchar_t* alternate = std::wcsrchr(modulePath, L'/');
    if (!separator || (alternate && alternate > separator)) separator = alternate;
    if (!separator) return;
    separator[1] = L'\0';
    if (wcscat_s(modulePath, std::size(modulePath), L"NovaFix.log") != 0) return;

    AcquireSRWLockExclusive(&g_logLock);
    wcscpy_s(g_logPath, std::size(g_logPath), modulePath);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void SetLogLevelFromIni(const wchar_t* configPath) {
    wchar_t value[32]{};
    if (configPath && *configPath) {
        GetPrivateProfileStringW(L"Diagnostics", L"LogLevel", L"Info", value,
                                 static_cast<DWORD>(std::size(value)), configPath);
    } else {
        wcscpy_s(value, L"Info");
    }
    const LogLevel level = ParseLevel(value);
    g_logLevel.store(level, std::memory_order_release);
    g_debugLogActive.store(level == LogLevel::Debug, std::memory_order_relaxed);
}

LogLevel StoredLogLevel() {
    return g_logLevel.load(std::memory_order_acquire);
}

bool SaveLogLevelToIni(const wchar_t* configPath, LogLevel level) {
    if (!configPath || !*configPath) return false;
    const std::array<settings::ini::Entry, 1> entries{{
        {L"LogLevel", IniValue(level)},
    }};
    if (!settings::ini::WriteValues(
            std::wstring(configPath), L"Diagnostics", entries)) {
        return false;
    }
    g_logLevel.store(level, std::memory_order_release);
    g_debugLogActive.store(level == LogLevel::Debug, std::memory_order_relaxed);
    return true;
}

bool IsLogEnabled(LogLevel level) {
    return Enabled(level);
}

void LogMessage(LogLevel level, const char* format, ...) {
    va_list args;
    va_start(args, format);
    WriteFormatted(level, format, args);
    va_end(args);
}

} // namespace novafix
