// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <optional>
#include <string_view>

#include "common/common_types.h"

namespace Common {

struct MemoryInfo {
    u64 TotalPhysicalMemory{};
    u64 TotalSwapMemory{};
};

/**
 * Gets the memory info of the host system
 * @return Reference to a MemoryInfo struct with the physical and swap memory sizes in bytes
 */
[[nodiscard]] const MemoryInfo& GetMemInfo();

/// The host's RAM in bytes. installed: the amount fitted in the machine (Windows' firmware table,
/// macOS). Otherwise it is the memory the OS manages, short of what firmware and an integrated GPU
/// reserve.
struct HostRam {
    u64 bytes{};
    bool installed{};
};

[[nodiscard]] HostRam GetHostRam();

/// The sum of the MEMORY_DEVICE_<n>_SIZE entries in udev's data for the DMI device
/// (/run/udev/data/+dmi:id), or 0 without any.
[[nodiscard]] u64 InstalledRamFromUdev(std::string_view data);

/// The host's RAM from udev's data for the DMI device and the memory the OS manages. The udev total
/// counts as installed RAM only when it covers the managed memory; otherwise the result is the
/// managed memory.
[[nodiscard]] HostRam HostRamFromUdev(std::string_view data, u64 managed);

/// Whether the host has less than the 16 GiB of RAM Switch 2 titles need. Memory the OS manages
/// passes from 12 GiB, so a 16 GiB machine that reserves up to 4 GiB for its GPU still passes.
[[nodiscard]] bool IsBelowSwitch2RamMinimum(HostRam ram);

/// This process's memory in bytes. Zero where the host does not report a value.
struct ProcessMemoryUsage {
    u64 commit{};              ///< Private commit (Windows PrivateUsage, Linux VmData).
    u64 working_set{};         ///< Resident memory.
    u64 private_working_set{}; ///< Resident memory not shared with other mappings.
    u64 system_commit{};       ///< Commit charge of the whole system (Windows).
    u64 system_commit_limit{}; ///< Commit limit of the whole system (Windows).
};

[[nodiscard]] ProcessMemoryUsage GetProcessMemoryUsage();

/// Page faults this process has taken since it started, soft and hard, in every thread.
[[nodiscard]] u64 GetProcessPageFaults();

/// Commit this process can still take, in bytes: the system's remaining commit, or less under
/// a job object's commit limit. No value if the query fails or the host is not Windows.
[[nodiscard]] std::optional<u64> GetProcessCommitRoom();

/// Physical memory the host can hand out now without paging anything out, or no value when unknown.
[[nodiscard]] std::optional<u64> GetAvailablePhysicalMemory();

/// Whether the host is short of RAM: less than a quarter of it, and less than 4 GiB, free.
[[nodiscard]] constexpr bool IsLowOnMemory(std::optional<u64> available, u64 total) {
    return available.has_value() && *available < (std::min<u64>)(total / 4, u64{4} << 30);
}

/// IsLowOnMemory for this host, read again at most once a second.
[[nodiscard]] bool IsHostLowOnMemory();

/// Whether a GLIBC_TUNABLES value sets any of glibc's malloc tunables.
[[nodiscard]] bool SetsMallocTunables(std::string_view glibc_tunables);

/// With glibc and up to 18 GiB of RAM, holds malloc to 4 arenas. glibc otherwise gives a thread
/// that finds its arena busy a new one, up to 8 per core, and memory freed in an arena only serves
/// the threads using it. Leaves malloc alone when MALLOC_ARENA_MAX or GLIBC_TUNABLES tunes it.
/// Call before starting threads.
void LimitHeapArenas();

/// This process's private memory, resident and swapped out, before and after a trim, in bytes. No
/// value where it could not be read.
struct HeapTrimResult {
    std::optional<u64> before;
    std::optional<u64> after;
};

/// Bytes a trim handed back, or no value unless both readings succeeded.
[[nodiscard]] constexpr std::optional<u64> TrimmedBytes(const HeapTrimResult& result) {
    if (!result.before || !result.after) {
        return std::nullopt;
    }
    return *result.before > *result.after ? *result.before - *result.after : 0;
}

/// Hands the free memory malloc holds back to the host (glibc's malloc_trim). By itself glibc only
/// returns free memory at the top of an arena. It holds each arena's lock while it works, so call
/// it from a thread that can wait. No readings on other hosts.
HeapTrimResult TrimHeap();

/// TrimHeap when the host is low on memory, else nothing. A trim stalls every thread allocating
/// from the arena it holds, so a host with RAM to spare skips the pass.
std::optional<HeapTrimResult> TrimHeapIfLowOnMemory(bool low_on_memory);

} // namespace Common
