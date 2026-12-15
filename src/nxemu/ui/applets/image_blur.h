#pragma once
#include <cstdint>
#include <vector>

// Blurs RGBA pixels in place, close to a gaussian of the radius in pixels; the pixels past the edges are taken as the
// edge pixel.
void BlurPixels(uint8_t * rgba, int width, int height, int radius);

// Averages each factor by factor block of RGBA pixels into one; the pixels past the last whole block are dropped.
void ShrinkPixels(std::vector<uint8_t> & rgba, int & width, int & height, int factor);
