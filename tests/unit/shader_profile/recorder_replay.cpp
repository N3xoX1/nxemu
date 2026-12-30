#include <set>
#include "recorder_fixture.h"
int main(int argc,char** argv)try {
    Check(argc==2);
    // With memos the recorder skips prefix comparisons and hashing; it must
    // still record exactly the same recipes, also when memos are mixed with
    // draws that have none and when a pipeline resets one (a new shared key).
    for(bool memo:{false,true})
    for(unsigned bits:{0U,63U}){
        auto path=std::filesystem::path(argv[1]);path+=std::to_string(bits)+(memo?"-memo":"")+".nxr";
        std::array<uint64_t,3> memos{};
        Check(!std::filesystem::exists(path));
        auto regs=RecorderRegisters();
        std::array<DrawBlocksFixture,2> draws;
        const DynamicFeatures features{bool(bits&1),bool(bits&2),bool(bits&4),bool(bits&8),bool(bits&16),bool(bits&32),bool(bits&64)};
        Common::ThreadWorker writer(1,"recorder test");
        std::set<Journal::Entry> seen;
        std::vector<Journal::Entry> expected;
        const auto replay=[&](GuestPipelineRecorder& recorder){
            for(size_t i=0;i<2400;++i){
                // Repeated transitions, a hidden vertex layout, prefix-only
                // changes and channel switches must all retain their recipes.
                regs->vertex_attrib_format[0].offset.Assign((i/3)%4*16);
                regs->point_size=float((i/7)%3+1);
                const VideoCommon::IR::DrawParameterSource hint=i%5?VideoCommon::IR::DrawParameterSource::Guest:VideoCommon::IR::DrawParameterSource::Host;
                const VideoCommon::IR::Topology topology=VideoCommon::IR::Topology::Triangles;
                const VideoCommon::GuestPipelineState guest=VideoCommon::CaptureRegisters(*regs,topology,hint);
                GraphicsPipelineCacheKey key;key.prefix[0]=uint32_t((i/11)%3);key.state=guest.Project(features);
                Journal::Entry entry{};entry[0]=bits;const auto words=LegacyWords(guest);
                std::copy(words.begin(),words.end(),entry.begin()+1);std::copy(key.prefix.begin(),key.prefix.end(),entry.begin()+279);
                if(seen.insert(entry).second)expected.push_back(entry);
                // Each channel has its own blocks and changes
                DrawBlocksFixture& draw=draws[i%13?0:1];
                if(i%500==0)memos[(i/500)%3]=0;
                uint64_t* const prefix_memo=memo && i%7?&memos[(i/11)%3]:nullptr;
                recorder.Observe(&draw,draw.Draw(*regs,topology,hint),draw.changes,key,features,prefix_memo);
                if(i%60==0)recorder.Flush();
            }
            recorder.Flush();
            writer.WaitForRequests();
        };
        {GuestPipelineRecorder recorder(path,writer);replay(recorder);}
        Check(!std::filesystem::exists(path.string()+".failed"));
        Check(Journal::Read(path).entries==expected);
        const auto before=std::filesystem::file_size(path);
        {GuestPipelineRecorder recorder(path,writer);replay(recorder);}
        Check(std::filesystem::file_size(path)==before && Journal::Read(path).entries==expected);
        std::filesystem::remove(path);
    }
    {
        // Each dispatched compute key is kept once, in first-use order, after
        // and between the graphics recipes recorded around it.
        auto path=std::filesystem::path(argv[1]);path+="compute.nxr";
        Check(!std::filesystem::exists(path));
        Common::ThreadWorker writer(1,"compute test");
        std::array<uint32_t,Journal::ComputeWords> first{},second{};
        first[0]=11;second[0]=22;second[15]=7;
        {
            GuestPipelineRecorder recorder(path,writer);
            recorder.ObserveCompute(first);recorder.ObserveCompute(second);recorder.ObserveCompute(first);
        }
        {GuestPipelineRecorder recorder(path,writer);recorder.ObserveCompute(second);}
        const auto saved=Journal::Read(path);
        Check(saved.entries.size()==2 && Journal::IsCompute(saved.entries[0]) &&
              saved.entries[0][1]==11 && saved.entries[1][1]==22 && saved.entries[1][16]==7);
        std::filesystem::remove(path);
    }
    {
        // Backend-agnostic observation (Metal path): records the full state without a Vulkan
        // FixedPipelineState, populates prefix_memo, and reports projected state only on new entries.
        auto path=std::filesystem::path(argv[1]);path+="prefix-only.nxr";
        Check(!std::filesystem::exists(path));
        auto regs=RecorderRegisters();
        DrawBlocksFixture draws;
        const DynamicFeatures metal_features{true,true,true,false,true,false,true};
        std::array<uint32_t,104> prefix{};
        prefix[0]=0x12345678U;prefix[2]=0x9abcdef0U;
        uint64_t memo{};
        Common::ThreadWorker writer(1,"prefix test");
        {
            GuestPipelineRecorder recorder(path,writer);
            FixedPipelineState recorded_state{};
            size_t fills=0;
            const auto observe=[&](VideoCommon::IR::Topology topology){
                return recorder.ObservePrefix(
                    regs.get(),draws.Draw(*regs,topology,VideoCommon::IR::DrawParameterSource::Guest),
                    draws.changes,[&](std::array<uint32_t,104>& out){out=prefix;++fills;},metal_features,
                    &memo,&recorded_state);
            };
            Check(observe(VideoCommon::IR::Topology::Triangles));
            Check(memo!=0 && draws.changes==0 && fills==1);
            Check(recorded_state.Topology()==VideoCommon::IR::Topology::Triangles);
            // Repeated identical draw hits the fast path and does not report a new recipe.
            Check(!observe(VideoCommon::IR::Topology::Triangles) && fills==1);
            // Same Metal PSO (Triangles vs TriangleStrip) records a new recipe and returns projected state.
            Check(observe(VideoCommon::IR::Topology::TriangleStrip));
            Check(recorded_state.Topology()==VideoCommon::IR::Topology::TriangleStrip);
        }
        const auto saved=Journal::Read(path);
        Check(saved.entries.size()==2 && saved.entries[0][0]==GuestPipelineRecorder::FeatureBits(metal_features));
        std::filesystem::remove(path);
    }
    // A partial batch is drained on destruction; an asynchronous write failure
    // must leave an incomplete marker rather than silently authorizing export.
    auto path=std::filesystem::path(argv[1]);path+="flush-failure.nxr";
    Check(!std::filesystem::exists(path));
    auto regs=RecorderRegisters();
    DrawBlocksFixture draws;
    const DynamicFeatures features{};
    const VideoCommon::IR::Topology topology=VideoCommon::IR::Topology::Triangles;
    const VideoCommon::IR::DrawParameterSource hint=VideoCommon::IR::DrawParameterSource::Guest;
    GraphicsPipelineCacheKey key;key.state=VideoCommon::CaptureRegisters(*regs,topology,hint).Project(features);
    Common::ThreadWorker writer(1,"flush test");
    {
        GuestPipelineRecorder recorder(path,writer);
        recorder.Observe(regs.get(),draws.Draw(*regs,topology,hint),draws.changes,key,features);
    }
    Check(Journal::Read(path).entries.size()==1);
    std::filesystem::remove(path);
    {
        GuestPipelineRecorder recorder(path,writer);
        std::filesystem::remove(path);
        std::filesystem::create_directory(path); // Deterministic write failure, no permissions assumptions.
        recorder.Observe(regs.get(),draws.Draw(*regs,topology,hint),draws.changes,key,features);
        recorder.Flush();writer.WaitForRequests();
        Check(std::filesystem::exists(path.string()+".failed"));
    }
    std::filesystem::remove(path);
    std::filesystem::remove(path.string()+".failed");
    std::cout<<"PASS: recorder matches legacy recipe sets and reuses existing journals\n";
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
