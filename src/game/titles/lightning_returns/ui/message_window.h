#pragma once

#include <stddef.h>
#include <stdint.h>

namespace novafix::game {
class ImageView;
}

namespace novafix::game::lr_message_window {

bool Bind(const ImageView& image);
bool Available();
int Language();
int WideToGameText(char* dst, const wchar_t* src);

void* CreateRawSystemMessage(const char* nativeText);
void SetLayer(void* product, int layer);

bool AppendText(char* dst, size_t dstCap, size_t& ioLen,
                const wchar_t* src, size_t srcLen);
bool ConvertText(const wchar_t* src, size_t srcLen,
                 char* dst, size_t dstCap, size_t* outLen = nullptr);

void* Open(const char* message, int layer = 2,
           int horizontalAlignment = 1, int verticalAlignment = 1);
void* OpenChoice(const char* message, int layer = 2,
                 int horizontalAlignment = 1,
                 int verticalAlignment = 1);
bool Close(void* product);
bool FocusChoice(void* product);

} // namespace novafix::game::lr_message_window
