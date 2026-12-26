// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "yuzu_shader_recompiler/environment.h"
#include <algorithm>
#include "yuzu_video_core/shader_profile_sph.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_candidate_budget.h"
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace VideoCommon::ShaderProfile {
// Reserved constant buffer bank of an environment's cbuf_values: the sample count of the
// texture whose handle is the offset. Older readers never ask for it, so they ignore it.
inline constexpr uint32_t TEXTURE_SAMPLES_BANK = UINT32_MAX - 1;
[[nodiscard]] constexpr uint64_t TextureSamplesKey(uint32_t handle) {
    return (uint64_t{TEXTURE_SAMPLES_BANK} << 32) | handle;
}
// Whether an instruction gives another result at another address: the absolute jumps (JMX, JMP and
// JCAL) and LEPC. All other supported control flow is relative to the instruction.
[[nodiscard]] constexpr bool DependsOnAddress(uint64_t instruction) {
    const uint64_t jump = instruction >> 52;
    return jump == 0xe20 || jump == 0xe21 || jump == 0xe22 || (instruction >> 51) == 0xa1a; // one more bit: VOTE is next to LEPC
}
// The same for the numeric type of the texture (Shader::TextureNumericType).
inline constexpr uint32_t TEXTURE_NUMERIC_BANK = UINT32_MAX - 2;
[[nodiscard]] constexpr uint64_t TextureNumericKey(uint32_t handle) {
    return (uint64_t{TEXTURE_NUMERIC_BANK} << 32) | handle;
}
// Runtime proof only. Hash each immutable target program once, independently
// of pipeline count. Candidate guest code can be released after preparation.
class ProgramEquivalence {
    using Program=std::shared_ptr<const std::vector<uint64_t>>;
    using Owner=std::weak_ptr<const std::vector<uint64_t>>;
    std::map<Owner,std::array<uint8_t,8>,std::owner_less<>> relocation;
    std::map<Owner,std::string,std::owner_less<>> digests;
public:
    bool MatchDigest(std::string_view expected,size_t bytes,const Program& target) {
        if(!target || expected.size()!=64 || target->size()*sizeof(uint64_t)!=bytes)return false;
        std::map<Owner,std::string,std::owner_less<>>::iterator found=digests.find(Owner(target));
        if(found==digests.end()) {
            if(digests.size()>=16384)digests.clear();
            found=digests.emplace(Owner(target),ResourceSha256(
                {reinterpret_cast<const char*>(target->data()),bytes})).first;
        }
        return expected==found->second;
    }
    bool CanRebase(const Program& program,Shader::Stage stage,uint32_t source,uint32_t target) {
        if(!program || program->empty() || (stage!=Shader::Stage::Compute && program->size()<10) || source%8 || source%32!=target%32 ||
           program->size()*8>UINT32_MAX-source || program->size()*8>UINT32_MAX-target)return false;
        if(relocation.size()>=16384)relocation.clear();
        std::array<uint8_t,8>& facts=relocation[Owner(program)];
        const size_t key=(stage==Shader::Stage::Compute?0:4)+(source%32)/8;
        if(!facts[key]) {
            bool safe=true;
            // Scheduling words are aligned in GPU program address space.
            for(size_t i=stage==Shader::Stage::Compute?0:10;i<program->size();++i) {
                if((uint64_t{source}+i*8)%32==0)continue;
                if(DependsOnAddress((*program)[i])){safe=false;break;}
            }
            facts[key]=safe?1:2;
        }
        return facts[key]==1;
    }

};
// Learned locally while translating a foreign candidate, never shared or serialized.
// Overflow disables relaxation; the original exact checks remain the fallback.
struct SemanticTextureProof {
    struct Query {
        Shader::TextureHandleSource source;
        Shader::TextureQueryKind kind;
        uint32_t old_handle, answer;
    };
    std::vector<Query> queries;
    std::vector<std::pair<unsigned,uint64_t>> strict_reads;
    bool complete{true}, in_query{};
    void Strict(unsigned kind,uint64_t key) {
        if(in_query || !complete)return;
        const std::pair<unsigned,uint64_t> value=std::pair{kind,key};
        if(std::find(strict_reads.begin(),strict_reads.end(),value)!=strict_reads.end())return;
        if(strict_reads.size()>=CandidateWarmupBudget::MaxStrictTextureReads){complete=false;return;}
        strict_reads.push_back(value);
    }
    void Add(Query query) {
        if(!complete)return;
        for(const Query& previous:queries)
            if(previous.source==query.source && previous.kind==query.kind) {
                if(previous.old_handle!=query.old_handle || previous.answer!=query.answer)complete=false;
                return;
            }
        if(queries.size()>=CandidateWarmupBudget::MaxTextureProofQueries){complete=false;return;}
        queries.push_back(std::move(query));
    }
    bool StrictlyRead(unsigned kind,uint64_t key) const {
        return std::find(strict_reads.begin(),strict_reads.end(),std::pair{kind,key})!=strict_reads.end();
    }
    bool OnlyTextureConstant(uint64_t key) const {
        if(!complete || StrictlyRead(0,key))return false;
        for(const Query& query:queries) {
            const Shader::TextureHandleSource& source=query.source;
            if(key==((uint64_t{source.cbuf_index}<<32)|source.cbuf_offset) ||
               (source.has_secondary && key==((uint64_t{source.secondary_cbuf_index}<<32)|source.secondary_cbuf_offset)))return true;
            for(const Shader::TextureHandleTerm& term:source.extra_terms)
                if(key==((uint64_t{term.cbuf_index}<<32)|term.cbuf_offset))return true;
            // What was asked of a queried texture is proven by the query on the live handle.
            if(query.kind==Shader::TextureQueryKind::Samples && key==TextureSamplesKey(query.old_handle))return true;
            if(query.kind==Shader::TextureQueryKind::Numeric && key==TextureNumericKey(query.old_handle))return true;
        }
        return false;
    }
    bool OnlyTextureHandle(unsigned kind,uint32_t handle) const {
        if(!complete || StrictlyRead(kind,handle))return false;
        for(const Query& query:queries)if(query.old_handle==handle &&
            ((kind==1 && query.kind==Shader::TextureQueryKind::Type) ||
             (kind==2 && (query.kind==Shader::TextureQueryKind::Format ||
                          query.kind==Shader::TextureQueryKind::Integer))))return true;
        return false;
    }
    bool Matches(Shader::Environment& live) const {
        if(!complete)return false;
        const uint32_t banks=live.ShaderStage()==Shader::Stage::Compute?8U:18U;
        for(const Query& query:queries) {
            const Shader::TextureHandleSource& source=query.source;
            if(source.count!=1 || source.shift_left>=32 || source.secondary_shift_left>=32)return false;
            const auto valid=[&](uint32_t bank,uint32_t offset){return bank<banks && offset%4==0 && live.ReadCbufSize(bank)!=0;};
            if(!valid(source.cbuf_index,source.cbuf_offset) ||
               (source.has_secondary && !valid(source.secondary_cbuf_index,source.secondary_cbuf_offset)))return false;
            for(const Shader::TextureHandleTerm& term:source.extra_terms)
                if(term.shift_left>=32 || !valid(term.cbuf_index,term.cbuf_offset))return false;
            if(live.ReadTextureQuery(source,query.kind)!=query.answer)return false;
        }
        return true;
    }
    size_t Units() const {return queries.size()+strict_reads.size();}
};

struct DependencyProof {
    Shader::Stage stage;
    uint32_t start,local_memory,shared_memory,texture_bound,viewport;
    std::array<uint32_t,3> workgroup;
    const Shader::ProgramHeader& header;
    const std::array<uint32_t,8>& passthrough;
    const std::unordered_map<uint32_t,Shader::TextureType>& texture_types;
    const std::unordered_map<uint32_t,Shader::TexturePixelFormat>& pixel_formats;
    const std::unordered_map<uint64_t,uint32_t>& constants;
    const std::unordered_map<uint64_t,Shader::ReplaceConstant>& replacements;
    const std::unordered_map<uint64_t,std::optional<Shader::ReplaceConstant>>* replacement_queries{};
    bool complete{},hle{},viewport_queried{true},missing_pool{};
    const SemanticTextureProof* semantic_textures{};
    // Call only after exact immutable program equivalence and matching pipeline
    // state. No reads of unrelated resources, full cbufs or descriptor tables.
    bool Matches(Shader::Environment& live,bool relative_relocation=false) const {
        if(complete) {
            if(hle!=live.HasHLEMacroState() || !replacement_queries)return false;
            for(const auto& [key,value]:*replacement_queries) {
                const uint32_t bank=static_cast<uint32_t>(key>>32),offset=static_cast<uint32_t>(key);
                if(bank>=18 || offset%4 || live.GetReplaceConstBuffer(bank,offset)!=value)return false;
            }
        } else if(!replacements.empty() || live.HasHLEMacroState())return false;
        if(missing_pool && live.ReadTexturePoolInfo())return false;
        if(stage!=live.ShaderStage() || (!relative_relocation && start!=live.StartAddress()) ||
           local_memory!=live.LocalMemorySize() || shared_memory!=live.SharedMemorySize() ||
           texture_bound!=live.TextureBoundBuffer() || workgroup!=live.WorkgroupSize() ||
           ((!complete || viewport_queried) && viewport!=live.ReadViewportTransformState()))return false;
        if(stage!=Shader::Stage::Compute && CanonicalGuestHeader(header)!=CanonicalGuestHeader(live.SPH()))return false;
        if(stage==Shader::Stage::Geometry && passthrough!=live.GpPassthroughMask())return false;
        const SemanticTextureProof* semantic=complete && semantic_textures && semantic_textures->complete &&
            !semantic_textures->queries.empty() ? semantic_textures : nullptr;
        if(semantic && !semantic->Matches(live))return false;
        for(const auto& [handle,type]:texture_types)
            if((!semantic || !semantic->OnlyTextureHandle(1,handle)) && live.ReadTextureType(handle)!=type)return false;
        for(const auto& [handle,format]:pixel_formats)
            if((!semantic || !semantic->OnlyTextureHandle(2,handle)) && live.ReadTexturePixelFormat(handle)!=format)return false;
        std::optional<Shader::TexturePoolInfo> pool;
        for(const auto& [key,value]:constants) {
            if(semantic && semantic->OnlyTextureConstant(key))continue;
            const uint32_t bank=static_cast<uint32_t>(key>>32),offset=static_cast<uint32_t>(key);
            if(key==UINT64_MAX) {
                if(live.ReadTextureTableSize()!=value)return false;
            } else if(key==UINT64_MAX-1 || key==UINT64_MAX-2) {
                if(!pool)pool=live.ReadTexturePoolInfo();
                if(!pool)return false;
                const uint32_t expected=key==UINT64_MAX-1?pool->num_textures:
                    pool->num_samplers|(pool->linked_samplers?1U<<31:0U);
                if(expected!=value)return false;
            } else if(bank==TEXTURE_SAMPLES_BANK) {
                if(live.ReadTextureSamples(offset)!=value)return false;
            } else if(bank==TEXTURE_NUMERIC_BANK) {
                if(static_cast<uint32_t>(live.ReadTextureNumericType(offset))!=value)return false;
            } else {
                if(bank >= (stage==Shader::Stage::Compute?8U:18U))return false;
                if(offset==UINT32_MAX) {
                    if(live.ReadCbufSize(bank)!=value)return false;
                } else {
                    // A changed update may disable this bank; live reads assert enabled.
                    if(offset%4 || !live.ReadCbufSize(bank) || live.ReadCbufValue(bank,offset)!=value)return false;
                }
            }
        }
        return true;
    }
};

// The questions one translation asked of an environment. A synthetic one answers others too: every texture slot
// its shader list names, of which a program reads a few.
struct AskedQuestions {
    // Constant buffer reads the code itself made (not to find a texture handle), sizes, table and pool:
    // answers it may depend on in any way.
    std::unordered_set<uint64_t> constants;
    // Texture queries: where the handle came from, what was asked of it and the answer.
    std::vector<SemanticTextureProof::Query> textures;
    // Texture types and formats asked by handle outside a query.
    std::unordered_set<uint32_t> texture_types, pixel_formats;
    bool viewport{};
    // Translated for an HLE macro draw: every constant buffer load asked whether the draw replaces it, and
    // the answer, none included. Without it the translation never asked, so it proves nothing about them.
    bool hle{};
    std::unordered_map<uint64_t, std::optional<Shader::ReplaceConstant>> replacements;
    void Texture(const SemanticTextureProof::Query& query) {
        for (const SemanticTextureProof::Query& previous : textures)
            if (previous.source == query.source && previous.kind == query.kind) return;
        textures.push_back(query);
    }
};
// The live answers to a synthetic environment's questions.
struct SyntheticAnswers {
    std::unordered_map<uint64_t, uint32_t> constants;
    std::unordered_map<uint32_t, Shader::TextureType> texture_types;
    std::unordered_map<uint32_t, Shader::TexturePixelFormat> pixel_formats;
};
// Answers the questions a translation asked of a synthetic (generated) environment from a live draw. A
// constant the code read must be the same; a texture query is asked again where its handle comes from, so a
// generated handle stands for whatever the live draw holds there, and its answer must mean the same to
// translation. Also the draw's own state. Empty, naming the first difference in mismatch, when an answer
// differs in a way the translated code depends on. relocatable: the program runs unchanged at the live start
// address. q holds the environment's answers and fixed facts.
inline std::optional<SyntheticAnswers> AnswerSynthetic(const DependencyProof& q, const AskedQuestions& asked,
                                                       Shader::Environment& live, bool relocatable,
                                                       const char*& mismatch) try {
    const auto differ = [&](const char* why) {
        mismatch = why;
        return std::optional<SyntheticAnswers>{};
    };
    if (live.ShaderStage() != q.stage) return differ("stage");
    if (live.TextureBoundBuffer() != q.texture_bound) return differ("texture bank");
    if (live.LocalMemorySize() != q.local_memory) return differ("local memory");
    if (q.stage == Shader::Stage::Compute
            ? live.SharedMemorySize() != q.shared_memory || live.WorkgroupSize() != q.workgroup
            : CanonicalGuestHeader(q.header) != CanonicalGuestHeader(live.SPH()))
        return differ("program header");
    if (q.stage == Shader::Stage::Geometry && q.passthrough != live.GpPassthroughMask()) return differ("passthrough");
    if (live.StartAddress() != q.start && !relocatable) return differ("start address");
    if (!q.replacements.empty()) return differ("HLE replacement");
    // Stages before rasterization may read the viewport transform; fragment and compute stages never do.
    if (asked.viewport && q.stage != Shader::Stage::Fragment && q.stage != Shader::Stage::Compute &&
        live.ReadViewportTransformState() != q.viewport)
        return differ("viewport transform");
    const uint32_t banks = q.stage == Shader::Stage::Compute ? 8U : 18U;
    // A live read of a disabled bank asserts.
    const auto readable = [&](uint32_t bank, uint32_t offset) { return bank < banks && offset % 4 == 0 && live.ReadCbufSize(bank) != 0; };
    // The draw must replace exactly the loads the translation was told it replaces: none.
    if (asked.hle && !live.HasHLEMacroState()) return differ("HLE draw");
    for (const auto& [key, answer] : asked.replacements) {
        const uint32_t bank = static_cast<uint32_t>(key >> 32), offset = static_cast<uint32_t>(key);
        if (bank >= banks || offset % 4 || live.GetReplaceConstBuffer(bank, offset) != answer) return differ("HLE replacement");
    }
    SyntheticAnswers answers;
    for (const uint64_t key : asked.constants) {
        const std::unordered_map<uint64_t, uint32_t>::const_iterator found = q.constants.find(key);
        if (found == q.constants.end()) return differ("constant buffer");
        const uint32_t value = found->second, bank = static_cast<uint32_t>(key >> 32), offset = static_cast<uint32_t>(key);
        if (key == UINT64_MAX) {
            if (live.ReadTextureTableSize() != value) return differ("texture table size");
        } else if (key == UINT64_MAX - 1 || key == UINT64_MAX - 2) {
            const std::optional<Shader::TexturePoolInfo> pool = live.ReadTexturePoolInfo();
            if (!pool) return differ("texture pool");
            const uint32_t expected = key == UINT64_MAX - 1 ? pool->num_textures
                                                       : pool->num_samplers | (pool->linked_samplers ? 1U << 31 : 0U);
            if (expected != value) return differ("texture pool");
        } else if (bank == TEXTURE_SAMPLES_BANK) {
            if (live.ReadTextureSamples(offset) != value) return differ("texture samples");
        } else if (bank == TEXTURE_NUMERIC_BANK) {
            if (static_cast<uint32_t>(live.ReadTextureNumericType(offset)) != value) return differ("texture numeric type");
        } else if (bank >= banks) {
            return differ("constant buffer");
        } else if (offset == UINT32_MAX) {
            if (live.ReadCbufSize(bank) != value) return differ("constant buffer size");
        } else {
            if (!readable(bank, offset)) return differ("constant buffer");
            if (live.HasHLEMacroState() && live.GetReplaceConstBuffer(bank, offset)) return differ("HLE replacement");
            if (live.ReadCbufValue(bank, offset) != value) return differ("constant value");
        }
        answers.constants.emplace(key, value);
    }
    for (const SemanticTextureProof::Query& query : asked.textures) {
        const Shader::TextureHandleSource& source = query.source;
        if (source.count != 1 || source.shift_left >= 32 || source.secondary_shift_left >= 32 ||
            !readable(source.cbuf_index, source.cbuf_offset) ||
            (source.has_secondary && !readable(source.secondary_cbuf_index, source.secondary_cbuf_offset)))
            return differ("texture handle");
        std::vector<std::pair<uint32_t, uint32_t>> reads{{source.cbuf_index, source.cbuf_offset}};
        if (source.has_secondary) reads.emplace_back(source.secondary_cbuf_index, source.secondary_cbuf_offset);
        for (const Shader::TextureHandleTerm& term : source.extra_terms) {
            if (term.shift_left >= 32 || !readable(term.cbuf_index, term.cbuf_offset))
                return differ("texture handle");
            reads.emplace_back(term.cbuf_index, term.cbuf_offset);
        }
        for (const auto& [bank, offset] : reads) {
            if (live.HasHLEMacroState() && live.GetReplaceConstBuffer(bank, offset)) return differ("HLE replacement");
            answers.constants.try_emplace((uint64_t{bank} << 32) | offset, live.ReadCbufValue(bank, offset));
        }
        const uint32_t handle = live.ResolveTextureHandle(source);
        switch (query.kind) {
        case Shader::TextureQueryKind::Type: {
            const Shader::TextureType answer = live.ReadTextureType(handle);
            if (static_cast<uint32_t>(answer) != query.answer) return differ("texture type");
            answers.texture_types.emplace(handle, answer);
            break;
        }
        case Shader::TextureQueryKind::Format: {
            const Shader::TexturePixelFormat answer = live.ReadTexturePixelFormat(handle);
            // Raw image loads specialize on the exact format (RawImageReadFormat).
            if (static_cast<uint32_t>(answer) != query.answer) return differ("texture format");
            answers.pixel_formats.emplace(handle, answer);
            break;
        }
        case Shader::TextureQueryKind::Integer:
            if (live.IsTexturePixelFormatInteger(handle) != (query.answer != 0)) return differ("texture format");
            answers.pixel_formats.emplace(handle, live.ReadTexturePixelFormat(handle));
            break;
        case Shader::TextureQueryKind::Samples: {
            const uint32_t answer = live.ReadTextureSamples(handle);
            if (answer != query.answer) return differ("texture samples");
            answers.constants.emplace(TextureSamplesKey(handle), answer);
            break;
        }
        case Shader::TextureQueryKind::Numeric: {
            const uint32_t answer = static_cast<uint32_t>(live.ReadTextureNumericType(handle));
            if (answer != query.answer) return differ("texture numeric type");
            answers.constants.emplace(TextureNumericKey(handle), answer);
            break;
        }
        }
    }
    // Asked by handle, outside a query: a generated handle means nothing to the live draw.
    for (const uint32_t handle : asked.texture_types) {
        const std::unordered_map<uint32_t, Shader::TextureType>::const_iterator found = q.texture_types.find(handle);
        if (found == q.texture_types.end() || live.ReadTextureType(handle) != found->second) return differ("texture type");
        answers.texture_types.emplace(handle, found->second);
    }
    for (const uint32_t handle : asked.pixel_formats) {
        const std::unordered_map<uint32_t, Shader::TexturePixelFormat>::const_iterator found = q.pixel_formats.find(handle);
        if (found == q.pixel_formats.end() || live.ReadTexturePixelFormat(handle) != found->second) return differ("texture format");
        answers.pixel_formats.emplace(handle, found->second);
    }
    return answers;
} catch (const std::exception&) {
    mismatch = "live read";
    return std::nullopt;
}
} // namespace VideoCommon::ShaderProfile
