// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_pairs.h"
#include "yuzu_video_core/shader_profile_harvest.h"
#include "yuzu_video_core/shader_profile_parallel.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace VideoCommon::ShaderProfile
{
namespace
{
constexpr size_t ProgramHeaderSize = 0x50;

std::vector<std::pair<uint64_t, uint32_t>> NamedVectors(std::string_view record)
{
    const auto number = [&](size_t at) {
        uint32_t value;
        std::memcpy(&value, record.data() + at, sizeof(value));
        return value;
    };
    constexpr uint32_t MaxName = 0x100;
    std::vector<std::pair<uint64_t, uint32_t>> result;
    for (size_t at = 4; at + 8 < record.size();)
    {
        const std::string_view name = record.substr(at);
        const size_t prefix = name.starts_with("in_") ? 3 : name.starts_with("out_") ? 4 : 0;
        const uint32_t size = prefix ? number(at - 4) : 0;
        if (size <= prefix || size > MaxName || at + size + 4 > record.size() || record[at + size - 1] != 0)
        {
            ++at;
            continue;
        }
        result.emplace_back(std::hash<std::string_view>{}(name.substr(prefix, size - 1 - prefix)), number(at + size));
        at += size + 4;
    }
    std::ranges::sort(result);
    return result;
}

// 0 for the same name, then the less the longer their common start is.
size_t NameDistance(std::string_view a, std::string_view b)
{
    constexpr size_t Longest = 0x100;
    return a == b ? 0 : Longest + 1 - std::min<size_t>(static_cast<size_t>(std::ranges::mismatch(a, b).in1 - a.begin()), Longest);
}
// How badly a pair fits, in 1/256 of a component: what the vertex program writes for nobody, less for
// one the game has many copies of, which it draws more.
constexpr long Component = 256;
long Doublings(uint64_t count) { return std::lround(std::log2(static_cast<double>(count)) * Component); }
long Misfit(const ProgramInterface & vertex, const ProgramInterface & fragment, uint64_t copies)
{
    return static_cast<long>((vertex.vectors ^ fragment.vectors).count() + vertex.names.size() - fragment.names.size()) * Component - Doublings(std::max<uint64_t>(copies, 1)) / 2;
}

// The best partners of a program, the best first.
class Partners
{
public:
    static constexpr size_t Most = 4;
    using Guess = std::tuple<int, size_t, long, size_t, std::string_view>; // place, name, misfit, distance, key

    void Add(const Guess & guess)
    {
        if (best.size() == Most && guess >= best.back()) return;
        // A program can be stored several times: its best copy counts.
        const std::vector<Guess>::iterator same = std::ranges::find(best, std::get<std::string_view>(guess), Key);
        if (same != best.end())
        {
            if (guess >= *same) return;
            best.erase(same);
        }
        else if (best.size() == Most)
            best.pop_back();
        best.insert(std::ranges::upper_bound(best, guess), guess);
    }
    static std::string_view Key(const Guess & guess) { return std::get<std::string_view>(guess); }

    std::vector<Guess> best;
};

// Where a program comes from; the same for vs_name and ps_name, which some games keep in two files.
std::string SourceFile(std::string origin)
{
    const size_t slash = origin.find_last_of("/#"), name = slash == std::string::npos ? 0 : slash + 1;
    if (const std::string_view prefix = std::string_view(origin).substr(name, 3); prefix == "vs_" || prefix == "ps_") origin.erase(name, prefix.size());
    return origin;
}
} // namespace

bool ProgramInterface::Reads(const ProgramInterface & from) const
{
    return (vectors & ~from.vectors).none() && std::ranges::includes(from.names, names);
}

std::optional<ProgramInterface> ReadInterface(uint8_t platform, uint8_t stage, std::string_view code, std::string_view names)
{
    if (platform != Harvest::Switch1 || code.size() < ProgramHeaderSize || (stage != Harvest::VertexB && stage != Harvest::Fragment)) return {};
    ProgramInterface result{stage == Harvest::VertexB, {}, NamedVectors(names)};
    for (size_t i = 0; i < result.vectors.size(); ++i)
        result.vectors[i] = result.vertex ? ((static_cast<uint8_t>(code[0x36 + i / 8]) >> (i % 8)) & 1) != 0 : ((static_cast<uint8_t>(code[0x18 + i / 4]) >> (i % 4 * 2)) & 3) != 0;
    return result;
}

std::string ShaderName(std::string_view file)
{
    constexpr size_t Hash = 8; // digits, at least
    file.remove_prefix(file.find_last_of('/') + 1);
    file = file.substr(0, file.find('.'));
    std::string name, digits, result;
    const auto end_digits = [&] {
        if (digits.size() < Hash) name += digits;
        digits.clear();
    };
    for (const char c : file)
    {
        const char lower = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        if ((lower >= '0' && lower <= '9') || (lower >= 'a' && lower <= 'f'))
        {
            digits += lower;
            continue;
        }
        end_digits();
        name += lower;
    }
    end_digits();
    // vs_name and name_ps are both "name".
    for (size_t at = 0; at <= name.size();)
    {
        const size_t end = std::min(name.find('_', at), name.size());
        const std::string_view word = std::string_view(name).substr(at, end - at);
        if (!word.empty() && word != "vs" && word != "ps" && word != "vp" && word != "fp") (result += result.empty() ? "" : "_") += word;
        at = end + 1;
    }
    return result;
}

void PairPrograms(const std::vector<PairProgram> & programs, PairOrder order,
                  const std::function<void(std::string_view fragment, std::string_view vertex, size_t rank)> & pair)
{
    const size_t farthest = order == PairOrder::Stored ? 200 : programs.size();
    for (size_t i = 0; i < programs.size(); ++i)
    {
        const PairProgram & fragment = programs[i];
        if (fragment.io->vertex) continue;
        Partners partners;
        for (size_t at = i - std::min(i, farthest); at < programs.size() && at <= i + farthest; ++at)
        {
            const PairProgram & vertex = programs[at];
            if (!vertex.io->vertex || !fragment.io->Reads(*vertex.io)) continue;
            const size_t distance = at < i ? i - at : at - i;
            const long misfit = Misfit(*vertex.io, *fragment.io, vertex.copies) + (order == PairOrder::Stored ? Doublings(distance) : 0);
            partners.Add({0, NameDistance(fragment.name, vertex.name), misfit, distance, vertex.key});
        }
        for (size_t rank = 0; rank < partners.best.size(); ++rank) pair(fragment.key, Partners::Key(partners.best[rank]), rank);
    }
}

std::vector<MatchedSet> MatchedSets(const HarvestReport & harvest, const std::function<void()> & step)
{
    struct Entry
    {
        const std::string * key;
        size_t file, folder; // numbers for their names
        std::string name;
        uint64_t copies;
        ProgramInterface io;
        bool used;
    };
    std::set<std::string_view> together, single;
    for (const std::vector<std::string> & group : harvest.groups)
    {
        if (group.size() > 1)
            together.insert(group.begin(), group.end());
        else
            single.insert(group[0]); // a file of one stage; a vertex program is a set as it is
    }
    std::set<std::string> alone = harvest.alone;
    alone.insert(single.begin(), single.end());
    std::map<std::string, size_t> numbers;
    const auto number = [&](std::string name) { return numbers.try_emplace(std::move(name), numbers.size()).first->second; };
    std::map<size_t, size_t> in_file;
    std::vector<Entry> vertices, fragments;
    for (const std::string & key : alone)
    {
        if (together.contains(key)) continue;
        const HarvestedProgram & program = harvest.programs.at(key);
        std::optional<ProgramInterface> io = ReadInterface(program.platform, program.stage, program.code);
        if (!io) continue;
        const std::string source = SourceFile(program.origin);
        const size_t file = number(source), folder = number(source.substr(0, source.find_last_of('/') + 1));
        ++in_file[file];
        std::vector<Entry> & entries = io->vertex ? vertices : fragments;
        entries.push_back({&key, file, folder, ShaderName(program.origin), program.copies, *std::move(io), &entries == &vertices && single.contains(key)});
    }
    // For each of `some`, partners among the others: of its file first, then of its folder, with the
    // closest name, and what fits best.
    const auto find = [&](const std::vector<const Entry *> & some, const std::vector<Entry> & others) {
        std::vector<Partners> found(some.size());
        Parallel(some.size(), [&](size_t i) {
            if (step) step();
            const Entry & entry = *some[i];
            for (const Entry & other : others)
            {
                const Entry & vertex = entry.io.vertex ? entry : other, & fragment = entry.io.vertex ? other : entry;
                if (!fragment.io.Reads(vertex.io)) continue;
                const int place = entry.file == other.file ? 0 : entry.folder == other.folder ? 1 : 2;
                found[i].Add({place, NameDistance(entry.name, other.name), Misfit(vertex.io, fragment.io, other.copies), 0, *other.key});
            }
        });
        return found;
    };
    std::vector<MatchedSet> sets, less_likely;
    const auto add = [&](Entry & vertex, const Entry & fragment, size_t rank, bool unlikely) {
        vertex.used |= rank < 2;
        (rank < 2 ? sets : less_likely).push_back({{*vertex.key, *fragment.key}, unlikely});
    };
    std::map<std::string_view, Entry *> vertex_of;
    for (Entry & vertex : vertices) vertex_of.emplace(*vertex.key, &vertex);
    std::vector<const Entry *> left;
    for (const Entry & fragment : fragments)
    {
        bool matched = false;
        if (const std::map<std::string, std::map<std::string, size_t>>::const_iterator stored = harvest.neighbours.find(*fragment.key); stored != harvest.neighbours.end())
            for (const auto & [key, rank] : stored->second)
                if (const std::map<std::string_view, Entry *>::const_iterator vertex = vertex_of.find(key); vertex != vertex_of.end())
                {
                    matched = true;
                    add(*vertex->second, fragment, rank, rank != 0);
                }
        if (!matched) left.push_back(&fragment);
    }
    const std::vector<Partners> found_vertices = find(left, vertices);
    for (size_t i = 0; i < left.size(); ++i)
        for (size_t rank = 0; rank < found_vertices[i].best.size(); ++rank)
        {
            // A partner in another file is a weak guess, unless the game keeps each program in its own.
            const Partners::Guess & guess = found_vertices[i].best[rank];
            const bool weak = std::get<int>(guess) != 0 && in_file.at(left[i]->file) > 1;
            add(*vertex_of.at(Partners::Key(guess)), *left[i], rank, rank != 0 || weak);
        }
    // The third and fourth guesses are right one time in ten: only for the games that stay quick to compile.
    constexpr size_t MaxSets = 20000;
    if (sets.size() + less_likely.size() <= MaxSets)
        for (MatchedSet & set : less_likely)
        {
            vertex_of.at(set.programs[0])->used = true;
            sets.push_back(std::move(set));
        }
    // A small game: every set its programs can form takes seconds, and the drawn ones are in there.
    constexpr size_t MaxEverySet = 10000;
    if (vertices.size() * fragments.size() <= MaxEverySet)
    {
        std::set<std::pair<std::string_view, std::string_view>> known;
        for (const MatchedSet & set : sets) known.emplace(set.programs[0], set.programs[1]);
        for (Entry & vertex : vertices)
            for (const Entry & fragment : fragments)
            {
                if (!fragment.io.Reads(vertex.io) || known.contains({*vertex.key, *fragment.key})) continue;
                vertex.used = true;
                sets.push_back({{*vertex.key, *fragment.key}, true});
            }
    }
    left.clear();
    for (const Entry & vertex : vertices)
        if (!vertex.used) left.push_back(&vertex);
    const std::vector<Partners> found_fragments = find(left, fragments);
    for (size_t i = 0; i < left.size(); ++i)
    {
        sets.push_back({{*left[i]->key}, true});
        if (!found_fragments[i].best.empty()) sets.back().programs.emplace_back(Partners::Key(found_fragments[i].best[0]));
    }
    return sets;
}
} // namespace VideoCommon::ShaderProfile
