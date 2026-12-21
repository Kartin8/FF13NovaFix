#include "overlay/panels/diagnostics_panel.h"

#include "common/module_path.h"
#include "d3d9/backend.h"
#include "diagnostics/log.h"
#include "display/aspect_ratio.h"
#include "overlay/overlay.h"
#include "overlay/overlay_style.h"
#include "overlay/panels/settings_widgets.h"
#include "performance/frame_metrics.h"
#include "settings/input_settings.h"
#include "settings/performance_settings.h"

#include "imgui.h"

#include <windows.h>
#include <d3d9.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace novafix::ui {
namespace {

constexpr const char* kLogLevelLabels[]{
    "Off",
    "Errors",
    "Warnings",
    "Info",
    "Debug",
};

struct ProcessMemoryCountersLite {
    DWORD cb;
    DWORD pageFaultCount;
    SIZE_T peakWorkingSetSize;
    SIZE_T workingSetSize;
    SIZE_T quotaPeakPagedPoolUsage;
    SIZE_T quotaPagedPoolUsage;
    SIZE_T quotaPeakNonPagedPoolUsage;
    SIZE_T quotaNonPagedPoolUsage;
    SIZE_T pagefileUsage;
    SIZE_T peakPagefileUsage;
};

struct MemorySnapshot {
    double vaUsedMiB = 0.0;
    double vaTotalMiB = 0.0;
    double workingSetMiB = 0.0;
    bool hasWorkingSet = false;
    bool valid = false;
};

const MemorySnapshot& QueryMemorySnapshot() {
    static MemorySnapshot cached{};
    static ULONGLONG lastSampleMs = 0;

    const ULONGLONG now = GetTickCount64();
    if (cached.valid && now - lastSampleMs < 250u) {
        return cached;
    }
    lastSampleMs = now;

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        constexpr double kMiB = 1024.0 * 1024.0;
        cached.vaTotalMiB = static_cast<double>(mem.ullTotalVirtual) / kMiB;
        cached.vaUsedMiB =
            static_cast<double>(mem.ullTotalVirtual - mem.ullAvailVirtual) / kMiB;
        cached.valid = true;
    }

    using GetProcessMemoryInfoFn = BOOL(WINAPI*)(HANDLE, ProcessMemoryCountersLite*, DWORD);
    static const auto getProcessMemInfo = reinterpret_cast<GetProcessMemoryInfoFn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo"));
    if (getProcessMemInfo) {
        ProcessMemoryCountersLite pmc{};
        pmc.cb = sizeof(pmc);
        if (getProcessMemInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            constexpr double kMiB = 1024.0 * 1024.0;
            cached.workingSetMiB = static_cast<double>(pmc.workingSetSize) / kMiB;
            cached.hasWorkingSet = true;
        }
    }

    return cached;
}

struct GpuSnapshot {
    IDirect3DDevice9* device = nullptr;
    char adapterName[256]{};
    DWORD vendorId = 0;
    DWORD deviceId = 0;
    double vramUsedMiB = 0.0;
    double vramBudgetMiB = 0.0;
    bool hasAdapter = false;
    bool hasVram = false;
};

constexpr IID kIidDxgiFactory1 = {
    0x770aae78, 0xf26f, 0x4dba,
    {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
constexpr IID kIidDxgiAdapter3 = {
    0x645967a4, 0x1392, 0x4310,
    {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};

void RefreshAdapterInfo(IDirect3DDevice9* device, GpuSnapshot& snap) {
    snap.device = device;
    snap.hasAdapter = false;
    snap.vendorId = 0;
    snap.deviceId = 0;
    snap.adapterName[0] = '\0';
    if (!device) return;

    D3DDEVICE_CREATION_PARAMETERS params{};
    IDirect3D9* d3d = nullptr;
    if (FAILED(device->GetCreationParameters(&params)) ||
        FAILED(device->GetDirect3D(&d3d)) || !d3d) {
        return;
    }

    D3DADAPTER_IDENTIFIER9 ident{};
    if (SUCCEEDED(d3d->GetAdapterIdentifier(params.AdapterOrdinal, 0, &ident))) {
        std::snprintf(snap.adapterName, sizeof(snap.adapterName), "%s",
                      ident.Description);
        snap.vendorId = ident.VendorId;
        snap.deviceId = ident.DeviceId;
        snap.hasAdapter = snap.adapterName[0] != '\0';
    }
    d3d->Release();
}

void QueryDxgiVram(GpuSnapshot& snap) {
    using CreateDxgiFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    static HMODULE dxgiMod = nullptr;
    static CreateDxgiFactory1Fn createFactory1 = nullptr;
    static bool triedLoad = false;
    if (!triedLoad) {
        triedLoad = true;
        dxgiMod = GetModuleHandleW(L"dxgi.dll");
        if (!dxgiMod) dxgiMod = LoadLibraryW(L"dxgi.dll");
        if (dxgiMod) {
            createFactory1 = reinterpret_cast<CreateDxgiFactory1Fn>(
                GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
        }
    }
    if (!createFactory1) return;

    IDXGIFactory1* factory = nullptr;
    if (FAILED(createFactory1(kIidDxgiFactory1, reinterpret_cast<void**>(&factory))) ||
        !factory) {
        return;
    }

    IDXGIAdapter1* bestAdapter = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            const bool exactMatch =
                snap.vendorId != 0 &&
                desc.VendorId == snap.vendorId &&
                desc.DeviceId == snap.deviceId;
            if (exactMatch) {
                if (bestAdapter) bestAdapter->Release();
                bestAdapter = adapter;
                break;
            }
            if (!bestAdapter && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                bestAdapter = adapter;
                continue;
            }
        }
        adapter->Release();
    }

    if (bestAdapter) {
        IDXGIAdapter3* adapter3 = nullptr;
        if (SUCCEEDED(bestAdapter->QueryInterface(
                kIidDxgiAdapter3, reinterpret_cast<void**>(&adapter3))) &&
            adapter3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
                    0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) &&
                info.Budget > 0u) {
                constexpr double kMiB = 1024.0 * 1024.0;
                snap.vramUsedMiB = static_cast<double>(info.CurrentUsage) / kMiB;
                snap.vramBudgetMiB = static_cast<double>(info.Budget) / kMiB;
                snap.hasVram = true;
            }
            adapter3->Release();
        }
        bestAdapter->Release();
    }
    factory->Release();
}

const GpuSnapshot& QueryGpuSnapshot() {
    static GpuSnapshot cached{};
    static ULONGLONG lastVramMs = 0;

    IDirect3DDevice9* const device = overlay::ActiveDevice();
    if (device != cached.device) {
        RefreshAdapterInfo(device, cached);
        cached.hasVram = false;
        lastVramMs = 0;
    }

    const ULONGLONG now = GetTickCount64();
    if (lastVramMs == 0 || now - lastVramMs >= 500u) {
        lastVramMs = now;
        QueryDxgiVram(cached);
    }
    return cached;
}

float ChooseGraphCeilingMs(float worstMs) {
    if (worstMs <= 20.0f) return 20.0f;
    if (worstMs <= 35.0f) return 35.0f;
    if (worstMs <= 50.0f) return 50.0f;
    return std::min(100.0f, std::ceil(worstMs / 10.0f) * 10.0f);
}

void DrawSeries(ImDrawList* dl, const ImVec2& plotMin, const ImVec2& plotMax,
                const float* samples, std::size_t count, std::size_t capacity,
                float maxMs, ImU32 color, float thickness) {
    if (count < 2u) return;
    const float plotW = plotMax.x - plotMin.x;
    const float plotH = plotMax.y - plotMin.y;
    const float xStep = plotW / static_cast<float>(capacity - 1u);
    const std::size_t startOffset = capacity - count;
    ImVec2 prev{};
    for (std::size_t i = 0; i < count; ++i) {
        const float x = plotMin.x + static_cast<float>(startOffset + i) * xStep;
        const float norm = std::clamp(samples[i] / maxMs, 0.0f, 1.0f);
        const ImVec2 cur(x, plotMax.y - norm * plotH);
        if (i > 0) {
            dl->AddLine(prev, cur, color, thickness);
        }
        prev = cur;
    }
}

void DrawFrameTimeGraph(const performance::FrameStatisticsSnapshot& stats) {
    const float fontSize = ImGui::GetFontSize();
    const float scale = overlay::style::CurrentUiScale();
    const float totalW = ImGui::GetContentRegionAvail().x;
    const float totalH = 144.0f * scale;
    const float axisLeft = 34.0f * scale;
    const float axisTop = 6.0f * scale;
    const float axisRight = 16.0f * scale;
    const float axisBottom = 18.0f * scale;

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(totalW, totalH));

    const ImVec2 plotMin(origin.x + axisLeft, origin.y + axisTop);
    const ImVec2 plotMax(origin.x + totalW - axisRight,
                         origin.y + totalH - axisBottom);
    const float plotW = plotMax.x - plotMin.x;
    const float plotH = plotMax.y - plotMin.y;
    if (plotW <= 8.0f || plotH <= 8.0f) return;

    ImDrawList* const dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(plotMin, plotMax, IM_COL32(10, 12, 16, 235));
    dl->AddRect(plotMin, plotMax, IM_COL32(60, 72, 92, 200));

    const float maxMs = ChooseGraphCeilingMs(stats.worstFrameMs);
    constexpr int kGridRows = 4;
    const float labelSize = fontSize * 0.85f;
    ImFont* const font = ImGui::GetFont();

    for (int i = 0; i <= kGridRows; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kGridRows);
        const float y = plotMax.y - t * plotH;
        const float ms = t * maxMs;
        if (i > 0 && i < kGridRows) {
            dl->AddLine(ImVec2(plotMin.x, y), ImVec2(plotMax.x, y),
                        IM_COL32(42, 50, 64, 160));
        }
        char tick[16]{};
        std::snprintf(tick, sizeof(tick), "%.0f", ms);
        const ImVec2 sz = font->CalcTextSizeA(labelSize, FLT_MAX, 0.0f, tick);
        dl->AddText(font, labelSize,
                    ImVec2(plotMin.x - sz.x - 5.0f * scale, y - sz.y * 0.5f),
                    IM_COL32(150, 162, 180, 220), tick);
    }

    constexpr int kGridCols = 4;
    for (int i = 0; i <= kGridCols; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kGridCols);
        const float x = plotMin.x + t * plotW;
        if (i > 0 && i < kGridCols) {
            dl->AddLine(ImVec2(x, plotMin.y), ImVec2(x, plotMax.y),
                        IM_COL32(42, 50, 64, 120));
        }
        char tick[16]{};
        std::snprintf(tick, sizeof(tick), "%u",
                      static_cast<unsigned>(t * static_cast<float>(stats.kCapacity)));
        const ImVec2 sz = font->CalcTextSizeA(labelSize, FLT_MAX, 0.0f, tick);
        dl->AddText(font, labelSize,
                    ImVec2(x - sz.x * 0.5f, plotMax.y + 3.0f * scale),
                    IM_COL32(150, 162, 180, 220), tick);
    }

    dl->PushClipRect(plotMin, plotMax, true);

    constexpr ImU32 kFrameCol = IM_COL32(95, 175, 250, 255);
    constexpr ImU32 kCpuCol = IM_COL32(92, 204, 138, 225);
    constexpr ImU32 kPresentCol = IM_COL32(235, 160, 70, 225);

    DrawSeries(dl, plotMin, plotMax, stats.presentTimes.data(),
               stats.sampleCount, stats.kCapacity, maxMs, kPresentCol, 1.15f);
    DrawSeries(dl, plotMin, plotMax, stats.cpuTimes.data(),
               stats.sampleCount, stats.kCapacity, maxMs, kCpuCol, 1.15f);
    DrawSeries(dl, plotMin, plotMax, stats.frameTimes.data(),
               stats.sampleCount, stats.kCapacity, maxMs, kFrameCol, 1.4f);

    dl->PopClipRect();
}

void DrawPerfCard(const char* label, const char* value, ImU32 dotColor = 0u) {
    if (dotColor != 0u) {
        const float sz = ImGui::GetFontSize() * 0.50f;
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float yOff = (ImGui::GetTextLineHeight() - sz) * 0.5f;
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(pos.x, pos.y + yOff),
            ImVec2(pos.x + sz, pos.y + yOff + sz),
            dotColor, 1.5f);
        ImGui::Dummy(ImVec2(sz, ImGui::GetTextLineHeight()));
        ImGui::SameLine(0.0f, 5.0f * overlay::style::CurrentUiScale());
    }
    ImGui::TextColored(ImVec4(0.68f, 0.73f, 0.80f, 1.0f), "%s", label);
    ImGui::TextUnformatted(value);
}

void DrawPerformanceSection() {
    if (!ImGui::CollapsingHeader("Performance", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    const performance::FrameStatisticsSnapshot stats =
        performance::CurrentFrameStatistics();
    if (!stats.sampleCount || stats.averageFrameMs <= 0.0f) {
        ImGui::TextDisabled("Collecting frame data...");
        return;
    }

    DrawFrameTimeGraph(stats);
    ImGui::Spacing();

    const float avgFps = 1000.0f / stats.averageFrameMs;
    const float cpuShare =
        std::clamp((stats.averageCpuMs / stats.averageFrameMs) * 100.0f, 0.0f, 100.0f);
    const float presentShare =
        std::clamp((stats.averagePresentMs / stats.averageFrameMs) * 100.0f, 0.0f, 100.0f);

    char fpsBuf[32]{};
    char frameBuf[32]{};
    char lowBuf[32]{};
    char cpuBuf[40]{};
    char presentBuf[40]{};
    char worstBuf[32]{};
    std::snprintf(fpsBuf, sizeof(fpsBuf), "%.1f", avgFps);
    std::snprintf(frameBuf, sizeof(frameBuf), "%.2f ms", stats.averageFrameMs);
    std::snprintf(lowBuf, sizeof(lowBuf), "%.1f", stats.onePercentLowFps);
    std::snprintf(cpuBuf, sizeof(cpuBuf), "%.2f ms (%.0f%%)", stats.averageCpuMs, cpuShare);
    std::snprintf(presentBuf, sizeof(presentBuf), "%.2f ms (%.0f%%)", stats.averagePresentMs, presentShare);
    std::snprintf(worstBuf, sizeof(worstBuf), "%.2f ms", stats.worstFrameMs);

    const float scale = overlay::style::CurrentUiScale();
    constexpr ImGuiTableFlags cardFlags =
        ImGuiTableFlags_SizingStretchSame |
        ImGuiTableFlags_BordersInnerV |
        ImGuiTableFlags_PadOuterX;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale, 4.0f * scale));
    if (ImGui::BeginTable("##PerfGrid", 3, cardFlags)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0); DrawPerfCard("Average FPS", fpsBuf);
        ImGui::TableSetColumnIndex(1); DrawPerfCard("Frame time", frameBuf, IM_COL32(95, 175, 250, 255));
        ImGui::TableSetColumnIndex(2); DrawPerfCard("1% low", lowBuf);

        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0); DrawPerfCard("Game CPU", cpuBuf, IM_COL32(92, 204, 138, 255));
        ImGui::TableSetColumnIndex(1); DrawPerfCard("Present", presentBuf, IM_COL32(235, 160, 70, 255));
        ImGui::TableSetColumnIndex(2); DrawPerfCard("Worst frame", worstBuf);
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
}

void InfoRow(const char* name, const char* value) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextColored(ImVec4(0.72f, 0.76f, 0.82f, 1.0f), "%s", name);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(value);
}

void DrawMemorySection() {
    if (!ImGui::CollapsingHeader("Memory", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    const MemorySnapshot& mem = QueryMemorySnapshot();
    if (!mem.valid) {
        ImGui::TextDisabled("Memory statistics unavailable");
        return;
    }

    char vaBuf[48]{};
    std::snprintf(vaBuf, sizeof(vaBuf), "%.0f / %.0f MiB",
                  mem.vaUsedMiB, mem.vaTotalMiB);
    char wsBuf[32]{};
    std::snprintf(wsBuf, sizeof(wsBuf), "%.1f MiB", mem.workingSetMiB);

    if (ImGui::BeginTable("##MemoryTable", 2,
                          ImGuiTableFlags_SizingStretchProp |
                              ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.45f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.55f);
        InfoRow("Virtual Address Space", vaBuf);
        if (mem.hasWorkingSet) InfoRow("Working Set (RAM)", wsBuf);
        ImGui::EndTable();
    }
}

void DrawGpuSection() {
    if (!ImGui::CollapsingHeader("GPU", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    const GpuSnapshot& gpu = QueryGpuSnapshot();
    const auto aspect = display::CurrentAspectRatio();
    const char* const backendName =
        d3d9::backend::IsDxvk() ? "DXVK (Direct3D 9)" : "Direct3D 9";

    char vramBuf[64]{};
    if (gpu.hasVram) {
        std::snprintf(vramBuf, sizeof(vramBuf), "%.0f / %.0f MiB",
                      gpu.vramUsedMiB, gpu.vramBudgetMiB);
    }

    char resBuf[48]{};
    if (aspect.valid) {
        std::snprintf(resBuf, sizeof(resBuf), "%ux%u", aspect.width, aspect.height);
    } else {
        std::snprintf(resBuf, sizeof(resBuf), "Unknown");
    }

    if (ImGui::BeginTable("##GpuTable", 2,
                          ImGuiTableFlags_SizingStretchProp |
                              ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.45f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.55f);

        if (gpu.hasAdapter) InfoRow("Device", gpu.adapterName);
        InfoRow("Backend", backendName);
        if (gpu.hasVram) InfoRow("VRAM", vramBuf);
        InfoRow("Resolution", resBuf);
        ImGui::EndTable();
    }
}

void DrawLoggingSection() {
    if (!ImGui::CollapsingHeader("Overlay & Logging", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    if (widgets::BeginSettingsTable("##DiagnosticsSettings")) {
        settings::PerformanceSettings perf = settings::StoredPerformance();
        widgets::SettingRow("Show FPS counter");
        if (ImGui::Checkbox("##ShowFpsCounter", &perf.showFpsCounter)) {
            settings::SavePerformance(perf);
        }

        widgets::SettingRow(
            "Log level",
            "Use Debug for hook failures, timing issues, and performance diagnostics");
        int logLevel = static_cast<int>(StoredLogLevel());
        if (ImGui::Combo("##LogLevel", &logLevel, kLogLevelLabels,
                         static_cast<int>(std::size(kLogLevelLabels)))) {
            SaveLogLevelToIni(settings::storage::ConfigFile().c_str(),
                              static_cast<LogLevel>(logLevel));
        }
        widgets::EndSettingsTable();
    }
}

void MetricCell(const char* label, const char* value) {
    ImGui::TextColored(ImVec4(0.72f, 0.72f, 0.72f, 1.0f), "%s", label);
    ImGui::TextUnformatted(value);
}

void DrawClassicDiagnosticsPanel() {
    if (widgets::BeginSettingsTable("##DiagnosticsSettings")) {
        widgets::SettingRow(
            "Log level",
            "Use Debug for hook failures, timing issues, and performance diagnostics");
        int logLevel = static_cast<int>(StoredLogLevel());
        if (ImGui::Combo("##LogLevel", &logLevel, kLogLevelLabels,
                         static_cast<int>(std::size(kLogLevelLabels)))) {
            SaveLogLevelToIni(
                settings::storage::ConfigFile().c_str(),
                static_cast<LogLevel>(logLevel));
        }

        settings::PerformanceSettings performance =
            settings::StoredPerformance();
        widgets::SettingRow("Show FPS counter");
        if (ImGui::Checkbox(
                "##ShowFpsCounter", &performance.showFpsCounter)) {
            settings::SavePerformance(performance);
        }
        widgets::EndSettingsTable();
    }

    ImGui::Spacing();
    const performance::FrameStatisticsSnapshot statistics =
        performance::CurrentFrameStatistics();
    if (!statistics.sampleCount || statistics.averageFrameMs <= 0.0f) {
        ImGui::TextDisabled("Collecting frame data...");
    } else {
        char averageFps[32]{};
        char frameTime[32]{};
        char onePercentLow[32]{};
        std::snprintf(averageFps, sizeof(averageFps), "%.1f",
                      1000.0f / statistics.averageFrameMs);
        std::snprintf(frameTime, sizeof(frameTime), "%.2f ms",
                      statistics.currentFrameMs);
        std::snprintf(onePercentLow, sizeof(onePercentLow), "%.1f",
                      statistics.onePercentLowFps);

        if (ImGui::BeginTable(
                "##MetricCards", 3,
                ImGuiTableFlags_SizingStretchSame |
                    ImGuiTableFlags_BordersInnerV)) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            MetricCell("Average FPS", averageFps);
            ImGui::TableSetColumnIndex(1);
            MetricCell("Frame time", frameTime);
            ImGui::TableSetColumnIndex(2);
            MetricCell("1% low", onePercentLow);
            ImGui::EndTable();
        }

        ImGui::Spacing();
        const float graphMaximum =
            std::clamp(statistics.worstFrameMs, 16.67f, 50.0f);
        const float graphHeight =
            90.0f * overlay::style::CurrentUiScale();
        const float graphWidth = ImGui::GetContentRegionAvail().x;

        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f);
        ImGui::BeginDisabled();
        ImGui::PlotLines(
            "##NovaFixFrametime", statistics.frameTimes.data(),
            static_cast<int>(statistics.sampleCount), 0, nullptr, 0.0f,
            graphMaximum, ImVec2(graphWidth, graphHeight));
        ImGui::EndDisabled();
        ImGui::PopStyleVar();

        ImGui::Text("Late frames: %u", statistics.missedFrames);
    }

    const MemorySnapshot& mem = QueryMemorySnapshot();
    if (mem.valid) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        char vaBuf[48]{};
        std::snprintf(vaBuf, sizeof(vaBuf), "%.0f / %.0f MiB",
                      mem.vaUsedMiB, mem.vaTotalMiB);
        char wsBuf[32]{};
        std::snprintf(wsBuf, sizeof(wsBuf), "%.1f MiB", mem.workingSetMiB);

        if (ImGui::BeginTable("##ClassicMemoryTable", 2,
                              ImGuiTableFlags_SizingStretchProp |
                                  ImGuiTableFlags_PadOuterX)) {
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.45f);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.55f);
            InfoRow("Virtual Address Space", vaBuf);
            if (mem.hasWorkingSet) InfoRow("Working Set (RAM)", wsBuf);
            ImGui::EndTable();
        }
    }

    const GpuSnapshot& gpu = QueryGpuSnapshot();
    const auto aspect = display::CurrentAspectRatio();
    const char* const backendName =
        d3d9::backend::IsDxvk() ? "DXVK (Direct3D 9)" : "Direct3D 9";
    char vramBuf[64]{};
    if (gpu.hasVram) {
        std::snprintf(vramBuf, sizeof(vramBuf), "%.0f / %.0f MiB",
                      gpu.vramUsedMiB, gpu.vramBudgetMiB);
    }
    char resBuf[48]{};
    if (aspect.valid) {
        std::snprintf(resBuf, sizeof(resBuf), "%ux%u", aspect.width, aspect.height);
    } else {
        std::snprintf(resBuf, sizeof(resBuf), "Unknown");
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    if (ImGui::BeginTable("##ClassicGpuTable", 2,
                          ImGuiTableFlags_SizingStretchProp |
                              ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.45f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.55f);
        if (gpu.hasAdapter) InfoRow("Device", gpu.adapterName);
        InfoRow("Backend", backendName);
        if (gpu.hasVram) InfoRow("VRAM", vramBuf);
        InfoRow("Resolution", resBuf);
        ImGui::EndTable();
    }
}

} // namespace

void DrawDiagnosticsPanel() {
    if (settings::ActiveInput().classicOverlayStyle) {
        DrawClassicDiagnosticsPanel();
        return;
    }

    DrawPerformanceSection();
    ImGui::Spacing();
    DrawMemorySection();
    ImGui::Spacing();
    DrawGpuSection();
    ImGui::Spacing();
    DrawLoggingSection();
}

} // namespace novafix::ui
