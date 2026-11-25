#include "game/core/game_profile.h"

#include "common/module_path.h"
#include "compat/platform.h"
#include "game/core/catalog.h"
#include "game/titles/ff13/title_adapter.h"
#include "game/titles/ff13_2/title_adapter.h"
#include "game/titles/lightning_returns/title_adapter.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace novafix::game {
namespace {

constexpr std::uint64_t kMaximumExecutableSize = 512ull * 1024ull * 1024ull;

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
GameProfile g_profile{};

bool RangeInFile(std::size_t offset, std::size_t size, std::size_t fileSize) {
    return offset <= fileSize && size <= fileSize - offset;
}

std::string_view SectionName(const IMAGE_SECTION_HEADER& section) {
    const auto* name = reinterpret_cast<const char*>(section.Name);
    std::size_t length = 0;
    while (length < IMAGE_SIZEOF_SHORT_NAME && name[length] != '\0') ++length;
    return {name, length};
}

void HashByte(std::uint64_t* hash, std::uint8_t value) {
    *hash ^= value;
    *hash *= 1099511628211ull;
}

std::optional<ImageFingerprint> FingerprintExecutableFile(
    std::wstring_view filePath) {
    if (filePath.empty()) return std::nullopt;
    struct MappedFileGuard {
        HANDLE file{INVALID_HANDLE_VALUE};
        HANDLE mapping{};
        const std::byte* base{};
        ~MappedFileGuard() {
            if (base) UnmapViewOfFile(base);
            if (mapping) CloseHandle(mapping);
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        }
    } guard;

    const std::wstring path(filePath);
    guard.file = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (guard.file == INVALID_HANDLE_VALUE) return std::nullopt;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(guard.file, &size) || size.QuadPart <= 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > kMaximumExecutableSize) {
        return std::nullopt;
    }
    const std::size_t fileSize = static_cast<std::size_t>(size.QuadPart);
    guard.mapping = CreateFileMappingW(
        guard.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!guard.mapping) return std::nullopt;
    guard.base = static_cast<const std::byte*>(
        MapViewOfFile(guard.mapping, FILE_MAP_READ, 0, 0, 0));
    if (!guard.base) return std::nullopt;

    if (!RangeInFile(0, sizeof(IMAGE_DOS_HEADER), fileSize)) {
        return std::nullopt;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(guard.base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return std::nullopt;
    }
    const std::size_t ntOffset = static_cast<std::size_t>(dos->e_lfanew);
    if (!RangeInFile(ntOffset, sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER),
                     fileSize) ||
        *reinterpret_cast<const DWORD*>(guard.base + ntOffset) !=
            IMAGE_NT_SIGNATURE) {
        return std::nullopt;
    }

    const auto* fileHeader = reinterpret_cast<const IMAGE_FILE_HEADER*>(
        guard.base + ntOffset + sizeof(DWORD));
    const std::size_t optionalOffset =
        ntOffset + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
    const std::size_t sectionOffset =
        optionalOffset + fileHeader->SizeOfOptionalHeader;
    if (fileHeader->NumberOfSections == 0 ||
        fileHeader->SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER32) ||
        !RangeInFile(optionalOffset, fileHeader->SizeOfOptionalHeader,
                     fileSize) ||
        !RangeInFile(sectionOffset,
                     static_cast<std::size_t>(fileHeader->NumberOfSections) *
                         sizeof(IMAGE_SECTION_HEADER),
                     fileSize)) {
        return std::nullopt;
    }

    const auto* optional = guard.base + optionalOffset;
    const WORD magic = *reinterpret_cast<const WORD*>(optional);
    if (magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) return std::nullopt;
    const std::uint32_t imageSize =
        reinterpret_cast<const IMAGE_OPTIONAL_HEADER32*>(optional)->SizeOfImage;
    if (!imageSize) return std::nullopt;

    const auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(
        guard.base + sectionOffset);
    for (unsigned index = 0; index < fileHeader->NumberOfSections; ++index) {
        const IMAGE_SECTION_HEADER& section = sections[index];
        if (SectionName(section) != ".text") continue;
        const std::uint32_t virtualSize =
            section.Misc.VirtualSize != 0
                ? section.Misc.VirtualSize
                : section.SizeOfRawData;
        const std::size_t hashedRawSize =
            std::min<std::size_t>(virtualSize, section.SizeOfRawData);
        if (!virtualSize ||
            !RangeInFile(section.PointerToRawData, hashedRawSize, fileSize)) {
            return std::nullopt;
        }

        std::uint64_t hash = 14695981039346656037ull;
        const auto* raw = guard.base + section.PointerToRawData;
        for (std::size_t byte = 0; byte < hashedRawSize; ++byte) {
            HashByte(&hash, std::to_integer<std::uint8_t>(raw[byte]));
        }
        for (std::size_t byte = hashedRawSize; byte < virtualSize; ++byte) {
            HashByte(&hash, 0);
        }
        return ImageFingerprint{
            fileHeader->Machine,
            magic,
            fileHeader->TimeDateStamp,
            imageSize,
            virtualSize,
            hash,
        };
    }
    return std::nullopt;
}

ReleaseChannel DetectReleaseChannel() {
    // Wine/Proton uses desktop releases and may stub package APIs.
    if (compat::IsWine()) return ReleaseChannel::Unknown;

    using GetCurrentPackageFullNameFn = LONG (WINAPI*)(UINT32*, PWSTR);
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    const auto getCurrentPackageFullName = kernel
        ? reinterpret_cast<GetCurrentPackageFullNameFn>(
              GetProcAddress(kernel, "GetCurrentPackageFullName"))
        : nullptr;
    if (!getCurrentPackageFullName) return ReleaseChannel::Unknown;

    UINT32 length = 0;
    return getCurrentPackageFullName(&length, nullptr) ==
            ERROR_INSUFFICIENT_BUFFER
        ? ReleaseChannel::MicrosoftStore
        : ReleaseChannel::Unknown;
}

bool Equal(const ImageFingerprint& left, const ImageFingerprint& right) {
    return left.machine == right.machine &&
           left.optionalHeaderMagic == right.optionalHeaderMagic &&
           left.timeDateStamp == right.timeDateStamp &&
           left.imageSize == right.imageSize &&
           left.textSize == right.textSize &&
           left.textHash == right.textHash;
}

bool SameLayout(const ImageFingerprint& left, const ImageFingerprint& right) {
    return left.machine == right.machine &&
           left.optionalHeaderMagic == right.optionalHeaderMagic &&
           left.imageSize == right.imageSize &&
           left.textSize == right.textSize;
}

std::wstring_view Filename(std::wstring_view pathValue) {
    const std::size_t separator = pathValue.find_last_of(L"\\/");
    return pathValue.substr(separator == std::wstring_view::npos ? 0 : separator + 1);
}

bool EqualInsensitive(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size()) return false;
    return CompareStringOrdinal(
               left.data(), static_cast<int>(left.size()),
               right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool MatchesExecutableName(std::wstring_view filename,
                           std::wstring_view canonical) {
    if (EqualInsensitive(filename, canonical)) return true;
    constexpr std::wstring_view kPatchedSuffix = L".patch";
    return filename.size() == canonical.size() + kPatchedSuffix.size() &&
           EqualInsensitive(filename.substr(0, canonical.size()), canonical) &&
           EqualInsensitive(filename.substr(canonical.size()), kPatchedSuffix);
}

const char* TitleName(Title title) {
    switch (title) {
    case Title::FinalFantasyXIII: return "Final Fantasy XIII";
    case Title::FinalFantasyXIII2: return "Final Fantasy XIII-2";
    case Title::LightningReturns: return "Lightning Returns: Final Fantasy XIII";
    case Title::Unknown: return "Unknown application";
    }
    return "Unknown application";
}

Title InferTitleFromLayout(const ImageFingerprint& fingerprint) {
    constexpr std::array kTitles{
        Title::FinalFantasyXIII,
        Title::FinalFantasyXIII2,
        Title::LightningReturns,
    };

    Title inferred = Title::Unknown;
    for (const Title candidate : kTitles) {
        bool matches = false;
        for (const adapters::BuildDescriptor& build :
             adapters::BuildsFor(candidate)) {
            if (Equal(build.fingerprint, fingerprint) ||
                SameLayout(build.fingerprint, fingerprint)) {
                matches = true;
                break;
            }
        }
        if (!matches) continue;
        if (inferred != Title::Unknown && inferred != candidate) {
            // Never guess if two title catalogs happen to describe the same
            // PE layout in a future release.
            return Title::Unknown;
        }
        inferred = candidate;
    }
    return inferred;
}

GameProfile ResolveProfile(
    Title title, const ImageFingerprint& fingerprint, bool imageValid,
    ReleaseChannel releaseChannel) {
    if (title == Title::Unknown && imageValid) {
        title = InferTitleFromLayout(fingerprint);
    }
    GameProfile profile{};
    profile.title = title;
    profile.titleName = TitleName(title);
    profile.releaseChannel = releaseChannel;
    profile.support = title == Title::Unknown
        ? BuildSupport::UnknownTitle : BuildSupport::RecognizedTitle;
    profile.fingerprint = fingerprint;
    profile.imageValid = imageValid;
    if (!imageValid) return profile;

    const auto builds = adapters::BuildsFor(title);
    for (const adapters::BuildDescriptor& build : builds) {
        if (!Equal(build.fingerprint, fingerprint)) continue;
        profile.support = BuildSupport::ExactBuild;
        profile.releaseChannel = build.releaseChannel;
        profile.buildName = build.exactName;
        profile.capabilities = build.capabilities;
        break;
    }
    if (profile.support == BuildSupport::ExactBuild) return profile;

    for (const adapters::BuildDescriptor& build : builds) {
        if (!SameLayout(build.fingerprint, fingerprint)) continue;
        profile.support = BuildSupport::CompatibleLayout;
        profile.releaseChannel = build.releaseChannel;
        profile.buildName = build.compatibleName;
        profile.capabilities = build.capabilities;
        break;
    }
    return profile;
}

BOOL CALLBACK Capture(PINIT_ONCE, PVOID, PVOID*) {
    const std::wstring executable = path::ModuleFile(nullptr);
    const Title title = IdentifyTitle(executable);
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    const auto fingerprint = FingerprintExecutableFile(executable);
    g_profile = ResolveProfile(
        title, fingerprint.value_or(ImageFingerprint{}),
        image.has_value() && fingerprint.has_value(),
        DetectReleaseChannel());
    return TRUE;
}

} // namespace

const char* ReleaseChannelName(ReleaseChannel channel) {
    switch (channel) {
    case ReleaseChannel::Steam: return "Steam";
    case ReleaseChannel::MicrosoftStore: return "Microsoft Store";
    case ReleaseChannel::Unknown: return "unidentified desktop release";
    }
    return "unidentified desktop release";
}

Title IdentifyTitle(std::wstring_view executablePath) {
    if (executablePath.empty()) return Title::Unknown;
    const std::wstring_view filename = Filename(executablePath);
    if (MatchesExecutableName(filename, L"ffxiiiimg.exe")) return Title::FinalFantasyXIII;
    if (MatchesExecutableName(filename, L"ffxiii2img.exe")) return Title::FinalFantasyXIII2;
    if (MatchesExecutableName(filename, L"LRFF13.exe")) return Title::LightningReturns;
    return Title::Unknown;
}

const char* SupportName(BuildSupport support) {
    switch (support) {
    case BuildSupport::UnknownTitle: return "transparent proxy only";
    case BuildSupport::RecognizedTitle: return "recognized title, unvalidated build";
    case BuildSupport::CompatibleLayout: return "compatible modified layout";
    case BuildSupport::ExactBuild: return "exact build contract";
    }
    return "unknown";
}

const GameProfile& CurrentProfile() {
    InitOnceExecuteOnce(&g_once, &Capture, nullptr, nullptr);
    return g_profile;
}

bool Supports(Capability capability) {
    return (CurrentProfile().capabilities & CapabilityBit(capability)) != 0;
}

namespace adapters {

std::span<const BuildDescriptor> BuildsFor(Title title) {
    switch (title) {
    case Title::FinalFantasyXIII: return ff13::Builds();
    case Title::FinalFantasyXIII2: return ff13_2::Builds();
    case Title::LightningReturns: return lightning_returns::Builds();
    case Title::Unknown: return {};
    }
    return {};
}

std::span<const FeatureDescriptor> FeaturesFor(Title title) {
    switch (title) {
    case Title::FinalFantasyXIII: return ff13::Features();
    case Title::FinalFantasyXIII2: return ff13_2::Features();
    case Title::LightningReturns: return lightning_returns::Features();
    case Title::Unknown: return {};
    }
    return {};
}

} // namespace adapters
} // namespace novafix::game
