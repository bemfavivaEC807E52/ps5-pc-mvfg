// Exercises the same Input, marker decoder, shader and textures used by the Veyra patch.
// The probe waits only to inspect its own test results; Input never waits on the network.
#include "veyra/pipeline/AuxGuidance.h"
#include "veyra/engine/ContentDedup.h"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace aux=veyra::pipeline::aux;
constexpr UINT W=768,H=432;
static void checked(HRESULT h,const char* where) {
    if(FAILED(h)) throw std::runtime_error(std::string(where)+" HRESULT="+std::to_string(uint32_t(h)));
}
static void verifyCadence(const std::filesystem::path& dir) {
    veyra::engine::ContentDedup dedup;
    unsigned kept=0;
    for(unsigned id=1;id<=12;++id){
        std::ifstream f(dir/(std::to_string(id)+".p010"),std::ios::binary);
        std::vector<uint8_t> rows(384*2*8);
        if(!f.read(reinterpret_cast<char*>(rows.data()),rows.size()))throw std::runtime_error("cadence fixture missing");
        auto m=aux::readMarker(rows.data(),768,384,216,true);
        if(!m || m.frame!=id)throw std::runtime_error("cadence fixture marker invalid");
        const uint64_t key=uint64_t(m.stream)<<32|m.frame;
        for(unsigned repeat=0;repeat<3;++repeat){
            const unsigned sample=(id-1)*3+repeat;
            const auto choice=dedup.observe(&key,1000000+sample*83333,83333,sample==0,0,0,false,false);
            if(choice.keep!=(repeat==0))throw std::runtime_error("120 Hz HDMI cadence did not keep exactly one copy");
            kept+=choice.keep;
        }
    }
    std::cerr<<"Veyra ContentDedup: 36 HDMI samples; "<<kept<<" distinct render frames\n";
}
#ifdef AUX_FSR_CHECK
#include "fsr_check.h"
#else
namespace veyra::log {
void warn(const char* tag,const std::string& message) { std::cerr << tag << ' ' << message << '\n'; }
}
#endif
struct Probe {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> read[2];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[2]{};
    HANDLE completed=nullptr;
    uint64_t value=0;
    explicit Probe(aux::Input& input) {
        ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> warp;
        checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"DXGI factory");
#ifdef AUX_FSR_CHECK
        for (unsigned i=0;;++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if(factory->EnumAdapters1(i,&adapter)==DXGI_ERROR_NOT_FOUND)break;
            DXGI_ADAPTER_DESC1 desc{};
            if(adapter && SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId==0x10de) {
                checked(adapter.As(&warp),"select hardware adapter");
                std::wcerr<<L"FSR test adapter: "<<desc.Description<<std::endl;
                break;
            }
        }
        if(!warp)throw std::runtime_error("no NVIDIA hardware adapter for the optional FSR test");
#else
        checked(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)),"WARP adapter");
#endif
        checked(D3D12CreateDevice(warp.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev)),"D3D12 WARP");
        if(!input.initialize(dev.Get(),W,H)) throw std::runtime_error("auxiliary texture/shader initialization failed");
        D3D12_COMMAND_QUEUE_DESC q{};
        checked(dev->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)),"queue");
        checked(dev->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&allocator)),"allocator");
        checked(dev->CreateCommandList(0,q.Type,allocator.Get(),nullptr,IID_PPV_ARGS(&list)),"command list");
        checked(list->Close(),"initial close");
        checked(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"fence");
        completed=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if(!completed) throw std::runtime_error("fence event failed");
        ID3D12Resource* sources[]={input.motion(),input.depth()};
        for(unsigned i=0;i<2;++i) {
            auto desc=sources[i]->GetDesc(); UINT64 total=0;
            dev->GetCopyableFootprints(&desc,0,1,0,&layouts[i],nullptr,nullptr,&total);
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type=D3D12_HEAP_TYPE_READBACK; heap.CreationNodeMask=heap.VisibleNodeMask=1;
            desc={}; desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width=total; desc.Height=1;
            desc.MipLevels=desc.DepthOrArraySize=desc.SampleDesc.Count=1; desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            checked(dev->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&read[i])),"readback");
        }
    }
    ~Probe(){if(completed)CloseHandle(completed);}
    void verify(aux::Input& input,unsigned parity) {
        checked(allocator->Reset(),"allocator reset");
        checked(list->Reset(allocator.Get(),nullptr),"list reset");
        input.record(list.Get(),parity);
        ID3D12Resource* textures[]={input.motion(),input.depth()};
        for(unsigned i=0;i<2;++i) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition={textures[i],D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};
            from.pResource=textures[i]; from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=read[i].Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint=layouts[i];
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            std::swap(b.Transition.StateBefore,b.Transition.StateAfter); list->ResourceBarrier(1,&b);
        }
        checked(list->Close(),"close"); ID3D12CommandList* lists[]={list.Get()};
        queue->ExecuteCommandLists(1,lists); checked(queue->Signal(fence.Get(),++value),"signal");
        input.submitted(parity,fence.Get(),value);
        checked(fence->SetEventOnCompletion(value,completed),"event");
        if(WaitForSingleObject(completed,5000)!=WAIT_OBJECT_0) throw std::runtime_error("probe GPU result timed out");
        for(unsigned i=0;i<2;++i) {
            uint8_t* mapped=nullptr;
            checked(read[i]->Map(0,nullptr,reinterpret_cast<void**>(&mapped)),"inspect texture");
            const auto pitch=layouts[i].Footprint.RowPitch;
            for(unsigned x:{0u,14u,W/2,W/2+14}) {
                const auto* cell=mapped+(H/2)*pitch+4*x;
                bool front=x>=W/2;
                if(i==0) {
                    uint16_t bits[2]; std::memcpy(bits,cell,4);
                    if (bits[0]!=(front?0x4600:0xc800) || bits[1]!=(front?0xc000:0x4500))
                        throw std::runtime_error("RG16F motion does not match known geometry");
                } else {
                    float actual; std::memcpy(&actual,cell,4);
                    float expected=(1000.f/999.9f)*(1.f-2.f*(front?16384.f:3277.f)/65535.f);
                    if(!std::isfinite(actual) || std::abs(actual-expected)>0.00001f)
                        throw std::runtime_error("R32F depth does not match known geometry");
                }
            }
            D3D12_RANGE noWrite{0,0}; read[i]->Unmap(0,&noWrite);
        }
    }
};

int main(int argc,char** argv) try {
    if(argc!=3) throw std::runtime_error("usage: pc_check.exe fixture-directory ipc-channel");
    verifyCadence(argv[1]);
    std::string name=argv[2]; std::wstring wide(name.begin(),name.end());
    aux::Input input(wide.c_str()); Probe probe(input);
    std::clog << "VGM2 reader QPC clockUs=" << aux::qpcUs()
              << " retentionUs=" << aux::maxAgeUs << '\n';
#ifdef AUX_FSR_CHECK
    FsrTest fsr;fsr.open(probe.dev.Get());
    std::cout<<"READY FSR3"<<std::endl;
#else
    std::cout<<"READY D3D12 WARP"<<std::endl;
#endif
    std::string line;
    while(std::getline(std::cin,line) && line!="quit") {
        std::istringstream args(line); unsigned id=0; std::string action;
        if(!(args>>id>>action) || id<1 || id>12) throw std::runtime_error("invalid fixture request");
        std::ifstream video(std::filesystem::path(argv[1])/(std::to_string(id)+".p010"),std::ios::binary);
        std::vector<uint8_t> pixels(384*216*3);
        if(!video.read(reinterpret_cast<char*>(pixels.data()),pixels.size())) throw std::runtime_error("missing P010 fixture");
        if(action=="damage") pixels[(2*384+2)*2+1]=120;
        aux::Marker marker=aux::readMarker(pixels.data(),384*2,384,216,true);
        if(action=="nv12") {
            std::vector<uint8_t> y(384*216);
            for(unsigned n=0;n<y.size();++n) y[n]=pixels[2*n+1];
            marker=aux::readMarker(y.data(),384,384,216,false);
        }
        ComPtr<ID3D12Fence> pending;
        if(action=="busy"){
            checked(probe.dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&pending)),"busy fixture fence");
            input.submitted(id%2,pending.Get(),1);
        }
        bool external=input.select(marker,384,216,action=="reset",id%2).mvValid;
        if(pending)checked(pending->Signal(1),"release busy fixture");
        if(external) probe.verify(input,id%2);
#ifdef AUX_FSR_CHECK
        if(external)fsr.check(probe,input,pixels,id,id%2);
#endif
        std::cout<<(external?"EXTERNAL GPU-values=pass":"FALLBACK")<<" marker="<<marker.frame<<std::endl;
    }
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
