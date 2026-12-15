// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "audio_core/renderer/splitter/splitter_destinations_data.h"
#include "audio_core/renderer/splitter/splitter_info.h"
#include "common/common_types.h"

namespace {

using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::SplitterContext;
using AudioCore::Renderer::SplitterDestinationData;
using AudioCore::Renderer::SplitterInfo;

constexpr u64 UpdateHeaderSize{0x40};
constexpr u64 SplitterHeaderSize{0x20};
constexpr u64 InfoRecordSize{sizeof(SplitterInfo::InParameter)};
constexpr u64 DataRecordSize{sizeof(SplitterDestinationData::InParameter)};

struct SplitterFixture {
    SplitterFixture() {
        // Revision 7: splitter bug fixed (no compat clamp), pre-biquad base record format.
        behaviour.SetUserLibRevision(7);
        AudioCore::AudioRendererParameterInternal params{};
        params.splitter_infos = 1;
        params.splitter_destinations = 1;
        splitter_context.Initialize(behaviour, params, allocator);
    }

    // Run the splitter section of an update over the given section bytes.
    Result RunSplitterUpdate(const std::vector<u8>& section) {
        std::vector<u8> input(UpdateHeaderSize + section.size(), 0);
        std::vector<u8> output(UpdateHeaderSize, 0);
        std::memcpy(input.data() + UpdateHeaderSize, section.data(), section.size());

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x24, static_cast<u32>(section.size()));
        write_u32(0x3C, UpdateHeaderSize);

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateSplitterInfo(splitter_context);
    }

    static void WriteSplitterHeader(std::vector<u8>& section, const s32 info_count,
                                    const s32 destination_count) {
        section.resize(SplitterHeaderSize, 0);
        const u32 magic{AudioCore::GetSplitterInParamHeaderMagic()};
        std::memcpy(section.data() + 0x00, &magic, sizeof(u32));
        std::memcpy(section.data() + 0x04, &info_count, sizeof(s32));
        std::memcpy(section.data() + 0x08, &destination_count, sizeof(s32));
    }

    static void WriteInfoRecord(u8* at, const s32 id, const u32 destination_count,
                                const std::vector<u32>& destination_ids) {
        auto* record{reinterpret_cast<SplitterInfo::InParameter*>(at)};
        record->magic = AudioCore::GetSplitterInfoMagic();
        record->id = id;
        record->sample_rate = 48000;
        record->destination_count = destination_count;
        if (!destination_ids.empty()) {
            std::memcpy(at + InfoRecordSize, destination_ids.data(),
                        destination_ids.size() * sizeof(u32));
        }
    }

    static void WriteDataRecord(u8* at, const s32 id, const u32 mix_id, const bool in_use) {
        auto* record{reinterpret_cast<SplitterDestinationData::InParameter*>(at)};
        record->magic = AudioCore::GetSplitterSendDataMagic();
        record->id = id;
        record->mix_volumes.fill(0);
        record->mix_id = mix_id;
        record->in_use = in_use;
        record->reset_prev_volume = false;
    }

    BehaviorInfo behaviour{};
    std::array<u8, 0x1000> workbuffer{};
    AudioCore::WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    SplitterContext splitter_context{};
};

} // namespace

TEST_CASE("Splitter updates reject an out-of-range info id", "[audio][renderer][splitter]") {
    SplitterFixture fixture;
    std::vector<u8> section;
    SplitterFixture::WriteSplitterHeader(section, 1, 0);
    const u64 record_size{InfoRecordSize + 3 * sizeof(s32)};
    section.resize(SplitterHeaderSize + record_size, 0);
    // One past the end of the context's splitter array.
    SplitterFixture::WriteInfoRecord(section.data() + SplitterHeaderSize, 1, 0, {});

    REQUIRE(fixture.RunSplitterUpdate(section) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Splitter updates reject an out-of-range destination id",
          "[audio][renderer][splitter]") {
    SplitterFixture fixture;
    std::vector<u8> section;
    SplitterFixture::WriteSplitterHeader(section, 0, 1);
    section.resize(SplitterHeaderSize + DataRecordSize, 0);
    // One past the end of the context's destination array.
    SplitterFixture::WriteDataRecord(section.data() + SplitterHeaderSize, 1, 0, true);

    REQUIRE(fixture.RunSplitterUpdate(section) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Splitter updates reject a section smaller than its records",
          "[audio][renderer][splitter]") {
    SplitterFixture fixture;
    std::vector<u8> section;
    SplitterFixture::WriteSplitterHeader(section, 2, 0);
    const u64 record_size{InfoRecordSize + 3 * sizeof(s32)};
    // Only one info record is present, but the header claims two.
    section.resize(SplitterHeaderSize + record_size, 0);
    SplitterFixture::WriteInfoRecord(section.data() + SplitterHeaderSize, 0, 0, {});

    REQUIRE(fixture.RunSplitterUpdate(section) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Splitter updates reject an over-long destination id list",
          "[audio][renderer][splitter]") {
    SplitterFixture fixture;
    std::vector<u8> section;
    SplitterFixture::WriteSplitterHeader(section, 1, 0);
    const u64 record_size{InfoRecordSize + 3 * sizeof(s32)};
    section.resize(SplitterHeaderSize + record_size, 0);
    // The id list runs far past the end of the section.
    SplitterFixture::WriteInfoRecord(section.data() + SplitterHeaderSize, 0, 0x10000000, {});

    REQUIRE(fixture.RunSplitterUpdate(section) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Splitter updates reject out-of-range destination list entries",
          "[audio][renderer][splitter]") {
    SplitterFixture fixture;
    std::vector<u8> section;
    SplitterFixture::WriteSplitterHeader(section, 1, 0);
    const u64 record_size{InfoRecordSize + 2 * sizeof(u32) + 3 * sizeof(s32)};
    section.resize(SplitterHeaderSize + record_size, 0);
    // The second list entry indexes past the destination array.
    SplitterFixture::WriteInfoRecord(section.data() + SplitterHeaderSize, 0, 2,
                                     {0xFFFFFFFF, 0});

    REQUIRE(fixture.RunSplitterUpdate(section) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Splitter updates apply in-range records", "[audio][renderer][splitter]") {
    SplitterFixture fixture;
    std::vector<u8> section;
    SplitterFixture::WriteSplitterHeader(section, 1, 1);
    const u64 info_size{InfoRecordSize + sizeof(u32) + 3 * sizeof(s32)};
    section.resize(SplitterHeaderSize + info_size + DataRecordSize, 0);
    SplitterFixture::WriteInfoRecord(section.data() + SplitterHeaderSize, 0, 1, {0});
    SplitterFixture::WriteDataRecord(section.data() + SplitterHeaderSize + info_size, 0, 0,
                                     true);

    REQUIRE(fixture.RunSplitterUpdate(section).IsSuccess());
    REQUIRE(fixture.splitter_context.GetInfo(0).GetDestinationCount() == 1);
    REQUIRE(fixture.splitter_context.GetData(0).GetMixId() == 0);
}
