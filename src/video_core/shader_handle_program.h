// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/logging.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/memory_manager.h"

namespace VideoCommon {

/// Bound constant buffer range passed to handle program evaluators.
struct CbufBinding {
    GPUVAddr address{};
    u32 size{};
    /// Words held by the host instead of guest memory (NVN2's root tables, Maxwell3D::root_tables,
    /// for bank 17 when no buffer is bound there); size is then their size in bytes.
    const u32* host{};
};

/// The pages handle programs read storage words from. Handles are computed on the CPU from guest
/// memory, but a game can have the GPU write its handle tables (Monster Hunter Stories 3 copies its
/// material tables with a compute kernel): guest memory then reads zero, every draw samples the
/// default texture, and the characters show no color. The rasterizer downloads the pages the host
/// GPU wrote once a frame (DownloadHandlePages), so the next frame's handles see the tables.
/// Words read through a 64-bit pointer (HandleOp::Global) count too: the same game reads its
/// material texture indices through pointers into a GPU-written heap.
class HandleReadPages {
public:
    static void Note(GPUVAddr address) {
        thread_local GPUVAddr last_page = ~GPUVAddr{};
        const GPUVAddr page = address >> PageBits;
        if (page == last_page || address == 0) {
            return;
        }
        last_page = page;
        std::scoped_lock lock{mutex};
        if (pages.size() < MaxPages &&
            std::find(pages.begin(), pages.end(), page) == pages.end()) {
            pages.push_back(page);
            pending.store(true, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] static bool Pending() noexcept {
        return pending.load(std::memory_order_relaxed);
    }

    /// The page addresses noted since the last call, sorted.
    static std::vector<GPUVAddr> Take() {
        std::vector<GPUVAddr> taken;
        {
            std::scoped_lock lock{mutex};
            taken.swap(pages);
            pending.store(false, std::memory_order_relaxed);
        }
        std::sort(taken.begin(), taken.end());
        for (GPUVAddr& page : taken) {
            page <<= PageBits;
        }
        return taken;
    }

    static constexpr u32 PageBits = 12;

private:
    static constexpr size_t MaxPages = 512;
    static inline std::mutex mutex;
    static inline std::vector<GPUVAddr> pages;
    static inline std::atomic<bool> pending{};
};

template <typename CbufAddress>
GPUVAddr ResolveCbufWordAddress(CbufAddress&& cbuf_address, u32 index, u32 offset,
                                u32 word_size = sizeof(u32)) {
    const auto binding{cbuf_address(index)};
    if constexpr (std::is_same_v<std::decay_t<decltype(binding)>, CbufBinding>) {
        if (binding.address == 0 || offset > binding.size || binding.size - offset < word_size) {
            return 0;
        }
        return binding.address + offset;
    } else {
        return binding != 0 ? binding + offset : GPUVAddr{};
    }
}

/// The constant buffer word at `offset` of bank `index`: from the host words of a CbufBinding
/// that has them, else read_u32 at its address; 0 when nothing is bound there.
template <typename CbufAddress, typename ReadU32>
u32 ReadCbufWord(CbufAddress&& cbuf_address, u32 index, u32 offset, ReadU32&& read_u32) {
    if constexpr (std::is_same_v<std::decay_t<decltype(cbuf_address(index))>, CbufBinding>) {
        const CbufBinding binding{cbuf_address(index)};
        if (binding.host != nullptr) {
            return offset % 4 == 0 && offset < binding.size && binding.size - offset >= 4
                       ? binding.host[offset / 4]
                       : 0U;
        }
    }
    const GPUVAddr addr{ResolveCbufWordAddress(cbuf_address, index, offset)};
    return addr != 0 ? read_u32(addr) : 0U;
}

/// The 64-bit address a storage buffer descriptor at `offset` of bank `index` holds, as
/// ReadCbufWord reads words; 0 when nothing is bound there.
template <typename CbufAddress, typename ReadU32>
GPUVAddr ReadCbufAddress(CbufAddress&& cbuf_address, u32 index, u32 offset, ReadU32&& read_u32) {
    if constexpr (std::is_same_v<std::decay_t<decltype(cbuf_address(index))>, CbufBinding>) {
        if (cbuf_address(index).host != nullptr) {
            return GPUVAddr{ReadCbufWord(cbuf_address, index, offset, read_u32)} |
                   (GPUVAddr{ReadCbufWord(cbuf_address, index, offset + 4, read_u32)} << 32);
        }
    }
    const GPUVAddr addr{ResolveCbufWordAddress(cbuf_address, index, offset, sizeof(u64))};
    return addr != 0 ? (GPUVAddr{read_u32(addr)} | (GPUVAddr{read_u32(addr + 4)} << 32)) : 0;
}

/// The address of storage buffer `binding` of a shader as its descriptor in a constant buffer gives
/// it; 0 when it has none. storage_alignment is the host storage buffer offset alignment: storage
/// offsets in a handle program are relative to the buffer address aligned down to it
/// (StorageOffset), which is also where the buffer cache binds the buffer.
template <typename Memory, typename CbufAddress>
GPUVAddr StorageBufferBase(const Shader::Info& info, u32 binding, Memory& gpu_memory,
                           CbufAddress& cbuf_address, u64 storage_alignment) {
    if (binding >= info.storage_buffers_descriptors.size()) {
        return 0;
    }
    const auto& descriptor{info.storage_buffers_descriptors[binding]};
    GPUVAddr base{ReadCbufAddress(cbuf_address, descriptor.cbuf_index, descriptor.cbuf_offset,
                                  [&](GPUVAddr addr) { return gpu_memory.template Read<u32>(addr); })};
    if (base != 0 && descriptor.indirect_offset != ~0U) {
        // The table entry is read at its exact address. Only the buffer address it holds is
        // aligned down, as the shader does.
        base = gpu_memory.template Read<u64>(base + descriptor.indirect_offset);
    }
    return base & ~(GPUVAddr{(std::max)(storage_alignment, u64{1})} - 1);
}

/// The texture handle a shader reads from a storage buffer, computed from the current constant
/// buffer and storage buffer words (Shader::Info::handle_programs). cbuf_address(index) is the
/// bound constant buffer's address, 0 when none is bound. storage_alignment is as for
/// StorageBufferBase. element is the descriptor array element, for a program computing one handle
/// per element.
template <typename Memory, typename CbufAddress>
u32 EvaluateTextureHandle(const Shader::Info& info, u32 program, Memory& gpu_memory,
                          CbufAddress&& cbuf_address, u64 storage_alignment, u32 element = 0) {
    return Shader::EvaluateHandleProgram(
               info.handle_programs[program],
               [&](u32 index, u32 offset) -> u32 {
                   return ReadCbufWord(cbuf_address, index, offset, [&](GPUVAddr addr) {
                       return gpu_memory.template Read<u32>(addr);
                   });
               },
               [&](u32 binding, u32 offset) -> u32 {
                   const GPUVAddr base{StorageBufferBase(info, binding, gpu_memory, cbuf_address,
                                                         storage_alignment)};
                   HandleReadPages::Note(base != 0 ? base + offset : 0);
                   return base != 0 ? gpu_memory.template Read<u32>(base + offset) : 0U;
               },
               element,
               [&](u64 address) -> u32 {
                   HandleReadPages::Note(address);
                   return address != 0 ? gpu_memory.template Read<u32>(address) : 0U;
               })
        .value_or(0U);
}

/// The handles of elements 0 to count - 1 of a descriptor array of handle program results, as
/// EvaluateTextureHandle computes each, passed to output(element, handle). The constant buffer
/// words and storage buffer addresses the program reads are read once for all the elements.
template <typename Memory, typename CbufAddress, typename Output>
void EvaluateTextureHandles(const Shader::Info& info, u32 program, Memory& gpu_memory,
                            CbufAddress&& cbuf_address, u64 storage_alignment, u32 count,
                            Output&& output) {
    struct CbufWord {
        u32 index;
        u32 offset;
        u32 value;
    };
    std::array<CbufWord, 16> words;
    size_t num_words{};
    std::array<GPUVAddr, Shader::Info::MAX_SSBOS> bases;
    // One bit per binding read so far: native programs bind up to MAX_SSBOS storage buffers
    // (Ocarina of Time binds 37), so the mask needs all 64 bits.
    static_assert(Shader::Info::MAX_SSBOS <= 64);
    u64 known_bases{};
    const auto read_cbuf = [&](u32 index, u32 offset) -> u32 {
        for (size_t word = 0; word < num_words; ++word) {
            if (words[word].index == index && words[word].offset == offset) {
                return words[word].value;
            }
        }
        const u32 value{ReadCbufWord(cbuf_address, index, offset, [&](GPUVAddr addr) {
            return gpu_memory.template Read<u32>(addr);
        })};
        if (num_words < words.size()) {
            words[num_words++] = {index, offset, value};
        }
        return value;
    };
    const auto read_storage = [&](u32 binding, u32 offset) -> u32 {
        if (binding >= bases.size()) {
            return 0U;
        }
        if ((known_bases & (u64{1} << binding)) == 0) {
            bases[binding] =
                StorageBufferBase(info, binding, gpu_memory, cbuf_address, storage_alignment);
            known_bases |= u64{1} << binding;
        }
        HandleReadPages::Note(bases[binding] != 0 ? bases[binding] + offset : 0);
        return bases[binding] != 0 ? gpu_memory.template Read<u32>(bases[binding] + offset) : 0U;
    };
    for (u32 element = 0; element < count; ++element) {
        output(element,
               Shader::EvaluateHandleProgram(info.handle_programs[program], read_cbuf,
                                             read_storage, element,
                                             [&](u64 address) -> u32 {
                                                 HandleReadPages::Note(address);
                                                 return address != 0
                                                            ? gpu_memory.template Read<u32>(address)
                                                            : 0U;
                                             })
                   .value_or(0U));
    }
}

/// Faster variants of EvaluateTextureHandle(s) that read memory through caller-provided page-cached
/// ReadU32 and pre-resolved StorageBase(binding) callbacks.
template <typename CbufAddress, typename ReadU32, typename StorageBase>
u32 EvaluateTextureHandleCached(const Shader::Info& info, u32 program, CbufAddress&& cbuf_address,
                                ReadU32&& read_u32, StorageBase&& storage_base, u32 element = 0) {
    return Shader::EvaluateHandleProgram(
               info.handle_programs[program],
               [&](u32 index, u32 offset) -> u32 {
                   return ReadCbufWord(cbuf_address, index, offset, read_u32);
               },
               [&](u32 binding, u32 offset) -> u32 {
                   const GPUVAddr base{storage_base(binding)};
                   HandleReadPages::Note(base != 0 ? base + offset : 0);
                   return base != 0 ? read_u32(base + offset) : 0U;
               },
               element,
               [&](u64 address) -> u32 {
                   HandleReadPages::Note(address);
                   return address != 0 ? read_u32(address) : 0U;
               })
        .value_or(0U);
}

template <typename CbufAddress, typename ReadU32, typename StorageBase, typename Output>
void EvaluateTextureHandlesCached(const Shader::Info& info, u32 program, CbufAddress&& cbuf_address,
                                  ReadU32&& read_u32, StorageBase&& storage_base, u32 count,
                                  Output&& output) {
    struct CbufWord {
        u32 index;
        u32 offset;
        u32 value;
    };
    std::array<CbufWord, 16> words;
    size_t num_words{};
    std::array<GPUVAddr, Shader::Info::MAX_SSBOS> bases;
    static_assert(Shader::Info::MAX_SSBOS <= 64);
    u64 known_bases{};
    const auto read_cbuf = [&](u32 index, u32 offset) -> u32 {
        for (size_t word = 0; word < num_words; ++word) {
            if (words[word].index == index && words[word].offset == offset) {
                return words[word].value;
            }
        }
        const u32 value{ReadCbufWord(cbuf_address, index, offset, read_u32)};
        if (num_words < words.size()) {
            words[num_words++] = {index, offset, value};
        }
        return value;
    };
    const auto read_storage = [&](u32 binding, u32 offset) -> u32 {
        if (binding >= bases.size()) {
            return 0U;
        }
        if ((known_bases & (u64{1} << binding)) == 0) {
            bases[binding] = storage_base(binding);
            known_bases |= u64{1} << binding;
        }
        HandleReadPages::Note(bases[binding] != 0 ? bases[binding] + offset : 0);
        return bases[binding] != 0 ? read_u32(bases[binding] + offset) : 0U;
    };
    for (u32 element = 0; element < count; ++element) {
        output(element,
               Shader::EvaluateHandleProgram(
                   info.handle_programs[program], read_cbuf, read_storage, element,
                   [&](u64 address) -> u32 {
                       HandleReadPages::Note(address);
                       return address != 0 ? read_u32(address) : 0U;
                   })
                   .value_or(0U));
    }
}

/// Logs what the elements of a descriptor array of handle program results (a table of per-light
/// shadow maps, say) hold, whenever that changes, for the first lines: how many distinct textures
/// and which, by TIC index with the first element holding each. Off unless
/// EDEN_NX2_HANDLE_TABLE_NOTES is set, so draws and dispatches don't gather the tables for it.
class HandleTableNotes {
public:
    [[nodiscard]] static bool Wanted() noexcept {
        static const bool enabled = std::getenv("EDEN_NX2_HANDLE_TABLE_NOTES") != nullptr;
        return enabled && lines.load(std::memory_order_relaxed) < MAX_LINES;
    }

    static void Note(u64 shader, u32 texture, std::span<const u32> tics) {
        std::vector<std::pair<u32, u32>> distinct;
        for (u32 element = 0; element < tics.size(); ++element) {
            if (std::ranges::none_of(distinct, [&](const auto& entry) {
                    return entry.first == tics[element];
                })) {
                distinct.emplace_back(tics[element], element);
            }
        }
        std::vector<u32> signature(distinct.size());
        std::ranges::transform(distinct, signature.begin(), &std::pair<u32, u32>::first);
        {
            std::scoped_lock lock{mutex};
            auto& last{seen[shader ^ (u64{texture} << 56)]};
            if (last == signature) {
                return;
            }
            last = std::move(signature);
        }
        if (lines.fetch_add(1, std::memory_order_relaxed) >= MAX_LINES) {
            return;
        }
        std::string list;
        for (size_t i = 0; i < distinct.size() && i < 16; ++i) {
            list += fmt::format(" tic{}@{}", distinct[i].first, distinct[i].second);
        }
        LOG_INFO(Render_Vulkan, "Handle table: shader {:016x} texture {}: {} elements, {} distinct:{}{}",
                 shader, texture, tics.size(), distinct.size(), list,
                 distinct.size() > 16 ? " ..." : "");
    }

private:
    static constexpr int MAX_LINES = 64;
    inline static std::atomic<int> lines{};
    inline static std::mutex mutex;
    inline static std::unordered_map<u64, std::vector<u32>> seen;
};

/// Whether texture descriptor `desc`'s handle word (element `index`) is where a storage buffer of
/// the same program keeps its address. The translation falls back to such a word when the shader
/// loads the handle per invocation, which no draw-time evaluation can give (a light's texture
/// read in a clustered light loop, Ocarina of Time's waterfall). Its low bits then name an
/// unrelated texture, a different one whenever the game moves the buffer: every frame for a
/// double-buffered one, so the surface flickers. Bind no texture for it instead.
template <typename Descriptor>
[[nodiscard]] bool HandleIsStoragePointer(const Shader::Info& info, const Descriptor& desc,
                                          u32 index) {
    if (desc.handle_program != ~0U) {
        return false;
    }
    if constexpr (requires { desc.handle_is_pointer_word; }) {
        // The translation saw the word dereferenced, also when no storage buffer binds it (a
        // capture that saw the pointer null)
        if (desc.handle_is_pointer_word) {
            return true;
        }
    }
    if (desc.has_secondary) {
        return false;
    }
    const u32 offset = desc.cbuf_offset + (index << desc.size_shift);
    return std::ranges::any_of(info.storage_buffers_descriptors, [&](const auto& storage) {
        return storage.cbuf_index == desc.cbuf_index && offset >= storage.cbuf_offset &&
               offset - storage.cbuf_offset < sizeof(u64);
    });
}

/// A texture handle no table holds: the texture cache binds its null view and sampler.
inline constexpr std::pair<u32, u32> NULL_TEXTURE_HANDLE{~0U, ~0U};

} // namespace VideoCommon
