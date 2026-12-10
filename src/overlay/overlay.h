#pragma once

#include <windows.h>

#include <string_view>

struct IDirect3DDevice9;

namespace novafix::overlay {

void SelectPresentationWindow(HWND window);
HWND PresentationWindow();
IDirect3DDevice9* ActiveDevice();

bool IsOpen();
bool OpenedByGamepad();
bool CapturesInput();
bool CapturesControllerInput();
void CloseForFocusLoss();
// Suspend ImGui while the game handles a potentially cancelable close request.
void PrepareForApplicationClose();
void ForwardWin32InputMessage(HWND window, UINT message, WPARAM wParam,
                              LPARAM lParam);

void OnPresent(IDirect3DDevice9* device);
void ShowNotification(std::string_view text, ULONGLONG durationMs = 5000u);
bool OwnsDevice(IDirect3DDevice9* device);
void DetachDevice(IDirect3DDevice9* device);
void BeforeDeviceReset(IDirect3DDevice9* device);
void AfterDeviceReset(IDirect3DDevice9* device, HRESULT result);

} // namespace novafix::overlay
