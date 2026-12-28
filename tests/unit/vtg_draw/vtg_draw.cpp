// SPDX-License-Identifier: GPL-2.0-or-later
// yuzu_video_core/vtg_draw.h: the scratch of an indirect draw always fits and grows with the draws,
// and the words that describe a draw are those the shaders read.

#include <cstdio>

#include "yuzu_video_core/vtg_draw.h"

namespace {

namespace IR = VideoCommon::IR;
namespace DrawInfo = Shader::VtgDrawInfo;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

void TestScratch() {
    using VideoCommon::VtgScratch;
    const VtgScratch small{4, 4, 3, 4};
    Check(small.Fits(0, 0), "an empty draw fits");
    Check(small.Fits(VtgScratch::MAX_INVOCATIONS, 1), "the most invocations fit");
    Check(!small.Fits(uint64_t{VtgScratch::MAX_INVOCATIONS} + 1, 1), "one more does not");
    Check(!small.Fits(1, uint64_t{1} << 40), "a count over 32 bits is not cut");

    Check(small.IndirectCapacity(0, 100) == 256, "twice the largest draw, rounded up");
    Check(small.IndirectCapacity(4096, 100) == 4096, "a capacity never shrinks on its own");
    Check(small.IndirectCapacity(0, uint64_t{1} << 40) == VtgScratch::MAX_INVOCATIONS,
          "limited to the most invocations");
    // 128 words a vertex, 100 vertices a primitive: far too large at the limit
    const VtgScratch large{128, 128, 100, 100};
    const uint32_t capacity = large.IndirectCapacity(0, uint64_t{1} << 20);
    Check(large.Fits(capacity, capacity), "a reduced capacity fits");
    Check(!large.Fits(uint64_t{capacity} * 2, uint64_t{capacity} * 2), "and is the largest that does");
}

void TestDescription() {
    IR::VertexInputBlock input{};
    IR::VertexBuffersBlock buffers{};
    input.attributes[5].offset = 12;
    input.attributes[5].buffer = 3;
    input.attributes[5].enable = 1;
    input.divisors[3] = 7;
    input.instanced_mask = 1U << 3;
    buffers.buffers[3].stride = 48;
    IR::DrawBlocks blocks{};
    blocks.vertex_input = &input;
    blocks.vertex_buffers = &buffers;
    std::array<uint32_t, IR::VertexBuffersBlock::Count> misalignments{};
    misalignments[3] = 2;

    VideoCommon::VtgDrawWords words{};
    words[DrawInfo::XFB_OFFSETS] = 99;
    VideoCommon::DescribeVtgDraw(blocks, {30, 2, 5, 6, 10, 2, 4}, misalignments, words);
    Check(words[DrawInfo::VERTEX_COUNT] == 30 && words[DrawInfo::INSTANCE_COUNT] == 2 &&
              words[DrawInfo::BASE_VERTEX] == 5 && words[DrawInfo::BASE_INSTANCE] == 6,
          "counts and bases");
    Check(words[DrawInfo::INDEX_SIZE] == 2 && words[DrawInfo::INDEX_OFFSET] == 4 + 10 * 2 &&
              words[DrawInfo::INDEX_MASK] == 0xffff,
          "16-bit indices");
    const uint32_t* const attribute = &words[DrawInfo::ATTRIBUTES + 5 * DrawInfo::ATTRIBUTE_WORDS];
    Check(attribute[DrawInfo::ATTRIBUTE_OFFSET] == 14 &&
              attribute[DrawInfo::ATTRIBUTE_STRIDE] == 48 &&
              attribute[DrawInfo::ATTRIBUTE_INSTANCED] == 1 &&
              attribute[DrawInfo::ATTRIBUTE_DIVISOR] == 7,
          "an instanced attribute");
    Check(words[DrawInfo::XFB_OFFSETS] == 99, "the words of transform feedback are kept");

    VideoCommon::DescribeVtgDraw(blocks, {30, 1, 0, 0, 10, 0, 0}, misalignments, words);
    Check(words[DrawInfo::INDEX_SIZE] == 0 && words[DrawInfo::INDEX_OFFSET] == 0,
          "a draw without indices has no offset in them");
}

} // Anonymous namespace

int main() {
    TestScratch();
    TestDescription();
    if (failures == 0) {
        std::puts("vtg draw: passed");
    }
    return failures == 0 ? 0 : 1;
}
