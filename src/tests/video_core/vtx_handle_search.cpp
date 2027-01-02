// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct NVN's search for the constant buffer word of a bindless handle: it gives up when it comes
// back to a value it is resolving or nests too deep, and keeps what it didn't find (see
// texture_track_loop.cpp and texture_track_failure_cache.cpp for the other recompiler).

#include <algorithm>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "shader_recompiler/vtx/ir_opt/passes.h"
#include "tests/video_core/vtx_hand_written.h"

namespace {
using namespace VtxHandWritten;

constexpr Instruction ShiftLeft(u32 dest, u32 src, u32 bits) {
    return {{0x7819U | dest << 16 | src << 24, bits, 0x000006ff, Sched}};
}

struct Result {
    std::string failure; ///< Why the program was refused, if it was
    std::size_t textures{};
    bool built{}; ///< Whether the first handle is built when drawing, and not read from one word
    u32 offset{};
    int found{}; ///< How many handles are read from the word at 0x100
    u64 searches{};
};

Result Translate(const std::vector<Instruction>& code) {
    Result result;
    const u64 before = VtxShader::Optimization::TrackCalls();
    try {
        const Translated shader{code};
        const auto& textures = shader.program.info.texture_descriptors;
        result.textures = textures.size();
        if (!textures.empty()) {
            result.built = textures[0].handle_program != ~0U;
            result.offset = textures[0].cbuf_offset;
        }
        result.found = static_cast<int>(std::ranges::count_if(textures, [](const auto& texture) {
            return texture.handle_program == ~0U && texture.cbuf_offset == 0x100;
        }));
    } catch (const VtxShader::Exception& exception) {
        result.failure = exception.what();
    }
    result.searches = VtxShader::Optimization::TrackCalls() - before;
    return result;
}

struct Job {
    const std::vector<Instruction>& code;
    Result result;
};
#ifdef _WIN32
unsigned __stdcall RunJob(void* job) {
#else
void* RunJob(void* job) {
#endif
    static_cast<Job*>(job)->result = Translate(static_cast<Job*>(job)->code);
    return {};
}

/// Translate on a thread with a stack of 1 MiB.
Result TranslateWithSmallStack(const std::vector<Instruction>& code) {
    constexpr unsigned StackSize = 1024 * 1024;
    Job job{code, {}};
#ifdef _WIN32
    const uintptr_t thread = _beginthreadex(nullptr, StackSize, &RunJob, &job,
                                            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    REQUIRE(thread != 0);
    const HANDLE handle = reinterpret_cast<HANDLE>(thread);
    REQUIRE(WaitForSingleObject(handle, INFINITE) == WAIT_OBJECT_0);
    CloseHandle(handle);
#else
    pthread_attr_t attr;
    REQUIRE(pthread_attr_init(&attr) == 0);
    REQUIRE(pthread_attr_setstacksize(&attr, StackSize) == 0);
    pthread_t thread;
    REQUIRE(pthread_create(&thread, &attr, &RunJob, &job) == 0);
    pthread_attr_destroy(&attr);
    REQUIRE(pthread_join(thread, nullptr) == 0);
#endif
    return job.result;
}

/// So many times: value = (value & 0xffffff) + 1. Each mask nests a search.
void AddMasks(std::vector<Instruction>& code, u32 value, int count) {
    for (int i = 0; i < count; ++i) {
        code.insert(code.end(), {And(value, value, 0xffffff), Add(value, value, 1)});
    }
}

// h = c2[0x100], masked so many times; sample(h);
std::vector<Instruction> Masks(int count) {
    std::vector<Instruction> code{Ldc(20, RZ, 0x100)};
    AddMasks(code, 20, count);
    code.insert(code.end(), {Sample(16, 20), Keep(16), Exit});
    return code;
}
} // Anonymous namespace

TEST_CASE("Direct NVN's handle search ends where a loop changes the handle",
          "[vtx][shader][handle_search]") {
    // h = c2[x * 8 + 0x100]; for (i = 0; i < 3; ++i) { sample(h); h <<= 1; } and with h &= 0xfffff,
    // h |= x
    const Instruction change =
        GENERATE(ShiftLeft(20, 20, 1), And(20, 20, 0xfffff), Or(20, 20, 4), Or(20, 4, 20));
    const Result result =
        Translate({LocalX(4), Mov(12, 0), Mul(8, 4, 8), Ldc(20, 8, 0x100), Sample(16, 20), Keep(16),
                   Add(12, 12, 1), change, Compare(1, LessThan, 12, 3), Bra(9, 4, 1), Exit});
    CHECK(result.failure.empty());
    // What the loop starts from is still found, without searching the change again and again.
    CHECK(result.textures == 1);
    CHECK_FALSE(result.built);
    CHECK(result.offset == 0x100);
    CHECK(result.searches <= 4);
}

TEST_CASE("Direct NVN searches nested Ors that reach no word in linear time",
          "[vtx][shader][handle_search]") {
    constexpr int Links = 28;
    std::vector<Instruction> code{LocalX(20)};
    for (int i = 0; i < Links; ++i) {
        code.insert(code.end(), {Add(21, 20, 1), Or(20, 20, 21)});
    }
    code.insert(code.end(), {Sample(16, 20), Keep(16), Exit});
    const Result result = Translate(code);
    CHECK(result.failure.find("Failed to track bindless texture") != std::string::npos);
    // Each Or searched all those below it twice: 2^30 searches.
    CHECK(result.searches <= 4 * (Links + 2));
}

TEST_CASE("Direct NVN's handle search nests 64 levels deep and no deeper",
          "[vtx][shader][handle_search]") {
    // Each mask nests a search; the word is one level below the last.
    const Result within = Translate(Masks(63));
    CHECK(within.failure.empty());
    REQUIRE(within.textures == 1);
    CHECK_FALSE(within.built);
    CHECK(within.offset == 0x100);
    CHECK(within.searches == 64);
    // One more is given up: the handle is built when drawing.
    const Result past = Translate(Masks(64));
    CHECK(past.failure.empty());
    REQUIRE(past.textures == 1);
    CHECK(past.built);
}

TEST_CASE("Direct NVN keeps nothing from a handle search that gives up",
          "[vtx][shader][handle_search]") {
    // a = c2[0x100], masked 40 times; b = c2[0x200], masked 64 times; sample(a | b);
    std::vector<Instruction> code{Ldc(20, RZ, 0x100), Ldc(21, RZ, 0x200)};
    AddMasks(code, 20, 40);
    AddMasks(code, 21, 64);
    code.insert(code.end(), {Or(22, 20, 21), Sample(16, 22)});
    // a, masked 40 times more; sample(a);
    AddMasks(code, 20, 40);
    code.insert(code.end(), {Sample(17, 20), Keep(16), Keep(17), Exit});
    const Result result = Translate(code);
    CHECK(result.failure.empty());
    REQUIRE(result.textures == 2);
    // The first search finds a and gives up at b. Had it kept a, the second would find the word 80
    // masks down.
    CHECK(result.found == 0);
}

TEST_CASE("Direct NVN gives up a long chain within a small stack", "[vtx][shader][handle_search]") {
    // Neither the search nor the program built instead go all the way down it.
    const Result result = TranslateWithSmallStack(Masks(3000));
    CHECK(result.failure.empty());
    REQUIRE(result.textures == 1);
    CHECK_FALSE(result.built);
    CHECK(result.offset == 0x100);
    // Built up to 256 levels: a mask and an addition each, and the word.
    CHECK(TranslateWithSmallStack(Masks(127)).built);
    CHECK_FALSE(TranslateWithSmallStack(Masks(128)).built);
}
