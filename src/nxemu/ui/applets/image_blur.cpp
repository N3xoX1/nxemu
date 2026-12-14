#include "image_blur.h"
#include <algorithm>
#include <vector>

namespace
{
// Three box blur passes (close to a gaussian) along one axis, the pixels past the edges taken as the edge pixel
void BoxBlurAxis(uint8_t * pixels, int width, int height, int radius, bool vertical)
{
    const int length = vertical ? height : width;
    const int lines = vertical ? width : height;
    const size_t step = vertical ? static_cast<size_t>(width) * 4 : 4;
    const size_t lineStep = vertical ? 4 : static_cast<size_t>(width) * 4;
    std::vector<uint32_t> line(static_cast<size_t>(length) * 4);
    const uint32_t window = static_cast<uint32_t>(radius * 2 + 1);
    for (int l = 0; l < lines; l++)
    {
        uint8_t * base = pixels + l * lineStep;
        for (int pass = 0; pass < 3; pass++)
        {
            for (int i = 0; i < length; i++)
            {
                for (int c = 0; c < 4; c++)
                {
                    line[i * 4 + c] = base[i * step + c];
                }
            }
            for (int c = 0; c < 4; c++)
            {
                uint32_t sum = 0;
                for (int k = -radius; k <= radius; k++)
                {
                    sum += line[std::clamp(k, 0, length - 1) * 4 + c];
                }
                for (int i = 0; i < length; i++)
                {
                    base[i * step + c] = static_cast<uint8_t>((sum + window / 2) / window);
                    sum += line[std::min(i + radius + 1, length - 1) * 4 + c];
                    sum -= line[std::max(i - radius, 0) * 4 + c];
                }
            }
        }
    }
}
} // namespace

void BlurPixels(uint8_t * rgba, int width, int height, int radius)
{
    BoxBlurAxis(rgba, width, height, radius, false);
    BoxBlurAxis(rgba, width, height, radius, true);
}

void ShrinkPixels(std::vector<uint8_t> & rgba, int & width, int & height, int factor)
{
    const int smallWidth = width / factor;
    const int smallHeight = height / factor;
    const size_t stride = static_cast<size_t>(width) * 4;
    const uint32_t count = static_cast<uint32_t>(factor * factor);
    // In place: a block is written at or before where it was read from.
    uint8_t * out = rgba.data();
    for (int y = 0; y < smallHeight; y++)
    {
        for (int x = 0; x < smallWidth; x++)
        {
            const uint8_t * block = rgba.data() + y * factor * stride + static_cast<size_t>(x) * factor * 4;
            uint32_t sum[4] = {};
            for (int row = 0; row < factor; row++)
            {
                for (int i = 0; i < factor * 4; i++)
                {
                    sum[i % 4] += block[row * stride + i];
                }
            }
            for (const uint32_t channel : sum)
            {
                *out++ = static_cast<uint8_t>((channel + count / 2) / count);
            }
        }
    }
    width = smallWidth;
    height = smallHeight;
    rgba.resize(static_cast<size_t>(width) * height * 4);
    rgba.shrink_to_fit();
}
