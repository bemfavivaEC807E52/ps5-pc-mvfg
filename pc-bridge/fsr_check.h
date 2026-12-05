// Optional real-provider test host. Both graph adapters are built from Veyra.
// All color conversion and waits in this file belong to the truth test only.
#include "veyra/gfx/FsrFgPresenter.h"
#include "veyra/Log.h"
#include <format>

namespace veyra::log {
void info(const char* tag,const std::string& s){std::cerr<<tag<<" "<<s<<'\n';}
void warn(const char* tag,const std::string& s){std::cerr<<tag<<" "<<s<<'\n';}
void error(const char* tag,const std::string& s){std::cerr<<tag<<" "<<s<<'\n';}
bool verboseFrameLogs(){return false;}
}

class FsrTest {
    veyra::gfx::FsrFgPresenter fg_;
    ComPtr<ID3D12Resource> color_,output_,upload_,read_;
    bool started_=false;
    double previousCenter_=0;
    static constexpr DXGI_FORMAT format=DXGI_FORMAT_R10G10B10A2_UNORM;
    static constexpr unsigned pitch=W*4;
    static constexpr uint64_t bytes=uint64_t(pitch)*H;
    static void transition(ID3D12GraphicsCommandList* list,ID3D12Resource* res,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER barrier{}; barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition={res,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,a,b}; list->ResourceBarrier(1,&barrier);
    }
    static double center(const uint32_t* rgb) {
        uint64_t sum=0,count=0;
        for(unsigned y=H/2-12;y<H/2+12;++y)
            for(unsigned x=0;x<W;++x) if((rgb[y*W+x]&1023)>525){sum+=x;++count;}
        return count?double(sum)/count:-10000;
    }
public:
    void open(ID3D12Device* dev) {
        if(!fg_.initializeIndependent(dev,W,H,format,false))throw std::runtime_error("FSR 3.1 context unavailable");
        D3D12_HEAP_PROPERTIES hp{}; hp.CreationNodeMask=hp.VisibleNodeMask=1; hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=W;desc.Height=H;desc.Format=format;
        desc.MipLevels=desc.DepthOrArraySize=desc.SampleDesc.Count=1;
        auto resource=[&](auto& target,D3D12_RESOURCE_STATES initial) {
            checked(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,initial,nullptr,IID_PPV_ARGS(&target)),"FSR test resource");
        };
        resource(color_,D3D12_RESOURCE_STATE_COMMON);
        desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; resource(output_,D3D12_RESOURCE_STATE_COMMON);
        desc={};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=bytes;desc.Height=1;
        desc.MipLevels=desc.DepthOrArraySize=desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hp.Type=D3D12_HEAP_TYPE_UPLOAD;resource(upload_,D3D12_RESOURCE_STATE_GENERIC_READ);
        hp.Type=D3D12_HEAP_TYPE_READBACK;resource(read_,D3D12_RESOURCE_STATE_COPY_DEST);
    }
    template<class Gpu>
    void check(Gpu& gpu,aux::Input& input,const std::vector<uint8_t>& frame,unsigned id,unsigned parity) {
        D3D12_RANGE none{0,0};uint32_t* rgb=nullptr;
        checked(upload_->Map(0,&none,reinterpret_cast<void**>(&rgb)),"map test color");
        for(unsigned y=0;y<H;++y)for(unsigned x=0;x<W;++x) {
            uint16_t y10;std::memcpy(&y10,frame.data()+2*((y/2)*384+x/2),2);
            const unsigned v=std::clamp((int(y10>>6)-64)*1023/876,0,1023);
            rgb[y*W+x]=v|(v<<10)|(v<<20)|0xc0000000u;
        }
        const double currentCenter=center(rgb);
        upload_->Unmap(0,nullptr);
        checked(gpu.allocator->Reset(),"reset FSR allocator");
        checked(gpu.list->Reset(gpu.allocator.Get(),nullptr),"reset FSR list");
        auto* list=gpu.list.Get();
        input.record(list,parity);
        D3D12_TEXTURE_COPY_LOCATION src{},dst{};
        src.pResource=upload_.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint={format,W,H,1,pitch};
        dst.pResource=color_.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        transition(list,color_.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        transition(list,color_.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
        if(!fg_.generate(list,color_.Get(),input.motion(),input.depth(),output_.Get(),!started_,25.f,input.fovY()))
            throw std::runtime_error("FSR Prepare/Generate failed");
        src.pResource=read_.Get();dst.pResource=output_.Get();
        transition(list,output_.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&src,0,0,0,&dst,nullptr);
        transition(list,output_.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        checked(list->Close(),"FSR close");ID3D12CommandList* lists[]={list};
        gpu.queue->ExecuteCommandLists(1,lists);checked(gpu.queue->Signal(gpu.fence.Get(),++gpu.value),"FSR signal");
        checked(gpu.fence->SetEventOnCompletion(gpu.value,gpu.completed),"FSR event");
        if(WaitForSingleObject(gpu.completed,15000)!=WAIT_OBJECT_0)throw std::runtime_error("FSR GPU timeout");
        const bool measure=started_ && id>=4;
        if(measure){
            uint32_t* read=nullptr;
            checked(read_->Map(0,nullptr,reinterpret_cast<void**>(&read)),"map FSR output");
            const double actual=center(read),expected=(currentCenter+previousCenter_)/2;
            read_->Unmap(0,&none);
            std::cerr<<"FSR_MIDPOINT frame="<<id<<" A="<<previousCenter_<<" B="<<currentCenter<<" generated="<<actual<<" expected="<<expected<<'\n';
            if(std::abs(currentCenter-previousCenter_)<5.9 || std::abs(actual-expected)>=2.5)
                throw std::runtime_error("generated centroid missed midpoint or copied an endpoint");
        }
        started_=true;previousCenter_=currentCenter;
    }
};
