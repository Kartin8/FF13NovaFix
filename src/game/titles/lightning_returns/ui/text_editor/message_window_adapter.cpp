#include "game/titles/lightning_returns/ui/text_editor/message_window_adapter.h"

#include "diagnostics/log.h"
#include "game/shared/crystal_language.h"
#include "game/titles/lightning_returns/ui/prompt_mode_manager.h"
#include "game/titles/lightning_returns/ui/text_editor/game_text_converter.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace novafix::game::lr_text_editor::detail {
namespace {

constexpr std::array<unsigned char, 2> kConfirmGlyph{{0xF1u, 0x40u}};
constexpr std::array<unsigned char, 2> kCancelGlyph{{0xF1u, 0x41u}};
constexpr std::array<unsigned char, 2> kPauseGlyph{{0xF1u, 0x44u}};
constexpr std::uint16_t kMaximumNativeTextRows = 20u;
constexpr std::size_t kLongEditorSizingColumns = 30u;
constexpr unsigned kMaximumEmergencyBreaks = 8u;

struct TextLayoutLine {
    const std::byte* start;     // +0x00
    std::uint16_t byteCount;    // +0x04
    BYTE pad_06[4];
    std::uint16_t width;        // +0x0A
    BYTE pad_0C[4];
};
static_assert(sizeof(TextLayoutLine) == 16u);
static_assert(offsetof(TextLayoutLine, start) == 0u);
static_assert(offsetof(TextLayoutLine, byteCount) == 4u);
static_assert(offsetof(TextLayoutLine, width) == 10u);

struct TextLayout {
    BYTE pad_00[214];
    std::uint16_t wrapWidth;    // +214
    BYTE pad_D8[118];
    std::uint16_t lineCount;    // +334
    const std::byte* source;    // +336
    TextLayoutLine lines[kMaximumNativeTextRows]; // +340
};
static_assert(offsetof(TextLayout, wrapWidth) == 214u);
static_assert(offsetof(TextLayout, lineCount) == 334u);
static_assert(offsetof(TextLayout, source) == 336u);
static_assert(offsetof(TextLayout, lines) == 340u);

struct TextLabel {
    BYTE pad_00[0xC4];
    TextLayout layout;          // +0xC4
};
static_assert(offsetof(TextLabel, layout) == 0xC4u);

struct GuiComponentRoot {
    BYTE pad_00[120];
    float scaleX;               // +120
    float scaleY;               // +124
    BYTE pad_80[36];
    std::uint32_t dirtyFlags;   // +164
};
static_assert(offsetof(GuiComponentRoot, scaleX) == 120u);
static_assert(offsetof(GuiComponentRoot, scaleY) == 124u);
static_assert(offsetof(GuiComponentRoot, dirtyFlags) == 164u);

struct MessageWindowProduct {
    void** vtable;              // +0x00 (slot 79 = Open, slot 80 = Close)
    BYTE pad_04[48];
    GuiComponentRoot* root;     // +52
    std::uint32_t flags;        // +56
    BYTE pad_3C[144];
    TextLabel* label;           // +204
    BYTE pad_D0[8];
    BYTE textStorage[sizeof(void*)]; // +216 (native string subobject)
};
static_assert(offsetof(MessageWindowProduct, root) == 52u);
static_assert(offsetof(MessageWindowProduct, flags) == 56u);
static_assert(offsetof(MessageWindowProduct, label) == 204u);
static_assert(offsetof(MessageWindowProduct, textStorage) == 216u);

struct OverlongLine {
    std::size_t sourceOffset{};
    std::uint16_t byteCount{};
    std::uint16_t width{};
};

enum class LayoutMeasure { Size, FirstLine, Overflow };

struct InputLayout {
    std::uint16_t rows{};
    std::uint16_t maximumWidth{};
    std::uint16_t firstLineWidth{};
    OverlongLine overlong;
};

struct LocalizedText {
    const wchar_t* done;
    const wchar_t* cancel;
};

// Ordered by settings::InterfaceLanguage (English at index 0).
constexpr std::array<LocalizedText, 8> kLocalizedText{{
    {L"Done", L"Cancel"},                                     // English
    {L"\x5B8C\x4E86", L"\x30AD\x30E3\x30F3\x30BB\x30EB"},     // Japanese
    {L"Fertig", L"Abbrechen"},                                // German
    {L"Terminer", L"Annuler"},                                // French
    {L"Fine", L"Annulla"},                                    // Italian
    {L"Listo", L"Cancelar"},                                  // Spanish
    {L"\xC644\xB8CC", L"\xCDE8\xC18C"},                       // Korean
    {L"\x5B8C\x6210", L"\x53D6\x6D88"},                       // Traditional Chinese
}};

const LocalizedText& CurrentLocalizedText(const NativeApi& api) {
    const int language = api.gameLanguage ? api.gameLanguage() : 1;
    return LookupByNativeLanguageId(kLocalizedText, language);
}

std::wstring SizingInputText(std::size_t maximumCharacters) {
    std::wstring sizing;
    sizing.reserve(maximumCharacters + 2u);
    for (std::size_t index = 0u; index < maximumCharacters; ++index) {
        if (index && maximumCharacters > kLongEditorSizingColumns &&
            index % kLongEditorSizingColumns == 0u) {
            sizing += L'\n';
        }
        sizing += L'W';
    }
    return sizing;
}

bool AppendNativeText(
    const NativeApi& api, std::vector<char>& destination,
    std::wstring_view source) {
    std::vector<char> converted;
    if (!BuildNativeText(api, source, converted) || converted.empty()) {
        return false;
    }
    destination.insert(destination.end(), converted.begin(),
                       converted.end() - 1u);
    return true;
}

void AppendControlGlyph(
    std::vector<char>& destination,
    const std::array<unsigned char, 2>& glyph) {
    destination.push_back(static_cast<char>(glyph[0]));
    destination.push_back(static_cast<char>(glyph[1]));
}

bool BuildEditorNativeText(
    const NativeApi& api, std::size_t currentCharacters,
    std::size_t maximumCharacters,
    const std::vector<char>& inputText, std::uint16_t paddingRows,
    std::vector<char>& text, std::size_t& footerOffset) {
    text.clear();
    footerOffset = 0u;
    if (inputText.empty()) return false;
    text.insert(text.end(), inputText.begin(), inputText.end() - 1u);
    text.insert(text.end(), paddingRows, '\n');
    text.push_back('\n');
    text.push_back('\n');
    footerOffset = text.size();

    const LocalizedText& localized = CurrentLocalizedText(api);
    const input::NativePromptMode promptMode = lr_prompts::CurrentMode();
    AppendControlGlyph(text, kConfirmGlyph);
    std::wstring done = L" ";
    done += localized.done;
    done += L"     ";
    if (!AppendNativeText(api, text, done)) return false;

    std::wstring cancel = L" ";
    AppendControlGlyph(
        text, promptMode == input::NativePromptMode::Controller
                  ? kCancelGlyph
                  : kPauseGlyph);
    cancel += localized.cancel;
    cancel += L"\n";
    cancel += std::to_wstring(currentCharacters);
    cancel += L" / ";
    cancel += std::to_wstring(maximumCharacters);
    if (!AppendNativeText(api, text, cancel)) return false;

    text.push_back('\0');
    return true;
}

bool ProductLabel(void* productPtr, TextLabel*& label) {
    label = nullptr;
    if (!productPtr) return false;
    auto* const product = static_cast<MessageWindowProduct*>(productPtr);
    label = product->label;
    return label != nullptr;
}

bool AssignProductText(const NativeApi& api, void* productPtr, TextLabel* label,
                       const std::vector<char>& text) {
    if (!api.gameStringAssign || !api.textLabelWrapper || text.empty()) {
        return false;
    }

    auto* const product = static_cast<MessageWindowProduct*>(productPtr);
    api.gameStringAssign(product->textStorage, text.data());
    api.textLabelWrapper(label, product->textStorage);
    return true;
}

bool ReadInputLayout(const TextLabel* label, std::size_t footerOffset,
                     LayoutMeasure measure, InputLayout& result,
                     std::uint16_t wrapWidth = 0u) {
    result = {};
    const TextLayout& layout = label->layout;
    if (!layout.source || layout.lineCount == 0u ||
        layout.lineCount > kMaximumNativeTextRows ||
        footerOffset > 8192u) {
        return false;
    }

    const std::byte* const footer = layout.source + footerOffset;
    for (std::uint16_t line = 0u; line < layout.lineCount; ++line) {
        if (layout.lines[line].start != footer) continue;

        // The editor deliberately leaves one empty native row between
        // the input and its footer controls.
        if (line < 2u) return false;
        result.rows = static_cast<std::uint16_t>(line - 1u);
        if (measure == LayoutMeasure::Size) {
            // The wrap limit also governs Done/Cancel; include its localized width.
            for (std::uint16_t layoutLine = 0u; layoutLine <= line; ++layoutLine) {
                if (layout.lines[layoutLine].width > result.maximumWidth) {
                    result.maximumWidth = layout.lines[layoutLine].width;
                }
            }
            if (!result.maximumWidth) return false;
        } else {
            for (std::uint16_t inputLine = 0u; inputLine < result.rows; ++inputLine) {
                const TextLayoutLine& entry = layout.lines[inputLine];
                if (!entry.start || entry.start < layout.source ||
                    entry.start > footer ||
                    static_cast<std::size_t>(footer - entry.start) <
                        entry.byteCount) {
                    return false;
                }
                if (inputLine == 0u) {
                    result.firstLineWidth = entry.width;
                }
                if (measure == LayoutMeasure::Overflow && wrapWidth &&
                    entry.width > wrapWidth && !result.overlong.width) {
                    result.overlong.sourceOffset =
                        static_cast<std::size_t>(entry.start - layout.source);
                    result.overlong.byteCount = entry.byteCount;
                    result.overlong.width = entry.width;
                }
            }
        }
        return result.rows != 0u;
    }
    return false;
}

bool SetNativeWrapWidth(TextLabel* label, std::uint16_t width) {
    if (!label || !width) return false;
    label->layout.wrapWidth = width;
    return true;
}

bool MeasureInputWidth(
    const NativeApi& api, void* product, TextLabel* label,
    std::size_t currentCharacters, std::size_t maximumCharacters,
    const std::vector<char>& inputText, std::size_t begin,
    std::size_t end, std::uint16_t wrapWidth,
    std::uint16_t& width) {
    width = 0u;
    if (begin >= end || end > inputText.size()) return false;

    std::vector<char> sample(
        inputText.begin() + static_cast<std::ptrdiff_t>(begin),
        inputText.begin() + static_cast<std::ptrdiff_t>(end));
    sample.push_back('\0');
    std::vector<char> editorText;
    std::size_t footerOffset{};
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
    std::size_t currentCharacters, std::vector<char>& inputText,
    const OverlongLine& line, std::size_t& cursorOffset) {
    const std::uint16_t wrapWidth = state.wrapWidth;
    if (!line.byteCount || line.width <= wrapWidth ||
        line.sourceOffset >= inputText.size()) {
        return false;
    }
    const std::size_t lineEnd = line.sourceOffset + line.byteCount;
    if (lineEnd >= inputText.size()) return false;

    std::vector<std::size_t> glyphs;
    for (std::size_t offset = line.sourceOffset; offset < lineEnd;) {
        const unsigned char first =
            static_cast<unsigned char>(inputText[offset]);
        if (first == '\n' || first == '\0') break;
        glyphs.push_back(offset);
        offset += (first & 0x80u) != 0u ? 2u : 1u;
        if (offset > lineEnd) return false;
    }
    if (glyphs.size() < 2u) return false;

    std::size_t first = 1u;
    std::size_t last = glyphs.size() - 1u;
    std::size_t splitGlyph = 1u;
    while (first <= last) {
        const std::size_t candidate = first + (last - first) / 2u;
        std::uint16_t width{};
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
    const std::size_t splitOffset = glyphs[splitGlyph];
    inputText.insert(
        inputText.begin() + static_cast<std::ptrdiff_t>(splitOffset), '\n');
    if (splitOffset <= cursorOffset) ++cursorOffset;
    return true;
}

bool InsertCursor(const NativeApi& api, const EditorState& state,
                  std::vector<char>& inputText,
                  std::size_t cursorOffset) {
    if (UnicodeCharacterCount(state.text) >= state.maximumCharacters) {
        return true;
    }
    std::vector<char> cursor;
    if (!BuildNativeText(
            api, state.cursorVisible ? L"_" : L" ", cursor) ||
        cursor.empty() || cursorOffset >= inputText.size()) {
        return false;
    }
    inputText.insert(
        inputText.begin() + static_cast<std::ptrdiff_t>(cursorOffset),
        cursor.begin(), cursor.end() - 1u);
    return true;
}

struct LayoutCache {
    void* product{};
    std::wstring text;
    std::size_t cursor{};
    input::NativePromptMode promptMode{input::NativePromptMode::Unknown};
    int language{-1};
    std::size_t currentCharacters{};
    std::vector<char> wrappedInput;
    std::size_t cursorOffset{};
    std::uint16_t paddingRows{};
    bool valid{};
};

LayoutCache g_layoutCache;

void InvalidateLayoutCache(void* product = nullptr) {
    if (!product || g_layoutCache.product == product) {
        g_layoutCache = {};
    }
}

} // namespace

bool RefreshProduct(const NativeApi& api, const EditorState& state) {
    if (!state.product || !api.gameStringAssign ||
        !api.textLabelWrapper ||
        !state.reservedInputRows) {
        return false;
    }

    TextLabel* label{};
    if (!ProductLabel(state.product, label)) return false;

    const input::NativePromptMode promptMode = lr_prompts::CurrentMode();
    const int language = api.gameLanguage ? api.gameLanguage() : 1;
    const bool cacheHit =
        g_layoutCache.valid &&
        g_layoutCache.product == state.product &&
        g_layoutCache.text == state.text &&
        g_layoutCache.cursor == state.cursor &&
        g_layoutCache.promptMode == promptMode &&
        g_layoutCache.language == language;

    std::vector<char> inputText;
    std::size_t currentCharacters{};
    std::size_t cursorOffset{};
    std::uint16_t paddingRows{};
    std::vector<char> editorText;
    std::size_t footerOffset{};

    if (cacheHit) {
        // Cursor blink fast-path: skip re-converting, overflow probing, and binary search.
        inputText = g_layoutCache.wrappedInput;
        currentCharacters = g_layoutCache.currentCharacters;
        cursorOffset = g_layoutCache.cursorOffset;
        paddingRows = g_layoutCache.paddingRows;
    } else {
        if (!SetNativeWrapWidth(label, state.wrapWidth)) return false;
        currentCharacters = UnicodeCharacterCount(state.text);
        if (!BuildNativeText(api, state.text, inputText)) {
            InvalidateLayoutCache(state.product);
            return false;
        }
        std::vector<char> cursorPrefix;
        if (!BuildNativeText(
                api, std::wstring_view(state.text).substr(0u, state.cursor),
                cursorPrefix) || cursorPrefix.empty()) {
            InvalidateLayoutCache(state.product);
            return false;
        }
        cursorOffset = cursorPrefix.size() - 1u;
        InputLayout layout;
        unsigned emergencyBreaks{};
        for (;;) {
            if (!BuildEditorNativeText(
                    api, currentCharacters, state.maximumCharacters,
                    inputText, 0u, editorText,
                    footerOffset) ||
                !AssignProductText(api, state.product, label, editorText)) {
                InvalidateLayoutCache(state.product);
                return false;
            }

            if (!ReadInputLayout(
                    label, footerOffset, LayoutMeasure::Overflow, layout,
                    state.wrapWidth)) {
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
            ? static_cast<std::uint16_t>(
                  state.reservedInputRows - layout.rows)
            : 0u;
        g_layoutCache.product = state.product;
        g_layoutCache.text = state.text;
        g_layoutCache.cursor = state.cursor;
        g_layoutCache.promptMode = promptMode;
        g_layoutCache.language = language;
        g_layoutCache.currentCharacters = currentCharacters;
        g_layoutCache.wrappedInput = inputText;
        g_layoutCache.cursorOffset = cursorOffset;
        g_layoutCache.paddingRows = paddingRows;
        g_layoutCache.valid = true;
    }

    if (!InsertCursor(api, state, inputText, cursorOffset)) {
        return false;
    }
    const std::uint32_t visualWrapWidth =
        static_cast<std::uint32_t>(state.wrapWidth) +
        (currentCharacters < state.maximumCharacters
             ? state.cursorWidth
             : 0u);
    if (visualWrapWidth > UINT16_MAX ||
        !SetNativeWrapWidth(
            label, static_cast<std::uint16_t>(visualWrapWidth))) {
        return false;
    }

    return BuildEditorNativeText(
               api, currentCharacters, state.maximumCharacters,
               inputText, paddingRows, editorText,
               footerOffset) &&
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
    if (!productPtr) return;
    auto* const product = static_cast<MessageWindowProduct*>(productPtr);
    if (!product->vtable) return;
    using CloseGuiProductFn = int (__thiscall*)(void*, int);
    const auto close = reinterpret_cast<CloseGuiProductFn>(product->vtable[80]);
    if (close) close(productPtr, 0);
}

bool CreateProduct(const NativeApi& api, EditorState& state) {
    InvalidateLayoutCache();
    // Size SystemMessage once with fixed rows of wide glyphs; use the measured
    // width as the live text's native wrap limit.
    const std::wstring sizingText =
        SizingInputText(state.maximumCharacters);
    std::vector<char> sizingInput;
    if (!BuildNativeText(api, sizingText, sizingInput)) {
        return false;
    }
    std::vector<char> native;
    std::size_t footerOffset{};
    if (!BuildEditorNativeText(
            api, state.maximumCharacters, state.maximumCharacters,
            sizingInput, 0u, native,
            footerOffset)) {
        return false;
    }

    state.product = api.createSystemMessage(native.data(), nullptr, 0, 0);
    if (!state.product) return false;

    auto* const product = static_cast<MessageWindowProduct*>(state.product);
    TextLabel* label{};
    InputLayout sizingLayout;
    if (!ProductLabel(state.product, label) ||
        !ReadInputLayout(label, footerOffset, LayoutMeasure::Size, sizingLayout) ||
        !SetNativeWrapWidth(label, sizingLayout.maximumWidth)) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }
    state.reservedInputRows = sizingLayout.rows;
    state.wrapWidth = sizingLayout.maximumWidth;
    std::vector<char> cursorInput;
    std::vector<char> cursorNative;
    std::size_t cursorFooterOffset{};
    InputLayout cursorLayout;
    if (!BuildNativeText(api, L"_", cursorInput) ||
        !BuildEditorNativeText(
            api, 0u, state.maximumCharacters, cursorInput, 0u,
            cursorNative, cursorFooterOffset) ||
        !AssignProductText(
            api, state.product, label, cursorNative) ||
        !ReadInputLayout(
            label, cursorFooterOffset, LayoutMeasure::FirstLine, cursorLayout) ||
        !cursorLayout.firstLineWidth) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }
    state.cursorWidth = cursorLayout.firstLineWidth;
    LogDebug(
        "LR text editor native layout reserved %u input rows at %u pixels for %zu characters cursor=%u",
        static_cast<unsigned>(state.reservedInputRows),
        static_cast<unsigned>(state.wrapWidth),
        state.maximumCharacters,
        static_cast<unsigned>(state.cursorWidth));
    if (!RefreshProduct(api, state)) {
        CloseProduct(state.product);
        state.product = nullptr;
        return false;
    }

    product->flags &= ~8u;
    api.setGuiLayer(state.product, 2);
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
