// Pixel format conversion, so that each application gets the format it asked
// for no matter which one the card is capturing in.
#pragma once

#include <cstddef>
#include <cstdint>

namespace deckmux {

enum class Matrix { Rec601, Rec709, Rec2020 };

// Bytes per row as defined by the DeckLink SDK; 0 for unsupported formats.
long rowBytesFor(uint32_t pixelFormat, long width);
bool isRgb(uint32_t pixelFormat);

void convertFrame(uint32_t sourceFormat, const uint8_t* source, long sourceRowBytes,
                  uint32_t targetFormat, uint8_t* target, long targetRowBytes,
                  long width, long height, Matrix matrix);

void fillBlack(uint32_t pixelFormat, uint8_t* target, long rowBytes, long width, long height);

// 32-bit interleaved samples to the requested width and channel count. Missing
// channels become silence.
void convertAudio(const int32_t* source, uint32_t sourceChannels, uint8_t* target,
                  uint32_t targetBits, uint32_t targetChannels, uint32_t samples);

}  // namespace deckmux
