#pragma once

#include <RmlUi_Renderer_GL3.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class UiRenderer final : public RenderInterface_GL3
{
public:
    // What the interface does not cover stays transparent, for a surface over the game.
    void BeginTransparentFrame();

    std::string AddMemoryImage(std::vector<uint8_t> encoded);
    // An image from opaque RGBA pixels.
    std::string AddPixelImage(std::vector<uint8_t> rgba, int width, int height);
    void RemoveMemoryImage(const std::string & source);

    Rml::TextureHandle LoadTexture(Rml::Vector2i & dimensions, const Rml::String & source) override;

private:
    struct PixelImage
    {
        std::vector<uint8_t> rgba;
        int width;
        int height;
    };

    std::string NextMemorySource();

    std::unordered_map<std::string, std::vector<uint8_t>> m_memoryImages;
    std::unordered_map<std::string, PixelImage> m_pixelImages;
    uint64_t m_nextMemoryImage = 0;
};
