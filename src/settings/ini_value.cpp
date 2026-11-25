#include "settings/ini_value.h"

#include <windows.h>

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <limits>
#include <vector>

namespace novafix::settings::ini {
namespace {

SRWLOCK g_writeLock = SRWLOCK_INIT;

bool ParseUnsigned(const wchar_t* text, unsigned* output) {
    if (!text || !output) return false;
    while (std::iswspace(*text)) ++text;
    if (!*text || *text == L'-' || *text == L'+') return false;

    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long long parsed = std::wcstoull(text, &end, 10);
    if (end == text || errno == ERANGE ||
        parsed > std::numeric_limits<unsigned>::max()) {
        return false;
    }
    while (end && std::iswspace(*end)) ++end;
    if (!end || *end != L'\0') return false;
    *output = static_cast<unsigned>(parsed);
    return true;
}

bool ReadText(const std::wstring& path, const wchar_t* section,
              const wchar_t* key, wchar_t (&text)[64]) {
    if (path.empty() || !section || !key) return false;
    const DWORD length = GetPrivateProfileStringW(
        section, key, L"", text, static_cast<DWORD>(std::size(text)),
        path.c_str());
    return length != 0 && length < std::size(text) - 1;
}

} // namespace

unsigned ReadUnsigned(const std::wstring& path, const wchar_t* section,
                      const wchar_t* key, unsigned fallback) {
    wchar_t text[64]{};
    if (!ReadText(path, section, key, text)) return fallback;
    unsigned value{};
    return ParseUnsigned(text, &value) ? value : fallback;
}

bool ReadBoolean(const std::wstring& path, const wchar_t* section,
                 const wchar_t* key, bool fallback) {
    wchar_t text[64]{};
    if (!ReadText(path, section, key, text)) return fallback;
    if (_wcsicmp(text, L"Off") == 0) return false;
    if (_wcsicmp(text, L"On") == 0) return true;

    // Accept legacy numeric booleans.
    unsigned numeric{};
    if (ParseUnsigned(text, &numeric) && numeric <= 1u) {
        return numeric != 0u;
    }
    return fallback;
}

unsigned ReadChoice(
    const std::wstring& path, const wchar_t* section,
    const wchar_t* key, std::span<const wchar_t* const> names,
    unsigned fallback) {
    wchar_t text[64]{};
    if (!ReadText(path, section, key, text)) return fallback;
    for (unsigned index = 0; index < names.size(); ++index) {
        if (_wcsicmp(text, names[index]) == 0) return index;
    }

    // Accept legacy numeric choices.
    unsigned numeric{};
    if (!ParseUnsigned(text, &numeric)) return fallback;
    return numeric;
}

float ReadFloat(const std::wstring& path, const wchar_t* section,
                const wchar_t* key, float fallback) {
    wchar_t text[64]{};
    if (!ReadText(path, section, key, text)) return fallback;

    const wchar_t* begin = text;
    while (std::iswspace(*begin)) ++begin;
    char ascii[64]{};
    std::size_t length = 0;
    while (*begin && !std::iswspace(*begin)) {
        if (*begin > 0x7F || length + 1 >= std::size(ascii)) return fallback;
        ascii[length++] = static_cast<char>(*begin++);
    }
    while (std::iswspace(*begin)) ++begin;
    if (*begin != L'\0' || length == 0) return fallback;

    float parsed{};
    const auto result = std::from_chars(ascii, ascii + length, parsed);
    if (result.ec != std::errc{} || result.ptr != ascii + length ||
        !std::isfinite(parsed)) {
        return fallback;
    }
    return parsed;
}

std::wstring FormatChoice(
    unsigned value, std::span<const wchar_t* const> names) {
    if (value >= names.size()) return std::to_wstring(value);
    return names[value];
}

std::wstring FormatBoolean(bool value) {
    return value ? L"On" : L"Off";
}

bool WriteValues(const std::wstring& path, const wchar_t* section,
                 std::span<const Entry> entries) {
    if (path.empty() || !section || entries.empty()) return false;

    AcquireSRWLockExclusive(&g_writeLock);
    bool saved = true;
    for (const Entry& entry : entries) {
        if (!entry.key ||
            !WritePrivateProfileStringW(
                section, entry.key, entry.value.c_str(), path.c_str())) {
            saved = false;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_writeLock);
    return saved;
}

} // namespace novafix::settings::ini
