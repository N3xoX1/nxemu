// SPDX-License-Identifier: GPL-2.0-or-later
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/bindless_descriptor.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace Shader;
VideoSettings videoSettings{};
std::filesystem::path emit_directory;
class Environment final : public Shader::Environment {
public:
  Environment() { stage = Stage::Fragment; }
  uint32_t size = 16384;
  std::optional<TexturePoolInfo> pool;
  std::optional<TexturePoolInfo> ReadTexturePoolInfo() override { return pool; }
  uint64_t ReadInstruction(uint32_t) override { return 0; }
  uint32_t ReadCbufValue(uint32_t, uint32_t offset) override {
    if (offset > size || size - offset < 4)
      std::abort();
    return 0;
  }
  uint32_t ReadCbufSize(uint32_t) override { return size; }
  TextureType ReadTextureType(uint32_t) override { return TextureType::Color2D; }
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
double pass_ns{};
void Check(bool valid, const char *message) {
  if (!valid) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", message);
  }
}

// Evaluate the production-generated descriptor index with an independent guest
// input.
uint32_t Evaluate(IR::Value value, uint32_t input) {
  value = value.Resolve();
  if (value.IsImmediate())
    return value.U32();
  const auto *inst = value.Inst();
  const auto arg = [&](size_t i) { return Evaluate(inst->Arg(i), input); };
  switch (inst->GetOpcode()) {
  case IR::Opcode::GetCbufU32:
    return input;
  case IR::Opcode::IAdd32:
    return arg(0) + arg(1);
  case IR::Opcode::IMul32:
    return arg(0) * arg(1);
  case IR::Opcode::BitwiseAnd32:
    return arg(0) & arg(1);
  case IR::Opcode::UMin32:
    return std::min(arg(0), arg(1));
  case IR::Opcode::ShiftLeftLogical32:
    return arg(0) << arg(1);
  case IR::Opcode::ShiftRightLogical32:
    return arg(0) >> arg(1);
  case IR::Opcode::FindUMsb32:
    return arg(0) ? 31U - std::countl_zero(arg(0)) : ~0U;
  default:
    std::abort();
  }
}

enum class HandlePacking { None, Or, Add };

void Case(uint32_t stride, uint32_t base, unsigned mode, bool shift = false,
          HandlePacking packing = HandlePacking::None) {
  ObjectPool<IR::Inst> pool;
  IR::Block block{pool};
  IR::IREmitter ir{block};
  ir.Prologue();
  auto index = ir.GetCbuf(ir.Imm32(3), ir.Imm32(0));
  if (mode == 1)
    index = ir.BitwiseAnd(index, ir.Imm32(31));
  if (mode == 2)
    index = ir.FindUMsb(index);
  IR::U32 offset = shift ? IR::U32{ir.ShiftLeftLogical(
                               index, ir.Imm32(std::countr_zero(stride)))}
                         : ir.IMul(index, ir.Imm32(stride));
  if (base)
    offset = ir.IAdd(ir.Imm32(base), offset);
  auto handle = ir.GetCbuf(ir.Imm32(2), offset);
  if (packing != HandlePacking::None) {
    const auto texture = ir.BitFieldExtract(handle, ir.Imm32(0), ir.Imm32(20));
    const auto sampler = ir.GetCbuf(ir.Imm32(5), ir.Imm32(3928));
    const auto shifted_sampler = ir.ShiftLeftLogical(sampler, ir.Imm32(20));
    handle = packing == HandlePacking::Add ? IR::U32{ir.IAdd(texture, shifted_sampler)}
                                          : ir.BitwiseOr(texture, shifted_sampler);
  }
  IR::TextureInstInfo flags{};
  flags.type.Assign(TextureType::Color2D);
  const auto fetch =
      ir.ImageFetch(handle, ir.CompositeConstruct(ir.Imm32(0), ir.Imm32(0)), {},
                    ir.Imm32(0), {}, flags);
  for (uint32_t component = 0; component < 4; ++component)
    ir.SetFragColor(0, component,
                    IR::F32{ir.CompositeExtract(fetch, component)});
  ir.Epilogue();
  IR::Program program{};
  program.stage = Stage::Fragment;
  program.blocks = {&block};
  program.post_order_blocks = {&block};
  program.syntax_list = {
      {.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block},
      {.type = IR::AbstractSyntaxNode::Type::Return},
  };
  ::Environment env;
  HostTranslateInfo host{};
  host.support_separate_sampler = true;
  host.max_bindless_descriptors_per_stage = 32768;
  const auto start = std::chrono::steady_clock::now();
  Optimization::TexturePass(env, program, host);
  pass_ns += std::chrono::duration<double, std::nano>(
                 std::chrono::steady_clock::now() - start)
                 .count();
  Check(program.info.texture_descriptors.size() == 1, "one descriptor");
  if (program.info.texture_descriptors.size() != 1)
    return;
  const auto &desc = program.info.texture_descriptors.front();
  if (packing != HandlePacking::None) {
    Check(!desc.is_direct && desc.mask == 0xfffffU &&
              desc.has_secondary && desc.secondary_cbuf_index == 5 &&
              desc.secondary_cbuf_offset == 3928 &&
              desc.secondary_shift_left == 20,
          "unsigned extraction retains the dynamic TIC and fixed TSC");
  }
  Check(uint64_t(desc.cbuf_offset) + uint64_t(desc.count - 1) * desc.stride + 4 <=
            env.size,
        "all uploaded handles fit the cbuf");
  // A wrapped (negative) base needs the whole buffer enumerated at the index alignment.
  if ((mode == 1 && base < env.size) || (mode == 2 && base == 0)) {
    Check(desc.stride == stride && desc.count == 32, "compact bounded array");
  }
  const auto test = [&](uint32_t input) {
    const uint32_t guest_offset = Evaluate(offset, input);
    if (guest_offset > env.size - 4)
      return;
    // A draw-uniform index is read from its cbuf when the pipeline binds.
    const uint32_t uniform = desc.has_index_cbuf ? input << desc.index_shift : 0;
    const uint32_t selected =
        desc.count == 1 ? 0 : Evaluate(fetch.Inst()->Arg(0), input);
    const uint32_t host_offset = desc.cbuf_offset + uniform + selected * desc.stride;
    if (host_offset != guest_offset) {
      ++failures;
      std::fprintf(
          stderr,
          "FAIL: stride=%u base=%u mode=%u input=%08x guest=%u host=%u\n",
          stride, base, mode, input, guest_offset, host_offset);
    }
  };
  for (uint32_t i = 0; i < 64; ++i)
    test(i);
  for (uint32_t i : {0xffffffffU, 0x80000000U, 0x40000001U, 0xfffffffeU})
    test(i);
  if (!emit_directory.empty()) {
    try {
      Optimization::DeadCodeEliminationPass(program);
      Optimization::CollectShaderInfoPass(env, program);
      Profile profile{};
      profile.supported_spirv = 0x00010300;
      profile.support_sampled_image_array_nonuniform_indexing = true;
      RuntimeInfo runtime{};
      Backend::Bindings bindings{};
      const auto words =
          Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
      const auto name = std::to_string(stride) + "-" + std::to_string(base) +
                        "-" + std::to_string(mode) + (shift ? "-shift" : "");
      std::ofstream binary(emit_directory / (name + ".spv"), std::ios::binary);
      binary.write(reinterpret_cast<const char *>(words.data()),
                   words.size() * sizeof(uint32_t));
    } catch (const std::exception &e) {
      std::fprintf(stderr, "Shader emission: %s\n", e.what());
      std::exit(1);
    }
  }
}

// A large array is read from the guest texture table instead of one descriptor per handle.
bool SelectsTable(uint32_t stride, std::optional<TexturePoolInfo> pool,
                  bool reads_table = false, bool separate_sampler = true, bool two_types = false) {
  ObjectPool<IR::Inst> insts;
  IR::Block block{insts};
  IR::IREmitter ir{block};
  ir.Prologue();
  IR::TextureInstInfo flags{};
  flags.type.Assign(TextureType::Color2D);
  const auto fetch = [&](const IR::U32 &handle) {
    const IR::Value color = ir.ImageSampleImplicitLod(
        handle, ir.CompositeConstruct(ir.Imm32(0.0f), ir.Imm32(0.0f)), {}, {}, {}, flags);
    ir.SetFragColor(0, 0, IR::F32{ir.CompositeExtract(color, 0)});
  };
  // 32 records of 304 bytes, or as many as the buffer holds
  IR::U32 index = ir.GetCbuf(ir.Imm32(3), ir.Imm32(0));
  if (stride > 4)
    index = ir.BitwiseAnd(index, ir.Imm32(31));
  fetch(ir.GetCbuf(ir.Imm32(2), ir.IMul(index, ir.Imm32(stride))));
  if (two_types) {
    flags.type.Assign(TextureType::Color1D);
    fetch(ir.GetCbuf(ir.Imm32(2), ir.IMul(index, ir.Imm32(stride))));
  }
  if (reads_table) {
    // A handle computed by the shader: nothing but the table can serve it
    fetch(ir.BitCast<IR::U32>(ir.GetAttribute(IR::Attribute::Generic0X)));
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
  ::Environment env;
  env.pool = pool;
  HostTranslateInfo host{};
  host.support_separate_sampler = separate_sampler;
  host.max_bindless_descriptors_per_stage = 100000;
  Optimization::TexturePass(env, program, host);
  return std::ranges::all_of(program.info.texture_descriptors,
                             [](const auto &desc) { return desc.is_direct; });
}

int main(int argc, char **argv) {
  if (argc == 3) {
    emit_directory = argv[2];
    std::filesystem::create_directories(emit_directory);
  }
  for (uint32_t stride : {4U, 8U, 16U, 192U, 304U}) {
    for (uint32_t base : {0U, 512U})
      for (unsigned mode = 0; mode < 3; ++mode)
        Case(stride, base, mode);
  }
  for (uint32_t stride : {4U, 16U, 304U}) {
    for (unsigned mode = 0; mode < 3; ++mode)
      Case(stride, ~0U - 15U, mode);
    Case(stride, ~0U - 511U, 0);
  }
  Case(16, 0, 0, true);
  Case(16, 512, 0, true);
  Case(16, ~0U - 15U, 0, true);
  Case(192, 48, 1, false, HandlePacking::Or);
  Case(16, 12, 1, false, HandlePacking::Add);
  const TexturePoolInfo pool{.num_textures = 65536, .num_samplers = 4096};
  Check(!SelectsTable(4, pool, false, true, true), "two typed tables exceed the stage limit");
  Check(SelectsTable(4, pool), "thousands of handles are read from the table");
  Check(!SelectsTable(304, pool), "a small array keeps its own descriptors");
  Check(SelectsTable(304, pool, true), "unless the shader reads the table anyway");
  Check(!SelectsTable(4, std::nullopt), "no table to read from");
  Check(!SelectsTable(4, TexturePoolInfo{.num_textures = 99000, .num_samplers = 4096}),
        "a table beyond the host limit is not used");
  Check(!SelectsTable(4, pool, false, false), "the table needs separate samplers");
  using Optimization::BindlessDescriptorCountStrided;
  Check(BindlessDescriptorCountStrided(3, 0, 4) == 0, "truncated word");
  Check(BindlessDescriptorCountStrided(16, 17, 4) == 0, "base beyond buffer");
  Check(BindlessDescriptorCountStrided(16, 0, 0) == 0, "zero stride");
  Check(BindlessDescriptorCountStrided(612, 0, 304) == 3,
        "last complete handle");
  if (argc == 2) {
    for (unsigned mode : {1U, 0U}) {
      for (unsigned i = 0; i < 100; ++i)
        Case(304, 0, mode);
      pass_ns = 0;
      for (unsigned i = 0; i < 10000; ++i)
        Case(304, 0, mode);
      std::printf("304-byte records, %s index: TexturePass mean %.1f ns\n",
                  mode ? "bounded" : "unbounded", pass_ns / 10000);
    }
  }
  std::printf("strided handles: %u failures\n", failures);
  return failures ? 1 : 0;
}
