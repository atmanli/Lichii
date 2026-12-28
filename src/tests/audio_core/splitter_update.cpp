// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/splitter/splitter_context.h"

// SplitterContext::Update parses a guest update blob. The header counts and every record
// offset must stay inside the blob; a truncated blob must fail instead of reading past it.

namespace {
// Layout of the guest parameter header (private inside SplitterContext).
struct InParameterHeader {
    u32 magic;
    s32 info_count;
    s32 destination_count;
    char unk0C[0x14];
};
static_assert(sizeof(InParameterHeader) == 0x20);

AudioCore::Renderer::SplitterContext MakeContext(AudioCore::WorkbufferAllocator& allocator) {
    AudioCore::Renderer::BehaviorInfo behavior{};
    behavior.SetUserLibRevision(2);
    AudioCore::AudioRendererParameterInternal params{};
    params.splitter_infos = 2;
    params.splitter_destinations = 2;
    AudioCore::Renderer::SplitterContext context{};
    REQUIRE(context.Initialize(behavior, params, allocator));
    return context;
}
} // namespace

TEST_CASE("Audio renderer splitter update rejects truncated blobs", "[audio_core]") {
    std::vector<u8> workbuffer(0x1000, 0);
    AudioCore::WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    auto context{MakeContext(allocator)};

    // Smaller than the parameter header.
    std::vector<u8> blob(sizeof(InParameterHeader) - 1, 0);
    REQUIRE_FALSE(context.Update(blob.data(), blob.size()));

    // Valid header, one destination announced, but no record: parsing stops, nothing is read.
    blob.resize(sizeof(InParameterHeader));
    auto* header = reinterpret_cast<InParameterHeader*>(blob.data());
    header->magic = AudioCore::GetSplitterInParamHeaderMagic();
    header->info_count = 0;
    header->destination_count = 1;
    REQUIRE(context.Update(blob.data(), blob.size()));

    header->destination_count = -1;
    REQUIRE_FALSE(context.Update(blob.data(), blob.size()));
}

TEST_CASE("Audio renderer splitter update stops at the last record", "[audio_core]") {
    using AudioCore::Renderer::SplitterInfo;
    std::vector<u8> workbuffer(0x1000, 0);
    AudioCore::WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    auto context{MakeContext(allocator)};

    // Three splitters announced (more than the context holds), one record present.
    std::vector<u8> blob(
        sizeof(InParameterHeader) + sizeof(SplitterInfo::InParameter) + 3 * sizeof(s32), 0);
    auto* header = reinterpret_cast<InParameterHeader*>(blob.data());
    header->magic = AudioCore::GetSplitterInParamHeaderMagic();
    header->info_count = 3;
    header->destination_count = 0;
    auto* record = reinterpret_cast<SplitterInfo::InParameter*>(blob.data() + sizeof(*header));
    record->magic = AudioCore::GetSplitterInfoMagic();
    record->id = 1;
    record->sample_rate = 48000;
    record->destination_count = 0;

    REQUIRE(context.Update(blob.data(), blob.size()));
}

TEST_CASE("Audio renderer splitter update skips a record with a bad destination", "[audio_core]") {
    using AudioCore::Renderer::SplitterInfo;
    std::vector<u8> workbuffer(0x1000, 0);
    AudioCore::WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    auto context{MakeContext(allocator)};

    // Two records: the first names destination 7 of 2, the second is valid.
    constexpr size_t record_size = sizeof(SplitterInfo::InParameter) + 4 * sizeof(s32);
    std::vector<u8> blob(sizeof(InParameterHeader) + 2 * record_size, 0);
    auto* header = reinterpret_cast<InParameterHeader*>(blob.data());
    header->magic = AudioCore::GetSplitterInParamHeaderMagic();
    header->info_count = 2;
    header->destination_count = 0;
    for (s32 i = 0; i < 2; ++i) {
        auto* record = reinterpret_cast<SplitterInfo::InParameter*>(
            blob.data() + sizeof(InParameterHeader) + i * record_size);
        record->magic = AudioCore::GetSplitterInfoMagic();
        record->id = i;
        record->sample_rate = 48000;
        record->destination_count = 1;
        *reinterpret_cast<u32*>(record + 1) = i == 0 ? 7 : 1;
    }

    REQUIRE(context.Update(blob.data(), blob.size()));
    CHECK(context.GetInfo(0).GetDestinationCount() == 0);
    CHECK(context.GetInfo(1).GetDestinationCount() == 1);
}
