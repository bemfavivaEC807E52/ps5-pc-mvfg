// Owned D3D11 renderer. GPU-computed cells and stamped P010 Y are copied
// into a bounded staging ring; disk writes happen after the rendering run.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <io.h>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock=std::chrono::steady_clock;
constexpr unsigned W=384,H=216,GW=64,GH=36;
static void checked(HRESULT hr,const char* op) {
    if (FAILED(hr)) throw std::runtime_error(std::string(op)+" HRESULT="+std::to_string(uint32_t(hr)));
}
constexpr char shaderText[]=R"(
cbuffer Params : register(b0) { uint stamp0,stamp1,stamp2,frame; };
RWTexture2D<int2> mv : register(u0);
RWTexture2D<uint> z : register(u1);
RWTexture2D<uint> yplane : register(u2);
bool objectAt(float2 display) {
    float2 render=display*0.5;
    return all(abs(render-float2(96.0-1.5*frame,54.0+0.5*frame))<float2(32,24));
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x>=384 || id.y>=216) return;
    if(id.x<64 && id.y<36) {
        bool front=objectAt((float2(id.xy)+0.5)*6);
        mv[id.xy]=front?int2(24,-8):int2(-32,20);
        z[id.xy]=front?16384:3277;
    }
    float2 r=float2(id.xy)*0.5-float2(2,-1.25)*frame;
    uint tone=objectAt(id.xy)?580:((uint(floor(r.x/6)+floor(r.y/6))&1)?400:200);
    if (id.x<192 && id.y<8) {
        uint bit=(id.y/4)*48+id.x/4;
        uint word=bit<32?stamp0:(bit<64?stamp1:stamp2);
        tone=((word>>(31-(bit%32)))&1)?900:100;
    }
    yplane[id.xy]=tone<<6;
})";
struct Plane {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11UnorderedAccessView> view;
};
struct Slot {
    ComPtr<ID3D11Texture2D> cpu[3];
    ComPtr<ID3D11Query> done;
    uint32_t id=0;
    uint64_t time=0;
};
struct Output {
    uint32_t id;
    uint64_t time;
    std::vector<uint8_t> cells,picture;
};
// A slow or closed pipe can stall the worker only. Never take a waiting lock
// on the rendering thread. A lost record is a hole in the same frame sequence.
class StreamPipe {
    struct Record { uint32_t stream,id; uint64_t sourceUs; std::vector<uint8_t> cells; };
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Record> queue_;
    bool stopping_=false;
    std::thread worker_;
    void writeLoop(){
        for(;;){
            std::unique_lock lock(mutex_);
            wake_.wait(lock,[&]{return stopping_||!queue_.empty();});
            if(queue_.empty())return;
            Record r=std::move(queue_.front());queue_.pop_front();lock.unlock();
            if(std::fwrite("OGF1",1,4,stdout)!=4 || std::fwrite(&r.stream,4,1,stdout)!=1 ||
               std::fwrite(&r.id,4,1,stdout)!=1 || std::fwrite(&r.sourceUs,8,1,stdout)!=1 ||
               std::fwrite(r.cells.data(),1,r.cells.size(),stdout)!=r.cells.size() || std::fflush(stdout)!=0) return;
        }
    }
public:
    unsigned dropped=0;
    StreamPipe(){
        if(_setmode(_fileno(stdout),_O_BINARY)==-1)throw std::runtime_error("binary stream unavailable");
        worker_=std::thread([this]{writeLoop();});
    }
    ~StreamPipe(){
        {std::lock_guard lock(mutex_);stopping_=true;}
        wake_.notify_one();worker_.join();
    }
    void publish(uint32_t stream,const Output& frame){
        std::unique_lock lock(mutex_,std::try_to_lock);
        if(!lock || queue_.size()>=3){++dropped;return;}
        queue_.push_back({stream,frame.id,frame.time,frame.cells});
        lock.unlock();wake_.notify_one();
    }
};
static std::array<uint32_t,4> stamp(uint32_t stream,uint32_t frame) {
    uint8_t b[12]={'V','G'};
    for(unsigned i=0;i<4;++i) {
        b[2+i]=uint8_t(stream>>(24-i*8)); b[6+i]=uint8_t(frame>>(24-i*8));
    }
    uint16_t crc=0xffff;
    for(unsigned i=0;i<10;++i) {
        crc^=uint16_t(b[i])<<8;
        for(unsigned j=0;j<8;++j) crc=uint16_t((crc<<1)^((crc&0x8000)?0x1021:0));
    }
    b[10]=uint8_t(crc>>8); b[11]=uint8_t(crc);
    std::array<uint32_t,4> words{0,0,0,frame};
    for(unsigned i=0;i<12;++i) words[i/4]|=uint32_t(b[i])<<(24-8*(i%4));
    return words;
}

static bool harvest(ID3D11DeviceContext* ctx,Slot& s,std::vector<Output>& out,StreamPipe* stream,uint32_t session) {
    if (!s.id) return false;
    HRESULT ready=ctx->GetData(s.done.Get(),nullptr,0,D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (ready==S_FALSE) return false;
    checked(ready,"GetData");
    D3D11_MAPPED_SUBRESOURCE maps[3]{};
    for (unsigned i=0;i<3;++i) {
        HRESULT hr=ctx->Map(s.cpu[i].Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&maps[i]);
        if (FAILED(hr)) {
            for(unsigned j=0;j<i;++j) ctx->Unmap(s.cpu[j].Get(),0);
            if(hr==DXGI_ERROR_WAS_STILL_DRAWING) return false;
            checked(hr,"Map");
        }
    }
    Output result{s.id,s.time,std::vector<uint8_t>(GW*GH*6),std::vector<uint8_t>(W*H*3)};
    for(unsigned y=0;y<GH;++y) {
        const auto* m=static_cast<const uint8_t*>(maps[0].pData)+y*maps[0].RowPitch;
        const auto* z=static_cast<const uint8_t*>(maps[1].pData)+y*maps[1].RowPitch;
        for(unsigned x=0;x<GW;++x) {
            auto* dest=result.cells.data()+6*(y*GW+x);
            std::memcpy(dest,m+4*x,4); std::memcpy(dest+4,z+2*x,2);
        }
    }
    for(unsigned y=0;y<H;++y)
        std::memcpy(result.picture.data()+2*y*W,static_cast<const uint8_t*>(maps[2].pData)+y*maps[2].RowPitch,2*W);
    for(unsigned i=2*W*H;i<result.picture.size();i+=2) result.picture[i+1]=128; // P010 neutral 512<<6
    for (auto& plane:s.cpu) ctx->Unmap(plane.Get(),0);
    if(stream)stream->publish(session,result);
    out.push_back(std::move(result)); s.id=0; return true;
}

int main(int argc,char** argv) try {
    if(argc!=2 && !(argc==3 && std::string(argv[2])=="--pipe"))
        throw std::runtime_error("usage: owned_capture.exe output-directory [--pipe]");
    auto stream=argc==3?std::make_unique<StreamPipe>():nullptr;
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    // WARP is explicit so a run never depends on a particular physical GPU.
    checked(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx),"D3D11 WARP");
    ComPtr<ID3DBlob> bytecode,errors;
    HRESULT hr=D3DCompile(shaderText,sizeof(shaderText)-1,"OwnedScene",nullptr,nullptr,"main","cs_5_0",0,0,&bytecode,&errors);
    if(FAILED(hr) && errors) std::cerr<<static_cast<char*>(errors->GetBufferPointer());
    checked(hr,"compile scene");
    ComPtr<ID3D11ComputeShader> shader;
    checked(dev->CreateComputeShader(bytecode->GetBufferPointer(),bytecode->GetBufferSize(),nullptr,&shader),"scene shader");
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth=16; bd.Usage=D3D11_USAGE_DEFAULT; bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> constants; checked(dev->CreateBuffer(&bd,nullptr,&constants),"frame constants");
    std::array<Plane,3> live;
    std::array<Slot,3> slots;
    DXGI_FORMAT formats[]={DXGI_FORMAT_R16G16_SINT,DXGI_FORMAT_R16_UINT,DXGI_FORMAT_R16_UINT};
    for(unsigned i=0;i<3;++i) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width=i==2?W:GW; d.Height=i==2?H:GH; d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Format=formats[i]; d.Usage=D3D11_USAGE_DEFAULT; d.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
        checked(dev->CreateTexture2D(&d,nullptr,&live[i].tex),"scene texture");
        checked(dev->CreateUnorderedAccessView(live[i].tex.Get(),nullptr,&live[i].view),"scene UAV");
        d.Usage=D3D11_USAGE_STAGING; d.BindFlags=0; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        for(auto& s:slots) checked(dev->CreateTexture2D(&d,nullptr,&s.cpu[i]),"staging texture");
    }
    D3D11_QUERY_DESC query{D3D11_QUERY_EVENT,0};
    for(auto& s:slots) checked(dev->CreateQuery(&query,&s.done),"event query");
    ctx->CSSetShader(shader.Get(),nullptr,0); ID3D11Buffer* cb=constants.Get();
    ctx->CSSetConstantBuffers(0,1,&cb);
    ID3D11UnorderedAccessView* views[]={live[0].view.Get(),live[1].view.Get(),live[2].view.Get()};
    ctx->CSSetUnorderedAccessViews(0,3,views,nullptr);
    const uint32_t session=std::random_device{}()|1u;
    unsigned dropped=0;
    std::vector<Output> outputs; outputs.reserve(12);
    auto start=Clock::now();
    for(uint32_t id=1;id<=12;++id) {
        std::this_thread::sleep_until(start+std::chrono::milliseconds((id-1)*25));
        for(auto& s:slots) harvest(ctx.Get(),s,outputs,stream.get(),session);
        const auto sourceTime=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        const auto words=stamp(session,id);
        ctx->UpdateSubresource(cb,0,nullptr,words.data(),0,0);
        ctx->Dispatch((W+7)/8,(H+7)/8,1);
        Slot* free=nullptr;
        for(auto& s:slots) if(!s.id) {free=&s;break;}
        if(free) {
            free->id=id; free->time=uint64_t(sourceTime);
            for(unsigned i=0;i<3;++i) ctx->CopyResource(free->cpu[i].Get(),live[i].tex.Get());
            ctx->End(free->done.Get());
        } else ++dropped;
        ctx->Flush(); // submit offscreen work; no fence wait on the renderer
    }
    const auto deadline=Clock::now()+std::chrono::seconds(3);
    while(Clock::now()<deadline) {
        bool pending=false;
        for(auto& s:slots) {harvest(ctx.Get(),s,outputs,stream.get(),session); pending|=s.id!=0;}
        if(!pending) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::filesystem::path dir=argv[1]; std::filesystem::create_directories(dir);
    std::ofstream manifest(dir/"frames.csv");
    manifest.exceptions(std::ios::badbit|std::ios::failbit);
    manifest<<"stream,frame,previous,source_us\n";
    for(auto& f:outputs) {
        manifest<<session<<','<<f.id<<','<<f.id-1<<','<<f.time<<'\n';
        auto write=[&](const char* ext,const auto& data) {
            std::ofstream file(dir/(std::to_string(f.id)+ext),std::ios::binary);
            file.exceptions(std::ios::badbit|std::ios::failbit);
            file.write(reinterpret_cast<const char*>(data.data()),data.size());
        };
        write(".cells",f.cells); write(".p010",f.picture);
    }
    auto& summary=stream?std::cerr:std::cout;
    summary<<"D3D11 WARP; source=192x108; output=384x216; grid=64x36; harvested="<<outputs.size()<<" ring-full="<<dropped<<" stream-drops="<<(stream?stream->dropped:0)<<"\n";
    return outputs.size()+dropped==12 ? 0 : 1;
} catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
