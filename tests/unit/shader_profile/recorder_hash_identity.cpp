// SPDX-License-Identifier: GPL-2.0-or-later
#include "recorder_fixture.h"
int main(int argc,char** argv)try {
    Check(argc==2);
    // The same value change on two attributes must keep two recipes: attributes 1 and 4 going
    // from RGBA8 SNORM to UNORM once cancelled out in a weak hash.
    constexpr size_t attributes=offsetof(Maxwell,vertex_attrib_format)/4;
    auto path=std::filesystem::path(argv[1]);
    Check(!std::filesystem::exists(path));
    auto regs=RecorderRegisters();
    std::unique_ptr<DrawBlocksFixture> draws=std::make_unique<DrawBlocksFixture>();
    const DynamicFeatures features{};
    const VideoCommon::IR::Topology topology=VideoCommon::IR::Topology::Triangles;
    const VideoCommon::IR::DrawParameterSource hint=VideoCommon::IR::DrawParameterSource::Guest;
    std::vector<Journal::Entry> expected;
    Common::ThreadWorker writer(1,"hash identity test");
    {
        GuestPipelineRecorder recorder(path,writer);
        for(const uint32_t format:{0x09400000U,0x11400000U,0x09400000U,0x11400000U}){
            regs->reg_array[attributes+1]=format;
            regs->reg_array[attributes+4]=format;
            const VideoCommon::GuestPipelineState guest=VideoCommon::CaptureRegisters(*regs,topology,hint);
            GraphicsPipelineCacheKey key;key.state=guest.Project(features);
            Journal::Entry entry{};const auto words=LegacyWords(guest);
            std::copy(words.begin(),words.end(),entry.begin()+1);std::copy(key.prefix.begin(),key.prefix.end(),entry.begin()+279);
            if(std::find(expected.begin(),expected.end(),entry)==expected.end())expected.push_back(entry);
            recorder.Observe(regs.get(),draws->Draw(*regs,topology,hint),draws->changes,key,features);
        }
        recorder.Flush();
    }
    writer.WaitForRequests();
    Check(expected.size()==2 && Journal::Read(path).entries==expected);
    std::filesystem::remove(path);
    std::cout<<"PASS: equal value changes on two registers keep distinct recipes\n";
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
