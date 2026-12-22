#include "game/core/image_view.h"

#include <algorithm>
#include <cstring>

namespace novafix::game {
namespace {

std::string_view SectionName(const IMAGE_SECTION_HEADER& section) {
    const auto* name = reinterpret_cast<const char*>(section.Name);
    std::size_t length = 0;
    while (length < IMAGE_SIZEOF_SHORT_NAME && name[length] != '\0') ++length;
    return {name, length};
}

struct ParsedModule {
    const std::byte* base{};
    const IMAGE_FILE_HEADER* fileHeader{};
    const IMAGE_SECTION_HEADER* sections{};
    std::uint32_t imageSize{};
};

std::optional<ParsedModule> ParseModule(HMODULE module) {
    if (!module) return std::nullopt;

    const auto* base = reinterpret_cast<const std::byte*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) {
        return std::nullopt;
    }

    const std::byte* nt = base + dos->e_lfanew;
    if (*reinterpret_cast<const DWORD*>(nt) != IMAGE_NT_SIGNATURE) {
        return std::nullopt;
    }

    const auto* fileHeader =
        reinterpret_cast<const IMAGE_FILE_HEADER*>(nt + sizeof(DWORD));
    const std::byte* optional = reinterpret_cast<const std::byte*>(fileHeader + 1);
    if (fileHeader->NumberOfSections == 0 ||
        fileHeader->SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER32)) {
        return std::nullopt;
    }

    const auto* opt32 = reinterpret_cast<const IMAGE_OPTIONAL_HEADER32*>(optional);
    if (opt32->Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC || !opt32->SizeOfImage) {
        return std::nullopt;
    }

    const std::byte* sectionsPtr = optional + fileHeader->SizeOfOptionalHeader;
    const std::size_t sectionTableSize =
        static_cast<std::size_t>(fileHeader->NumberOfSections) *
        sizeof(IMAGE_SECTION_HEADER);
    const std::byte* imageEnd = base + opt32->SizeOfImage;
    if (sectionsPtr > imageEnd ||
        sectionTableSize > static_cast<std::size_t>(imageEnd - sectionsPtr)) {
        return std::nullopt;
    }

    return ParsedModule{
        base, fileHeader,
        reinterpret_cast<const IMAGE_SECTION_HEADER*>(sectionsPtr),
        opt32->SizeOfImage,
    };
}

INIT_ONCE g_mainImageOnce = INIT_ONCE_STATIC_INIT;
std::optional<ParsedModule> g_mainModule;

BOOL CALLBACK CacheMainImage(PINIT_ONCE, PVOID module, PVOID*) {
    g_mainModule = ParseModule(static_cast<HMODULE>(module));
    return TRUE;
}

} // namespace

ImageView::ImageView(const std::byte* base, const IMAGE_FILE_HEADER* fileHeader,
                     const IMAGE_SECTION_HEADER* sections,
                     std::uint32_t imageSize)
    : base_(base), fileHeader_(fileHeader), sections_(sections),
      imageSize_(imageSize) {}

std::optional<ImageView> ImageView::FromModule(HMODULE module) {
    if (!module) return std::nullopt;
    std::optional<ParsedModule> parsed;
    HMODULE const mainModule = GetModuleHandleW(nullptr);
    if (module == mainModule) {
        InitOnceExecuteOnce(&g_mainImageOnce, &CacheMainImage, mainModule, nullptr);
        parsed = g_mainModule;
    } else {
        parsed = ParseModule(module);
    }
    if (!parsed) return std::nullopt;
    return ImageView(parsed->base, parsed->fileHeader,
                     parsed->sections, parsed->imageSize);
}

std::span<const std::byte> ImageView::Bytes() const {
    return {base_, imageSize_};
}

std::optional<std::span<const std::byte>> ImageView::At(
    std::uint32_t rva, std::size_t size) const {
    if (size == 0 || rva > imageSize_ || size > imageSize_ - rva) {
        return std::nullopt;
    }
    return std::span<const std::byte>(base_ + rva, size);
}

std::optional<std::uint32_t> ImageView::Address32(
    std::uint32_t rva, std::size_t size) const {
    if (!At(rva, size)) return std::nullopt;
    return static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(base_) + rva);
}

std::optional<SectionView> ImageView::Section(std::string_view name) const {
    for (unsigned index = 0; index < fileHeader_->NumberOfSections; ++index) {
        const IMAGE_SECTION_HEADER& section = sections_[index];
        if (SectionName(section) != name) continue;
        const std::uint32_t rva = section.VirtualAddress;
        const std::uint32_t requestedSize = section.Misc.VirtualSize != 0
            ? section.Misc.VirtualSize
            : section.SizeOfRawData;
        if (rva >= imageSize_) return std::nullopt;
        const std::uint32_t size = std::min(requestedSize, imageSize_ - rva);
        const auto bytes = At(rva, size);
        if (!bytes) return std::nullopt;
        return SectionView{*bytes};
    }
    return std::nullopt;
}

bool ImageView::Contains(const void* address, std::size_t size) const {
    if (!address || size == 0) return false;
    const auto begin = reinterpret_cast<std::uintptr_t>(base_);
    const auto end = begin + imageSize_;
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    return value >= begin && value <= end && size <= end - value;
}

} // namespace novafix::game
