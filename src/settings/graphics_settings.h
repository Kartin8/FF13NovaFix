#pragma once

#include <cstdint>

namespace novafix::game {
enum class Title : std::uint8_t;
}

namespace novafix::settings {

enum class DisplayMode : unsigned {
    Windowed,
    Borderless,
    BorderlessFullscreen,
};

struct GraphicsSettings {
    bool overrideLauncherGraphics{true};
    DisplayMode displayMode{DisplayMode::BorderlessFullscreen};
    unsigned monitorIndex{0};
    unsigned width{1920};
    unsigned height{1080};
    bool customBackBuffer{false};
    unsigned backBufferWidth{1920};
    unsigned backBufferHeight{1080};
    unsigned shadowResolution{4096};
    unsigned msaaSamples{4};
    bool highResolutionScissorFix{true};
    bool optimizeUiVertexBuffer{true};
    bool correctScreenSpaceAlignment{true};
    bool roundMinimap{false};
    float minimapScale{1.0f};
    float minimapHorizontalOffset{0.0f};
    float minimapVerticalOffset{0.0f};
    unsigned anisotropicFiltering{16};
    float xiii2MipLodBias{0.0f};
    bool xiii2ShaderCorrections{true};
    bool xiii2OptimizeShadowPipeline{true};
    bool ff13HardwareShadowPcf{false};
    float fieldOfViewOffset{0.0f};
};

void SetGraphicsTitle(game::Title title);
void SetLauncherIntegrationEnabled(bool enabled);
GraphicsSettings Active();
GraphicsSettings Stored();
void PreviewGraphics(const GraphicsSettings& value);
bool CorrectScreenSpaceAlignmentEnabled();
bool RoundMinimapEnabled();
float FieldOfViewOffset();
bool OverridesLauncherGraphics();
bool Save(const GraphicsSettings& value);

int ShadowLauncherIndex(unsigned resolution);
int MsaaLauncherIndex(unsigned samples);

} // namespace novafix::settings
