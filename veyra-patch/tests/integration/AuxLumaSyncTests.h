#pragma once

namespace luma_sync_test {

constexpr uint16_t width = 320, height = 180;
constexpr uint16_t gridW = 16, gridH = 9;
using aux::LumaFingerprint;
using aux::SyncState;

enum class Curve { Pq, Filmic, LowContrast };

double sceneLinear(unsigned scene, unsigned tile) {
    constexpr unsigned strides[] = {47, 59, 73, 97};
    return 0.03 + 7.0 * ((tile * strides[scene % 4] + 17 * scene) % 149) / 148.0;
}

uint8_t byteCode(double code) {
    return uint8_t(std::lround(std::clamp(code,0.0,1.0) * 255));
}

uint8_t captureCode(double luminance, Curve curve) {
    if (curve == Curve::LowContrast) return byteCode((204 + luminance) / 255);
    if (curve == Curve::Filmic)
        return byteCode((luminance * (2.51 * luminance + .03)) /
                        (luminance * (2.43 * luminance + .59) + .14));
    const auto power = std::pow(luminance / 100,2610.0 / 16384);
    return byteCode(std::pow((3424.0 / 4096 + 2413.0 / 128 * power) /
                             (1 + 2392.0 / 128 * power),2523.0 / 32));
}

LumaFingerprint ps5Fingerprint(unsigned scene) {
    LumaFingerprint fp{};
    for (unsigned i = 0; i < fp.size(); ++i) {
        const auto linear = sceneLinear(scene,i);
        fp[i] = byteCode(linear / (1 + linear));
    }
    return fp;
}

aux::LumaThumb captureThumb(unsigned scene, Curve curve, bool hud = false) {
    aux::LumaThumb thumb{};
    thumb.valid = true;
    for (unsigned y = 0; y < aux::kThumbH; ++y) {
        for (unsigned x = 0; x < aux::kThumbW; ++x) {
            const auto tile = (y / 10) * gridW + x / 10;
            const bool corner = y >= 60 && (x < 50 || x >= 120);
            thumb.y[y * aux::kThumbW + x] = hud && corner ? uint8_t(tile % 3 ? 5 : 251)
                : captureCode(sceneLinear(scene,tile),curve);
        }
    }
    return thumb;
}

struct RankRun {
    veyra::testing::AuxVga3Fixture wire;
    aux::Input input;
    std::array<AuxCell, gridW * gridH> cells;
    bool ready;

    explicit RankRun(gfx::D3D12DeviceContext& ctx)
        : ready(wire && input.initialize(ctx.device(),width,height)) {
        cells.fill(AuxCell{64,0,16384});
    }

    uint64_t publish(uint32_t frame, const LumaFingerprint& fp, uint32_t flags = 0) {
        return wire.publish(width,height,gridW,gridH,1,frame,flags,cells,&fp);
    }

    aux::Selection select(aux::LumaThumb thumb, uint64_t capture, bool reset = false) {
        thumb.captureUs = capture;
        return input.select({},width,height,reset,0,&thumb,false);
    }
};

void testArrivalWait(gfx::D3D12DeviceContext& ctx, const aux::LumaThumb& thumb,
                     const LumaFingerprint& target, const LumaFingerprint& other) {
    static_assert(aux::waitSliceUs == 500);
    veyra::testing::AuxFixtureEnv waitSetting(L"VEYRA_AUX_WAIT_MS");
    check("aux-wait: use default budget",waitSetting.set(nullptr));
    RankRun run(ctx);
    const auto neighbor = run.ready ? run.publish(79,other) : 0;
    const auto first = neighbor ? run.publish(80,target) : 0;
    // Keep a real submitted depth available, so an erroneous fallback would
    // increment depthHoldCount. Static luma and 4 px MV force a fingerprint vote.
    const bool locked = first && run.select(thumb,first,true).depthValid &&
        run.input.syncStats().state == SyncState::Locked && run.input.syncStats().match.frame == 80 &&
        submitAuxDepth(ctx,run.input,0) && run.input.fgDepthReady();
    check("aux-wait: acquire a visual lock with holdable depth",locked);
    if (!locked) return;

    gfx::ComPtr<ID3D12Fence> gate;
    if (FAILED(ctx.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)))) {
        check("aux-wait: create upload fence",false);
        return;
    }
    run.input.submitted(0,gate.Get(),1);
    unsigned busySlices = 0;
    const bool busy = run.input.waitForExpectedFrame(0,[&] { ++busySlices; });
    check("aux-wait: pending parity skips all waits and checkpoints",
          !busy && busySlices == 0 && run.input.syncStats().waitCalls == 0);
    if (FAILED(gate->Signal(1))) { check("aux-wait: retire upload fence",false); return; }

    // Start the worker before taking the capture timestamp. Normal Windows
    // sleep granularity is much coarser than the 1.5 ms delay under test.
    std::atomic<bool> armed{false};
    std::atomic<uint64_t> sendAt{0};
    uint64_t received = 0;
    std::thread sender([&] {
        armed.store(true);
        while (!sendAt.load()) YieldProcessor();
        const auto due = sendAt.load();
        while (aux::qpcUs() < due) YieldProcessor();
        received = run.publish(81,target);
    });
    while (!armed.load()) YieldProcessor();
    unsigned hitSlices = 0;
    const auto capture = aux::qpcUs();
    sendAt.store(capture + 1500);
    const bool hit = run.input.waitForExpectedFrame(0,[&] { ++hitSlices; });
    const auto selected = run.select(thumb,capture);
    sender.join();
    const auto matched = run.input.syncStats();
    std::printf("aux-wait: delayed frame=%u leadMs=%.3f callbacks=%u waitCalls=%llu waitHits=%llu depthHoldCount=%llu\n",
                matched.match.frame,matched.leadMs,hitSlices,static_cast<unsigned long long>(matched.waitCalls),
                static_cast<unsigned long long>(matched.waitHits),static_cast<unsigned long long>(matched.depthHoldCount));
    check("aux-wait: late expected fingerprint arrives during sliced wait without a depth hold",
          hit && hitSlices > 0 && received >= capture + 1500 && received <= capture + 3500 &&
          selected.mvValid && !selected.reusePreviousDepth && matched.state == SyncState::Locked &&
          matched.match.frame == 81 && matched.fpHits == 2 && matched.fpCorrelation >= .98f &&
          std::abs(matched.leadMs + double(received-capture)/1000.0) < .001 &&
          matched.waitCalls == 1 && matched.waitHits == 1 && matched.depthHoldCount == 0);

    // A packet already published must bypass the wait without counting a hit.
    const auto next = run.publish(82,target);
    check("aux-wait: already published frame bypasses wait",
          next && !run.input.waitForExpectedFrame(0,[&] { ++busySlices; }) && busySlices == 0 &&
          run.input.syncStats().waitCalls == 1 && run.select(thumb,next).mvValid);

    unsigned slices = 0;
    std::array<uint64_t,16> intervals{};
    uint64_t last = 0, longest = 0;
    const std::function<void()> checkpoint = [&] {
        const auto now = aux::qpcUs();
        if (slices < intervals.size()) intervals[slices] = now-last;
        longest = std::max(longest,now-last);
        last = now;
        ++slices;
    };
    constexpr uint64_t budgetUs = 7500, jitterUs = 500;
    const auto begin = aux::qpcUs();
    last = begin;
    const bool timedOut = !run.input.waitForExpectedFrame(0,checkpoint);
    const auto elapsed = aux::qpcUs()-begin;
    const auto firstMissing = run.select(thumb,begin);
    const auto afterTimeout = run.input.syncStats();
    const auto beforeRepeat = slices;
    std::printf("aux-wait: checkpoint intervals (us)");
    for (unsigned j = 0; j < beforeRepeat && j < intervals.size(); ++j)
        std::printf(" %llu",static_cast<unsigned long long>(intervals[j]));
    std::puts("");
    const bool skipped = !run.input.waitForExpectedFrame(0,checkpoint);
    const auto repeated = run.select(thumb,aux::qpcUs());
    const auto afterRepeat = run.input.syncStats();
    std::printf("aux-wait: timeoutUs=%llu slices=%u longestUs=%llu waitCalls=%llu waitHits=%llu\n",
                static_cast<unsigned long long>(elapsed),beforeRepeat,static_cast<unsigned long long>(longest),
                static_cast<unsigned long long>(afterRepeat.waitCalls),static_cast<unsigned long long>(afterRepeat.waitHits));
    check("aux-wait: tight-phase 7500us deadline returns to preview at each 500us slice",
          timedOut && beforeRepeat >= 10 && longest <= aux::waitSliceUs + jitterUs &&
          elapsed >= budgetUs && elapsed <= budgetUs + jitterUs && afterTimeout.waitCalls == 2);
    check("aux-wait: consecutive misses in LOCKED spend only one wait budget",
          firstMissing.reusePreviousDepth && afterTimeout.state == SyncState::Locked &&
          skipped && repeated.reusePreviousDepth && slices == beforeRepeat &&
          afterRepeat.waitCalls == 2 && afterRepeat.waitHits == 1 && afterRepeat.depthHoldCount == 2);

    // Because static hitch kept expectedFrame at 83 across both misses, publishing
    // 83 now advances latestFrame past the timeout (82 -> 83) so a 5.0 ms delayed
    // next frame (84) resumes waiting and lands inside the 7.5 ms tight-phase budget.
    const auto latePrev = run.publish(83,target);
    const auto latePrevSel = latePrev ? run.select(thumb,latePrev) : aux::Selection{};
    // Force a single miss on 84 -> timeout records latest=83, then publish 84 late -> 85 arrives 5ms late.
    // Even simpler: verify directly from absentMisses=2 by advancing expected via one moving capture, OR
    // verify 5.0 ms tight-phase arrival directly on 84 after 83 restores lock!
    std::atomic<bool> retryArmed{false};
    std::atomic<uint64_t> retrySendAt{0};
    uint64_t retryRx = 0;
    std::thread retrySender([&] {
        retryArmed.store(true);
        while (!retrySendAt.load()) YieldProcessor();
        const auto due = retrySendAt.load();
        while (aux::qpcUs() < due) YieldProcessor();
        retryRx = run.publish(84,target);
    });
    while (!retryArmed.load()) YieldProcessor();
    const auto retryCapture = aux::qpcUs();
    retrySendAt.store(retryCapture + 5000);
    const bool retryHit = latePrevSel.mvValid && run.input.waitForExpectedFrame(0,{});
    const auto retrySel = run.select(thumb,retryCapture);
    retrySender.join();
    const auto afterRetry = run.input.syncStats();
    check("aux-wait: tight-phase 7.5ms budget catches a 5.0ms delayed frame without depth-hold",
          retryHit && retryRx >= retryCapture + 5000 && retrySel.mvValid && !retrySel.reusePreviousDepth &&
          afterRetry.state == SyncState::Locked && afterRetry.match.frame == 84 &&
          afterRetry.waitCalls == 3 && afterRetry.waitHits == 2);

    // COAST with a live stream must also wait for the expected frame instead of
    // immediately skipping and cascading into depth-hold.
    run.cells.fill(AuxCell{0,0,16384});
    const auto coastFrame = run.publish(85,target);
    const auto coastSel = coastFrame ? run.select(thumb,coastFrame) : aux::Selection{};
    const auto inCoast = run.input.syncStats();
    std::atomic<bool> coastArmed{false};
    std::atomic<uint64_t> coastSendAt{0};
    uint64_t coastRx = 0;
    std::thread coastSender([&] {
        coastArmed.store(true);
        while (!coastSendAt.load()) YieldProcessor();
        const auto due = coastSendAt.load();
        while (aux::qpcUs() < due) YieldProcessor();
        coastRx = run.publish(86,target);
    });
    while (!coastArmed.load()) YieldProcessor();
    const auto coastCapture = aux::qpcUs();
    coastSendAt.store(coastCapture + 1500);
    const bool coastHit = coastSel.mvValid && run.input.waitForExpectedFrame(0,{});
    const auto coastAfterSel = run.select(thumb,coastCapture);
    coastSender.join();
    const auto afterCoast = run.input.syncStats();
    check("aux-wait: active stream waits during COAST tracking without depth-hold",
          inCoast.state == SyncState::Coast && coastHit && coastRx >= coastCapture + 1500 &&
          coastAfterSel.mvValid && !coastAfterSel.reusePreviousDepth && afterCoast.match.frame == 86 &&
          afterCoast.waitCalls == 4 && afterCoast.waitHits == 3);

    // Stale/paused stream (active-stream retry after a single miss): publish 87
    // late while absentMisses==1 (moving capture advanced expectedFrame 87->88)
    // and confirm wait resumes for 88!
    aux::LumaThumb shifted = thumb;
    for (auto& px : shifted.y) px = uint8_t(std::min(255, int(px) + 12));
    const auto miss87Begin = aux::qpcUs();
    const bool miss87TimedOut = !run.input.waitForExpectedFrame(0,{});
    const auto miss87Sel = run.select(shifted,miss87Begin); // moving -> expectedFrame advances 87 -> 88, absentMisses=1
    const auto late87 = run.publish(87,target); // stream IS alive; latestFrame advances 86 -> 87
    std::atomic<bool> recovArmed{false};
    std::atomic<uint64_t> recovSendAt{0};
    uint64_t recovRx = 0;
    std::thread recovSender([&] {
        recovArmed.store(true);
        while (!recovSendAt.load()) YieldProcessor();
        const auto due = recovSendAt.load();
        while (aux::qpcUs() < due) YieldProcessor();
        recovRx = run.publish(88,target);
    });
    while (!recovArmed.load()) YieldProcessor();
    const auto recovCapture = aux::qpcUs();
    recovSendAt.store(recovCapture + 1500);
    const bool recovHit = miss87TimedOut && miss87Sel.reusePreviousDepth && late87 &&
                          run.input.waitForExpectedFrame(0,{});
    const auto recovSel = run.select(thumb,recovCapture);
    recovSender.join();
    const auto afterRecov = run.input.syncStats();
    check("aux-wait: active stream resumes waiting when prior frame arrives late (absentMisses=1)",
          recovHit && recovRx >= recovCapture + 1500 && recovSel.mvValid && !recovSel.reusePreviousDepth &&
          afterRecov.match.frame == 88 && afterRecov.waitCalls == 6 && afterRecov.waitHits == 4);
}

} // namespace luma_sync_test

void testLumaFingerprintSync(gfx::D3D12DeviceContext& ctx) {
    using namespace luma_sync_test;
    constexpr uint64_t lead = 24'000;
    const auto scene0 = ps5Fingerprint(0), scene1 = ps5Fingerprint(1);
    const auto pq = captureThumb(0,Curve::Pq,true);
    const auto filmic = captureThumb(1,Curve::Filmic,true);
    veyra::testing::AuxFixtureEnv toggle(L"VEYRA_AUX_LUMA_SYNC");
    check("luma-sync: default fingerprint mode environment",toggle.set(nullptr));
    testArrivalWait(ctx,pq,scene0,scene1);
    {
        RankRun run(ctx);
        check("luma-sync: VGA3 fixture initializes",run.ready);
        if (run.ready) {
            (void)run.select(pq,aux::qpcUs(),true);
            const auto neighbor = run.publish(9,scene1);
            const auto captured = run.publish(10,scene0);
            const auto first = run.select(pq,captured + lead);
            const auto stats = run.input.syncStats();
            std::printf("luma-sync: PQ/Reinhard static HUD rank=%.5f R0=%.5f leadMs=%.1f fpHits=%llu fpLocked=%llu\n",
                stats.fpCorrelation,stats.r0,stats.leadMs,static_cast<unsigned long long>(stats.fpHits),
                static_cast<unsigned long long>(stats.fpLocked));
            check("luma-sync: static PQ with HUD locks on first qualifying capture",neighbor && captured && first.mvValid &&
                stats.state == SyncState::Locked && stats.match.frame == 10 && stats.r0 == 0 &&
                stats.fpCorrelation >= .98f && stats.fpLocked == 1);

            const auto repeat = run.publish(11,scene0);
            std::this_thread::sleep_for(std::chrono::milliseconds(17));
            const auto tiedRepeat = run.publish(12,scene0);
            const auto second = run.select(pq,repeat + lead + 15'000);
            const auto locked = run.input.syncStats();
            check("luma-sync: static expected confirmation leaves learned lead unchanged",
                repeat && tiedRepeat && tiedRepeat < repeat + lead + 15'000 && second.mvValid &&
                locked.state == SyncState::Locked && locked.match.frame == 11 && locked.fpHits == 2 &&
                locked.depthHoldCount == 0 && locked.learnedLeadMs == stats.learnedLeadMs &&
                std::abs(locked.leadMs - 39.0) < .001);

            const auto advanced = run.select(pq,tiedRepeat + lead);
            const auto cutAt = run.publish(13,scene1,aux::FLAG_CUT);
            const auto cut = run.select(filmic,cutAt + lead);
            const auto cutState = run.input.syncStats();
            const auto next = run.publish(14,scene1);
            const auto nextNeighbor = run.publish(15,scene0);
            const auto recovered = run.select(filmic,nextNeighbor + lead);
            const auto recoveredState = run.input.syncStats();
            std::printf("luma-sync: Filmic/Reinhard post-cut HUD rank=%.5f R0=%.5f frame=%u fpLocked=%llu\n",
                recoveredState.fpCorrelation,recoveredState.r0,recoveredState.match.frame,
                static_cast<unsigned long long>(recoveredState.fpLocked));
            check("luma-sync: first static Filmic capture after cut locks on its own side",
                advanced.mvValid && cutAt && next && nextNeighbor &&
                cut.cut && !cut.depthValid && cutState.state == SyncState::Search && recovered.mvValid &&
                recoveredState.state == SyncState::Locked && recoveredState.match.frame == 14 &&
                recoveredState.r0 == 0 && recoveredState.fpCorrelation >= .97f && recoveredState.fpLocked == 2);
        }
    }

    {
        RankRun run(ctx);
        if (run.ready) {
            const auto neighbor = run.publish(14,scene1);
            const auto taken = run.publish(15,scene0);
            const auto seed = run.select(pq,taken + lead,true);
            const auto stats = run.input.syncStats();
            check("luma-sync: first capture establishes phase with depth only",neighbor && taken && seed.depthValid &&
                !seed.mvValid && stats.state == SyncState::Locked && stats.match.frame == 15 && stats.fpLocked == 1);
        } else check("luma-sync: first-capture fixture initializes",false);
    }
    {
        RankRun run(ctx);
        if (run.ready) {
            const auto alone = run.publish(21,scene0);
            const auto cold = run.select(pq,alone + lead,true);
            const auto coldStats = run.input.syncStats();
            check("luma-sync: lone candidate on stream start cannot lock",alone && !cold.depthValid &&
                coldStats.state == SyncState::Search && !coldStats.hasLearnedLead && coldStats.fpLocked == 0);

            const auto flat = run.publish(22,{});
            const auto oneScored = run.select(pq,flat + lead);
            check("luma-sync: a flat neighbor does not count as a scored candidate",flat && !oneScored.depthValid &&
                run.input.syncStats().state == SyncState::Search && run.input.syncStats().fpLocked == 0);

            const auto second = run.publish(23,scene1);
            const auto acquired = run.select(pq,second + lead);
            const auto trained = run.input.syncStats();
            check("luma-sync: two scored candidates can establish a genuine peak",second && acquired.mvValid &&
                trained.state == SyncState::Locked && trained.match.frame == 21 && trained.fpLocked == 1);

            std::this_thread::sleep_for(std::chrono::microseconds(aux::maxAgeUs + 20'000));
            const auto resumed = run.publish(44,scene0);
            const auto afterGap = run.select(pq,resumed + lead,true);
            const auto gap = run.input.syncStats();
            check("luma-sync: lone candidate after UDP expiry cannot re-lock",resumed && !afterGap.depthValid &&
                gap.state == SyncState::Search && gap.fpLocked == trained.fpLocked &&
                gap.learnedLeadMs == trained.learnedLeadMs);
        } else check("luma-sync: lone candidate fixture initializes",false);
    }
    {
        RankRun run(ctx);
        if (run.ready) {
            run.cells.fill(AuxCell{0,0,16384});
            const auto neighbor = run.publish(59,scene1);
            const auto first = run.publish(60,scene0);
            (void)run.select(pq,first + lead,true);
            const auto trained = run.input.syncStats();
            bool passed = neighbor && first && trained.state == SyncState::Locked && trained.match.frame == 60;
            uint32_t frame = 60;
            for (unsigned onset = 0; onset < 3; ++onset) {
                const bool alternate = (onset & 1) != 0;
                const auto& thumb = alternate ? filmic : pq;
                const auto& fp = alternate ? scene1 : scene0;
                const auto hitsBefore = run.input.syncStats().fpHits;
                const auto lagging = run.publish(frame + 1,fp);
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                const auto middle = run.publish(frame + 2,fp);
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                frame += 3;
                const auto timed = run.publish(frame,fp);
                const auto selected = run.select(thumb,timed + lead);
                const auto stats = run.input.syncStats();
                std::printf("luma-sync: dedup onset=%u expected=%u matched=%u learned=%.3f measured=%.3f\n",
                    onset + 1,frame,stats.match.frame,stats.learnedLeadMs,stats.leadMs);
                passed &= lagging && middle && timed && timed - lagging < 65'000 && selected.mvValid &&
                    stats.state == SyncState::Coast && stats.match.frame == frame &&
                    stats.learnedLeadMs == trained.learnedLeadMs && stats.slips == 0 && stats.fpHits == hitsBefore;
                if (onset == 2) break;
                const auto changed = run.publish(++frame,alternate ? scene0 : scene1);
                const auto selectedChange = run.select(alternate ? pq : filmic,changed + lead);
                passed &= changed && selectedChange.mvValid && run.input.syncStats().state == SyncState::Locked &&
                    run.input.syncStats().match.frame == frame;
            }
            check("luma-sync: repeated 3-slot dedup gaps re-anchor without lag or lead drift",passed);
        } else check("luma-sync: dedup timing fixture initializes",false);
    }
    {
        RankRun run(ctx);
        if (run.ready) {
            run.cells.fill(AuxCell{0,0,16384});
            const auto neighbor = run.publish(69,scene1);
            const auto first = run.publish(70,scene0);
            (void)run.select(pq,first + lead,true);
            const auto trained = run.input.syncStats();
            const auto lagged = run.publish(71,scene0);
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            const auto older = run.publish(72,scene0);
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            const auto lone = run.publish(73,scene0);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const auto nearer = run.publish(74,scene0);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const auto timed = run.publish(75,scene0);
            const auto afterStall = run.select(pq,timed + lead);
            const auto stats = run.input.syncStats();
            std::printf("luma-sync: stall expected=75 matched=%u learned=%.3f olderAgeUs=%llu loneAgeUs=%llu\n",
                stats.match.frame,stats.learnedLeadMs,static_cast<unsigned long long>(timed - older),
                static_cast<unsigned long long>(timed - lone));
            check("luma-sync: one scored candidate after 5-frame stall does not block re-anchor",
                neighbor && first && trained.state == SyncState::Locked && trained.match.frame == 70 &&
                lagged && older && lone && nearer && timed && timed - older > 65'000 && timed - lone < 65'000 &&
                afterStall.mvValid && stats.state == SyncState::Coast && stats.match.frame == 75 &&
                stats.clear == trained.clear && stats.slips == 0 && stats.learnedLeadMs == trained.learnedLeadMs);
        } else check("luma-sync: stall timing fixture initializes",false);
    }
    {
        RankRun run(ctx);
        if (run.ready) {
            aux::LumaThumb black{};
            black.valid = true;
            (void)run.select(black,aux::qpcUs(),true);
            const auto neighbor = run.publish(19,scene1);
            const auto taken = run.publish(20,scene0);
            const auto result = run.select(black,taken + lead);
            check("luma-sync: solid black cannot acquire a visual lock",neighbor && taken && !result.depthValid &&
                run.input.syncStats().state == SyncState::Search && run.input.syncStats().fpHits == 0);
        } else check("luma-sync: black fixture initializes",false);
    }
    {
        RankRun run(ctx);
        if (run.ready) {
            (void)run.select(pq,aux::qpcUs(),true);
            const auto earlier = run.publish(30,scene0);
            const auto later = run.publish(31,scene0);
            const auto tied = run.select(pq,later + lead);
            check("luma-sync: indistinguishable cold candidates require a unique peak",earlier && later &&
                !tied.depthValid && run.input.syncStats().state == SyncState::Search &&
                run.input.syncStats().fpLocked == 0);
        } else check("luma-sync: ambiguous fixture initializes",false);
    }
    {
        RankRun run(ctx);
        if (run.ready) {
            (void)run.select(pq,aux::qpcUs(),true);
            const auto prior = run.publish(39,scene1);
            const auto future = run.publish(40,scene0);
            // Anchor both sides of the cutoff to the receiver's own timestamp.
            const auto rejected = run.select(pq,future - 8001);
            check("luma-sync: reject a cold fingerprint 8.001 ms after capture",prior && future && !rejected.depthValid &&
                run.input.syncStats().state == SyncState::Search && run.input.syncStats().fpLocked == 0);
            const auto accepted = run.select(pq,future - 8000);
            const auto& stats = run.input.syncStats();
            check("luma-sync: accept a cold fingerprint exactly 8 ms after capture",prior && future && accepted.mvValid &&
                stats.state == SyncState::Locked && stats.match.frame == 40 && stats.leadMs == -8.0 && stats.fpLocked == 1);
        } else check("luma-sync: timing fixture initializes",false);
    }
    for (const int offset : {-2,-1,1,2}) {
        RankRun run(ctx);
        if (!run.ready) {
            check("luma-sync: phase fixture initializes",false);
            continue;
        }
        constexpr uint32_t start = 100;
        const auto sceneFor = [](uint32_t frame) { return unsigned(frame - start + 1); };
        const auto thumbFor = [&](uint32_t frame) { return captureThumb(sceneFor(frame),Curve::LowContrast); };
        (void)run.select(thumbFor(start),aux::qpcUs(),true);
        const auto neighbor = run.publish(start - 1,ps5Fingerprint(0));
        const auto first = run.publish(start,ps5Fingerprint(sceneFor(start)));
        bool passed = neighbor && first && run.select(thumbFor(start),first + lead).mvValid;

        // An unconfirmed capture advances the expected phase without
        // committing another packet. Build room for a backward correction.
        for (int gap = 0; gap < -offset; ++gap) {
            const auto absence = run.select(thumbFor(start + 8 + unsigned(gap)),aux::qpcUs() + lead);
            passed &= !absence.mvValid;
        }
        uint32_t published = start;
        uint32_t actual = 0;
        for (unsigned vote = 1; vote <= 3; ++vote) {
            const auto expected = start + vote + unsigned(std::max(0,-offset));
            actual = uint32_t(int64_t(expected) + offset);
            uint64_t latest = 0;
            while (published < std::max(actual,expected)) {
                ++published;
                latest = run.publish(published,ps5Fingerprint(sceneFor(published)));
                passed &= latest != 0;
            }
            const auto result = run.select(thumbFor(actual),latest + lead);
            passed &= result.mvValid == (vote == 3);
        }
        const auto stats = run.input.syncStats();
        std::printf("luma-sync: phase offset=%+d R0=%.5f frame=%u rank=%.5f slips=%llu fpHits=%llu\n",
            offset,stats.r0,stats.match.frame,stats.fpCorrelation,static_cast<unsigned long long>(stats.slips),
            static_cast<unsigned long long>(stats.fpHits));
        check("luma-sync: three visual wins correct a low-motion phase slip",passed &&
            stats.state == SyncState::Locked && stats.match.frame == actual && stats.slips == 1 && stats.fpHits == 2);
    }
    check("luma-sync: environment override applied",toggle.set(L"0"));
    {
        RankRun run(ctx);
        if (run.ready) {
            (void)run.select(pq,aux::qpcUs(),true);
            const auto neighbor = run.publish(49,scene1);
            const auto taken = run.publish(50,scene0);
            const auto disabled = run.select(pq,taken + lead);
            check("luma-sync: environment override restores static legacy SEARCH",neighbor && taken && !disabled.depthValid &&
                run.input.syncStats().state == SyncState::Search && run.input.syncStats().fpHits == 0);
        } else check("luma-sync: override fixture initializes",false);
    }
}
