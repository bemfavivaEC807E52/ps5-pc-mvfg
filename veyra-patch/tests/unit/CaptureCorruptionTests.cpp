#include "veyra/pipeline/CaptureUploadFrame.h"
#include "veyra/source/CaptureCorruptionGuard.h"

#include <dxgi1_4.h>
#include <fcntl.h>
#include <io.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

using veyra::source::CaptureCorruptionGuard;
using veyra::source::P010CorruptionView;
using Microsoft::WRL::ComPtr;

namespace {
struct P010 {
    unsigned width, height;
    std::vector<uint16_t> words;
    P010(unsigned w, unsigned h) : width(w), height(h), words(size_t(w)*h*3/2) {}
    auto y() { return words.data(); }
    auto uv() { return y()+size_t(width)*height; }
    P010CorruptionView view() const {
        const auto* data = reinterpret_cast<const uint8_t*>(words.data());
        return {data,data+size_t(width)*height*2,width,height,width*2,width*2};
    }
    void solid(unsigned luma, unsigned u, unsigned v) {
        std::fill(y(),uv(),uint16_t(luma<<6));
        for (size_t i=0;i<size_t(width)*height/2;i+=2) {
            uv()[i]=uint16_t(u<<6);
            uv()[i+1]=uint16_t(v<<6);
        }
    }
};

int failures=0;
void check(bool passed, const char* name) {
    failures+=!passed;
    std::printf("%s %s\n",passed?"PASS":"FAIL",name);
}

P010 testScene(bool wrapped) {
    P010 picture(2560,1440);
    for (unsigned y=0;y<picture.height;++y) {
        for (unsigned x=0;x<picture.width;++x) {
            const unsigned sourceY=(y+(wrapped?816:0))%picture.height;
            const unsigned sourceX=(x+(wrapped?1550:0))%picture.width;
            picture.y()[size_t(y)*picture.width+x]=uint16_t((110+sourceY/4+sourceX%97)<<6);
        }
    }
    for (unsigned y=0;y<picture.height/2;++y) {
        for (unsigned x=0;x<picture.width/2;++x) {
            const unsigned sourceY=(y+(wrapped?408:0))%(picture.height/2);
            const unsigned sourceX=(x+(wrapped?775:0))%(picture.width/2);
            auto* cell=picture.uv()+size_t(y)*picture.width+2*x;
            const unsigned value=330+sourceY%300+sourceX%50;
            const unsigned separation=70+sourceY%100;
            cell[0]=uint16_t(value<<6);
            cell[1]=uint16_t((value+(wrapped&&x>=505?0:separation))<<6);
        }
    }
    return picture;
}

P010 edgeSeam(unsigned seamColumn, unsigned stepRow, unsigned quietSlopeTenths=120) {
    P010 sample(2*CaptureCorruptionGuard::columns,2*CaptureCorruptionGuard::rows);
    for (unsigned y=0;y<sample.height;++y) {
        auto* row=sample.y()+size_t(y)*sample.width;
        std::fill_n(row,sample.width,uint16_t((y/2<=stepRow?260:480)<<6));
    }
    for (unsigned y=0;y<sample.height/2;++y) {
        for (unsigned x=0;x<sample.width/2;++x) {
            auto* cell=sample.uv()+size_t(y)*sample.width+2*x;
            const unsigned level=360+quietSlopeTenths*(y%18)/10+x%7;
            cell[0]=uint16_t(level<<6);
            cell[1]=uint16_t((level+(x<=seamColumn?78+3*y:0))<<6);
        }
    }
    return sample;
}

void pixelTests(const P010& good, const P010& bad) {
    P010 sample(2560,1440);
    bool safe=true;
    for (const auto& codes : {std::array{64u,512u,512u},std::array{940u,512u,512u},
                             std::array{330u,330u,1000u},std::array{170u,1000u,451u},
                             std::array{642u,135u,110u}}) {
        sample.solid(codes[0],codes[1],codes[2]);
        safe &= !CaptureCorruptionGuard{}.observe(sample.view(),std::nullopt).drop;
    }
    check(safe,"black, white and saturated red/blue/green");
    sample.solid(250,650,650);
    for (unsigned y=0;y<sample.height/2;++y) {
        for(unsigned x=0;x<505;++x) {
            auto* cell=sample.uv()+size_t(y)*sample.width+2*x;
            cell[0]=400<<6;
            cell[1]=630<<6;
        }
    }
    check(!CaptureCorruptionGuard{}.observe(sample.view(),std::nullopt).drop,"ordinary saturated vertical split");
    sample=bad;
    std::fill(sample.y(),sample.uv(),uint16_t(350<<6));
    check(!CaptureCorruptionGuard{}.observe(sample.view(),std::nullopt).drop,"chroma seam without luma break");

    CaptureCorruptionGuard guard;
    check(!guard.observe(good.view(),std::nullopt).drop,"normal textured HDR game proxy");
    const auto first=guard.observe(bad.view(),std::nullopt);
    check(first.drop&&first.firstDrop&&!first.reconnect,"first wrapped P010 frame quarantined");
    check(!guard.observe(good.view(),std::nullopt).drop,"isolated hit clears on the next clean sample");
    bool allRejected=true, earlyReconnect=false, staticReconnect=false;
    for(unsigned i=1;i<=24;++i){
        const auto decision=guard.observe(bad.view(),std::nullopt);
        allRejected &= decision.drop;
        earlyReconnect |= i<24&&decision.reconnect;
        if(i==3)check(allRejected&&!earlyReconnect,"one bad-looking 40 fps picture repeated three times stays below reconnect threshold");
        if(i==24)staticReconnect=decision.reconnect;
    }
    check(allRejected&&!earlyReconnect&&staticReconnect,"static corruption reconnects on the 24th consecutive sample");
    const auto latched=guard.observe(good.view(),std::nullopt);
    check(latched.drop&&!latched.reconnect,"confirmed old graph stays quarantined");
    guard={};
    check(guard.observe(bad.view(),std::nullopt).drop,"first post-Run sample still passes through the gate");
    check(!guard.observe(good.view(),std::nullopt).drop,"clean post-Run sample resumes delivery");

    const auto firstDistinct=guard.observe(bad.view(),std::nullopt);
    sample=bad;
    for(auto* luma=sample.y();luma!=sample.uv();++luma)*luma+=16<<6;
    const auto secondDistinct=guard.observe(sample.view(),std::nullopt);
    const auto repeat=guard.observe(sample.view(),std::nullopt);
    for(auto* luma=sample.y();luma!=sample.uv();++luma)*luma+=16<<6;
    const auto thirdDistinct=guard.observe(sample.view(),std::nullopt);
    check(firstDistinct.drop&&!firstDistinct.reconnect&&secondDistinct.drop&&!secondDistinct.reconnect&&
          repeat.drop&&!repeat.reconnect&&thirdDistinct.drop&&thirdDistinct.reconnect,
          "three distinct bad pictures reconnect even with a repeated transport sample");

    const auto hitEdge=[](unsigned x,unsigned y){
        const auto edge=edgeSeam(x,y);
        return CaptureCorruptionGuard{}.observe(edge.view(),std::nullopt).drop;
    };
    constexpr auto columns=CaptureCorruptionGuard::columns, rows=CaptureCorruptionGuard::rows;
    check(hitEdge(2,20),"left-edge chroma seam with two supported columns");
    check(hitEdge(columns-4,20),"right-edge chroma seam with two supported columns");
    check(hitEdge(40,0),"first adjacent rows can supply the luma break");
    check(hitEdge(40,rows-2),"last adjacent rows can supply the luma break");
    check(!hitEdge(1,20)&&!hitEdge(columns-3,20),"reject seams with only one supporting column");

    const auto lowSpread=edgeSeam(40,20,26);
    check(!CaptureCorruptionGuard{}.observe(lowSpread.view(),std::nullopt).drop,
          "08:12 low-chroma-spread seam lookalike passes with a strong luma edge");
    const auto midSpread=edgeSeam(40,20,52);
    check(!CaptureCorruptionGuard{}.observe(midSpread.view(),std::nullopt).drop,
          "22:53 dark-plus-UI chromaStd~27 seam lookalike passes without phase jump");
    const auto phaseCorroborated=edgeSeam(40,20,78);
    check(!CaptureCorruptionGuard{}.observe(phaseCorroborated.view(),std::nullopt).drop,
          "chromaStd~40 seam passes without phase corroboration");
    {
        CaptureCorruptionGuard phased;
        P010 cleanA = good, cleanB = good;
        for(size_t k=0;k<size_t(cleanB.width)*cleanB.height;++k)
            cleanB.y()[k]=uint16_t(((cleanB.y()[k]>>6)+24)<<6);
        for(unsigned w=0;w<3;++w){
            for(unsigned i=0;i<24;++i){
                const bool flip = ((i/3)&1)!=0;
                (void)phased.observe((flip?cleanB:cleanA).view(),50'000);
            }
        }
        const auto hit=phased.observe(phaseCorroborated.view(),80'000);
        check(hit.drop&&hit.cause==CaptureCorruptionGuard::Cause::Chroma,
              "chromaStd~40 seam triggers when corroborated by +2.5ms phase jump");
    }
}

void noiseTests() {
    constexpr auto columns=CaptureCorruptionGuard::columns, rows=CaptureCorruptionGuard::rows;
    P010 sample(2*columns,2*rows);
    auto fillNoise=[&](uint32_t seed,unsigned amplitude,bool stripe){
        std::fill(sample.y(),sample.uv(),uint16_t(400<<6));
        for(unsigned y=0;y<rows;++y){
            for(unsigned x=0;x<columns;++x){
                seed^=seed<<13; seed^=seed>>17; seed^=seed<<5;
                const bool magenta=stripe?((x/3)%2!=0):(seed&1)!=0;
                const unsigned mean=magenta?512+amplitude:512-amplitude;
                auto* uv=sample.uv()+size_t(y)*sample.width+2*x;
                const unsigned separation=50-(seed>>1)%16;
                uv[0]=uint16_t((mean-separation)<<6);
                uv[1]=uint16_t((mean+separation)<<6);
            }
        }
    };
    CaptureCorruptionGuard moving;
    for(unsigned i=0;i<3;++i){
        fillNoise(12+i,i==1?300u:225u,false);
        const auto hit=moving.observe(sample.view(),std::nullopt);
        check(hit.drop&&hit.cause==CaptureCorruptionGuard::Cause::ChromaNoise&&hit.reconnect==(i==2)&&
              hit.chromaDeviation>=220&&hit.saturatedPercent==100&&hit.flipXPercent>=40&&hit.flipYPercent>=40,
              i==0?"rainbow noise quarantined on its first frame":
              i==1?"second random rainbow picture stays quarantined":"three distinct rainbow pictures reconnect");
    }
    CaptureCorruptionGuard still;
    bool allQuarantined=true, reconnectOn24=true;
    for(unsigned i=1;i<=24;++i){
        const auto hit=still.observe(sample.view(),std::nullopt);
        allQuarantined &= hit.drop&&hit.cause==CaptureCorruptionGuard::Cause::ChromaNoise;
        reconnectOn24 &= hit.reconnect==(i==24);
    }
    check(allQuarantined&&reconnectOn24,"static rainbow noise reconnects on sample 24");

    auto passes=[&]{return !CaptureCorruptionGuard{}.observe(sample.view(),std::nullopt).drop;};
    fillNoise(12,230,true);
    check(passes(),"saturated alternating color bars pass without vertical flips");
    fillNoise(12,110,false);
    check(passes(),"two-dimensional moderate chroma texture passes");
    fillNoise(12,230,false);
    for(unsigned y=rows/4;y<rows;++y)
        std::fill_n(sample.uv()+size_t(y)*sample.width,sample.width,uint16_t(512<<6));
    check(passes(),"localized neon high-frequency texture passes");
    constexpr std::array<std::array<unsigned,2>,6> colors{{
        {240,240},{790,790},{770,450},{430,800},{512,180},{300,530}
    }};
    for(unsigned y=0;y<rows;++y){
        for(unsigned x=0;x<columns;++x){
            const auto& c=colors[(x+2*y)%colors.size()];
            auto* uv=sample.uv()+size_t(y)*sample.width+2*x;
            uv[0]=uint16_t(c[0]<<6);
            uv[1]=uint16_t(c[1]<<6);
        }
    }
    check(passes(),"full-color high-frequency palette passes");
    for(unsigned y=0;y<rows;++y){
        for(unsigned x=0;x<columns;++x){
            const bool red=(x+y)%2==0;
            auto* uv=sample.uv()+size_t(y)*sample.width+2*x;
            uv[0]=uint16_t((red?409:189)<<6);
            uv[1]=uint16_t((red?960:100)<<6);
        }
    }
    check(passes(),"red-green chroma checkerboard passes");
    for(unsigned y=0;y<2*rows;++y){
        for(unsigned x=0;x<2*columns;++x){
            const bool mortar=y%8==0||(x+4*(y/8))%8==0;
            sample.y()[size_t(y)*sample.width+x]=uint16_t((mortar?650:370+(x*13+y*7)%50)<<6);
        }
    }
    for(unsigned y=0;y<rows;++y){
        for(unsigned x=0;x<columns;++x){
            auto* uv=sample.uv()+size_t(y)*sample.width+2*x;
            uv[0]=uint16_t((460+(x*13+y*7)%50)<<6);
            uv[1]=uint16_t((560+(x*7+y*13)%50)<<6);
        }
    }
    check(passes(),"brick and mortar with fine luma/chroma texture passes");
}

void byteOffsetTests(const P010& clean) {
    P010 damaged=clean;
    const auto* source=reinterpret_cast<const uint8_t*>(clean.words.data());
    auto* data=reinterpret_cast<uint8_t*>(damaged.words.data());
    const size_t yBytes=size_t(clean.width)*clean.height*2;
    const size_t uvBytes=yBytes/2;
    auto firstFrameHit=[&]{
        const auto decision=CaptureCorruptionGuard{}.observe(damaged.view(),std::nullopt);
        return decision.drop&&decision.firstDrop&&!decision.reconnect&&
            decision.cause==CaptureCorruptionGuard::Cause::ChromaNoise&&decision.byteOffsetPercent>=35;
    };
    std::memcpy(data+yBytes,source+yBytes+1,uvBytes-1);
    check(firstFrameHit(),"P010 UV plane shifted by one byte is quarantined immediately");

    const auto ySpillOffset=yBytes-size_t(64)*clean.width*2;
    std::memcpy(data+yBytes,source+ySpillOffset+1,uvBytes);
    check(firstFrameHit(),"P010 luma spill into UV with a one-byte shift is quarantined immediately");

    for(bool left : {true,false}){
        std::memcpy(data,source,yBytes+uvBytes);
        for(unsigned y=0;y<clean.height/2;++y){
            const auto half=yBytes+size_t(y)*clean.width*2+(left?0:clean.width);
            std::memcpy(data+half,source+(left?half+1:half-1),clean.width);
        }
        check(firstFrameHit(),left?"P010 left half shifted by one byte is quarantined immediately":
              "P010 right half shifted by one byte is quarantined immediately");
    }

    // Neutral black/dark-gray frames whose FPGA/CSC low 6 bits are non-zero must never false-trigger.
    for(const uint16_t lowBits : {uint16_t(0x20), uint16_t(0x3F)}){
        P010 neutral(clean.width,clean.height);
        neutral.solid(lowBits==0x20?64:220,512,512);
        for(size_t i=0;i<size_t(neutral.width)*(neutral.height/2);++i) neutral.uv()[i] |= lowBits;
        const auto decision=CaptureCorruptionGuard{}.observe(neutral.view(),std::nullopt);
        check(!decision.drop&&decision.byteOffsetPercent==0,
              lowBits==0x20?"neutral black frame with 0x20 CSC low bits passes":
              "dark gray frame with 0x3F low bits passes");
    }
    // Pure maximum BT.2020 full-range green (R=0,G=1,B=0) has Y~694, U=143, V=42: must pass.
    P010 greenTest(clean.width,clean.height);
    greenTest.solid(694,143,42);
    check(!CaptureCorruptionGuard{}.observe(greenTest.view(),std::nullopt).drop,
          "pure full-range BT.2020 RGB green (U=143,V=42) passes");
    // All-zero blank buffer (Y=0,U=0,V=0) must pass.
    P010 blank(clean.width,clean.height);
    std::fill(blank.words.begin(),blank.words.end(),uint16_t(0));
    check(!CaptureCorruptionGuard{}.observe(blank.view(),std::nullopt).drop,
          "all-zero blank frame (Y=0,U=0,V=0) passes");
    // 05:08 solid neon-green zeroed-chroma DMA corruption (left 75% U=0,V=0 with visible luma, right 25% normal).
    P010 neonCorrupt=clean;
    for(unsigned y=0;y<neonCorrupt.height/2;++y){
        for(unsigned x=0;x<neonCorrupt.width*3/8;++x){
            auto* uv=neonCorrupt.uv()+size_t(y)*neonCorrupt.width+2*x;
            uv[0]=0;
            uv[1]=0;
        }
    }
    const auto neonHit=CaptureCorruptionGuard{}.observe(neonCorrupt.view(),std::nullopt);
    check(neonHit.drop&&neonHit.cause==CaptureCorruptionGuard::Cause::ChromaNoise,
          "05:08 solid neon-green zeroed-chroma corruption is quarantined on frame 1");
    // 08:38 right-half dark-luma-in-UV neon-green corruption (Y=180, U=180, V=180 on right 45%, normal dark scene on left).
    P010 lumaSpillGreen=clean;
    std::fill(lumaSpillGreen.y(),lumaSpillGreen.uv(),uint16_t(180<<6));
    for(unsigned y=0;y<lumaSpillGreen.height/2;++y){
        for(unsigned x=lumaSpillGreen.width*55/200;x<lumaSpillGreen.width/2;++x){
            auto* uv=lumaSpillGreen.uv()+size_t(y)*lumaSpillGreen.width+2*x;
            uv[0]=uint16_t(180<<6);
            uv[1]=uint16_t(180<<6);
        }
    }
    const auto darkGreenHit=CaptureCorruptionGuard{}.observe(lumaSpillGreen.view(),std::nullopt);
    check(darkGreenHit.drop&&darkGreenHit.cause==CaptureCorruptionGuard::Cause::ChromaNoise,
          "08:38 right-half dark-luma-in-UV neon-green corruption is quarantined on frame 1");
    // Valid BT.709/BT.2020 green shades across G=0.3..1.0 must all pass.
    bool validGreensPass=true;
    for(const auto [yVal,uVal,vVal] : std::array<std::array<unsigned,3>,5>{{
        {691,167,105}, {658,189,100}, {480,286,224}, {361,351,306}, {242,415,388}
    }}){
        greenTest.solid(yVal,uVal,vVal);
        validGreensPass &= !CaptureCorruptionGuard{}.observe(greenTest.view(),std::nullopt).drop;
    }
    check(validGreensPass,"valid BT.709/BT.2020 green shades (G=0.3..1.0) all pass");
}

void cadenceTests() {
    P010 first(192,108), second(192,108);
    first.solid(280,512,512);
    second.solid(420,512,512);
    for (unsigned experiment=0;experiment<5;++experiment) {
        CaptureCorruptionGuard guard;
        bool cleanWarmup=true;
        bool scene=false;
        for (unsigned i=0;i<72;++i) {
            if (i%3==0) scene=!scene;
            cleanWarmup &= !guard.observe((scene?first:second).view(),50'000).drop;
        }
        check(cleanWarmup,"normal 40/120 cadence learns baseline");
        unsigned firstDrop=0, reconnect=0;
        bool dropping=false;
        for (unsigned i=0;i<48;++i) {
            const bool transientEnded=experiment==4&&i>=24;
            const bool shift=experiment!=2&&!transientEnded;
            const bool faster=experiment!=1&&!transientEnded;
            if (faster?i%3!=1:i%3==0) scene=!scene;
            const auto age=shift?90'000:50'000;
            const auto decision=guard.observe((scene?first:second).view(),experiment==3?std::nullopt:std::optional<int64_t>(age));
            if(decision.drop&&!firstDrop)firstDrop=i+1;
            if(decision.reconnect)reconnect=i+1;
            dropping=decision.drop;
        }
        if(experiment==0)check(firstDrop==24&&reconnect==48,"phase step and 80/120 cadence quarantine then reconnect");
        else if(experiment==4)check(firstDrop==24&&!reconnect&&!dropping,"phase and cadence recover during confirmation");
        else check(!firstDrop&&!reconnect,experiment==1?"phase step alone passes":
                   experiment==2?"cadence change alone passes":"invalid clock cannot arm timing lane");
    }
    bool scene=false;
    auto window=[&](CaptureCorruptionGuard& guard,unsigned changes,int64_t phase,bool* allPass=nullptr){
        CaptureCorruptionGuard::Decision last;
        for(unsigned i=0;i<24;++i){
            if(i*changes/24!=(i+1)*changes/24)scene=!scene;
            last=guard.observe((scene?first:second).view(),phase);
            if(allPass)*allPass &= !last.drop&&!last.reconnect;
        }
        return last;
    };
    for(const auto& cadence:{std::array{6u,6u,6u,10u},std::array{7u,8u,7u,11u},std::array{8u,8u,8u,12u}}){
        CaptureCorruptionGuard guard;
        bool warmup=true;
        for(unsigned i=0;i<3;++i)warmup &= !window(guard,cadence[i],50'000).drop;
        const auto below=window(guard,cadence[3]-1,90'000);
        // Re-establish the baseline after testing the lower boundary.
        for(unsigned i=0;i<3;++i)warmup &= !window(guard,cadence[i],50'000).drop;
        const auto suspect=window(guard,cadence[3],90'000);
        const auto confirm=window(guard,cadence[3],90'000);
        check(warmup&&!below.drop&&suspect.drop&&!suspect.reconnect&&confirm.reconnect&&
              confirm.cause==CaptureCorruptionGuard::Cause::PhaseCadence,
              cadence[0]==6?"30 fps learns relative timing threshold":
              cadence[0]==7?"36 fps tolerates 7/8-frame cadence":"40 fps learns relative timing threshold");
    }
    for(const auto jump:{300'000,-300'000}){
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,550'000);
        const auto suspect=window(guard,12,590'000);
        const auto jumped=window(guard,7,550'000+jump);
        const auto second=window(guard,8,550'000+jump);
        const auto third=window(guard,7,550'000+jump);
        const auto newSuspect=window(guard,11,590'000+jump);
        const auto newConfirm=window(guard,11,590'000+jump);
        check(suspect.drop&&!suspect.reconnect&&!jumped.drop&&!second.drop&&!third.drop&&
              newSuspect.drop&&!newSuspect.reconnect&&newConfirm.reconnect,
              jump>0?"positive PTS jump clears confirmation and relearns in three windows":
                     "negative PTS jump clears confirmation and relearns in three windows");
    }
    struct TransitionCase {
        const char* name;
        int64_t baseline, transitionPhase, corruptPhase;
        unsigned transitionNovel;
    };
    for(const auto& c : {
        TransitionCase{"17:58 partial 12/24 window preserves clean baseline",50'000,60'000,112'000,12},
        TransitionCase{"08:16 transition then +1.6 ms joins strong cadence",53'000,61'000,69'000,11},
        TransitionCase{"S4 strong cadence detects a +0.9 ms phase step",44'000,44'000,53'000,0}
    }){
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,c.baseline);
        const bool bridgePassed=c.transitionNovel==0||!window(guard,c.transitionNovel,c.transitionPhase).drop;
        const auto suspect=window(guard,16,c.corruptPhase);
        const auto confirm=window(guard,16,c.corruptPhase);
        check(bridgePassed&&suspect.drop&&!suspect.reconnect&&confirm.reconnect&&
              suspect.baselinePhase100ns==c.baseline&&confirm.baselinePhase100ns==c.baseline,
              c.name);
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,50'000);
        bool passes=true;
        for(unsigned i=0;i<12;++i)passes &= !window(guard,12,54'000).drop;
        const auto afterMenu=window(guard,16,63'000);
        check(passes&&!afterMenu.drop&&afterMenu.baselinePhase100ns==54'000,
              "normal 60 fps menu with phase shift below +0.8 ms stays clean and relearns");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,46'000);
        const auto suspect=window(guard,16,96'000);
        const auto transition=window(guard,10,63'000);
        const auto confirm=window(guard,16,96'000);
        check(suspect.drop&&!suspect.reconnect&&transition.drop&&!transition.reconnect&&
              confirm.reconnect&&confirm.baselinePhase100ns==46'000,
              "partial gap between qualifying windows keeps clean baseline and first vote");
    }
    {
        CaptureCorruptionGuard guard;
        for(const unsigned changes : {8u,7u,8u})window(guard,changes,50'000);
        const auto borderline=window(guard,10,54'000);
        const auto suspect=window(guard,16,99'000);
        const auto confirm=window(guard,16,99'000);
        check(!borderline.drop&&suspect.drop&&!suspect.reconnect&&confirm.reconnect&&
              confirm.baselinePhase100ns==50'000,
              "borderline +2 novelty window cannot invalidate a learned variable cadence");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,50'000);
        bool passes=true;
        for(unsigned i=0;i<8;++i)passes &= !window(guard,8,90'000).drop;
        const auto menu=window(guard,12,90'000);
        const auto second=window(guard,12,90'000);
        check(passes&&!menu.drop&&!second.drop&&menu.baselinePhase100ns==73'125,
              "eight +4 ms phase-only windows track the offset before a 60 fps menu");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,50'000);
        bool passes=true;
        for(unsigned i=0;i<300;++i){
            // One 200 ms window adds 60 ticks at a drift of +1.8 ms/min.
            window(guard,12,60'000+60*i,&passes);
        }
        const auto faster=window(guard,16,80'000);
        check(passes&&!faster.drop&&faster.baselinePhase100ns>76'000,
              "60 fps menu with +1 ms phase step and +1.8 ms/min drift relearns");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,50'000);
        const auto suspect=window(guard,16,90'000);
        const auto menu=window(guard,12,50'000);
        bool passes=true;
        for(unsigned i=0;i<10;++i)window(guard,12,50'000,&passes);
        check(suspect.drop&&!suspect.reconnect&&!menu.drop&&!menu.reconnect&&passes,
              "phase recovery into a different cadence clears the pending quarantine");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<3;++i)window(guard,8,50'000);
        const auto suspect=window(guard,16,90'000);
        const auto first=window(guard,11,61'000);
        const auto second=window(guard,11,61'000);
        const auto third=window(guard,11,61'000);
        const auto again=window(guard,16,90'000);
        check(suspect.drop&&first.drop&&second.drop&&!third.drop&&again.drop&&!again.reconnect,
              "confirmation keeps its first vote across at most two anomalous transitions");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<4;++i)check(!window(guard,0,50'000).drop,"static idle screen stays clean while learning phase baseline");
        const auto firstSlip=window(guard,16,112'000);
        const auto secondSlip=window(guard,16,112'000);
        check(firstSlip.drop&&firstSlip.cause==CaptureCorruptionGuard::Cause::PhaseCadence&&!firstSlip.reconnect&&
              secondSlip.drop&&secondSlip.reconnect,
              "01:15 static idle screen catches +6.2ms 80fps slip without prior motion");
    }
    {
        CaptureCorruptionGuard guard;
        for(unsigned i=0;i<4;++i)(void)window(guard,0,50'000);
        bool clean=true;
        for(unsigned i=0;i<4;++i)clean&=!window(guard,12,55'000).drop;
        check(clean,"static idle screen unpausing to normal 60fps without phase jump stays clean");
    }
    veyra::source::CaptureCorruptionRetry retry;
    using namespace std::chrono;
    const auto t=steady_clock::time_point{};
    check(retry.delay(t)==seconds(0)&&retry.delay(t+seconds(2))==seconds(1)&&
        retry.delay(t+seconds(10))==seconds(30)&&retry.delay(t+seconds(71))==seconds(0),
        "rolling 60-second corruption reconnect cooldown");
}

void uploadTests() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    const bool ready=SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))&&
        SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))&&
        SUCCEEDED(D3D12CreateDevice(warp.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)))&&
        SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    check(ready,"CPU WARP device and unsignalled fence");
    if(!ready)return;
    using namespace veyra::pipeline;
    auto* frame=allocCaptureUploadFrame(device.Get(),AV_PIX_FMT_P010,192,108);
    check(frame!=nullptr,"P010 upload buffer");
    if(!frame)return;
    auto* info=captureUploadFrame(frame);
    check(selectCaptureUploadTarget(*frame)&&info->direct,"idle slot uses mapped upload");
    info->mapped[0]=47;
    info->mapped[info->chromaOffset]=83;
    info->gpuRead(fence.Get(),1);
    av_max_alloc(128);
    const bool rejected=!selectCaptureUploadTarget(*frame);
    av_max_alloc(std::numeric_limits<int>::max());
    check(rejected&&info->gpuBusy()&&!info->cpu&&frame->data[0]==info->mapped&&
          info->mapped[0]==47&&info->mapped[info->chromaOffset]==83,
          "busy slot OOM returns false with both planes untouched");
    check(selectCaptureUploadTarget(*frame)&&info->cpu&&!info->direct&&frame->data[0]==info->cpu&&
          frame->data[1]==info->cpu+info->chromaOffset,"busy slot selects independent CPU planes");
    const bool retired=SUCCEEDED(fence->Signal(1))&&selectCaptureUploadTarget(*frame)&&info->direct&&
        frame->data[0]==info->mapped;
    check(retired,"retired fence restores direct upload");
    av_frame_free(&frame);
}

P010 worstCaseSeamTexture() {
    P010 sample(2560,1440);
    uint32_t noise=42;
    auto next=[&]{
        noise^=noise<<13;
        noise^=noise>>17;
        noise^=noise<<5;
        return noise&63;
    };
    // Every candidate stripe supplies seam votes, and the same horizontal
    // boundary passes the luma check across all viable strip pairs.
    for(unsigned y=0;y<sample.height;++y){
        const unsigned level=y<sample.height/2?295:500;
        for(unsigned x=0;x<sample.width;++x)
            sample.y()[size_t(y)*sample.width+x]=uint16_t((level+next())<<6);
    }
    for(unsigned y=0;y<sample.height/2;++y){
        for(unsigned x=0;x<sample.width/2;++x){
            const unsigned stripe=((2*x+1)*CaptureCorruptionGuard::columns/sample.width)%2;
            const unsigned u=360+next();
            const unsigned v=u+(stripe==0?85+next():0);
            auto* cell=sample.uv()+size_t(y)*sample.width+2*x;
            cell[0]=uint16_t(u<<6);
            cell[1]=uint16_t(v<<6);
        }
    }
    return sample;
}

void benchmark(const P010& frame, const char* label, bool expectedBad) {
    using Clock=std::chrono::steady_clock;
    std::vector<double> samples;
    constexpr unsigned loops=3000;
    samples.reserve(loops);
    unsigned hits=0;
    CaptureCorruptionGuard guard;
    for(unsigned i=0;i<loops;++i){
        const auto before=Clock::now();
        const auto decision=guard.observe(frame.view(),50'000);
        const auto after=Clock::now();
        samples.push_back(std::chrono::duration<double,std::milli>(after-before).count());
        hits+=decision.drop;
        if(decision.drop)guard={};
    }
    std::sort(samples.begin(),samples.end());
    std::printf("BENCH %s n=%u hits=%u p50=%.4f p95=%.4f p99=%.4f max=%.4f ms\n",
                label,loops,hits,samples[loops/2],samples[loops*95/100],samples[loops*99/100],samples.back());
    check(samples[loops*99/100]<.15,"P010 guard p99 < 0.15 ms");
    check(hits==(expectedBad?loops:0),"benchmark frames preserve expected classification");
}

int replay(unsigned width, unsigned height, bool expectedBad) {
    _setmode(_fileno(stdin),_O_BINARY);
    P010 frame(width,height);
    unsigned hit=0, noiseHits=0, total=0, minRows=CaptureCorruptionGuard::rows, maxRows=0;
    unsigned minQuiet=100, minChroma=100, minLuma=CaptureCorruptionGuard::columns;
    std::array<unsigned,CaptureCorruptionGuard::rows+1> histogram{};
    while (const auto n=std::fread(frame.words.data(),sizeof(uint16_t),frame.words.size(),stdin)) {
        if (n!=frame.words.size()) return 2;
        const auto decision=CaptureCorruptionGuard{}.observe(frame.view(),std::nullopt);
        noiseHits+=decision.cause==CaptureCorruptionGuard::Cause::ChromaNoise;
        if (total<5 || decision.drop!=expectedBad)
            std::printf("frame=%u drop=%d seamRows=%u quiet=%u chroma=%u std=%.2f lumaStep=%u saturated=%u flipX=%u flipY=%u byteOffset=%u\n",
                        total,decision.drop,decision.seamRows,decision.quietPercent,decision.chromaPercent,
                        decision.chromaDeviation,decision.lumaStepPoints,decision.saturatedPercent,
                        decision.flipXPercent,decision.flipYPercent,decision.byteOffsetPercent);
        if(decision.drop){
            ++hit;
            minQuiet=std::min(minQuiet,decision.quietPercent);
            minChroma=std::min(minChroma,decision.chromaPercent);
            minLuma=std::min(minLuma,decision.lumaStepPoints);
        }
        ++total;
        minRows=std::min(minRows,decision.seamRows);
        maxRows=std::max(maxRows,decision.seamRows);
        ++histogram[decision.seamRows];
    }
    unsigned median=0, count=0;
    for (;median<histogram.size();++median) {
        count+=histogram[median];
        if(count>total/2)break;
    }
    std::printf("REPLAY total=%u hits=%u noiseHits=%u seamRows(min/median/max)=%u/%u/%u minQuietPct=%u minChromaPct=%u minLumaStep=%u\n",
                total,hit,noiseHits,minRows,median,maxRows,minQuiet,minChroma,minLuma);
    return total && hit==(expectedBad?total:0) ? 0 : 1;
}
}

int main(int argc,char** argv) {
    if(argc==5&&std::strcmp(argv[1],"--replay")==0)
        return replay(unsigned(std::strtoul(argv[2],nullptr,10)),unsigned(std::strtoul(argv[3],nullptr,10)),std::strcmp(argv[4],"bad")==0);
    const auto good=testScene(false);
    const auto bad=testScene(true);
    pixelTests(good,bad);
    noiseTests();
    byteOffsetTests(good);
    cadenceTests();
    uploadTests();
    benchmark(good,"textured-clean",false);
    benchmark(bad,"wrapped",true);
    const auto worst=worstCaseSeamTexture();
    const auto seam=CaptureCorruptionGuard{}.observe(worst.view(),std::nullopt);
    check(!seam.drop&&seam.seamRows==18,"worst-case striped texture supplies all 18 seam votes");
    benchmark(worst,"worst-seam-texture",false);
    return failures?1:0;
}
