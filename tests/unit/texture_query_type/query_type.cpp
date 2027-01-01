// SPDX-License-Identifier: GPL-2.0-or-later
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <vector>

using namespace Shader;
VideoSettings videoSettings{};

class Environment final : public Shader::Environment {
public:
  explicit Environment(TextureType bound_type_) : bound_type{bound_type_} {
    stage = Stage::Fragment;
  }
  TextureType bound_type;
  uint32_t cbuf_size{0x1000};
  uint32_t bound_samples{1};
  std::optional<TexturePoolInfo> texture_pool;
  std::optional<TexturePoolInfo> ReadTexturePoolInfo() override {
    return texture_pool;
  }
  unsigned sample_reads{};
  uint32_t ReadTextureSamples(uint32_t) override {
    ++sample_reads;
    return bound_samples;
  }
  TextureNumericType bound_numeric{};
  unsigned numeric_reads{};
  TextureNumericType ReadTextureNumericType(uint32_t) override {
    ++numeric_reads;
    return bound_numeric;
  }
  uint64_t ReadInstruction(uint32_t) override { return 0; }
  uint32_t ReadCbufValue(uint32_t, uint32_t) override { return 0; }
  uint32_t ReadCbufSize(uint32_t) override { return cbuf_size; }
  TextureType ReadTextureType(uint32_t) override { return bound_type; }
  TexturePixelFormat ReadTexturePixelFormat(uint32_t) override { return {}; }
  bool IsTexturePixelFormatInteger(uint32_t) override { return false; }
  uint32_t ReadViewportTransformState() override { return 0; }
  uint32_t TextureBoundBuffer() const override { return 2; }
  uint32_t LocalMemorySize() const override { return 0; }
  uint32_t SharedMemorySize() const override { return 0; }
  std::array<uint32_t, 3> WorkgroupSize() const override { return {1, 1, 1}; }
  bool HasHLEMacroState() const override { return false; }
  std::optional<ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
    return {};
  }
  void Dump(uint64_t, uint64_t) override {}
};

unsigned failures{};

constexpr uint32_t QUERIED_HANDLE = 0x40;
constexpr uint32_t OTHER_HANDLE = 0x48;

enum class Op { Query, Sample, Fetch, QueryLod };
struct Use {
  Op op;
  TextureType type{};
  uint32_t handle{QUERIED_HANDLE};
};

TextureType FirstQueryType(const std::vector<Use> &uses, TextureType bound_type,
                           bool *dimensions_only = nullptr) {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  IR::Inst *query{};
  for (const Use &use : uses) {
    IR::TextureInstInfo flags{};
    flags.type.Assign(use.type);
    const IR::Value handle{ir.Imm32(use.handle)};
    const IR::Value coords{
        ir.CompositeConstruct(ir.Imm32(0), ir.Imm32(0), ir.Imm32(0))};
    switch (use.op) {
    case Op::Query: {
      const IR::Value value{
          ir.ImageQueryDimension(handle, ir.Imm32(0), ir.Imm1(false))};
      if (!query)
        query = value.Inst();
      break;
    }
    case Op::Sample:
      (void)ir.ImageSampleExplicitLod(handle, coords, ir.Imm32(0.0f), {},
                                      flags);
      break;
    case Op::Fetch:
      (void)ir.ImageFetch(handle, coords, {}, ir.Imm32(0), {}, flags);
      break;
    case Op::QueryLod:
      (void)ir.ImageQueryLod(handle, coords, flags);
      break;
    }
  }
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  program.syntax_list = {
      {.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block},
      {.type = IR::AbstractSyntaxNode::Type::Return},
  };
  ::Environment env{bound_type};
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  Optimization::TexturePass(env, program, host);
  if (dimensions_only) {
    const uint32_t index = query->Flags<IR::TextureInstInfo>().descriptor_index;
    *dimensions_only = program.info.texture_descriptors.at(index).dimensions_only;
  }
  return query->Flags<IR::TextureInstInfo>().type;
}

void Check(const char *name, const std::vector<Use> &uses,
           TextureType bound_type, TextureType expected) {
  const TextureType type{FirstQueryType(uses, bound_type)};
  if (type != expected) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s: type %d, expected %d\n", name,
                 static_cast<int>(type), static_cast<int>(expected));
  }
}

enum class SamplesUse { QueryOnly, QueryAndSize, QueryAndFetch, Indexed };

// Whether the texture of a sample count query gets a multisampled descriptor.
bool QueryMultisampled(SamplesUse use, uint32_t bound_samples, unsigned &reads) {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  // Bindless handles read from c1[0x40]; the indexed one adds a runtime offset.
  const IR::U32 offset{
      use == SamplesUse::Indexed
          ? IR::U32{ir.IAdd(ir.Imm32(0x40),
                            ir.ShiftLeftLogical(ir.GetCbuf(ir.Imm32(2), ir.Imm32(0)),
                                                ir.Imm32(2)))}
          : ir.Imm32(0x40)};
  const IR::Value handle{ir.GetCbuf(ir.Imm32(1), offset)};
  IR::TextureInstInfo flags{};
  flags.type.Assign(TextureType::Color2D);
  const IR::U32 samples{ir.ImageQuerySamples(handle)};
  if (use == SamplesUse::QueryAndSize)
    (void)ir.ImageQueryDimension(handle, ir.Imm32(0), ir.Imm1(false));
  if (use == SamplesUse::QueryAndFetch) {
    const IR::Value coords{ir.CompositeConstruct(ir.Imm32(0), ir.Imm32(0))};
    (void)ir.ImageFetch(handle, coords, {}, ir.Imm32(0), {}, flags);
  }
  (void)samples;
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  program.syntax_list = {
      {.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block},
      {.type = IR::AbstractSyntaxNode::Type::Return},
  };
  ::Environment env{TextureType::Color2D};
  env.bound_samples = bound_samples;
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  Optimization::TexturePass(env, program, host);
  reads = env.sample_reads;
  bool multisampled{}, from_binding{};
  for (const auto &desc : program.info.texture_descriptors) {
    multisampled |= desc.is_multisample;
    from_binding |= desc.samples_from_binding;
  }
  // Marked exactly when the bound texture decided, so a later binding can be checked.
  if (from_binding != (reads != 0))
    reads = 1000;
  return multisampled;
}

void CheckSamples(const char *name, SamplesUse use, uint32_t bound_samples,
                  bool expected, bool expect_read) {
  unsigned reads{};
  const bool multisampled{QueryMultisampled(use, bound_samples, reads)};
  if (multisampled != expected || (reads != 0) != expect_read) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s: multisampled %d (expected %d), reads %u\n",
                 name, multisampled, expected, reads);
  }
}

enum class TexelUse { Raw, Float, FloatThenRaw, RawDepth, FloatRegister, Copy, CopyAndFloat };

// The numeric type a fetched or sampled texture is declared with.
void CheckNumeric(const char *name, TexelUse use, TextureType type,
                  TextureNumericType bound, TextureNumericType expected,
                  unsigned expected_reads) {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  const IR::Value handle{ir.Imm32(QUERIED_HANDLE)};
  IR::TextureInstInfo flags{};
  flags.type.Assign(type);
  flags.is_depth.Assign(use == TexelUse::RawDepth ? 1 : 0);
  const auto fetch{[&] {
    const IR::Value coords{type == TextureType::Buffer
                               ? IR::Value{ir.Imm32(0)}
                               : ir.CompositeConstruct(ir.Imm32(0), ir.Imm32(0))};
    return ir.ImageFetch(handle, coords, {}, ir.Imm32(0), {}, flags);
  }};
  if (use == TexelUse::Float || use == TexelUse::FloatThenRaw) {
    const IR::F32 texel{ir.CompositeExtract(fetch(), 0)};
    (void)ir.FPAdd(texel, texel);
  }
  if (use == TexelUse::Raw || use == TexelUse::FloatThenRaw || use == TexelUse::RawDepth) {
    const IR::U32 bits{ir.BitCast<IR::U32>(IR::F32{ir.CompositeExtract(fetch(), 1)})};
    (void)ir.IAdd(bits, bits);
  }
  if (use == TexelUse::FloatRegister) {
    // How the translator writes a component to a register, then reads it as a float
    const IR::U32 reg{ir.BitCast<IR::U32>(IR::F32{ir.CompositeExtract(fetch(), 0)})};
    const IR::F32 texel{ir.BitCast<IR::F32>(reg)};
    ir.SetFragDepth(ir.FPAdd(texel, texel));
  }
  if (use == TexelUse::Copy || use == TexelUse::CopyAndFloat) {
    const IR::Value texel{fetch()};
    for (uint32_t component = 0; component < 4; ++component) {
      const IR::U32 reg{ir.BitCast<IR::U32>(IR::F32{ir.CompositeExtract(texel, component)})};
      const IR::F32 value{ir.BitCast<IR::F32>(reg)};
      ir.SetFragColor(0, component, value);
      if (use == TexelUse::CopyAndFloat && component == 3)
        ir.SetFragDepth(ir.FPAdd(value, value));
    }
  }
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  program.syntax_list = {
      {.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block},
      {.type = IR::AbstractSyntaxNode::Type::Return},
  };
  ::Environment env{type};
  env.bound_numeric = bound;
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  host.support_snorm_render_buffer = true;
  Optimization::ConstantPropagationPass(env, program);
  Optimization::TexturePass(env, program, host);
  const Info &info{program.info};
  const size_t count{info.texture_descriptors.size() +
                     info.texture_buffer_descriptors.size()};
  const TextureNumericType declared{
      type == TextureType::Buffer
          ? info.texture_buffer_descriptors.at(0).numeric_type
          : info.texture_descriptors.at(0).numeric_type};
  const bool from_binding{
      type == TextureType::Buffer
          ? info.texture_buffer_descriptors.at(0).numeric_type_from_binding
          : info.texture_descriptors.at(0).numeric_type_from_binding};
  const bool expected_from_binding{expected_reads != 0};
  if (count != 1 || declared != expected || env.numeric_reads != expected_reads ||
      from_binding != expected_from_binding) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s: %zu textures, numeric type %u, from_binding %u, %u reads\n",
                 name, count, static_cast<uint32_t>(declared), static_cast<uint32_t>(from_binding),
                 env.numeric_reads);
  }
}

void CheckNumericTypes() {
  using enum TextureNumericType;
  for (const TextureType type : {TextureType::Color2D, TextureType::Buffer}) {
    CheckNumeric("raw unsigned", TexelUse::Raw, type, UnsignedInt, UnsignedInt, 1);
    CheckNumeric("raw signed", TexelUse::Raw, type, SignedInt, SignedInt, 1);
    CheckNumeric("raw bits of a float texture", TexelUse::Raw, type,
                 TextureNumericType::Float, TextureNumericType::Float, 1);
    CheckNumeric("float operations never ask", TexelUse::Float, type,
                 UnsignedInt, TextureNumericType::Float, 0);
    CheckNumeric("accesses share the integer type", TexelUse::FloatThenRaw,
                 type, UnsignedInt, UnsignedInt, 1);
    CheckNumeric("float operations through a register never ask", TexelUse::FloatRegister,
                 type, UnsignedInt, TextureNumericType::Float, 0);
    CheckNumeric("a copy keeps the type", TexelUse::Copy, type, SignedInt, SignedInt, 1);
    CheckNumeric("a copy that is also computed is float", TexelUse::CopyAndFloat, type,
                 UnsignedInt, TextureNumericType::Float, 0);
  }
  CheckNumeric("depth stays float", TexelUse::RawDepth, TextureType::Color2D,
               UnsignedInt, TextureNumericType::Float, 0);
}

uint32_t Evaluate(IR::Value value, uint32_t lane) {
  value = value.Resolve();
  if (value.IsImmediate())
    return value.U32();
  const IR::Inst *const inst = value.Inst();
  if (inst->GetOpcode() == IR::Opcode::LaneId)
    return lane;
  const uint32_t lhs = Evaluate(inst->Arg(0), lane);
  const uint32_t rhs = Evaluate(inst->Arg(1), lane);
  switch (inst->GetOpcode()) {
  case IR::Opcode::IAdd32:
    return lhs + rhs;
  case IR::Opcode::ShiftLeftLogical32:
    return lhs << rhs;
  case IR::Opcode::ShiftRightLogical32:
    return lhs >> rhs;
  case IR::Opcode::UMin32:
    return std::min(lhs, rhs);
  default:
    std::abort();
  }
}

// LDC sign-extends its displacement, so c1[((lane + 1) << 4) - 16] is a valid handle
// array. A size query has no runtime fallback: the handle must be tracked.
void CheckNegativeDisplacement() {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  const IR::U32 next_lane{ir.IAdd(ir.LaneId(), ir.Imm32(1))};
  const IR::U32 offset{
      ir.IAdd(ir.ShiftLeftLogical(next_lane, ir.Imm32(4)), ir.Imm32(-16))};
  const IR::Value query{ir.ImageQueryDimension(ir.GetCbuf(ir.Imm32(1), offset),
                                               ir.Imm32(0), ir.Imm1(false))};
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  ::Environment env{TextureType::Color2D};
  env.cbuf_size = 512;
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  host.max_bindless_descriptors_per_stage = 4096;
  try {
    Optimization::TexturePass(env, program, host);
  } catch (const std::exception &e) {
    ++failures;
    std::fprintf(stderr, "FAIL: negative displacement: %s\n", e.what());
    return;
  }
  bool valid = program.info.texture_descriptors.size() == 1;
  if (valid) {
    const TextureDescriptor &desc = program.info.texture_descriptors.front();
    valid = desc.cbuf_offset == 0 && desc.count == 32 && desc.stride == 16;
    for (uint32_t lane = 0; valid && lane < 32; ++lane)
      valid = Evaluate(query.Inst()->Arg(0), lane) == lane;
  }
  if (!valid) {
    ++failures;
    std::fputs("FAIL: negative displacement selects another handle\n", stderr);
  }
}

void CheckDirectSampling(uint32_t threshold, uint32_t budget, bool linked, bool expected) {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  IR::TextureInstInfo flags{};
  flags.type.Assign(TextureType::Color2D);
  const IR::Value coords{ir.CompositeConstruct(ir.Imm32(0.0f), ir.Imm32(0.0f))};
  const IR::Value bound = ir.ImageSampleExplicitLod(
      ir.Imm32(QUERIED_HANDLE), coords, ir.Imm32(0.0f), {}, flags);
  const IR::U32 handle = ir.GetCbuf(ir.Imm32(1), ir.Imm32(OTHER_HANDLE));
  const IR::Value indirect = ir.ImageSampleExplicitLod(
      handle, coords, ir.Imm32(0.0f), {}, flags);
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  ::Environment env{TextureType::Color2D};
  env.texture_pool = TexturePoolInfo{.num_textures = 12,
                                    .num_samplers = linked ? 12U : 4U,
                                    .linked_samplers = linked};
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  host.direct_texture_threshold = threshold;
  host.max_bindless_descriptors_per_stage = budget;
  Optimization::TexturePass(env, program, host);
  const Info& info = program.info;
  const bool valid = expected
      ? info.texture_descriptors.size() == 1 && info.texture_descriptors[0].is_direct &&
            info.texture_descriptors[0].count == 12 &&
            info.runtime_sampler_count == (linked ? 12U : 4U) &&
            info.runtime_samplers_linked == linked &&
            !bound.Inst()->Arg(0).IsEmpty() && !indirect.Inst()->Arg(0).IsEmpty()
      : info.texture_descriptors.size() == 2 && !info.texture_descriptors[0].is_direct &&
            !info.texture_descriptors[1].is_direct && info.runtime_sampler_count == 0;
  if (!valid) {
    ++failures;
    std::fprintf(stderr, "direct sampling failed for threshold %u, budget %u, linked %d\n",
                 threshold, budget, linked);
  }
}

void CheckDimensions(const char *name, const std::vector<Use> &uses, bool expected) {
  bool dimensions_only{};
  FirstQueryType(uses, TextureType::Color2D, &dimensions_only);
  if (dimensions_only != expected) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s: unexpected dimensions-only flag\n", name);
  }
}

// One path overwrites a screen coordinate. Only a use excluding that path
// can replace the sample with a local attachment read.
void CheckScreenPhi(bool inverse, bool independent, bool expect_local, bool gradient = false) {
  using Node = IR::AbstractSyntaxNode;
  ObjectPool<IR::Inst> pool;
  IR::Block entry{pool}, left{pool}, merge{pool}, sample{pool}, end{pool};
  IR::IREmitter ir{entry}, alternate{left}, join{merge}, body{sample};
  const IR::U1 predicate = ir.INotEqual(ir.GetAttributeU32(IR::Attribute::Generic1X), ir.Imm32(0));
  const IR::F32 reciprocal{ir.FPRecip(ir.GetAttribute(IR::Attribute::Generic0W))};
  const IR::F32 x{ir.FPMul(ir.GetAttribute(IR::Attribute::Generic0X), reciprocal)};
  const IR::F32 y{ir.FPMul(ir.GetAttribute(IR::Attribute::Generic0Y), reciprocal)};
  IR::Inst& phi = *merge.PrependNewInst(merge.end(), IR::Opcode::Phi, {},
                                        static_cast<uint32_t>(IR::Type::U32));
  phi.AddPhiOperand(&entry, ir.BitCast<IR::U32>(x));
  phi.AddPhiOperand(&left, alternate.GetCbuf(alternate.Imm32(4), alternate.Imm32(16)));
  const IR::U1 guard = independent
      ? join.INotEqual(join.GetAttributeU32(IR::Attribute::Generic1Y), join.Imm32(0))
      : inverse ? join.LogicalNot(predicate) : predicate;
  const IR::F32 merged = body.BitCast<IR::F32>(IR::U32{IR::Value{&phi}});
  IR::TextureInstInfo flags{};
  flags.type.Assign(TextureType::Color2D);
  IR::Inst* const read = body.ImageSampleImplicitLod(
      body.Imm32(0), body.CompositeConstruct(merged, y), {}, {}, {}, flags).Inst();
  read->ReplaceOpcode(gradient ? IR::Opcode::ImageGradient : IR::Opcode::ImageSampleImplicitLod);
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&entry, &left, &merge, &sample, &end};
  program.syntax_list = {
      {.data = {.block = &entry}, .type = Node::Type::Block},
      {.data = {.if_node = {predicate, &left, &merge}}, .type = Node::Type::If},
      {.data = {.block = &left}, .type = Node::Type::Block},
      {.data = {.end_if = {&merge}}, .type = Node::Type::EndIf},
      {.data = {.block = &merge}, .type = Node::Type::Block},
      {.data = {.if_node = {guard, &sample, &end}}, .type = Node::Type::If},
      {.data = {.block = &sample}, .type = Node::Type::Block},
      {.data = {.end_if = {&end}}, .type = Node::Type::EndIf},
      {.data = {.block = &end}, .type = Node::Type::Block},
      {.type = Node::Type::Return},
  };
  program.info.interpolation[0] = Interpolation::Smooth;
  program.info.texture_descriptors.push_back({.type = TextureType::Color2D, .count = 1});
  if (Optimization::FindPixelLocalTextureReads(program, 1) != expect_local) {
    ++failures;
    std::fprintf(stderr, "FAIL: conditional screen coordinate inverse=%d independent=%d\n",
                 inverse, independent);
  }
}

// Coordinates in pixels are divided by the size of the texture that is sampled (FAST RMX), also when
// it is not the first one of the shader.
void CheckPixelCoordinates() {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  const IR::Value coords{ir.CompositeConstruct(ir.Imm32(1.0f), ir.Imm32(2.0f))};
  IR::TextureInstInfo flags{};
  flags.type.Assign(TextureType::Color2D);
  for (const uint32_t handle : {0x40U, 0x48U, 0x50U}) {
    (void)ir.ImageSampleImplicitLod(ir.Imm32(handle), coords, IR::F32{}, {}, IR::F32{}, flags);
  }
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  program.syntax_list = {
      {.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block},
      {.type = IR::AbstractSyntaxNode::Type::Return},
  };
  ::Environment env{TextureType::Color2DRect};
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  Optimization::TexturePass(env, program, host);

  std::vector<uint32_t> sampled;
  std::optional<uint32_t> measured;
  for (const IR::Inst &inst : block.Instructions()) {
    const uint32_t index{inst.Flags<IR::TextureInstInfo>().descriptor_index};
    if (inst.GetOpcode() == IR::Opcode::ImageQueryDimensions) {
      measured = index;
    } else if (inst.GetOpcode() == IR::Opcode::ImageSampleImplicitLod) {
      if (measured != index) {
        ++failures;
        std::fprintf(stderr, "FAIL: texture %u is sampled with the size of texture %d\n", index,
                     measured ? static_cast<int>(*measured) : -1);
      }
      sampled.push_back(index);
      measured.reset();
    }
  }
  if (sampled.size() != 3 || sampled[0] == sampled[1] || sampled[1] == sampled[2] ||
      sampled[0] == sampled[2]) {
    ++failures;
    std::fprintf(stderr, "FAIL: three textures with coordinates in pixels\n");
  }
}

int main() {
  CheckPixelCoordinates();
  CheckNumericTypes();
  CheckScreenPhi(true, false, true);
  CheckScreenPhi(true, false, false, true);
  CheckScreenPhi(false, false, false);
  CheckScreenPhi(false, true, false);
  CheckDimensions("repeated queries", {{Op::Query}, {Op::Query}}, true);
  CheckDimensions("query then fetch", {{Op::Query}, {Op::Fetch, TextureType::Color2D}}, false);
  CheckDimensions("sample then query", {{Op::Sample, TextureType::Color2D}, {Op::Query}}, false);
  CheckDimensions("unrelated fetch", {{Op::Query}, {Op::Fetch, TextureType::Color2D,
                                                    QUERIED_HANDLE + 4}}, true);
  CheckDirectSampling(0, 32, false, false);
  CheckDirectSampling(3, 32, false, false);
  CheckDirectSampling(2, 15, false, false);
  CheckDirectSampling(2, 16, false, true);
  CheckDirectSampling(2, 24, true, true);
  using enum TextureType;
  CheckSamples("query only, 1x texture", SamplesUse::QueryOnly, 1, false, true);
  CheckSamples("query only, 4x texture", SamplesUse::QueryOnly, 4, true, true);
  CheckSamples("query and size, 4x texture", SamplesUse::QueryAndSize, 4, true,
               true);
  // A fetch of the texture decides on its own; the bound texture is not asked.
  CheckSamples("query and fetch", SamplesUse::QueryAndFetch, 4, false, false);
  // The base entry of an indexed handle is not the texture read at run time.
  CheckSamples("indexed handle", SamplesUse::Indexed, 4, false, false);
  Check("matching siblings override a stale descriptor (Pokemon Z-A)",
        {{Op::Sample, Color2D}, {Op::Query}, {Op::Sample, Color2D}}, Color1D,
        Color2D);
  Check("conflicting siblings",
        {{Op::Sample, Color2D}, {Op::Query}, {Op::Sample, ColorArray2D}},
        ColorCube, ColorCube);
  Check("conflicting siblings, reversed",
        {{Op::Sample, ColorArray2D}, {Op::Query}, {Op::Sample, Color2D}},
        ColorCube, ColorCube);
  Check("no sibling", {{Op::Query}}, Color3D, Color3D);
  Check("no eligible sibling",
        {{Op::Query},
         {Op::Query},
         {Op::Fetch, Color1D},
         {Op::Fetch, Buffer},
         {Op::QueryLod, Color2D},
         {Op::Sample, Color2D, OTHER_HANDLE}},
        Color3D, Color3D);
  Check("ineligible siblings do not conflict",
        {{Op::Fetch, Color1D},
         {Op::QueryLod, ColorArray2D},
         {Op::Fetch, Buffer},
         {Op::Sample, ColorArray2D, OTHER_HANDLE},
         {Op::Query},
         {Op::Sample, Color2D}},
        Color1D, Color2D);
  CheckNegativeDisplacement();
  if (failures != 0)
    return 1;
  std::puts("texture query type tests passed");
  return 0;
}
