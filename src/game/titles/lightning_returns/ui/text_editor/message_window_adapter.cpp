#include "game/titles/lightning_returns/ui/text_editor/message_window_adapter.h"

#include "game/shared/crystal_language.h"
#include "game/titles/lightning_returns/ui/message_window.h"
#include "game/titles/lightning_returns/ui/prompt_mode_manager.h"
#include "game/titles/lightning_returns/ui/text_editor/game_text_converter.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

namespace novafix::game::lr_text_editor::detail {
namespace {

constexpr BYTE kConfirmGlyph[2] = {0xF1u, 0x40u};
constexpr BYTE kCancelGlyph[2] = {0xF1u, 0x41u};
constexpr BYTE kPauseGlyph[2] = {0xF1u, 0x44u};
constexpr uint16_t kMaximumNativeTextRows = 20u;
constexpr size_t kLongEditorSizingColumns = 30u;
constexpr unsigned kMaximumEmergencyBreaks = 8u;
constexpr size_t kNativeTextBufferCap = 2048u;
constexpr size_t kMaxLineGlyphs = 512u;

struct TextBuf {
    char data[kNativeTextBufferCap];
    size_t len;
};

void ClearBuf(TextBuf& buf) {
    buf.len = 0u;
    buf.data[0] = '\0';
}

bool AppendBytes(TextBuf& buf, const char* src, size_t count) {
    if (count > kNativeTextBufferCap - 1u - buf.len) return false;
    if (count > 0u) memcpy(buf.data + buf.len, src, count);
    buf.len += count;
    buf.data[buf.len] = '\0';
    return true;
}

bool AppendRepeatedByte(TextBuf& buf, char ch, size_t count) {
    if (count > kNativeTextBufferCap - 1u - buf.len) return false;
    if (count > 0u) memset(buf.data + buf.len, ch, count);
    buf.len += count;
    buf.data[buf.len] = '\0';
    return true;
}

bool InsertBytes(TextBuf& buf, size_t pos, const char* src, size_t count) {
    if (pos > buf.len || count > kNativeTextBufferCap - 1u - buf.len) {
        return false;
    }
    memmove(buf.data + pos + count, buf.data + pos, buf.len - pos + 1u);
    if (count > 0u) memcpy(buf.data + pos, src, count);
    buf.len += count;
    return true;
}

struct TextLayoutLine {
    const BYTE* start;      // +0x00
    uint16_t byteCount;     // +0x04
    BYTE pad_06[4];
    uint16_t width;         // +0x0A
    BYTE pad_0C[4];
};
static_assert(sizeof(TextLayoutLine) == 16u);
static_assert(offsetof(TextLayoutLine, start) == 0u);
static_assert(offsetof(TextLayoutLine, byteCount) == 4u);
static_assert(offsetof(TextLayoutLine, width) == 10u);

struct TextLayout {
    BYTE pad_00[214];
    uint16_t wrapWidth;     // +214
    BYTE pad_D8[118];
    uint16_t lineCount;     // +334
    const BYTE* source;     // +336
    TextLayoutLine lines[kMaximumNativeTextRows]; // +340
};
static_assert(offsetof(TextLayout, wrapWidth) == 214u);
static_assert(offsetof(TextLayout, lineCount) == 334u);
static_assert(offsetof(TextLayout, source) == 336u);
static_assert(offsetof(TextLayout, lines) == 340u);

struct TextLabel {
    BYTE pad_00[0xC4];
    TextLayout layout;      // +0xC4
};
static_assert(offsetof(TextLabel, layout) == 0xC4u);

struct GuiComponentRoot {
    BYTE pad_00[120];
    float scaleX;           // +120
    float scaleY;           // +124
    BYTE pad_80[36];
    uint32_t dirtyFlags;    // +164
};
static_assert(offsetof(GuiComponentRoot, scaleX) == 120u);
static_assert(offsetof(GuiComponentRoot, scaleY) == 124u);
static_assert(offsetof(GuiComponentRoot, dirtyFlags) == 164u);

struct MessageWindowProduct {
    void** vtable;          // +0x00 (slot 79 = Open, slot 80 = Close)
    BYTE pad_04[48];
    GuiComponentRoot* root; // +52
    uint32_t flags;         // +56
    BYTE pad_3C[144];
    TextLabel* label;       // +204
    BYTE pad_D0[8];
    BYTE textStorage[sizeof(void*)]; // +216 (native string subobject)
};
static_assert(offsetof(MessageWindowProduct, root) == 52u);
static_assert(offsetof(MessageWindowProduct, flags) == 56u);
static_assert(offsetof(MessageWindowProduct, label) == 204u);
static_assert(offsetof(MessageWindowProduct, textStorage) == 216u);

struct OverlongLine {
    size_t sourceOffset;
    uint16_t byteCount;
    uint16_t width;
};

enum class LayoutMeasure { Size, FirstLine, Overflow };

struct InputLayout {
    uint16_t rows;
    uint16_t maximumWidth;
    uint16_t firstLineWidth;
    OverlongLine overlong;
};

struct LocalizedText {
    const wchar_t* done;
    const wchar_t* cancel;
};

// Ordered by settings::InterfaceLanguage (English at index 0).
constexpr LocalizedText kLocalizedText[8] = {
    {L"Done", L"Cancel"},                                     // English
    {L"\x5B8C\x4E86", L"\x30AD\x30E3\x30F3\x30BB\x30EB"},     // Japanese
    {L"Fertig", L"Abbrechen"},                                // German
    {L"Terminer", L"Annuler"},                                // French
    {L"Fine", L"Annulla"},                                    // Italian
    {L"Listo", L"Cancelar"},                                  // Spanish
    {L"\xC644\xB8CC", L"\xCDE8\xC18C"},                       // Korean
    {L"\x5B8C\x6210", L"\x53D6\x6D88"},                       // Traditional Chinese
};

const LocalizedText& CurrentLocalizedText() {
    return LookupByNativeLanguageId(
        kLocalizedText, lr_message_window::Language());
}

size_t BuildSizingInputWide(size_t maximumCharacters,
                            wchar_t* out, size_t outCap) {
    size_t len = 0u;
    for (size_t i = 0u; i < maximumCharacters; ++i) {
        if (i != 0u && maximumCharacters > kLongEditorSizingColumns &&
            i % kLongEditorSizingColumns == 0u) {
            if (len + 1u >= outCap) break;
            out[len++] = L'\n';
        }
        if (len + 1u >= outCap) break;
        out[len++] = L'W';
    }
    out[len] = L'\0';
    return len;
}

bool AppendNativeWide(const NativeApi& api, TextBuf& dst,
                      const wchar_t* src) {
    if (!src) return false;
    const size_t srcLen = wcslen(src);
    if (srcLen == 0u) return true;
    char converted[256];
    size_t convertedLen = 0u;
    if (!BuildNativeText(api, src, srcLen, converted, sizeof(converted),
                         convertedLen)) {
        return false;
    }
    return AppendBytes(dst, converted, convertedLen);
}

bool AppendControlGlyph(TextBuf& dst, const BYTE (&glyph)[2]) {
    return AppendBytes(dst, reinterpret_cast<const char*>(glyph), 2u);
}

bool BuildEditorNativeText(
    const NativeApi& api, size_t currentCharacters, size_t maximumCharacters,
    const TextBuf& inputText, uint16_t paddingRows,
    TextBuf& text, size_t& footerOffset) {
    ClearBuf(text);
    footerOffset = 0u;
    if (!AppendBytes(text, inputText.data, inputText.len) ||
        !AppendRepeatedByte(text, '\n',
                            static_cast<size_t>(paddingRows) + 2u)) {
        return false;
    }
    footerOffset = text.len;

    const LocalizedText& localized = CurrentLocalizedText();
    const input::NativePromptMode promptMode = lr_prompts::CurrentMode();
    if (!AppendControlGlyph(text, kConfirmGlyph) ||
        !AppendNativeWide(api, text, L" ") ||
        !AppendNativeWide(api, text, localized.done) ||
        !AppendNativeWide(api, text, L"     ") ||
        !AppendControlGlyph(
            text, promptMode == input::NativePromptMode::Controller
                      ? kCancelGlyph
                      : kPauseGlyph) ||
        !AppendNativeWide(api, text, L" ") ||
        !AppendNativeWide(api, text, localized.cancel)) {
        return false;
    }

    wchar_t counterWide[48];
    const int counterLen = swprintf(
        counterWide, sizeof(counterWide) / sizeof(counterWide[0]),
        L"\n%u / %u",
        static_cast<unsigned>(currentCharacters),
        static_cast<unsigned>(maximumCharacters));
    if (counterLen <= 0) return false;
    return AppendNativeWide(api, text, counterWide);
}

bool ProductLabel(void* productPtr, TextLabel*& label) {
    label = nullptr;
    if (!productPtr) return false;
    label = static_cast<MessageWindowProduct*>(productPtr)->label;
    return label != nullptr;
}

bool AssignProductText(const NativeApi& api, void* productPtr, TextLabel* label,
                       const TextBuf& text) {
    if (!api.gameStringAssign || !api.textLabelWrapper) return false;
    auto* const product = static_cast<MessageWindowProduct*>(productPtr);
    api.gameStringAssign(product->textStorage, text.data);
    api.textLabelWrapper(label, product->textStorage);
    return true;
}

bool ReadInputLayout(const TextLabel* label, size_t footerOffset,
                     LayoutMeasure measure, InputLayout& result,
                     uint16_t wrapWidth = 0u) {
    result = {};
    const TextLayout& layout = label->layout;
    if (!layout.source || layout.lineCount == 0u ||
        layout.lineCount > kMaximumNativeTextRows ||
        footerOffset > kNativeTextBufferCap) {
        return false;
    }

    const BYTE* const footer = layout.source + footerOffset;
    for (uint16_t line = 0u; line < layout.lineCount; ++line) {
        if (layout.lines[line].start != footer) continue;
        if (line < 2u) return false;

        result.rows = static_cast<uint16_t>(line - 1u);
        if (measure == LayoutMeasure::Size) {
            for (uint16_t i = 0u; i <= line; ++i) {
                if (layout.lines[i].width > result.maximumWidth) {
                    result.maximumWidth = layout.lines[i].width;
                }
            }
            if (!result.maximumWidth) return false;
        } else {
            for (uint16_t i = 0u; i < result.rows; ++i) {
                const TextLayoutLine& entry = layout.lines[i];
                if (!entry.start || entry.start < layout.source ||
                    entry.start > footer ||
                    static_cast<size_t>(footer - entry.start) <
                        entry.byteCount) {
                    return false;
                }
                if (i == 0u) result.firstLineWidth = entry.width;
                if (measure == LayoutMeasure::Overflow && wrapWidth &&
                    entry.width > wrapWidth && !result.overlong.width) {
                    result.overlong.sourceOffset =
                        static_cast<size_t>(entry.start - layout.source);
                    result.overlong.byteCount = entry.byteCount;
                    result.overlong.width = entry.width;
                }
            }
        }
        return result.rows != 0u;
    }
    return false;
}

bool SetNativeWrapWidth(TextLabel* label, uint16_t width) {
    if (!label || !width) return false;
    label->layout.wrapWidth = width;
    return true;
}

bool MeasureInputWidth(
    const NativeApi& api, void* product, TextLabel* label,
    size_t currentCharacters, size_t maximumCharacters,
    const TextBuf& inputText, size_t begin, size_t end,
    uint16_t wrapWidth, uint16_t& width) {
    width = 0u;
    if (begin >= end || end > inputText.len) return false;

    TextBuf sample;
    ClearBuf(sample);
    if (!AppendBytes(sample, inputText.data + begin, end - begin)) {
        return false;
    }

    TextBuf editorText;
    size_t footerOffset = 0u;
    if (!SetNativeWrapWidth(label, UINT16_MAX) ||
        !BuildEditorNativeText(
            api, currentCharacters, maximumCharacters, sample, 0u,
            editorText, footerOffset) ||
        !AssignProductText(api, product, label, editorText)) {
        SetNativeWrapWidth(label, wrapWidth);
        return false;
    }
    InputLayout measurement;
    const bool measured = ReadInputLayout(
        label, footerOffset, LayoutMeasure::FirstLine, measurement);
    width = measurement.firstLineWidth;
    return SetNativeWrapWidth(label, wrapWidth) && measured && width != 0u;
}

bool InsertEmergencyBreak(
    const NativeApi& api, const EditorState& state, TextLabel* label,
    size_t currentCharacters, TextBuf& inputText,
    const OverlongLine& line, size_t& cursorOffset) {
    const uint16_t wrapWidth = state.wrapWidth;
    if (!line.byteCount || line.width <= wrapWidth ||
        line.sourceOffset >= inputText.len) {
        return false;
    }
    const size_t lineEnd = line.sourceOffset + line.byteCount;
    if (lineEnd > inputText.len) return false;

    size_t glyphs[kMaxLineGlyphs];
    size_t glyphCount = 0u;
    for (size_t offset = line.sourceOffset; offset < lineEnd;) {
        const BYTE first = static_cast<BYTE>(inputText.data[offset]);
        if (first == '\n' || first == '\0') break;
        if (glyphCount >= kMaxLineGlyphs) return false;
        glyphs[glyphCount++] = offset;
        offset += (first & 0x80u) != 0u ? 2u : 1u;
        if (offset > lineEnd) return false;
    }
    if (glyphCount < 2u) return false;

    size_t first = 1u;
    size_t last = glyphCount - 1u;
    size_t splitGlyph = 1u;
    while (first <= last) {
        const size_t candidate = first + (last - first) / 2u;
        uint16_t width = 0u;
        if (!MeasureInputWidth(
                api, state.product, label, currentCharacters,
                state.maximumCharacters, inputText, line.sourceOffset,
                glyphs[candidate], wrapWidth, width)) {
            return false;
        }
        if (width <= wrapWidth) {
            splitGlyph = candidate;
            first = candidate + 1u;
        } else {
            if (candidate == 1u) break;
            last = candidate - 1u;
        }
    }

    const size_t splitOffset = glyphs[splitGlyph];
    const char newline = '\n';
    if (!InsertBytes(inputText, splitOffset, &newline, 1u)) return false;
    if (splitOffset <= cursorOffset) ++cursorOffset;
    return true;
}

bool InsertCursor(const NativeApi& api, const EditorState& state,
                  size_t currentCharacters, TextBuf& inputText,
                  size_t cursorOffset) {
    if (currentCharacters >= state.maximumCharacters) return true;
    char cursorBytes[16];
    size_t cursorLen = 0u;
    if (!BuildNativeText(
            api, state.cursorVisible ? L"_" : L" ", 1u,
            cursorBytes, sizeof(cursorBytes), cursorLen) ||
        cursorLen == 0u) {
        return false;
    }
    return InsertBytes(inputText, cursorOffset, cursorBytes, cursorLen);
}

struct LayoutCache {
    void* product;
    wchar_t text[kMaxEditorWideUnits];
    size_t textLen;
    size_t cursor;
    input::NativePromptMode promptMode;
    int language;
    size_t currentCharacters;
    TextBuf wrappedInput;
    size_t cursorOffset;
    uint16_t paddingRows;
    bool valid;
};

LayoutCache g_layoutCache;

void InvalidateLayoutCache(void* product = nullptr) {
    if (!product || g_layoutCache.product == product) {
        g_layoutCache.valid = false;
        g_layoutCache.product = nullptr;
    }
}

} // namespace

bool RefreshProduct(const NativeApi& api, const EditorState& state) {
    if (!state.product || !api.gameStringAssign || !api.textLabelWrapper ||
        !state.reservedInputRows) {
        return false;
    }

    TextLabel* label = nullptr;
    if (!ProductLabel(state.product, label)) return false;

    const input::NativePromptMode promptMode = lr_prompts::CurrentMode();
    const int language = lr_message_window::Language();
    const bool cacheHit =
        g_layoutCache.valid &&
        g_layoutCache.product == state.product &&
        g_layoutCache.textLen == state.textLen &&
        g_layoutCache.cursor == state.cursor &&
        g_layoutCache.promptMode == promptMode &&
        g_layoutCache.language == language &&
        memcmp(g_layoutCache.text, state.text,
               state.textLen * sizeof(wchar_t)) == 0;

    TextBuf inputText;
    size_t currentCharacters = 0u;
    size_t cursorOffset = 0u;
    uint16_t paddingRows = 0u;
    TextBuf editorText;
    size_t footerOffset = 0u;

    if (cacheHit) {
        inputText = g_layoutCache.wrappedInput;
        currentCharacters = g_layoutCache.currentCharacters;
        cursorOffset = g_layoutCache.cursorOffset;
        paddingRows = g_layoutCache.paddingRows;
    } else {
        if (!SetNativeWrapWidth(label, state.wrapWidth)) return false;
        currentCharacters = UnicodeCharacterCount(state.text, state.textLen);
        ClearBuf(inputText);
        if (!BuildNativeText(api, state.text, state.textLen,
                             inputText.data, sizeof(inputText.data),
                             inputText.len)) {
            InvalidateLayoutCache(state.product);
            return false;
        }

        char cursorPrefix[kNativeTextBufferCap];
        size_t cursorPrefixLen = 0u;
        if (!BuildNativeText(api, state.text, state.cursor,
                             cursorPrefix, sizeof(cursorPrefix),
                             cursorPrefixLen)) {
            InvalidateLayoutCache(state.product);
            return false;
        }
        cursorOffset = cursorPrefixLen;

        InputLayout layout;
        unsigned emergencyBreaks = 0u;
        for (;;) {
            if (!BuildEditorNativeText(
                    api, currentCharacters, state.maximumCharacters,
                    inputText, 0u, editorText, footerOffset) ||
                !AssignProductText(api, state.product, label, editorText) ||
                !ReadInputLayout(label, footerOffset, LayoutMeasure::Overflow,
                                 layout, state.wrapWidth)) {
                InvalidateLayoutCache(state.product);
                return false;
            }
            if (!layout.overlong.width) break;
            if (emergencyBreaks++ >= kMaximumEmergencyBreaks ||
                !InsertEmergencyBreak(
                    api, state, label, currentCharacters, inputText,
                    layout.overlong, cursorOffset)) {
                InvalidateLayoutCache(state.product);
                return false;
            }
        }
        paddingRows = layout.rows < state.reservedInputRows
            ? static_cast<uint16_t>(state.reservedInputRows - layout.rows)
            : 0u;

        g_layoutCache.product = state.product;
        memcpy(g_layoutCache.text, state.text,
               (state.textLen + 1u) * sizeof(wchar_t));
        g_layoutCache.textLen = state.textLen;
        g_layoutCache.cursor = state.cursor;
        g_layoutCache.promptMode = promptMode;
        g_layoutCache.language = language;
        g_layoutCache.currentCharacters = currentCharacters;
        g_layoutCache.wrappedInput = inputText;
        g_layoutCache.cursorOffset = cursorOffset;
        g_layoutCache.paddingRows = paddingRows;
        g_layoutCache.valid = true;
    }

    if (!InsertCursor(api, state, currentCharacters, inputText,
                      cursorOffset)) {
        return false;
    }
    const uint32_t visualWrapWidth =
        static_cast<uint32_t>(state.wrapWidth) +
        (currentCharacters < state.maximumCharacters ? state.cursorWidth : 0u);
    if (visualWrapWidth > UINT16_MAX ||
        !SetNativeWrapWidth(label, static_cast<uint16_t>(visualWrapWidth))) {
        return false;
    }

    return BuildEditorNativeText(
               api, currentCharacters, state.maximumCharacters,
               inputText, paddingRows, editorText, footerOffset) &&
        AssignProductText(api, state.product, label, editorText);
}

bool SuppressProductVisuals(EditorState& state, bool suppress) {
    if (!state.product) return false;
    if (state.visualsSuppressed == suppress) return true;

    auto* const product = static_cast<MessageWindowProduct*>(state.product);
    GuiComponentRoot* const root = product->root;
    if (!root) return false;

    if (suppress) {
        state.visibleScaleX = root->scaleX;
        state.visibleScaleY = root->scaleY;
        root->scaleX = 0.0f;
        root->scaleY = 0.0f;
    } else {
        root->scaleX = state.visibleScaleX;
        root->scaleY = state.visibleScaleY;
    }
    root->dirtyFlags |= 4u;
    state.visualsSuppressed = suppress;
    return true;
}

void CloseProduct(void* productPtr) {
    InvalidateLayoutCache(productPtr);
    (void)lr_message_window::Close(productPtr);
}

bool CreateProduct(const NativeApi& api, EditorState& state) {
    InvalidateLayoutCache();

    wchar_t sizingWide[kMaxEditorWideUnits];
    const size_t sizingWideLen = BuildSizingInputWide(
        state.maximumCharacters, sizingWide,
        sizeof(sizingWide) / sizeof(sizingWide[0]));

    TextBuf sizingInput;
    ClearBuf(sizingInput);
    if (!BuildNativeText(api, sizingWide, sizingWideLen,
                         sizingInput.data, sizeof(sizingInput.data),
                         sizingInput.len)) {
        return false;
    }

    TextBuf native;
    size_t footerOffset = 0u;
    if (!BuildEditorNativeText(
            api, state.maximumCharacters, state.maximumCharacters,
            sizingInput, 0u, native, footerOffset)) {
        return false;
    }

    state.product = lr_message_window::CreateRawSystemMessage(native.data);
    if (!state.product) return false;

    auto* const product = static_cast<MessageWindowProduct*>(state.product);
    TextLabel* label = nullptr;
    InputLayout sizingLayout;
    if (!ProductLabel(state.product, label) ||
        !ReadInputLayout(label, footerOffset, LayoutMeasure::Size,
                         sizingLayout) ||
        !SetNativeWrapWidth(label, sizingLayout.maximumWidth)) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }
    state.reservedInputRows = sizingLayout.rows;
    state.wrapWidth = sizingLayout.maximumWidth;

    TextBuf cursorInput;
    ClearBuf(cursorInput);
    TextBuf cursorNative;
    size_t cursorFooterOffset = 0u;
    InputLayout cursorLayout;
    if (!BuildNativeText(api, L"_", 1u, cursorInput.data,
                         sizeof(cursorInput.data), cursorInput.len) ||
        !BuildEditorNativeText(
            api, 0u, state.maximumCharacters, cursorInput, 0u,
            cursorNative, cursorFooterOffset) ||
        !AssignProductText(api, state.product, label, cursorNative) ||
        !ReadInputLayout(label, cursorFooterOffset, LayoutMeasure::FirstLine,
                         cursorLayout) ||
        !cursorLayout.firstLineWidth) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }
    state.cursorWidth = cursorLayout.firstLineWidth;
    if (!RefreshProduct(api, state)) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }

    product->flags &= ~8u;
    lr_message_window::SetLayer(state.product, 2);
    if (!product->vtable) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }

    using OpenGuiProductFn = void (__thiscall*)(void*, int, int);
    const auto open = reinterpret_cast<OpenGuiProductFn>(product->vtable[79]);
    if (!open) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }

    product->flags |= 0x80u;
    open(state.product, 0, 1);
    return true;
}

} // namespace novafix::game::lr_text_editor::detail
