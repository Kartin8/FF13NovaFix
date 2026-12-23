#include "game/titles/lightning_returns/ui/message_window.h"

#include "compat/addons/native_notification_text.h"
#include "game/core/image_view.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_message_window {
namespace {

constexpr uint32_t kCreateSystemMessageRva = 0x003C1500u;
constexpr uint32_t kCreateChoiceMessageRva = 0x003A5480u;
constexpr uint32_t kProductLookupRva = 0x003A5360u;
constexpr uint32_t kSelectChoiceRva = 0x0043F0E0u;
constexpr uint32_t kGuiManagerSlotRva = 0x04CF19F4u;
constexpr uint32_t kAlignMessageRva = 0x00441500u;
constexpr uint32_t kSetGuiLayerRva = 0x0044D540u;
constexpr uint32_t kGameLanguageRva = 0x00353E00u;
constexpr uint32_t kGameWideToTextRva = 0x003BE2C0u;

using CreateSystemMessageFn = void* (__cdecl*)(const char*, void*, int, int);
using CreateChoiceMessageFn = int (__thiscall*)(
    void*, int, int, int, int, const char*, int, int, int, int, int, int,
    int, int);
using ProductLookupFn = void* (__thiscall*)(void*, int, int);
using SelectChoiceFn = int (__thiscall*)(void*, int);
using AlignMessageFn = int (__thiscall*)(void*, int, int);
using SetGuiLayerFn = void (__thiscall*)(void*, int);
using GameLanguageFn = int (__cdecl*)();
using GameWideToTextFn = int (__cdecl*)(char*, const wchar_t*);

struct GuiProductBase {
    void** vtable;  // +0x00 (slot 79 = Open, slot 80 = Close)
    BYTE pad_04[52];
    uint32_t flags; // +56 (0x38)
};
static_assert(offsetof(GuiProductBase, flags) == 56u);

struct ChoiceProduct {
    GuiProductBase base;
    BYTE pad_3C[84];
    int32_t selection; // +144 (0x90)
};
static_assert(offsetof(ChoiceProduct, selection) == 144u);

struct NativeApi {
    CreateSystemMessageFn createSystemMessage;
    CreateChoiceMessageFn createChoiceMessage;
    ProductLookupFn productLookup;
    SelectChoiceFn selectChoice;
    void** guiManagerSlot;
    AlignMessageFn alignMessage;
    SetGuiLayerFn setGuiLayer;
    GameLanguageFn gameLanguage;
    GameWideToTextFn gameWideToText;
};

INIT_ONCE g_bindOnce = INIT_ONCE_STATIC_INIT;
NativeApi g_api = {};
bool g_bound = false;

BOOL CALLBACK BindOnceCallback(PINIT_ONCE, PVOID context, PVOID*) {
    const auto* const image = static_cast<const ImageView*>(context);
    if (!image) return TRUE;

    const auto createSystemMessage = image->At(kCreateSystemMessageRva, 1u);
    const auto createChoiceMessage = image->At(kCreateChoiceMessageRva, 1u);
    const auto productLookup = image->At(kProductLookupRva, 1u);
    const auto selectChoice = image->At(kSelectChoiceRva, 1u);
    const auto guiManagerSlot = image->At(kGuiManagerSlotRva, sizeof(void*));
    const auto alignMessage = image->At(kAlignMessageRva, 1u);
    const auto setGuiLayer = image->At(kSetGuiLayerRva, 1u);
    const auto gameLanguage = image->At(kGameLanguageRva, 1u);
    const auto gameWideToText = image->At(kGameWideToTextRva, 1u);
    if (!createSystemMessage || !createChoiceMessage || !productLookup ||
        !selectChoice || !guiManagerSlot || !alignMessage || !setGuiLayer ||
        !gameLanguage || !gameWideToText) {
        return TRUE;
    }

    g_api = {
        reinterpret_cast<CreateSystemMessageFn>(
            const_cast<std::byte*>(createSystemMessage->data())),
        reinterpret_cast<CreateChoiceMessageFn>(
            const_cast<std::byte*>(createChoiceMessage->data())),
        reinterpret_cast<ProductLookupFn>(
            const_cast<std::byte*>(productLookup->data())),
        reinterpret_cast<SelectChoiceFn>(
            const_cast<std::byte*>(selectChoice->data())),
        reinterpret_cast<void**>(
            const_cast<std::byte*>(guiManagerSlot->data())),
        reinterpret_cast<AlignMessageFn>(
            const_cast<std::byte*>(alignMessage->data())),
        reinterpret_cast<SetGuiLayerFn>(
            const_cast<std::byte*>(setGuiLayer->data())),
        reinterpret_cast<GameLanguageFn>(
            const_cast<std::byte*>(gameLanguage->data())),
        reinterpret_cast<GameWideToTextFn>(
            const_cast<std::byte*>(gameWideToText->data())),
    };
    g_bound = true;
    return TRUE;
}

} // namespace

bool Bind(const ImageView& image) {
    InitOnceExecuteOnce(
        &g_bindOnce, &BindOnceCallback, const_cast<ImageView*>(&image),
        nullptr);
    return g_bound;
}

bool Available() {
    return g_bound;
}

int Language() {
    return (g_bound && g_api.gameLanguage) ? g_api.gameLanguage() : 1;
}

int WideToGameText(char* dst, const wchar_t* src) {
    if (!g_bound || !g_api.gameWideToText || !src) return -1;
    return g_api.gameWideToText(dst, src);
}

void* CreateRawSystemMessage(const char* nativeText) {
    if (!g_bound || !g_api.createSystemMessage || !nativeText) return nullptr;
    return g_api.createSystemMessage(nativeText, nullptr, 0, 0);
}

void SetLayer(void* product, int layer) {
    if (g_bound && g_api.setGuiLayer && product) {
        g_api.setGuiLayer(product, layer);
    }
}

bool AppendText(char* dst, size_t dstCap, size_t& ioLen,
                const wchar_t* src, size_t srcLen) {
    if (!g_bound || !g_api.gameWideToText || !dst || dstCap == 0u ||
        ioLen >= dstCap) {
        return false;
    }
    if (!src || srcLen == 0u) {
        dst[ioLen] = '\0';
        return true;
    }

    const size_t initialLen = ioLen;
    size_t offset = 0u;
    wchar_t chunk[512];

    while (offset < srcLen) {
        size_t glyphAt = offset;
        while (glyphAt < srcLen &&
               !compat::native_notification_text::IsGlyph(src[glyphAt])) {
            ++glyphAt;
        }

        size_t segOffset = offset;
        while (segOffset < glyphAt) {
            size_t segLen = glyphAt - segOffset;
            if (segLen >= sizeof(chunk) / sizeof(chunk[0])) {
                segLen = (sizeof(chunk) / sizeof(chunk[0])) - 1u;
                if (segLen > 0u &&
                    IS_HIGH_SURROGATE(src[segOffset + segLen - 1u])) {
                    --segLen;
                }
            }
            memcpy(chunk, src + segOffset, segLen * sizeof(wchar_t));
            chunk[segLen] = L'\0';

            const int bytes = g_api.gameWideToText(nullptr, chunk);
            if (bytes < 0 ||
                static_cast<size_t>(bytes) > dstCap - 1u - ioLen) {
                ioLen = initialLen;
                dst[ioLen] = '\0';
                return false;
            }
            if (bytes > 0 &&
                g_api.gameWideToText(dst + ioLen, chunk) != bytes) {
                ioLen = initialLen;
                dst[ioLen] = '\0';
                return false;
            }
            ioLen += static_cast<size_t>(bytes);
            dst[ioLen] = '\0';
            segOffset += segLen;
        }

        if (glyphAt == srcLen) break;
        if (2u > dstCap - 1u - ioLen) {
            ioLen = initialLen;
            dst[ioLen] = '\0';
            return false;
        }
        const auto encoded =
            compat::native_notification_text::EncodeGlyph(src[glyphAt]);
        dst[ioLen++] = encoded[0];
        dst[ioLen++] = encoded[1];
        dst[ioLen] = '\0';
        offset = glyphAt + 1u;
    }
    return ioLen != initialLen;
}

bool ConvertText(const wchar_t* src, size_t srcLen,
                 char* dst, size_t dstCap, size_t* outLen) {
    if (outLen) *outLen = 0u;
    if (!dst || dstCap == 0u) return false;
    dst[0] = '\0';
    size_t len = 0u;
    if (!src || srcLen == 0u ||
        !AppendText(dst, dstCap, len, src, srcLen) || len == 0u) {
        dst[0] = '\0';
        return false;
    }
    if (outLen) *outLen = len;
    return true;
}

void* Open(const char* message, int layer,
           int horizontalAlignment, int verticalAlignment) {
    if (!g_bound || !message || !*message) return nullptr;

    auto* const product = static_cast<GuiProductBase*>(
        g_api.createSystemMessage(message, nullptr, 0, 0));
    if (!product) return nullptr;

    product->flags |= 8u;
    g_api.alignMessage(product, horizontalAlignment, verticalAlignment);
    g_api.setGuiLayer(product, layer);
    if (!product->vtable) return nullptr;

    using OpenGuiProductFn = void (__thiscall*)(void*, int, int);
    const auto open = reinterpret_cast<OpenGuiProductFn>(product->vtable[79]);
    if (!open) return nullptr;

    product->flags |= 0x80u;
    open(product, 0, 1);
    return product;
}

void* OpenChoice(const char* message, int layer,
                 int horizontalAlignment, int verticalAlignment) {
    if (!g_bound || !message || !*message || !*g_api.guiManagerSlot) {
        return nullptr;
    }
    const int productId = g_api.createChoiceMessage(
        *g_api.guiManagerSlot, 0, 400, 0, 0, message, 1, 0,
        0, 0, 1, 1, 0, 0);
    void* const wrapper = g_api.productLookup(
        *g_api.guiManagerSlot, productId, 0);
    if (!wrapper) return nullptr;

    void** const wrapperVtable = *static_cast<void***>(wrapper);
    if (!wrapperVtable || !wrapperVtable[1]) return nullptr;
    using GetProductFn = GuiProductBase* (__thiscall*)(void*);
    GuiProductBase* const product =
        reinterpret_cast<GetProductFn>(wrapperVtable[1])(wrapper);
    if (!product) return nullptr;

    product->flags |= 0x88u;
    g_api.alignMessage(product, horizontalAlignment, verticalAlignment);
    g_api.setGuiLayer(product, layer);
    if (!product->vtable) return nullptr;

    using OpenGuiProductFn = void (__thiscall*)(void*, int, int);
    const auto open = reinterpret_cast<OpenGuiProductFn>(product->vtable[79]);
    if (!open) return nullptr;
    open(product, 0, 1);
    return product;
}

bool Close(void* productPtr) {
    if (!productPtr) return false;
    auto* const product = static_cast<GuiProductBase*>(productPtr);
    if (!product->vtable) return false;

    using CloseGuiProductFn = int (__thiscall*)(void*, int);
    const auto close = reinterpret_cast<CloseGuiProductFn>(product->vtable[80]);
    if (!close) return false;
    close(productPtr, 0);
    return true;
}

bool FocusChoice(void* productPtr) {
    if (!g_bound || !productPtr || !g_api.selectChoice) return false;
    auto* const choice = static_cast<ChoiceProduct*>(productPtr);
    if (choice->selection >= 0) return true;
    g_api.selectChoice(productPtr, 1);
    return choice->selection >= 0;
}

} // namespace novafix::game::lr_message_window
