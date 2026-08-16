#pragma once

#include <cstddef>

const unsigned char* mic_icon_png(bool muted, std::size_t* size);
void mic_icon_apply_level(unsigned char* px, int w, int h, int stride, bool bgra, float level);
