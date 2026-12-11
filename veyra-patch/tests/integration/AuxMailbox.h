#pragma once

#include "veyra/pipeline/AuxGuidance.h"
#include <windows.h>
#include <cstring>
#include <string>
#include <vector>

namespace veyra::testing {

struct AuxCell {
    int16_t mx = 0, my = 0;
    uint16_t z = 16384;
};
static_assert(sizeof(AuxCell) == 6);

struct AuxMailbox {
    std::wstring channel;
    HANDLE mutex = nullptr, mapping = nullptr;
    uint8_t* view = nullptr;

    explicit AuxMailbox(const wchar_t* name) {
        channel = L"Local\\VeyraAuxV1.Test.Phase2." + std::to_wstring(GetCurrentProcessId()) + L"." + name;
        constexpr DWORD bytes = static_cast<DWORD>(pipeline::aux::slots * pipeline::aux::slotBytes);
        mutex = CreateMutexW(nullptr, FALSE, (channel + L".Lock").c_str());
        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, bytes,
                                     (channel + L".Frames").c_str());
        if (mapping) view = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, bytes));
    }

    AuxMailbox(const AuxMailbox&) = delete;
    AuxMailbox& operator=(const AuxMailbox&) = delete;

    ~AuxMailbox() {
        if (view) UnmapViewOfFile(view);
        if (mapping) CloseHandle(mapping);
        if (mutex) CloseHandle(mutex);
    }

    void publish(uint16_t w, uint16_t h, uint16_t rw, uint16_t rh, uint16_t gw, uint16_t gh,
                 uint32_t stream, uint32_t frame, uint32_t flags, const std::vector<AuxCell>& cells,
                 uint64_t received = pipeline::aux::qpcUs()) {
        const uint32_t bytes = uint32_t(cells.size()*sizeof(AuxCell));
        const pipeline::aux::Entry e{{'V','G','M','2'}, stream, frame, frame-1, 25000ull*frame,
                                     rw, rh, w, h, gw, gh, .05f, 1.1f, received, flags, bytes, 0};
        auto* slot = view + (frame % pipeline::aux::slots)*pipeline::aux::slotBytes;
        std::memcpy(slot, &e, sizeof(e));
        std::memcpy(slot + sizeof(e), cells.data(), bytes);
    }
};

} // namespace veyra::testing
