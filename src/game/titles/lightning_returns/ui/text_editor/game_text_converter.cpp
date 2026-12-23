#include "game/titles/lightning_returns/ui/text_editor/game_text_converter.h"

#include "game/titles/lightning_returns/ui/message_window.h"

#include <windows.h>

#include <string.h>

namespace novafix::game::lr_text_editor::detail {

size_t UnicodeCharacterCount(const wchar_t* text, size_t len) {
    size_t count = 0u;
    for (size_t i = 0u; i < len; ++i, ++count) {
        if (IS_HIGH_SURROGATE(text[i]) && i + 1u < len &&
            IS_LOW_SURROGATE(text[i + 1u])) {
            ++i;
        }
    }
    return count;
}

size_t TrimToMaximum(wchar_t* text, size_t len, size_t maximumCharacters) {
    size_t end = 0u;
    for (size_t count = 0u;
         end < len && count < maximumCharacters; ++count) {
        if (IS_HIGH_SURROGATE(text[end]) && end + 1u < len &&
            IS_LOW_SURROGATE(text[end + 1u])) {
            ++end;
        }
        ++end;
    }
    text[end] = L'\0';
    return end;
}

bool WideToUtf8(const wchar_t* src, size_t srcLen,
                char* dst, size_t dstCap, size_t& outLen) {
    outLen = 0u;
    if (!dst || dstCap == 0u) return false;
    dst[0] = '\0';
    if (!src || srcLen == 0u) return true;

    const int bytes = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, src, static_cast<int>(srcLen),
        nullptr, 0, nullptr, nullptr);
    if (bytes <= 0 || static_cast<size_t>(bytes) >= dstCap) return false;

    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, src, static_cast<int>(srcLen),
            dst, bytes, nullptr, nullptr) != bytes) {
        dst[0] = '\0';
        return false;
    }
    outLen = static_cast<size_t>(bytes);
    dst[outLen] = '\0';
    return true;
}

bool Utf8ToWide(const char* src, size_t srcLen,
                wchar_t* dst, size_t dstCap, size_t& outLen) {
    outLen = 0u;
    if (!dst || dstCap == 0u) return false;
    dst[0] = L'\0';
    if (!src || srcLen == 0u) return true;

    const int chars = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(srcLen),
        nullptr, 0);
    if (chars <= 0 || static_cast<size_t>(chars) >= dstCap) return false;

    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(srcLen),
            dst, chars) != chars) {
        dst[0] = L'\0';
        return false;
    }
    outLen = static_cast<size_t>(chars);
    dst[outLen] = L'\0';
    return true;
}

bool BuildNativeText(const NativeApi& /*api*/, const wchar_t* src,
                     size_t srcLen, char* dst, size_t dstCap, size_t& outLen) {
    outLen = 0u;
    if (!lr_message_window::Available() || !dst || dstCap == 0u) return false;
    dst[0] = '\0';
    if (!src || srcLen == 0u) return true;
    if (srcLen >= kMaxEditorWideUnits) return false;

    wchar_t temp[kMaxEditorWideUnits];
    memcpy(temp, src, srcLen * sizeof(wchar_t));
    temp[srcLen] = L'\0';

    const int bytes = lr_message_window::WideToGameText(nullptr, temp);
    if (bytes < 0 || static_cast<size_t>(bytes) >= dstCap) return false;
    if (bytes > 0 && lr_message_window::WideToGameText(dst, temp) != bytes) {
        dst[0] = '\0';
        return false;
    }
    outLen = static_cast<size_t>(bytes);
    dst[outLen] = '\0';
    return true;
}

} // namespace novafix::game::lr_text_editor::detail
