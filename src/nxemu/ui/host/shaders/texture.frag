#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(location = 0) in vec2 fragTexCoord;
layout(location = 1) in vec4 fragColor;
layout(location = 0) out vec4 finalColor;

// Averages the texels a pixel covers. Blending two mip levels instead mixes in one smaller than
// what is drawn, which blurs icons: a 96 pixel icon drawn at 16 is mostly its 12 pixel level.
vec4 SampleArea(vec2 texCoord)
{
    const vec2 size = vec2(textureSize(tex, 0));
    const vec2 stepX = dFdx(texCoord);
    const vec2 stepY = dFdy(texCoord);
    const float texels = max(max(length(stepX * size), length(stepY * size)), 1.0);

    // The last level that is not smaller than what is drawn: a pixel covers one to two of its
    // texels. The reads spread with that number, from a single point to half a texel each way.
    const float level = floor(log2(texels));
    const float spread = 0.5 - 0.5 * exp2(level) / texels;
    const vec2 sum = (stepX + stepY) * spread;
    const vec2 difference = (stepX - stepY) * spread;
    return 0.25 * (textureLod(tex, texCoord + sum, level) + textureLod(tex, texCoord - sum, level) +
                   textureLod(tex, texCoord + difference, level) + textureLod(tex, texCoord - difference, level));
}

void main()
{
    finalColor = fragColor * SampleArea(fragTexCoord);
}
