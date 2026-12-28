// SPDX-License-Identifier: GPL-2.0-or-later
#include "container_fixture.h"
#include "module_common/log.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_guest_state.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_validation.h"
#include "video_settings.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <source_location>
#include <span>

VideoSettings videoSettings{};
namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char*, unsigned int, const char*, const char*, const fmt::format_args&) {}
}
void assert_fail_impl(const char *, uint32_t, const char *, const char *) {throw std::runtime_error("renderer assertion");}
[[noreturn]] void unreachable_impl(const char *, uint32_t, const char *, const char *) {throw std::runtime_error("renderer unreachable");}
using namespace VideoCommon;
namespace Profile = ShaderProfile;
void Require(bool ok, const char* message, std::source_location where = std::source_location::current()) {
    if (!ok) throw std::runtime_error(std::string(message) + " (line " + std::to_string(where.line()) + ")");
}
void Write(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream out(path,std::ios::binary|std::ios::trunc);
    out.write(bytes.data(),bytes.size());Require(bool(out),"Synthetic output failed");
}
struct Scratch {
    std::filesystem::path root=std::filesystem::temp_directory_path()/
        ("nxshader-merge-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch(){Require(std::filesystem::create_directory(root),"Fresh scratch required");}
    ~Scratch(){std::error_code error;std::filesystem::remove_all(root,error);}
};
constexpr uint64_t Title=0x0100152000022000;
// The exporter's representation: large values are strings.
uint64_t Number(const JsonValue& n){return n.isString() ? std::stoull(n.asString()) : n.asUInt64();}
JsonValue Num(uint64_t n){return n > UINT32_MAX ? JsonValue(std::to_string(n)) : JsonValue(static_cast<uint32_t>(n));}
// One game version: an NCA named "main" holding its programs at their offsets,
// and one compute recipe per program, distinguished by its workgroup size.
struct Version {
    std::string context, file;
    std::vector<std::pair<std::string,uint64_t>> programs; // code, offset
    JsonValue profile;
    Version(std::string context_, std::vector<std::pair<std::string,uint64_t>> programs_, size_t file_size)
        : context(std::move(context_)), file(file_size, '.'), programs(std::move(programs_)) {
        for (const auto& [code, offset] : programs) file.replace(offset, code.size(), code);
        profile=Profile::ParseMetadata(R"({"format":"nxshader","version":2,"title_id":"0100152000022000","guest_state_version":1,"content_label":"synthetic","shaders":{},"environments":{},"recipes":[],"unresolved_recipes":[],"source_files":[]})");
        profile["source_context"]=context;
        JsonValue source(JsonValueType::Object);
        source["name"]="main";source["size"]=Num(file.size());
        source["header"]=Profile::ResourceSha256(std::string_view(file).substr(0,std::min<size_t>(file.size(),4096)));
        profile["source_files"].Append(source);
        for (const auto& [code, offset] : programs) Add(code, offset, Workgroup(code));
    }
    static uint64_t Workgroup(const std::string& code) { return 1 + static_cast<unsigned char>(code[0]) % 32; }
    void Add(const std::string& code, uint64_t offset, uint64_t workgroup) {
        const auto digest=Profile::ResourceSha256(code);
        JsonValue locator(JsonValueType::Object);
        locator["encoding"]="raw";locator["file"]="main";locator["offset"]=Num(offset);locator["size"]=Num(code.size());
        auto& shader=profile["shaders"][digest];
        shader["size"]=Num(code.size());
        shader["references"]=JsonValue(JsonValueType::Array);
        shader["references"].Append(locator);
        auto env=Profile::ParseMetadata(R"({"local_memory_size":0,"texture_bound":0,"guest_start_address":0,"guest_read_lowest":0,"viewport_transform_state":1,"stage":5,"texture_types":[],"texture_pixel_formats":[],"cbuf_values":[],"cbuf_replacements":[],"workgroup_size":[1,1,1],"shared_memory_size":0})");
        env["guest_read_highest"]=Num(code.size()-8);env["shader"]=digest;env["workgroup_size"][0u]=Num(workgroup);
        // Environment ids are a source detail; the merge must not depend on them.
        env["program_header_sha256"]=Profile::ResourceSha256(context);
        const auto env_id=context+"-"+digest+"-"+std::to_string(workgroup);
        profile["environments"][env_id]=env;
        auto recipe=Profile::ParseMetadata(R"({"kind":"compute","shared_memory_size":0,"workgroup_size":[1,1,1],"cbuf_sizes":[0,0,0,0,0,0,0,0],"texture_table_size":0,"environments":[]})");
        recipe["workgroup_size"][0]=Num(workgroup);
        recipe["shader_hash"]=Num(Common::CityHash64(code.data(),code.size()));
        recipe["environments"].Append(env_id);
        profile["recipes"].Append(recipe);
    }
    // What an export of this capture assembles before the merge.
    JsonValue Current() const { auto copy=profile; Profile::CanonicalizeEnvironments(copy); return copy; }
    std::string Payload() const { return Profile::Unpack(Profile::PackCompact(Current())); }
};
std::string Code(char tag) { return std::string(15, tag) + '!'; }
std::vector<Profile::Recipe> Import(std::string_view payload, const std::filesystem::path& root,
                                    const std::string& context, Profile::ImportReport& report, bool leave_searched = false) {
    return Profile::ReadCompact(payload, root, Title, nullptr, nullptr, {}, &report, context, nullptr, nullptr, true, {}, false, leave_searched);
}
int main() try {
    Scratch scratch;
    {
        // Text fields: printable UTF-8 within the limit only.
        Require(Profile::ValidProfileText("", 4) && Profile::ValidProfileText("V1.0 full game", 32) &&
                Profile::ValidProfileText("Niveau 1 \xc3\xa9t\xc3\xa9 \xe2\x9c\x93", 64), "Valid text rejected");
        Require(!Profile::ValidProfileText("12345", 4), "Long text accepted");
        for (const std::string bad : {std::string("a\nb"), std::string("a\x7f"), std::string("\xc2\x85"),
                                      std::string("\xc0\xaf"), std::string("\xed\xa0\x80"), std::string("\xf4\x90\x80\x80"),
                                      std::string("\xe2\x9c"), std::string(1, '\0')})
            Require(!Profile::ValidProfileText(bad, 64), "Invalid text accepted");
    }
    const auto x=Code('x'), y=Code('y'), z=Code('z');
    // The base holds X and Y, the update moved X and replaced Y with Z. Both
    // files are named "main" and have the same size, as on a real install.
    Version base(std::string(64,'a'), {{x,0},{y,32}}, 64);
    Version update(std::string(64,'b'), {{z,0},{x,48}}, 64);
    // Each export names the game version it was recorded with; a merge keeps both.
    base.profile["versions"][base.context]["base"]="1.0.0";
    update.profile["versions"][update.context]["base"]="1.0.0";
    update.profile["versions"][update.context]["update"]="4.0.1";
    update.profile["full_game"]=true;
    {
        // Canonical writer: map order, environment ids and duplicates do not change bytes.
        auto shuffled=base.profile;
        auto env=shuffled["environments"][base.context+"-"+Profile::ResourceSha256(x)+"-"+std::to_string(Version::Workgroup(x))];
        env["cbuf_values"]=Profile::ParseMetadata("[[8589934656,1],[8589934624,2]]");
        auto sorted=env;sorted["cbuf_values"]=Profile::ParseMetadata("[[8589934624,2],[8589934656,1]]");
        auto a=shuffled, b=shuffled;
        a["environments"]["custom"]=env; b["environments"]["other-id"]=sorted;
        auto recipe=a["recipes"][0u];recipe["environments"]=JsonValue(JsonValueType::Array);
        recipe["environments"].Append("custom");a["recipes"].Append(recipe);
        recipe["environments"]=JsonValue(JsonValueType::Array);recipe["environments"].Append("other-id");
        b["recipes"].Append(recipe);b["recipes"].Append(recipe);
        Require(Profile::PackCompact(a)==Profile::PackCompact(b), "Writer is not canonical");
        auto duplicated=Profile::ParseMetadata(R"({"cbuf_values":[[1,1],[1,2]]})");
        auto bad=a;bad["environments"]["custom"]["cbuf_values"]=duplicated["cbuf_values"];
        bool rejected{};try{Profile::PackCompact(bad);}catch(const std::exception&){rejected=true;}
        Require(rejected, "Duplicate map key accepted");
    }
    {
        // The searches of both versions in one file: each player gets the recipes of their own version, with
        // nothing but their own files, and an import leaves them alone when it is told to.
        Version old=base, latest=update;
        const auto mark=[](Version& version, std::initializer_list<unsigned> likelihoods) {
            unsigned i{};
            for (const unsigned likelihood : likelihoods) {
                JsonValue& recipe=version.profile["recipes"][i++];
                recipe["synthetic"]=true;
                recipe["likelihood"][version.context]=likelihood;
            }
        };
        mark(old,{0,2});
        mark(latest,{1,2});
        // Z lies in an archive no place describes: the file only says which file of the game to search.
        JsonValue in_file(JsonValueType::Object);
        in_file["encoding"]="game-file";in_file["file"]="/data/all.bundle";in_file["offset"]=0U;in_file["size"]=Num(z.size());
        latest.profile["shaders"][Profile::ResourceSha256(z)]["references"]=JsonValue(JsonValueType::Array);
        latest.profile["shaders"][Profile::ResourceSha256(z)]["references"].Append(in_file);
        auto both=old.Current();
        Profile::MergeProfiles(latest.Current(),both);
        both["search_method"]=3U;
        const auto payload=Profile::Unpack(Profile::PackCompact(both));
        std::set<std::string> asked;
        const auto files=[&](const Version& version) {
            Profile::GameContents game;
            game.open.push_back({version.file.size(),[&version](uint64_t offset,std::span<char> bytes) {
                Require(offset<=version.file.size() && bytes.size()<=version.file.size()-offset,"Read outside a content");
                std::copy_n(version.file.begin()+offset,bytes.size(),bytes.begin());
            }});
            game.search=[&](const std::set<std::string>& names,const Profile::ResourceProgress&) {
                asked=names;
                Profile::ProgramMap found;
                if (version.context==latest.context) found.emplace(Profile::ProgramIdentity(z),std::make_shared<const std::string>(z));
                return found;
            };
            return game;
        };
        const auto read=[&](const Version& version,const Profile::GameVersion& context,uint32_t method=3) {
            std::map<std::string,Profile::Likelihood> result;
            for (const auto& [recipe,likelihood] : Profile::ReadSearched(payload,files(version),Title,context,method)) {
                Require(recipe.compute && recipe.environments.size()==1 && recipe.source_context==context.context,"Searched recipe");
                result.emplace(recipe.environments[0].ProgramBytes(),likelihood);
            }
            return result;
        };
        using enum Profile::Likelihood;
        const std::map<std::string,Profile::Likelihood> of_old{{x,Stored},{y,Unlikely}}, of_latest{{z,Matched},{x,Unlikely}};
        Require(read(old,{old.context})==of_old && asked.empty(),"Search of the base alone");
        Require(read(latest,{latest.context})==of_latest &&
                asked==std::set<std::string>{"/data/all.bundle"},"Search of the updated game");
        // Not the files of this version, a version the file does not hold, a newer search: nothing, so the game is searched.
        Require(read(old,{latest.context}).empty() && read(latest,{old.context}).empty(),"Search with other files");
        Require(read(old,{std::string(64,'c')}).empty() && read(old,{old.context},4).empty(),"Search of another version or method");
        Require(Profile::HoldsSearch(payload,Title,{old.context},3) && Profile::HoldsSearch(payload,Title,{latest.context},2) &&
                !Profile::HoldsSearch(payload,Title,{old.context},4) && !Profile::HoldsSearch(payload,Title,{std::string(64,'c')},3),"Versions searched");
        {
            // Another dump of these versions: other headers, so another context and only the version numbers in common.
            const std::string context(64,'c');
            Version card=old, eshop=latest;
            card.file[20]=eshop.file[20]='#';
            Require(read(card,{context,"1.0.0"})==of_old && read(eshop,{context,"1.0.0","4.0.1"})==of_latest,"Search of another dump");
            Require(!Profile::HoldsSearch(payload,Title,{context,"1.0.0","4.0.2"},3) && !Profile::HoldsSearch(payload,Title,{context,"","4.0.1"},3) &&
                    !Profile::HoldsSearch(payload,Title,{context,"1.0.0"},4) && Profile::HoldsSearch(payload,Title,{context,"1.0.0","4.0.1"},3),"Version numbers");
            // The same numbers with one other shader: the game is searched.
            card.file[32]='#';
            Require(read(card,{context,"1.0.0"}).empty(),"Search of another game with the same version");
        }
        Profile::ImportReport report;
        const auto root=scratch.root/"searched";
        std::filesystem::create_directory(root);
        Write(root/"game.dnsp",ContainerFixture::Nsp({{"main",old.file}}));
        Require(Import(payload,root,old.context,report,true).empty() && report.searched==3,"Import left the searched recipes");
        // Where nothing prepares the shaders of the game's files, they are imported as predictions.
        const std::vector<Profile::Recipe> predicted=Import(payload,root,old.context,report);
        Require(report.searched==0 && predicted.size()==2 && predicted[0].synthetic && predicted[1].synthetic,"Import of the searched recipes");
        // Damaged files: an error or fewer recipes, never anything else.
        for (size_t at=0;at<payload.size();++at)
            for (const int bit : {0x01,0x80}) {
                auto damaged=payload;
                damaged[at]=static_cast<char>(damaged[at]^bit);
                try {
                    for (const auto& [recipe,likelihood] : Profile::ReadSearched(damaged,files(old),Title,{old.context},3))
                        Require(recipe.environments.size()==1 && (recipe.environments[0].ProgramBytes()==x || recipe.environments[0].ProgramBytes()==y) && likelihood<=Unlikely,"Damaged search");
                } catch (const std::exception& error) {
                    Require(std::string_view(error.what()).find("Damaged search")==std::string_view::npos && std::string_view(error.what()).find("Read outside")==std::string_view::npos,"Damaged search accepted");
                }
            }
    }
    {
        // A texture sample count is an optional fact (older readers skip it) and survives a round trip.
        auto profile=base.profile;
        auto env=profile["environments"][base.context+"-"+Profile::ResourceSha256(x)+"-"+std::to_string(Version::Workgroup(x))];
        // Bank UINT32_MAX - 1, handle 9: four samples.
        env["cbuf_values"]=Profile::ParseMetadata(R"([["18446744065119617033",4]])");
        profile["environments"]["custom"]=env;
        auto recipe=profile["recipes"][0u];recipe["environments"]=JsonValue(JsonValueType::Array);
        recipe["environments"].Append("custom");profile["recipes"].Append(recipe);
        const auto payload=Profile::Unpack(Profile::PackCompact(profile));
        const auto decoded=Profile::DecodeCompact(payload,Title);
        bool found{};
        for (const auto& id : decoded["environments"].GetMemberNames())
            for (const auto& entry : decoded["environments"][id.c_str()]["cbuf_values"])
                found|=Number(entry[0u])==0xFFFFFFFE00000009ULL && Number(entry[1u])==4;
        Require(found, "Texture samples fact lost");
        Require(Profile::Unpack(Profile::PackCompact(decoded))==payload, "Texture samples round trip changed bytes");
        auto bad=profile;bad["environments"]["custom"]["cbuf_values"]=Profile::ParseMetadata(R"([["18446744065119617033",0]])");
        bool rejected{};try{Profile::DecodeCompact(Profile::Unpack(Profile::PackCompact(bad)),Title);}catch(const std::exception&){rejected=true;}
        Require(rejected, "Zero texture samples accepted");
    }
    {
        // Decoding is the inverse of packing.
        const auto payload=base.Payload();
        Require(Profile::Unpack(Profile::PackCompact(Profile::DecodeCompact(payload,Title)))==payload, "Decode round trip changed bytes");
    }
    {
        // Re-exporting the installed profile with nothing new keeps it as is.
        auto current=base.Current();
        Require(Profile::MergeProfiles(Profile::DecodeCompact(base.Payload(),Title), current)==0, "Self merge inherited recipes");
        Require(Profile::Unpack(Profile::PackCompact(current))==base.Payload(), "Self merge changed the profile");
    }
    // The update also uses X with another pipeline the base never had.
    constexpr uint64_t UpdateOnly=30;
    update.Add(x,48,UpdateOnly);
    // An update player exports after importing the base player's profile.
    auto merged=update.Current();
    Require(Profile::MergeProfiles(Profile::DecodeCompact(base.Payload(),Title), merged)==1, "Base recipes not inherited");
    const auto payload=Profile::Unpack(Profile::PackCompact(merged));
    using Versions=std::vector<std::string>;
    {
        const auto info=Profile::InspectCompact(payload,Title);
        Require(info.compute==4 && info.programs==3 && info.versions==2, "Merged counts");
        Require(info.primary_context==update.context && info.contexts==Versions{base.context,update.context}, "Version identity inspection");
        Require(info.full_game && info.targets.size()==2 && Profile::GameVersionText(info.targets[0])=="1.0.0" &&
                Profile::GameVersionText(info.targets[1])=="1.0.0 + update 4.0.1", "Target versions");
        Require(!Profile::InspectCompact(base.Payload(),Title).full_game, "Whole game flag without the author");
        {
            // Origins are per recipe. A recording merged onto a synthetic profile keeps the synthetic recipes it
            // does not hold; one both hold is recorded. Played survives on the synthetic one left.
            auto generated=Profile::DecodeCompact(base.Payload(),Title);
            for (unsigned i=0;i<generated["recipes"].size();++i) {
                generated["recipes"][i]["synthetic"]=true;
                generated["recipes"][i]["played"]=true;
            }
            const auto synthetic=Profile::Unpack(Profile::PackCompact(generated));
            Require(Profile::Unpack(Profile::PackCompact(Profile::DecodeCompact(synthetic,Title)))==synthetic, "Origin round trip");
            Require(Profile::InspectCompact(synthetic,Title).synthetic==2 && Profile::InspectCompact(synthetic,Title).played==2 &&
                    Profile::InspectCompact(base.Payload(),Title).synthetic==0, "Recipe origin inspection");
            auto recorded=update.Current();
            Profile::MergeProfiles(generated, recorded);
            const auto info=Profile::InspectCompact(Profile::Unpack(Profile::PackCompact(recorded)),Title);
            Require(info.compute==4 && info.synthetic==1 && info.played==1, "Recipe origins after a recorded merge");
        }
        {
            // A synthetic recipe of a recorded recipe's very pipeline, with other environments, gives way to it.
            auto previous=base.profile;
            auto env=previous["environments"][base.context+"-"+Profile::ResourceSha256(x)+"-"+std::to_string(Version::Workgroup(x))];
            env["cbuf_values"]=Profile::ParseMetadata("[[8589934656,1]]");
            previous["environments"]["generated"]=env;
            JsonValue replaced(JsonValueType::Object);
            for (const auto& r : std::as_const(previous)["recipes"])
                if (Number(r["workgroup_size"][0u])==Version::Workgroup(x)) replaced=r;
            replaced["environments"]=JsonValue(JsonValueType::Array);
            replaced["environments"].Append("generated");
            replaced["synthetic"]=true;
            previous["recipes"]=JsonValue(JsonValueType::Array);
            previous["recipes"].Append(replaced);
            auto current=base.Current();
            Profile::MergeProfiles(previous, current);
            const auto info=Profile::InspectCompact(Profile::Unpack(Profile::PackCompact(current)),Title);
            Require(info.compute==2 && info.synthetic==0, "Recorded recipe did not replace a synthetic one");
        }
        const auto profiles=scratch.root/"profiles";
        std::filesystem::create_directory(profiles);
        const auto base_path=profiles/"Game - Base [0100152000022000].nxshader";
        const auto combined_path=profiles/"Game - Combined [0100152000022000].nxshader";
        Write(base_path,Profile::PackCompact(base.Current()));
        Write(combined_path,Profile::PackCompact(merged));
        Require(Profile::FindProfileForContext({profiles},Title,base.context)==base_path,"Exact version discovery");
        Require(Profile::FindProfileForContext({profiles},Title,update.context)==combined_path,"Combined version discovery");
        Write(profiles/"0000000000002000.nxshader",Profile::PackCompact(merged));
        Require(Profile::FindProfileForContext({profiles},0x2000,update.context).empty(),"Foreign title discovery");
        // The base's recipes come first, in their order, then the update's. The
        // pipeline both versions use is one recipe listing both.
        const auto decoded=Profile::DecodeCompact(payload,Title);
        std::vector<std::pair<Versions,uint64_t>> order;
        for (const auto& r : decoded["recipes"]) {
            Versions versions;
            for (const auto& v : r["source_contexts"]) versions.push_back(v.asString());
            order.emplace_back(versions, Number(r["workgroup_size"][0u]));
        }
        const std::vector<std::pair<Versions,uint64_t>> expected{
            {{base.context,update.context},Version::Workgroup(x)},{{base.context},Version::Workgroup(y)},
            {{update.context},Version::Workgroup(z)},{{update.context},UpdateOnly}};
        Require(order==expected, "Merged recipe order");
        // X, in both versions, keeps both locators: the update's, then the base's renamed file.
        const auto& shader=decoded["shaders"][Profile::ProgramKey(x)];
        Require(shader["references"].size()==2 && shader["references"][0u]["file"].asString()=="main" &&
                Number(shader["references"][0u]["offset"])==48 &&
                shader["references"][1u]["file"].asString()=="main~1" &&
                Number(shader["references"][1u]["offset"])==0, "Shared program locators");
        Require(decoded["source_files"].size()==2, "Source files of both versions");
        // Packing what was decoded changes nothing.
        Require(Profile::Unpack(Profile::PackCompact(decoded))==payload, "Multi-version round trip");
    }
    for (const auto* player : {&base, &update}) {
        // Each player finds every program of their own version. The shared
        // pipeline is theirs, not a candidate; only the other version's own
        // pipelines on shared programs are candidates to validate.
        const bool on_base=player==&base;
        const auto root=scratch.root/player->context.substr(0,1);
        std::filesystem::create_directory(root);
        Write(root/"game.dnsp", ContainerFixture::Nsp({{"cnmt.nca", "metadata"}, {"main", player->file}}));
        Profile::ImportReport report;
        const auto recipes=Import(payload, root, player->context, report);
        {
            // With ExeFS patches or cheats, even the player's own version needs validation.
            Require(Profile::ModdedContext(player->context,"")==player->context, "Modded context without mods");
            const auto context=Profile::ModdedContext(player->context,"mods");
            Require(Profile::ValidContext(context) && context!=player->context &&
                    context!=Profile::ModdedContext(player->context,"other mods"), "Modded context identity");
            Profile::ImportReport from_modded;
            const auto modded=Import(payload, root, context, from_modded);
            Require(modded.size()==recipes.size() && from_modded.candidates==modded.size(), "Modded import counts");
            for (const auto& r : modded)
                Require(r.requires_validation && r.source_context!=context, "Modded recipe skipped validation");
            // Generated environments cannot pass a live proof: synthetic recipes are trusted by key in every
            // context, the modded and the other version alike, while recorded ones in the same profile are not.
            auto generated=Profile::DecodeCompact(payload,Title);
            generated["recipes"][0u]["synthetic"]=true;
            const auto mixed=Profile::Unpack(Profile::PackCompact(generated));
            Require(Profile::InspectCompact(mixed,Title).synthetic==1, "Mixed profile origins");
            for (const auto& target : {context, player->context}) {
                Profile::ImportReport from_mixed;
                const auto trusted=Import(mixed, root, target, from_mixed);
                Require(trusted.size()==recipes.size(), "Mixed import counts");
                size_t synthetic{};
                for (const auto& r : trusted) {
                    synthetic+=r.synthetic;
                    Require(r.requires_validation==(!r.synthetic && r.source_context!=target), "Recipe origin and validation");
                }
                size_t validated{};
                for (const auto& r : trusted) validated+=r.requires_validation;
                Require(synthetic==1 && from_mixed.candidates==validated, "Mixed import candidates");
            }
        }
        {
            // The same content dumped as an XCI loads the same programs.
            const auto card=scratch.root/(player->context.substr(0,1)+"-xci");
            std::filesystem::create_directory(card);
            Write(card/"Game [cartridge].dxci", ContainerFixture::Xci({{"main", player->file}, {"cnmt.nca", "metadata"}}));
            Profile::ImportReport from_card;
            const auto card_recipes=Import(payload, card, player->context, from_card);
            Require(card_recipes.size()==recipes.size() && from_card.missing_resources==report.missing_resources &&
                    from_card.incompatible_resources==report.incompatible_resources, "XCI dump of the same version");
            for (size_t i=0;i<recipes.size();++i)
                Require(card_recipes[i].identity==recipes[i].identity &&
                        card_recipes[i].environments[0].ProgramBytes()==recipes[i].environments[0].ProgramBytes(), "XCI program bytes");
        }
        const auto other=on_base ? z : y;
        Require(recipes.size()==3 && report.candidates==(on_base ? 1U : 0U) &&
                report.missing_resources+report.incompatible_resources==1, "Player import of a merged profile");
        size_t shared{};
        for (const auto& r : recipes) {
            Require(r.environments[0].ProgramBytes()!=other, "Program of the other version loaded");
            Require(r.requires_validation==(r.source_context!=player->context), "Foreign recipe skipped validation");
            if (r.workgroup_size[0]==Version::Workgroup(x)) {
                ++shared;
                Require(!r.requires_validation && r.source_context==player->context, "Shared recipe not used as own");
            }
        }
        Require(shared==1, "Shared pipeline imported twice");
        // Their own programs alone: nothing of theirs is reported missing.
        Profile::ImportReport own;
        auto mine=Profile::Unpack(Profile::PackCompact(player->Current()));
        Require(Import(mine, root, player->context, own).size()==player->profile["recipes"].size() &&
                !own.missing_resources && !own.incompatible_resources, "Own profile import");
    }
    {
        // Over the limits, the oldest version goes first, never the one played:
        // the base loses Y, and the shared pipeline stays for the update only.
        auto trimmed=merged;
        Profile::ProfileLimits limits;
        limits.recipes=3;
        const auto report=Profile::TrimToLimits(trimmed, update.context, limits);
        Require(report.versions==1 && report.recipes==1 && trimmed["recipes"].size()==3, "Oldest version trimmed");
        const auto info=Profile::InspectCompact(Profile::Unpack(Profile::PackCompact(trimmed)),Title);
        Require(info.versions==1 && info.programs==2, "Trimmed profile tables");
        // The version played is kept whole even when it alone exceeds them.
        limits.recipes=1;
        trimmed=merged;
        Require(Profile::TrimToLimits(trimmed, update.context, limits).versions==1 && trimmed["recipes"].size()==3,
                "Played version trimmed");
        // Within the limits nothing changes.
        trimmed=merged;
        Require(Profile::TrimToLimits(trimmed, update.context, {}).versions==0 &&
                Profile::PackCompact(trimmed)==Profile::PackCompact(merged), "Profile within limits trimmed");
    }
    {
        // A previous program with the same identity but another size is a different
        // program: it is dropped with its recipes, never mixed with ours.
        auto previous=Profile::DecodeCompact(base.Payload(),Title);
        const auto key=Profile::ProgramKey(x);
        auto& shader=previous["shaders"][key];
        shader["size"]=Num(24);shader["references"][0u]["size"]=Num(24);
        for (const auto& id : previous["environments"].GetMemberNames())
            if (previous["environments"][id.c_str()]["shader"].asString()==key)
                previous["environments"][id.c_str()]["guest_read_highest"]=Num(16);
        auto current=update.Current();
        Require(Profile::MergeProfiles(previous, current)==1, "Conflicting program kept");
        Require(Profile::InspectCompact(Profile::Unpack(Profile::PackCompact(current)),Title).programs==3, "Conflict programs");
    }
    {
        // An observation stays unresolved once, and not at all once resolved.
        auto unresolved=Profile::ParseMetadata(R"({"kind":"graphics","reason":"no_serialized_environment_for_source_key","cbuf_sizes":[],"texture_pool":[0,0],"shader_hashes":[0,0,0,0,0,7],"environments":[],"guest_words":[]})");
        for (unsigned i=0;i<5;++i) unresolved["cbuf_sizes"].Append(JsonValue(JsonValueType::Array));
        for (unsigned i=0;i<5;++i) for (unsigned n=0;n<18;++n) unresolved["cbuf_sizes"][i].Append(Num(0));
        for (unsigned i=0;i<278;++i) unresolved["guest_words"].Append(Num(i==0 ? 63 : i==1 ? 1 : 0));
        unresolved["source_context"]=update.context;
        auto previous_profile=base.Current();
        previous_profile["unresolved_recipes"].Append(unresolved);
        auto current=update.Current();
        current["unresolved_recipes"].Append(unresolved);
        Profile::MergeProfiles(Profile::DecodeCompact(Profile::Unpack(Profile::PackCompact(previous_profile)),Title), current);
        Require(current["unresolved_recipes"].size()==1, "Unresolved observation duplicated");
    }
    {
        // A guest state with no register form is left out alone; the rest of the file is kept.
        const auto valid=Profile::GuestState::ToWords({});
        Require(valid.has_value(), "Empty register set");
        JsonValue profile(JsonValueType::Object);
        profile["recipes"]=JsonValue(JsonValueType::Array);
        for (const bool good : {true, false}) {
            JsonValue recipe(JsonValueType::Object);
            recipe["kind"]="graphics";
            recipe["guest_words"]=JsonValue(JsonValueType::Array);
            for (const auto word : *valid) recipe["guest_words"].Append(Num(good ? word : 0xffffffffU));
            profile["recipes"].Append(recipe);
        }
        JsonValue compute(JsonValueType::Object);
        compute["kind"]="compute";
        profile["recipes"].Append(compute);
        Require(Profile::DropUnrepresentable(profile)==1 && profile["recipes"].size()==2 &&
                profile["recipes"][1u]["kind"].asString()=="compute", "Unrepresentable guest state left out");
    }
    std::cout << "PASS: profile text, canonical writer, decode round trip, self merge, "
                 "base/update merge with shared locators and multi-version recipes, trimming, conflicts, unresolved dedup, unrepresentable states\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
