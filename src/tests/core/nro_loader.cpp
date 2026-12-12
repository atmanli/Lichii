// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/loader/nro.h"
#include "tests/core/system_test_context.h"

namespace {

void Put32(std::vector<u8>& out, std::size_t offset, u32 value) {
    std::memcpy(out.data() + offset, &value, sizeof(value));
}

// An NRO with `file_size` in its header and `real_size` bytes delivered. `mod_offset` is the
// header's module header offset; when `mod0` is set a MOD0 header with the given .bss extent sits
// there.
FileSys::VirtualFile MakeNro(u32 file_size, std::size_t real_size, u32 mod_offset = 0,
                             bool mod0 = false, u32 bss_start = 0, u32 bss_end = 0) {
    std::vector<u8> bytes(real_size, 0x5A);
    std::fill(bytes.begin(), bytes.begin() + (std::min)(real_size, std::size_t{0x80}), 0);
    Put32(bytes, 0x04, mod_offset);
    Put32(bytes, 0x10, Common::MakeMagic('N', 'R', 'O', '0'));
    Put32(bytes, 0x18, file_size);
    if (mod0) {
        Put32(bytes, mod_offset + 0x0, Common::MakeMagic('M', 'O', 'D', '0'));
        Put32(bytes, mod_offset + 0x8, bss_start);
        Put32(bytes, mod_offset + 0xC, bss_end);
    }
    return std::make_shared<FileSys::VectorVfsFile>(std::move(bytes), "test.nro");
}

Loader::ResultStatus Load(const FileSys::VirtualFile& nro) {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Loader::AppLoader_NRO loader{nro};
    return loader.Load(process, system).first;
}

} // Anonymous namespace

TEST_CASE("NRO with a header file size past the bytes read is rejected", "[core][loader]") {
    // The image used to be sized from the header alone and copied out of the file bytes.
    CHECK(Load(MakeNro(0x100000, 0x100)) == Loader::ResultStatus::ErrorLoadingNRO);
}

TEST_CASE("NRO with a page-alignment-wrapping file size is rejected", "[core][loader]") {
    // The aligned size used to wrap to zero and the MOD header read landed in an empty image.
    CHECK(Load(MakeNro(0xFFFFFFF1, 0x80)) == Loader::ResultStatus::ErrorLoadingNRO);
}

TEST_CASE("NRO with a MOD header offset outside the image is rejected", "[core][loader]") {
    // The MOD header used to be copied from wherever the offset pointed.
    CHECK(Load(MakeNro(0x1000, 0x1000, 0x7FFF0000)) == Loader::ResultStatus::ErrorLoadingNRO);
}

TEST_CASE("NRO with a MOD0 .bss that ends before it starts is rejected", "[core][loader]") {
    // The wrapped .bss size used to grow the image by gigabytes.
    CHECK(Load(MakeNro(0x1000, 0x1000, 0x100, true, 0x3000, 0x2000)) ==
          Loader::ResultStatus::ErrorLoadingNRO);
}
