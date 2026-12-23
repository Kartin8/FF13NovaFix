#pragma once

#include "game/titles/lightning_returns/ui/text_editor/editor.h"

#include <stddef.h>

namespace novafix::game::lr_text_editor::detail {

size_t UnicodeCharacterCount(const wchar_t* text, size_t len);
size_t TrimToMaximum(wchar_t* text, size_t len, size_t maximumCharacters);
bool WideToUtf8(const wchar_t* src, size_t srcLen,
                char* dst, size_t dstCap, size_t& outLen);
bool Utf8ToWide(const char* src, size_t srcLen,
                wchar_t* dst, size_t dstCap, size_t& outLen);
bool BuildNativeText(const NativeApi& api, const wchar_t* src, size_t srcLen,
                     char* dst, size_t dstCap, size_t& outLen);

} // namespace novafix::game::lr_text_editor::detail
