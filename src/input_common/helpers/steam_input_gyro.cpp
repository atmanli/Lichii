// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <numbers>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#ifdef __linux__
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/hidraw.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#include <cwctype>
#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <setupapi.h>
#endif

#ifdef __APPLE__
#include <SDL3/SDL_hidapi.h>
#endif

#include "common/logging.h"
#include "common/thread.h"
#include "input_common/helpers/steam_input_gyro.h"

namespace InputCommon::SteamInputGyro {

namespace {

constexpr f32 TwoPi = std::numbers::pi_v<f32> * 2.0f;
constexpr f32 DegToRad = std::numbers::pi_v<f32> / 180.0f;

constexpr f32 DefaultSonyGyroScale = (2000.0f / 32768.0f) * DegToRad;
constexpr f32 DefaultSonyAccelScale = GravityConstant / 8192.0f;

constexpr f32 ValveAccelScale = (2.0f * GravityConstant) / 32768.0f;
constexpr f32 ValveGyroScale = (2000.0f / 32768.0f) * DegToRad;

constexpr f32 SwitchAccelScale = (4.0f * GravityConstant) / 16384.0f;
constexpr f32 SwitchGyroScale = (936.0f / 15335.0f) * DegToRad;

constexpr u64 MaxHardwareTimestampDeltaNs = 1'000'000'000ULL;
constexpr u64 SwitchSampleIntervalNs = 5'000'000ULL;
constexpr u64 SwitchMaxReportGapNs = 50'000'000ULL;
constexpr u64 MinSwitchSampleStepNs = 1'000ULL;
constexpr std::size_t ValveZeroImuWakeThreshold = 10;
constexpr auto ValveImuWakeInterval = std::chrono::seconds{2};
constexpr std::size_t SwitchZeroImuWakeThreshold = 10;
constexpr auto SwitchImuWakeInterval = std::chrono::seconds{2};
constexpr auto ReaderRetryInterval = std::chrono::seconds{1};
constexpr int PollTimeoutMs = 100;

bool IsSwitchWakeableProtocol(ControllerProtocol protocol) {
    return protocol == ControllerProtocol::SwitchPro ||
           protocol == ControllerProtocol::SwitchJoyConLeft ||
           protocol == ControllerProtocol::SwitchJoyConRight;
}

u16 ReadU16LE(std::span<const u8> data, std::size_t offset) {
    return static_cast<u16>(static_cast<u16>(data[offset]) |
                            (static_cast<u16>(data[offset + 1]) << 8));
}

s16 ReadS16LE(std::span<const u8> data, std::size_t offset) {
    return static_cast<s16>(ReadU16LE(data, offset));
}

u32 ReadU32LE(std::span<const u8> data, std::size_t offset) {
    return static_cast<u32>(data[offset]) | (static_cast<u32>(data[offset + 1]) << 8) |
           (static_cast<u32>(data[offset + 2]) << 16) | (static_cast<u32>(data[offset + 3]) << 24);
}

bool IsTritonReportId(u8 report_id) {
    return report_id == 0x42 || report_id == 0x45 || report_id == 0x47;
}

SonyImuCalibration ApplySonyCalibration(s16 gyro_bias_x, s16 gyro_bias_y, s16 gyro_bias_z,
                                        s16 gyro_plus_x, s16 gyro_minus_x, s16 gyro_plus_y,
                                        s16 gyro_minus_y, s16 gyro_plus_z, s16 gyro_minus_z,
                                        s16 speed_plus, s16 speed_minus, s16 acc_plus_x,
                                        s16 acc_minus_x, s16 acc_plus_y, s16 acc_minus_y,
                                        s16 acc_plus_z, s16 acc_minus_z) {
    SonyImuCalibration cal = DefaultSonyImuCalibration();

    const s32 speed_2x = static_cast<s32>(speed_plus) + static_cast<s32>(speed_minus);
    const std::array<s16, 3> gyro_bias{gyro_bias_x, gyro_bias_y, gyro_bias_z};
    const std::array<s16, 3> gyro_plus{gyro_plus_x, gyro_plus_y, gyro_plus_z};
    const std::array<s16, 3> gyro_minus{gyro_minus_x, gyro_minus_y, gyro_minus_z};

    if (speed_2x > 0) {
        for (std::size_t i = 0; i < 3; ++i) {
            const s32 denom = std::abs(static_cast<s32>(gyro_plus[i]) - gyro_bias[i]) +
                              std::abs(static_cast<s32>(gyro_minus[i]) - gyro_bias[i]);
            if (denom > 0) {
                const f32 scale =
                    (static_cast<f32>(speed_2x) / static_cast<f32>(denom)) * DegToRad;
                if (std::isfinite(scale) && scale > 0.0f) {
                    cal.gyro_bias[i] = static_cast<f32>(gyro_bias[i]);
                    cal.gyro_scale[i] = scale;
                }
            }
        }
    }

    const std::array<s16, 3> acc_plus{acc_plus_x, acc_plus_y, acc_plus_z};
    const std::array<s16, 3> acc_minus{acc_minus_x, acc_minus_y, acc_minus_z};
    for (std::size_t i = 0; i < 3; ++i) {
        const s32 range = static_cast<s32>(acc_plus[i]) - static_cast<s32>(acc_minus[i]);
        if (range > 0) {
            const f32 scale = (2.0f * GravityConstant) / static_cast<f32>(range);
            if (std::isfinite(scale) && scale > 0.0f) {
                cal.accel_bias[i] =
                    static_cast<f32>(static_cast<s32>(acc_plus[i]) + acc_minus[i]) * 0.5f;
                cal.accel_scale[i] = scale;
            }
        }
    }

    return cal;
}

u64 AdvanceTimestampU32(u32 hw_timestamp, u64 num, u64 denom, u64 host_timestamp_ns,
                        SteamGyroParserState& state) {
    if (!state.has_hw_timestamp) {
        state.has_hw_timestamp = true;
        state.last_hw_timestamp_u32 = hw_timestamp;
        state.timestamp_ns = host_timestamp_ns;
        return state.timestamp_ns;
    }

    const u32 delta_ticks = hw_timestamp - state.last_hw_timestamp_u32;
    state.last_hw_timestamp_u32 = hw_timestamp;
    const u64 delta_ns = static_cast<u64>(delta_ticks) * num / denom;
    if (delta_ns > 0 && delta_ns <= MaxHardwareTimestampDeltaNs) {
        state.timestamp_ns += delta_ns;
    } else if (host_timestamp_ns > state.timestamp_ns) {
        state.timestamp_ns = host_timestamp_ns;
    }
    return state.timestamp_ns;
}

u64 AdvanceTimestampU16(u16 hw_timestamp, u64 num, u64 denom, u64 host_timestamp_ns,
                        SteamGyroParserState& state) {
    if (!state.has_hw_timestamp) {
        state.has_hw_timestamp = true;
        state.last_hw_timestamp_u16 = hw_timestamp;
        state.timestamp_ns = host_timestamp_ns;
        return state.timestamp_ns;
    }

    const u16 delta_ticks = static_cast<u16>(hw_timestamp - state.last_hw_timestamp_u16);
    state.last_hw_timestamp_u16 = hw_timestamp;
    const u64 delta_ns = static_cast<u64>(delta_ticks) * num / denom;
    if (delta_ns > 0 && delta_ns <= MaxHardwareTimestampDeltaNs) {
        state.timestamp_ns += delta_ns;
    } else if (host_timestamp_ns > state.timestamp_ns) {
        state.timestamp_ns = host_timestamp_ns;
    }
    return state.timestamp_ns;
}

std::size_t ParseSonySample(std::span<const u8> report, std::size_t gyro_offset,
                            std::size_t accel_offset, u64 timestamp_ns,
                            const SonyImuCalibration& cal, SteamGyroParserState& state,
                            std::array<SteamGyroSample, 3>& out_samples) {
    std::array<s16, 3> raw_gyro{};
    std::array<s16, 3> raw_accel{};
    bool all_zero = true;
    for (std::size_t i = 0; i < 3; ++i) {
        raw_gyro[i] = ReadS16LE(report, gyro_offset + i * 2);
        raw_accel[i] = ReadS16LE(report, accel_offset + i * 2);
        if (raw_gyro[i] != 0 || raw_accel[i] != 0) {
            all_zero = false;
        }
    }
    if (all_zero) {
        ++state.consecutive_zero_imu_reports;
        return 0;
    }
    state.consecutive_zero_imu_reports = 0;

    SteamGyroSample sample{};
    sample.timestamp_ns = timestamp_ns;
    for (std::size_t i = 0; i < 3; ++i) {
        sample.gyro[i] = (static_cast<f32>(raw_gyro[i]) - cal.gyro_bias[i]) * cal.gyro_scale[i];
        sample.accel[i] = (static_cast<f32>(raw_accel[i]) - cal.accel_bias[i]) * cal.accel_scale[i];
    }
    out_samples[0] = sample;
    return 1;
}

std::size_t ParseValveSample(std::span<const u8> report, std::size_t accel_offset,
                             std::size_t gyro_offset, u64 timestamp_ns,
                             SteamGyroParserState& state,
                             std::array<SteamGyroSample, 3>& out_samples) {
    const s16 ax = ReadS16LE(report, accel_offset);
    const s16 ay = ReadS16LE(report, accel_offset + 2);
    const s16 az = ReadS16LE(report, accel_offset + 4);
    const s16 gx = ReadS16LE(report, gyro_offset);
    const s16 gy = ReadS16LE(report, gyro_offset + 2);
    const s16 gz = ReadS16LE(report, gyro_offset + 4);

    if (ax == 0 && ay == 0 && az == 0 && gx == 0 && gy == 0 && gz == 0) {
        ++state.consecutive_zero_imu_reports;
        return 0;
    }

    state.consecutive_zero_imu_reports = 0;
    // Matches SDL_hidapi_steamdeck.c / SDL_hidapi_steam_triton.c axis transform: {X, Z, -Y}.
    out_samples[0] = SteamGyroSample{
        .accel = {static_cast<f32>(ax) * ValveAccelScale, static_cast<f32>(az) * ValveAccelScale,
                  static_cast<f32>(-ay) * ValveAccelScale},
        .gyro = {static_cast<f32>(gx) * ValveGyroScale, static_cast<f32>(gz) * ValveGyroScale,
                 static_cast<f32>(-gy) * ValveGyroScale},
        .timestamp_ns = timestamp_ns,
    };
    return 1;
}

u64 MonotonicNowNs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::mutex g_claimed_paths_mutex;
std::unordered_set<std::string> g_claimed_paths;

class ClaimedPathGuard {
public:
    ClaimedPathGuard() = default;
    ~ClaimedPathGuard() {
        Release();
    }

    ClaimedPathGuard(const ClaimedPathGuard&) = delete;
    ClaimedPathGuard& operator=(const ClaimedPathGuard&) = delete;

    bool TryClaim(const std::string& p) {
        Release();
        std::scoped_lock lock{g_claimed_paths_mutex};
        if (!g_claimed_paths.insert(p).second) {
            return false;
        }
        path = p;
        return true;
    }

    void Release() {
        if (path.empty()) {
            return;
        }
        std::scoped_lock lock{g_claimed_paths_mutex};
        g_claimed_paths.erase(path);
        path.clear();
    }

private:
    std::string path;
};

bool IsPathClaimed(const std::string& p) {
    std::scoped_lock lock{g_claimed_paths_mutex};
    return g_claimed_paths.contains(p);
}

#ifdef __linux__

std::string ReadSysfsLine(const std::filesystem::path& path) {
    std::ifstream file{path};
    std::string line;
    if (file && std::getline(file, line)) {
        return line;
    }
    return {};
}

bool TestBit(unsigned long bit, const std::vector<unsigned long>& bits) {
    constexpr std::size_t BitsPerWord = sizeof(unsigned long) * 8;
    const std::size_t word = bit / BitsPerWord;
    const std::size_t offset = bit % BitsPerWord;
    return word < bits.size() && ((bits[word] >> offset) & 1UL) != 0;
}

bool IsSteamDeckVendorInterface(const std::filesystem::path& sysfs_device_dir) {
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::canonical(sysfs_device_dir, ec);
    if (ec) {
        return false;
    }
    for (int depth = 0; depth < 4 && !dir.empty(); ++depth) {
        const std::string iface = ReadSysfsLine(dir / "bInterfaceNumber");
        if (!iface.empty()) {
            return iface == "02";
        }
        dir = dir.parent_path();
    }
    return false;
}

bool IsHidrawKeyboardOrMouse(int fd) {
    int desc_size = 0;
    if (ioctl(fd, HIDIOCGRDESCSIZE, &desc_size) < 0 || desc_size < 4) {
        return false;
    }
    struct hidraw_report_descriptor desc{};
    desc.size = static_cast<unsigned int>(
        std::min<int>(desc_size, static_cast<int>(HID_MAX_DESCRIPTOR_SIZE)));
    if (ioctl(fd, HIDIOCGRDESC, &desc) < 0 || desc.size < 4) {
        return false;
    }
    return IsGenericDesktopKeyboardOrMouseDescriptor(
        std::span<const u8>{desc.value, static_cast<std::size_t>(desc.size)});
}

bool MatchesTargetIds(u16 dev_vid, u16 dev_pid, const SteamInputGyroReader::Target& target,
                      ControllerProtocol target_protocol, ControllerProtocol& out_protocol) {
    if (target.vendor_id != 0 && target.product_id != 0 &&
        !(target.vendor_id == ValveVendorId && target.product_id == SteamVirtualGamepadProductId)) {
        if (dev_vid == target.vendor_id && dev_pid == target.product_id) {
            out_protocol = target_protocol;
            return true;
        }
        return false;
    }
    if (!target.allow_unmatched_fallback) {
        return false;
    }
    const ControllerProtocol detected =
        ClassifyController(dev_vid, dev_pid, SDL_GAMEPAD_TYPE_UNKNOWN);
    if (detected != ControllerProtocol::None) {
        out_protocol = detected;
        return true;
    }
    return false;
}

bool PreferEvdevFirst(ControllerProtocol protocol) {
    switch (protocol) {
    case ControllerProtocol::DualSense:
    case ControllerProtocol::DualShock4:
    case ControllerProtocol::SwitchPro:
    case ControllerProtocol::SwitchJoyConLeft:
    case ControllerProtocol::SwitchJoyConRight:
    case ControllerProtocol::None:
        return true;
    case ControllerProtocol::SteamDeck:
    case ControllerProtocol::SteamController:
    case ControllerProtocol::SteamControllerTriton:
        return false;
    }
    return false;
}

void CloseFd(int& fd) {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

void SleepInterruptible(std::chrono::milliseconds total, const std::atomic<bool>& stop_requested) {
    constexpr auto Step = std::chrono::milliseconds{50};
    auto remaining = total;
    while (remaining.count() > 0 && !stop_requested.load(std::memory_order_relaxed)) {
        const auto slice = std::min(remaining, Step);
        std::this_thread::sleep_for(slice);
        remaining -= slice;
    }
}

bool HasEvdevImuCapabilities(int fd) {
    std::vector<unsigned long> prop_bits(4, 0);
    if (ioctl(fd, EVIOCGPROP(prop_bits.size() * sizeof(unsigned long)), prop_bits.data()) < 0 ||
        !TestBit(INPUT_PROP_ACCELEROMETER, prop_bits)) {
        return false;
    }

    std::vector<unsigned long> abs_bits(4, 0);
    return ioctl(fd, EVIOCGBIT(EV_ABS, abs_bits.size() * sizeof(unsigned long)), abs_bits.data()) >=
               0 &&
           TestBit(ABS_X, abs_bits) && TestBit(ABS_Y, abs_bits) && TestBit(ABS_Z, abs_bits) &&
           TestBit(ABS_RX, abs_bits) && TestBit(ABS_RY, abs_bits) && TestBit(ABS_RZ, abs_bits);
}

bool MatchesEvdevTarget(u16 dev_vid, u16 dev_pid, const SteamInputGyroReader::Target& target,
                        ControllerProtocol target_protocol) {
    ControllerProtocol matched_protocol = target_protocol;
    if (MatchesTargetIds(dev_vid, dev_pid, target, target_protocol, matched_protocol)) {
        return true;
    }
    if (target.vendor_id != 0 && target.product_id != 0 &&
        !(target.vendor_id == ValveVendorId && target.product_id == SteamVirtualGamepadProductId)) {
        return dev_vid == target.vendor_id && dev_pid == target.product_id;
    }
    return target.allow_unmatched_fallback && dev_vid != 0;
}

bool HasSysfsAccelerometerProp(const std::string& prop_line) {
    std::istringstream iss{prop_line};
    std::vector<unsigned long> words;
    unsigned long value = 0;
    while (iss >> std::hex >> value) {
        words.push_back(value);
    }
    if (words.empty()) {
        return false;
    }
    std::reverse(words.begin(), words.end());
    return TestBit(INPUT_PROP_ACCELEROMETER, words);
}

bool ParseHexU16(const std::string& text, u16& out) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const unsigned long val = std::strtoul(text.c_str(), &end, 16);
    if (end == text.c_str() || val > 0xFFFFUL) {
        return false;
    }
    out = static_cast<u16>(val);
    return true;
}

bool ParseHidIdLine(const std::string& line, u32& bustype, u16& vid, u16& pid) {
    constexpr std::string_view Prefix = "HID_ID=";
    if (!line.starts_with(Prefix)) {
        return false;
    }
    const std::string_view value = std::string_view{line}.substr(Prefix.size());
    const std::size_t sep1 = value.find(':');
    if (sep1 == std::string_view::npos) {
        return false;
    }
    const std::size_t sep2 = value.find(':', sep1 + 1);
    if (sep2 == std::string_view::npos) {
        return false;
    }
    const std::string bus_str{value.substr(0, sep1)};
    const std::string vid_str{value.substr(sep1 + 1, sep2 - sep1 - 1)};
    const std::string pid_str{value.substr(sep2 + 1)};
    char* end = nullptr;
    const unsigned long bus_val = std::strtoul(bus_str.c_str(), &end, 16);
    if (end == bus_str.c_str()) {
        return false;
    }
    const unsigned long vid_val = std::strtoul(vid_str.c_str(), &end, 16);
    if (end == vid_str.c_str()) {
        return false;
    }
    const unsigned long pid_val = std::strtoul(pid_str.c_str(), &end, 16);
    if (end == pid_str.c_str()) {
        return false;
    }
    bustype = static_cast<u32>(bus_val);
    vid = static_cast<u16>(vid_val & 0xFFFFUL);
    pid = static_cast<u16>(pid_val & 0xFFFFUL);
    return true;
}

void ReadHidrawUevent(const std::filesystem::path& uevent_path, bool& has_id, u32& bustype, u16& vid,
                      u16& pid, std::string& uniq) {
    std::ifstream file{uevent_path};
    std::string line;
    while (file && std::getline(file, line)) {
        if (!has_id && ParseHidIdLine(line, bustype, vid, pid)) {
            has_id = true;
        } else if (uniq.empty() && line.starts_with("HID_UNIQ=")) {
            uniq = line.substr(std::strlen("HID_UNIQ="));
        }
    }
}

std::string ReadEvdevStringIoctl(int fd, unsigned long request) {
    std::array<char, 256> buf{};
    if (ioctl(fd, request, buf.data()) < 0) {
        return {};
    }
    buf.back() = '\0';
    return std::string{buf.data()};
}

struct LinuxEvdevEntry {
    CandidateDevice candidate;
    u16 vid{};
    u16 pid{};
};

std::vector<LinuxEvdevEntry> CollectEvdevCandidates(const SteamInputGyroReader::Target& target,
                                                    ControllerProtocol target_protocol) {
    std::vector<LinuxEvdevEntry> entries;
    std::error_code ec;
    for (std::filesystem::directory_iterator it{"/dev/input", ec}, end; !ec && it != end;
         it.increment(ec)) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("event")) {
            continue;
        }
        const std::string dev_path = entry.path().string();
        const std::filesystem::path sys_device =
            std::filesystem::path{"/sys/class/input"} / name / "device";
        std::error_code phys_ec;
        const std::filesystem::path canon_parent =
            std::filesystem::canonical(sys_device / "device", phys_ec);
        std::string physical_key = !phys_ec ? canon_parent.string() : std::string{};

        const int fd = open(dev_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            struct input_id id{};
            if (HasEvdevImuCapabilities(fd) && ioctl(fd, EVIOCGID, &id) == 0 &&
                MatchesEvdevTarget(id.vendor, id.product, target, target_protocol)) {
                std::string uniq = ReadEvdevStringIoctl(fd, EVIOCGUNIQ(256));
                if (uniq.empty()) {
                    uniq = ReadSysfsLine(sys_device / "uniq");
                }
                if (physical_key.empty()) {
                    physical_key = ReadEvdevStringIoctl(fd, EVIOCGPHYS(256));
                }
                if (physical_key.empty()) {
                    physical_key = dev_path;
                }
                entries.push_back(LinuxEvdevEntry{
                    .candidate =
                        CandidateDevice{
                            .path = dev_path,
                            .physical_key = std::move(physical_key),
                            .unique_id = std::move(uniq),
                            .protocol = target_protocol,
                            .claimed = IsPathClaimed("evdev:" + dev_path),
                            .accessible = true,
                        },
                    .vid = id.vendor,
                    .pid = id.product,
                });
            }
            close(fd);
            continue;
        }

        if (errno != EACCES && errno != EPERM) {
            continue;
        }
        // Keep unreadable matching IMU nodes in the list so duplicate same-model devices still
        // trigger ambiguity rejection.
        if (!HasSysfsAccelerometerProp(ReadSysfsLine(sys_device / "properties"))) {
            continue;
        }
        u16 vid = 0;
        u16 pid = 0;
        if (!ParseHexU16(ReadSysfsLine(sys_device / "id" / "vendor"), vid) ||
            !ParseHexU16(ReadSysfsLine(sys_device / "id" / "product"), pid) ||
            !MatchesEvdevTarget(vid, pid, target, target_protocol)) {
            continue;
        }
        if (physical_key.empty()) {
            physical_key = dev_path;
        }
        entries.push_back(LinuxEvdevEntry{
            .candidate =
                CandidateDevice{
                    .path = dev_path,
                    .physical_key = std::move(physical_key),
                    .unique_id = ReadSysfsLine(sys_device / "uniq"),
                    .protocol = target_protocol,
                    .claimed = IsPathClaimed("evdev:" + dev_path),
                    .accessible = false,
                },
            .vid = vid,
            .pid = pid,
        });
    }
    return entries;
}

struct LinuxHidrawEntry {
    CandidateDevice candidate;
    u16 vid{};
    u16 pid{};
    u32 bustype{};
};

std::vector<LinuxHidrawEntry> CollectHidrawCandidates(const SteamInputGyroReader::Target& target,
                                                      ControllerProtocol target_protocol) {
    std::vector<LinuxHidrawEntry> entries;
    std::error_code ec;
    for (std::filesystem::directory_iterator it{"/sys/class/hidraw", ec}, end; !ec && it != end;
         it.increment(ec)) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("hidraw")) {
            continue;
        }
        const std::string dev_path = "/dev/" + name;
        const std::filesystem::path sys_device = entry.path() / "device";
        bool has_id = false;
        u32 bustype = 0;
        u16 vid = 0;
        u16 pid = 0;
        std::string uniq;
        ReadHidrawUevent(sys_device / "uevent", has_id, bustype, vid, pid, uniq);

        const bool readable = access(dev_path.c_str(), R_OK) == 0;
        bool is_lizard = false;
        if ((!has_id || uniq.empty() || vid == ValveVendorId) && readable) {
            const int fd = open(dev_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                if (!has_id) {
                    struct hidraw_devinfo info{};
                    if (ioctl(fd, HIDIOCGRAWINFO, &info) == 0) {
                        bustype = static_cast<u32>(info.bustype);
                        vid = static_cast<u16>(info.vendor);
                        pid = static_cast<u16>(info.product);
                        has_id = true;
                    }
                }
                if (uniq.empty()) {
                    uniq = ReadEvdevStringIoctl(fd, HIDIOCGRAWUNIQ(256));
                }
                if (vid == ValveVendorId) {
                    is_lizard = IsHidrawKeyboardOrMouse(fd);
                }
                close(fd);
            }
        }
        if (!has_id) {
            continue;
        }

        ControllerProtocol matched_protocol = target_protocol;
        if (!MatchesTargetIds(vid, pid, target, target_protocol, matched_protocol)) {
            continue;
        }
        if (is_lizard) {
            continue;
        }
        if (matched_protocol == ControllerProtocol::SteamDeck &&
            !IsSteamDeckVendorInterface(sys_device)) {
            continue;
        }

        std::error_code phys_ec;
        const std::filesystem::path canon_dev = std::filesystem::canonical(sys_device, phys_ec);
        std::string physical_key = !phys_ec ? canon_dev.string() : dev_path;

        entries.push_back(LinuxHidrawEntry{
            .candidate =
                CandidateDevice{
                    .path = dev_path,
                    .physical_key = std::move(physical_key),
                    .unique_id = std::move(uniq),
                    .protocol = matched_protocol,
                    .claimed = IsPathClaimed("hidraw:" + dev_path),
                    .accessible = readable,
                },
            .vid = vid,
            .pid = pid,
            .bustype = bustype,
        });
    }
    return entries;
}

template <typename Entry>
std::optional<std::size_t> SelectEntryCandidate(const SteamInputGyroReader::Target& target,
                                                const std::vector<Entry>& entries) {
    std::vector<CandidateDevice> candidates;
    candidates.reserve(entries.size());
    for (const auto& entry : entries) {
        candidates.push_back(entry.candidate);
    }
    return SelectPhysicalCandidate(target, candidates);
}

bool HasMatchingEvdevImu(const SteamInputGyroReader::Target& target,
                         ControllerProtocol target_protocol) {
    const auto entries = CollectEvdevCandidates(target, target_protocol);
    return SelectEntryCandidate(target, entries).has_value();
}

bool HasMatchingHidraw(const SteamInputGyroReader::Target& target,
                       ControllerProtocol target_protocol) {
    const auto entries = CollectHidrawCandidates(target, target_protocol);
    return SelectEntryCandidate(target, entries).has_value();
}

bool HasAvailableImuDevice(const SteamInputGyroReader::Target& target,
                           ControllerProtocol target_protocol) {
    if (HasMatchingEvdevImu(target, target_protocol)) {
        return true;
    }
    const bool allow_hidraw =
        target_protocol != ControllerProtocol::None || target.allow_unmatched_fallback;
    return allow_hidraw && HasMatchingHidraw(target, target_protocol);
}

bool TryReadEvdev(const SteamInputGyroReader::Target& target, ControllerProtocol target_protocol,
                  bool allow_fallback_to_hidraw, const std::atomic<bool>& stop_requested,
                  std::atomic<bool>& attached,
                  const SteamInputGyroReader::SampleCallback& callback) {
    const auto entries = CollectEvdevCandidates(target, target_protocol);
    const auto selected = SelectEntryCandidate(target, entries);
    if (!selected) {
        return false;
    }

    const auto& chosen = entries[*selected];
    ClaimedPathGuard claim;
    if (!claim.TryClaim("evdev:" + chosen.candidate.path)) {
        return false;
    }

    int fd = open(chosen.candidate.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    if (!HasEvdevImuCapabilities(fd)) {
        CloseFd(fd);
        return false;
    }

    int clock_id = CLOCK_MONOTONIC;
    (void)ioctl(fd, EVIOCSCLOCKID, &clock_id);

    const u16 dev_vid = chosen.vid;
    const u16 dev_pid = chosen.pid;
    const std::string chosen_path = chosen.candidate.path;

    std::array<s32, 3> accel_res{};
    std::array<s32, 3> gyro_res{};
    constexpr std::array<int, 3> AccelCodes{ABS_X, ABS_Y, ABS_Z};
    constexpr std::array<int, 3> GyroCodes{ABS_RX, ABS_RY, ABS_RZ};
    for (std::size_t i = 0; i < 3; ++i) {
        struct input_absinfo info{};
        if (ioctl(fd, EVIOCGABS(AccelCodes[i]), &info) == 0) {
            accel_res[i] = info.resolution;
        }
        if (ioctl(fd, EVIOCGABS(GyroCodes[i]), &info) == 0) {
            gyro_res[i] = info.resolution;
        }
    }

    LOG_INFO(Input, "Steam Input gyro reading evdev {} ({:04x}:{:04x})", chosen_path, dev_vid,
             dev_pid);

    std::array<s32, 3> raw_accel{};
    std::array<s32, 3> raw_gyro{};
    bool has_msc_timestamp = false;
    u32 msc_timestamp_us = 0;
    SteamGyroParserState ts_state{};
    bool saw_event = false;
    bool stalled = false;
    const auto opened_at = std::chrono::steady_clock::now();
    auto last_valid_sample_at = opened_at;
    constexpr auto FirstEventTimeout = std::chrono::milliseconds{500};
    constexpr auto StallFallbackTimeout = std::chrono::milliseconds{1000};
    const auto check_stall_fallback = [&] {
        if (!allow_fallback_to_hidraw) {
            return false;
        }
        const auto timeout = saw_event ? StallFallbackTimeout : FirstEventTimeout;
        if (std::chrono::steady_clock::now() - last_valid_sample_at < timeout) {
            return false;
        }
        if (saw_event) {
            LOG_INFO(Input, "Steam Input evdev {} stalled for 1000 ms, falling back to hidraw",
                     chosen_path);
        } else {
            LOG_INFO(Input, "Steam Input evdev {} silent after 500 ms, falling back to hidraw",
                     chosen_path);
        }
        stalled = true;
        return true;
    };
    attached.store(true, std::memory_order_release);

    std::array<struct input_event, 64> events{};
    while (!stop_requested.load(std::memory_order_relaxed)) {
        struct pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        const int pr = poll(&pfd, 1, PollTimeoutMs);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            if (check_stall_fallback()) {
                break;
            }
            continue;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
        const ssize_t n = read(fd, events.data(), sizeof(events));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            break;
        }
        const std::size_t count = static_cast<std::size_t>(n) / sizeof(struct input_event);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& ev = events[i];
            if (ev.type == EV_ABS) {
                switch (ev.code) {
                case ABS_X:
                    raw_accel[0] = ev.value;
                    break;
                case ABS_Y:
                    raw_accel[1] = ev.value;
                    break;
                case ABS_Z:
                    raw_accel[2] = ev.value;
                    break;
                case ABS_RX:
                    raw_gyro[0] = ev.value;
                    break;
                case ABS_RY:
                    raw_gyro[1] = ev.value;
                    break;
                case ABS_RZ:
                    raw_gyro[2] = ev.value;
                    break;
                default:
                    break;
                }
            } else if (ev.type == EV_MSC && ev.code == MSC_TIMESTAMP) {
                has_msc_timestamp = true;
                msc_timestamp_us = static_cast<u32>(ev.value);
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                const u64 ev_time_ns =
                    static_cast<u64>(ev.time.tv_sec) * 1'000'000'000ULL +
                    static_cast<u64>(ev.time.tv_usec) * 1'000ULL;
                const u64 fallback_ns = ev_time_ns != 0 ? ev_time_ns : MonotonicNowNs();
                u64 ts_ns = 0;
                if (has_msc_timestamp) {
                    ts_ns = AdvanceTimestampU32(msc_timestamp_us, 1000ULL, 1ULL, fallback_ns,
                                                ts_state);
                    has_msc_timestamp = false;
                } else {
                    ts_ns = fallback_ns > ts_state.timestamp_ns ? fallback_ns
                                                                : ts_state.timestamp_ns + 1000ULL;
                    ts_state.timestamp_ns = ts_ns;
                }
                if (const auto sample = ConvertEvdevImuSample(dev_vid, dev_pid, raw_accel,
                                                              accel_res, raw_gyro, gyro_res,
                                                              ts_ns)) {
                    last_valid_sample_at = std::chrono::steady_clock::now();
                    if (!saw_event) {
                        saw_event = true;
                        LOG_INFO(Input,
                                 "Steam Input gyro receiving live IMU samples from {} "
                                 "({:04x}:{:04x})",
                                 chosen_path, dev_vid, dev_pid);
                    }
                    attached.store(true, std::memory_order_release);
                    callback(*sample);
                }
            }
        }
        if (check_stall_fallback()) {
            break;
        }
    }

    attached.store(false, std::memory_order_release);
    CloseFd(fd);
    return saw_event && !stalled;
}

bool TryReadHidraw(const SteamInputGyroReader::Target& target, ControllerProtocol target_protocol,
                   const std::atomic<bool>& stop_requested, std::atomic<bool>& attached,
                   const SteamInputGyroReader::SampleCallback& callback) {
    const auto entries = CollectHidrawCandidates(target, target_protocol);
    const auto selected = SelectEntryCandidate(target, entries);
    if (!selected) {
        return false;
    }

    const auto& chosen = entries[*selected];
    ClaimedPathGuard claim;
    if (!claim.TryClaim("hidraw:" + chosen.candidate.path)) {
        return false;
    }

    bool writable = true;
    int fd = open(chosen.candidate.path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        writable = false;
        fd = open(chosen.candidate.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    }
    if (fd < 0) {
        return false;
    }

    const ControllerProtocol active_protocol = chosen.candidate.protocol;
    const u16 dev_vid = chosen.vid;
    const u16 dev_pid = chosen.pid;
    const u32 dev_bustype = chosen.bustype;
    const std::string chosen_path = chosen.candidate.path;

    SonyImuCalibration sony_cal = DefaultSonyImuCalibration();
    const bool is_bluetooth = dev_bustype == BUS_BLUETOOTH;
    if (active_protocol == ControllerProtocol::DualSense) {
        std::array<u8, 64> cal_buf{};
        cal_buf[0] = 0x05;
        if (ioctl(fd, HIDIOCGFEATURE(cal_buf.size()), cal_buf.data()) >= 35) {
            sony_cal = ParseDualSenseCalibration(cal_buf);
        }
    } else if (active_protocol == ControllerProtocol::DualShock4) {
        const bool is_dongle = dev_pid == 0x0BA0;
        std::array<u8, 64> cal_buf{};
        cal_buf[0] = is_bluetooth ? 0x05 : 0x02;
        if (ioctl(fd, HIDIOCGFEATURE(cal_buf.size()), cal_buf.data()) >= 35) {
            sony_cal = ParseDualShock4Calibration(cal_buf, is_bluetooth, is_bluetooth || is_dongle);
        }
    }

    const bool is_valve_wakeable = active_protocol == ControllerProtocol::SteamDeck ||
                                   active_protocol == ControllerProtocol::SteamController;
    const bool is_switch_wakeable = IsSwitchWakeableProtocol(active_protocol);
    auto last_wake_attempt = std::chrono::steady_clock::now();
    auto last_switch_wake_attempt = std::chrono::steady_clock::now() - SwitchImuWakeInterval;
    u8 switch_packet_counter = 0;
    bool switch_wake_logged = false;
    if (is_valve_wakeable && writable) {
        auto wake = BuildValveEnableImuFeatureReport();
        (void)ioctl(fd, HIDIOCSFEATURE(wake.size()), wake.data());
    }

    LOG_INFO(Input, "Steam Input gyro reading hidraw {} ({:04x}:{:04x}, rw={})", chosen_path,
             dev_vid, dev_pid, writable);
    attached.store(true, std::memory_order_release);

    SteamGyroParserState parser_state{};
    std::array<SteamGyroSample, 3> samples{};
    std::array<u8, 128> buffer{};
    bool saw_sample = false;

    while (!stop_requested.load(std::memory_order_relaxed)) {
        struct pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        const int pr = poll(&pfd, 1, PollTimeoutMs);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
        const ssize_t n = read(fd, buffer.data(), buffer.size());
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            continue;
        }

        const std::size_t count = ParseHidReport(
            active_protocol, std::span<const u8>{buffer.data(), static_cast<std::size_t>(n)},
            MonotonicNowNs(), sony_cal, parser_state, samples);
        for (std::size_t i = 0; i < count; ++i) {
            if (!saw_sample) {
                saw_sample = true;
                LOG_INFO(Input,
                         "Steam Input gyro receiving live IMU samples from {} ({:04x}:{:04x})",
                         chosen_path, dev_vid, dev_pid);
                attached.store(true, std::memory_order_release);
            }
            callback(samples[i]);
        }

        if (is_valve_wakeable && writable &&
            parser_state.consecutive_zero_imu_reports >= ValveZeroImuWakeThreshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_wake_attempt >= ValveImuWakeInterval) {
                last_wake_attempt = now;
                auto wake = BuildValveEnableImuFeatureReport();
                (void)ioctl(fd, HIDIOCSFEATURE(wake.size()), wake.data());
            }
        }
        if (is_switch_wakeable && writable &&
            parser_state.consecutive_zero_imu_reports >= SwitchZeroImuWakeThreshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_switch_wake_attempt >= SwitchImuWakeInterval) {
                last_switch_wake_attempt = now;
                parser_state.consecutive_zero_imu_reports = 0;
                auto wake = BuildSwitchEnableImuReport(switch_packet_counter++);
                if (!switch_wake_logged) {
                    switch_wake_logged = true;
                    LOG_INFO(Input,
                             "Steam Input gyro sending Switch IMU enable subcommand to {} "
                             "({:04x}:{:04x})",
                             chosen_path, dev_vid, dev_pid);
                }
                (void)write(fd, wake.data(), wake.size());
            }
        }
    }

    attached.store(false, std::memory_order_release);
    CloseFd(fd);
    return saw_sample;
}

#elif defined(_WIN32)

bool IsSteamDeckVendorHidPath(const std::wstring& path) {
    std::wstring lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return lower.find(L"mi_02") != std::wstring::npos;
}

bool MatchesTargetIdsWin(u16 dev_vid, u16 dev_pid, const SteamInputGyroReader::Target& target,
                         ControllerProtocol target_protocol, ControllerProtocol& out_protocol) {
    if (target.vendor_id != 0 && target.product_id != 0 &&
        !(target.vendor_id == ValveVendorId && target.product_id == SteamVirtualGamepadProductId)) {
        if (dev_vid == target.vendor_id && dev_pid == target.product_id) {
            out_protocol = target_protocol;
            return true;
        }
        return false;
    }
    if (!target.allow_unmatched_fallback) {
        return false;
    }
    const ControllerProtocol detected =
        ClassifyController(dev_vid, dev_pid, SDL_GAMEPAD_TYPE_UNKNOWN);
    if (detected != ControllerProtocol::None) {
        out_protocol = detected;
        return true;
    }
    return false;
}

std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int size =
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0,
                            nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

std::string StripWinHidCollectionSuffix(std::string lower_path) {
    const std::size_t col_pos = lower_path.find("&col");
    if (col_pos != std::string::npos) {
        std::size_t end = col_pos + 4;
        while (end < lower_path.size() &&
               std::isxdigit(static_cast<unsigned char>(lower_path[end])) != 0) {
            ++end;
        }
        lower_path.erase(col_pos, end - col_pos);
    }
    return lower_path;
}

struct Win32HidEntry {
    CandidateDevice candidate;
    std::wstring wpath;
    u16 vid{};
    u16 pid{};
    u16 input_report_len{64};
    u16 output_report_len{49};
};

std::vector<Win32HidEntry> CollectWin32HidCandidates(const SteamInputGyroReader::Target& target,
                                                     ControllerProtocol target_protocol) {
    std::vector<Win32HidEntry> entries;
    GUID hid_guid{};
    HidD_GetHidGuid(&hid_guid);

    HDEVINFO dev_info =
        SetupDiGetClassDevsW(&hid_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (dev_info == INVALID_HANDLE_VALUE) {
        return entries;
    }

    SP_DEVICE_INTERFACE_DATA iface_data{};
    iface_data.cbSize = sizeof(iface_data);
    for (DWORD index = 0;
         SetupDiEnumDeviceInterfaces(dev_info, nullptr, &hid_guid, index, &iface_data); ++index) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, nullptr, 0, &needed, nullptr);
        if (needed == 0) {
            continue;
        }
        std::vector<u8> detail_buf(needed);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, detail, needed, nullptr,
                                              nullptr)) {
            continue;
        }
        const std::wstring wpath{detail->DevicePath};
        const std::string utf8_path = WideToUtf8(wpath);
        std::string lower_path = utf8_path;
        std::transform(lower_path.begin(), lower_path.end(), lower_path.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        bool accessible = true;
        HANDLE candidate = CreateFileW(wpath.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_OVERLAPPED, nullptr);
        if (candidate == INVALID_HANDLE_VALUE) {
            accessible = false;
            // Metadata-only open still allows querying attributes and serial for ambiguity checks.
            candidate = CreateFileW(wpath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
        }
        if (candidate == INVALID_HANDLE_VALUE) {
            u16 path_vid = 0;
            u16 path_pid = 0;
            ControllerProtocol matched_protocol = target_protocol;
            if (ParseWinHidPathIds(lower_path, path_vid, path_pid) &&
                MatchesTargetIdsWin(path_vid, path_pid, target, target_protocol,
                                    matched_protocol) &&
                (matched_protocol != ControllerProtocol::SteamDeck ||
                 IsSteamDeckVendorHidPath(wpath))) {
                // Keep inaccessible matching controllers in the candidate list so ambiguity
                // rejection prevents assigning another same-model controller's motion.
                entries.push_back(Win32HidEntry{
                    .candidate =
                        CandidateDevice{
                            .path = utf8_path,
                            .physical_key = StripWinHidCollectionSuffix(lower_path),
                            .unique_id = {},
                            .protocol = matched_protocol,
                            .claimed = IsPathClaimed("winhid:" + utf8_path),
                            .accessible = false,
                        },
                    .wpath = wpath,
                    .vid = path_vid,
                    .pid = path_pid,
                });
            }
            continue;
        }
        HIDD_ATTRIBUTES attrs{};
        attrs.Size = sizeof(attrs);
        if (HidD_GetAttributes(candidate, &attrs)) {
            ControllerProtocol matched_protocol = target_protocol;
            if (MatchesTargetIdsWin(attrs.VendorID, attrs.ProductID, target, target_protocol,
                                    matched_protocol)) {
                PHIDP_PREPARSED_DATA preparsed = nullptr;
                HIDP_CAPS caps{};
                if (HidD_GetPreparsedData(candidate, &preparsed)) {
                    HidP_GetCaps(preparsed, &caps);
                    HidD_FreePreparsedData(preparsed);
                }
                const bool valve_ok =
                    attrs.VendorID != ValveVendorId || caps.UsagePage >= 0xFF00 ||
                    (matched_protocol == ControllerProtocol::SteamDeck &&
                     IsSteamDeckVendorHidPath(wpath));
                if (valve_ok) {
                    std::array<wchar_t, 128> serial_buf{};
                    std::string unique_id;
                    if (HidD_GetSerialNumberString(
                            candidate, serial_buf.data(),
                            static_cast<ULONG>(serial_buf.size() * sizeof(wchar_t)))) {
                        serial_buf.back() = L'\0';
                        unique_id = WideToUtf8(std::wstring{serial_buf.data()});
                    }
                    const std::string norm_uid = NormalizeDeviceIdentifier(unique_id);
                    std::string physical_key =
                        !norm_uid.empty() ? norm_uid : StripWinHidCollectionSuffix(lower_path);
                    entries.push_back(Win32HidEntry{
                        .candidate =
                            CandidateDevice{
                                .path = utf8_path,
                                .physical_key = std::move(physical_key),
                                .unique_id = std::move(unique_id),
                                .protocol = matched_protocol,
                                .claimed = IsPathClaimed("winhid:" + utf8_path),
                                .accessible = accessible,
                            },
                        .wpath = wpath,
                        .vid = attrs.VendorID,
                        .pid = attrs.ProductID,
                        .input_report_len =
                            caps.InputReportByteLength > 0 ? caps.InputReportByteLength : 64,
                        .output_report_len =
                            caps.OutputReportByteLength > 0 ? caps.OutputReportByteLength : 49,
                    });
                }
            }
        }
        CloseHandle(candidate);
    }

    SetupDiDestroyDeviceInfoList(dev_info);
    return entries;
}

template <typename Entry>
std::optional<std::size_t> SelectEntryCandidate(const SteamInputGyroReader::Target& target,
                                                const std::vector<Entry>& entries) {
    std::vector<CandidateDevice> candidates;
    candidates.reserve(entries.size());
    for (const auto& entry : entries) {
        candidates.push_back(entry.candidate);
    }
    return SelectPhysicalCandidate(target, candidates);
}

bool HasAvailableImuDevice(const SteamInputGyroReader::Target& target,
                           ControllerProtocol target_protocol) {
    const auto entries = CollectWin32HidCandidates(target, target_protocol);
    return SelectEntryCandidate(target, entries).has_value();
}

bool TryReadWin32Hid(const SteamInputGyroReader::Target& target, ControllerProtocol target_protocol,
                     HANDLE stop_evt, const std::atomic<bool>& stop_requested,
                     std::atomic<bool>& attached,
                     const SteamInputGyroReader::SampleCallback& callback) {
    const auto entries = CollectWin32HidCandidates(target, target_protocol);
    const auto selected = SelectEntryCandidate(target, entries);
    if (!selected) {
        return false;
    }

    const auto& chosen = entries[*selected];
    ClaimedPathGuard claim;
    if (!claim.TryClaim("winhid:" + chosen.candidate.path)) {
        return false;
    }

    bool writable = true;
    HANDLE handle = CreateFileW(chosen.wpath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        writable = false;
        handle = CreateFileW(chosen.wpath.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED, nullptr);
    }
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    const ControllerProtocol active_protocol = chosen.candidate.protocol;
    const u16 dev_vid = chosen.vid;
    const u16 dev_pid = chosen.pid;
    const u16 input_report_len = chosen.input_report_len;
    const u16 output_report_len = chosen.output_report_len;
    const std::string chosen_path = chosen.candidate.path;

    const bool is_bluetooth =
        active_protocol == ControllerProtocol::DualShock4 && input_report_len >= 78;
    SonyImuCalibration sony_cal = DefaultSonyImuCalibration();
    if (active_protocol == ControllerProtocol::DualSense) {
        std::array<u8, 64> cal_buf{};
        cal_buf[0] = 0x05;
        if (HidD_GetFeature(handle, cal_buf.data(), static_cast<ULONG>(cal_buf.size()))) {
            sony_cal = ParseDualSenseCalibration(cal_buf);
        }
    } else if (active_protocol == ControllerProtocol::DualShock4) {
        const bool is_dongle = dev_pid == 0x0BA0;
        std::array<u8, 64> cal_buf{};
        cal_buf[0] = is_bluetooth ? 0x05 : 0x02;
        if (HidD_GetFeature(handle, cal_buf.data(), static_cast<ULONG>(cal_buf.size()))) {
            sony_cal = ParseDualShock4Calibration(cal_buf, is_bluetooth, is_bluetooth || is_dongle);
        }
    }

    const bool is_valve_wakeable = active_protocol == ControllerProtocol::SteamDeck ||
                                   active_protocol == ControllerProtocol::SteamController;
    const bool is_switch_wakeable = IsSwitchWakeableProtocol(active_protocol);
    auto last_wake_attempt = std::chrono::steady_clock::now();
    auto last_switch_wake_attempt = std::chrono::steady_clock::now() - SwitchImuWakeInterval;
    u8 switch_packet_counter = 0;
    bool switch_wake_logged = false;
    if (is_valve_wakeable && writable) {
        auto wake = BuildValveEnableImuFeatureReport();
        (void)HidD_SetFeature(handle, wake.data(), static_cast<ULONG>(wake.size()));
    }

    HANDLE read_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (read_evt == nullptr) {
        CloseHandle(handle);
        return false;
    }
    HANDLE write_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (write_evt == nullptr) {
        CloseHandle(read_evt);
        CloseHandle(handle);
        return false;
    }

    LOG_INFO(Input, "Steam Input gyro reading Win32 HID {} ({:04x}:{:04x}, rw={})", chosen_path,
             dev_vid, dev_pid, writable);
    attached.store(true, std::memory_order_release);

    SteamGyroParserState parser_state{};
    std::array<SteamGyroSample, 3> samples{};
    std::vector<u8> buffer(std::max<std::size_t>(input_report_len, 128));
    bool saw_sample = false;

    while (!stop_requested.load(std::memory_order_relaxed)) {
        ResetEvent(read_evt);
        OVERLAPPED overlapped{};
        overlapped.hEvent = read_evt;
        DWORD bytes_read = 0;
        const BOOL ok = ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()),
                                 &bytes_read, &overlapped);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                break;
            }
            HANDLE wait_handles[2]{read_evt, stop_evt};
            const DWORD wait_count = stop_evt != nullptr ? 2U : 1U;
            const DWORD res = WaitForMultipleObjects(wait_count, wait_handles, FALSE,
                                                     static_cast<DWORD>(PollTimeoutMs));
            if (res == WAIT_OBJECT_0 + 1) {
                CancelIoEx(handle, &overlapped);
                DWORD unused = 0;
                GetOverlappedResult(handle, &overlapped, &unused, TRUE);
                break;
            }
            if (res == WAIT_TIMEOUT) {
                CancelIoEx(handle, &overlapped);
                DWORD unused = 0;
                GetOverlappedResult(handle, &overlapped, &unused, TRUE);
                continue;
            }
            if (res != WAIT_OBJECT_0) {
                CancelIoEx(handle, &overlapped);
                DWORD unused = 0;
                GetOverlappedResult(handle, &overlapped, &unused, TRUE);
                break;
            }
            if (!GetOverlappedResult(handle, &overlapped, &bytes_read, FALSE)) {
                break;
            }
        }
        if (bytes_read == 0) {
            continue;
        }
        const std::size_t count = ParseHidReport(
            active_protocol,
            std::span<const u8>{buffer.data(), static_cast<std::size_t>(bytes_read)},
            MonotonicNowNs(), sony_cal, parser_state, samples);
        for (std::size_t i = 0; i < count; ++i) {
            if (!saw_sample) {
                saw_sample = true;
                LOG_INFO(Input,
                         "Steam Input gyro receiving live IMU samples from {} ({:04x}:{:04x})",
                         chosen_path, dev_vid, dev_pid);
                attached.store(true, std::memory_order_release);
            }
            callback(samples[i]);
        }

        if (is_valve_wakeable && writable &&
            parser_state.consecutive_zero_imu_reports >= ValveZeroImuWakeThreshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_wake_attempt >= ValveImuWakeInterval) {
                last_wake_attempt = now;
                auto wake = BuildValveEnableImuFeatureReport();
                (void)HidD_SetFeature(handle, wake.data(), static_cast<ULONG>(wake.size()));
            }
        }
        if (is_switch_wakeable && writable &&
            parser_state.consecutive_zero_imu_reports >= SwitchZeroImuWakeThreshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_switch_wake_attempt >= SwitchImuWakeInterval) {
                last_switch_wake_attempt = now;
                parser_state.consecutive_zero_imu_reports = 0;
                auto wake = BuildSwitchEnableImuReport(switch_packet_counter++);
                if (!switch_wake_logged) {
                    switch_wake_logged = true;
                    LOG_INFO(Input,
                             "Steam Input gyro sending Switch IMU enable subcommand to {} "
                             "({:04x}:{:04x})",
                             chosen_path, dev_vid, dev_pid);
                }
                std::vector<u8> out_buf(std::max<std::size_t>(output_report_len, wake.size()), 0);
                std::memcpy(out_buf.data(), wake.data(), wake.size());
                ResetEvent(write_evt);
                OVERLAPPED write_ov{};
                write_ov.hEvent = write_evt;
                DWORD bytes_written = 0;
                const BOOL write_ok =
                    WriteFile(handle, out_buf.data(), static_cast<DWORD>(out_buf.size()),
                              &bytes_written, &write_ov);
                if (!write_ok && GetLastError() == ERROR_IO_PENDING) {
                    HANDLE wait_handles[2]{write_evt, stop_evt};
                    const DWORD wait_count = stop_evt != nullptr ? 2U : 1U;
                    const DWORD write_res = WaitForMultipleObjects(
                        wait_count, wait_handles, FALSE, static_cast<DWORD>(PollTimeoutMs));
                    if (write_res != WAIT_OBJECT_0) {
                        CancelIoEx(handle, &write_ov);
                        DWORD unused = 0;
                        GetOverlappedResult(handle, &write_ov, &unused, TRUE);
                    }
                }
            }
        }
    }

    attached.store(false, std::memory_order_release);
    CloseHandle(write_evt);
    CloseHandle(read_evt);
    CloseHandle(handle);
    return saw_sample;
}

#elif defined(__APPLE__)

std::string WcharToUtf8(const wchar_t* wide) {
    if (wide == nullptr || *wide == L'\0') {
        return {};
    }
    char* utf8 = SDL_iconv_wchar_utf8(wide);
    if (utf8 == nullptr) {
        return {};
    }
    std::string out{utf8};
    SDL_free(utf8);
    return out;
}

struct MacHidEntry {
    CandidateDevice candidate;
    u16 vid{};
    u16 pid{};
    u16 interface_number{};
    SDL_hid_bus_type bus_type{SDL_HID_API_BUS_UNKNOWN};
};

std::vector<MacHidEntry> CollectMacHidCandidates(const SteamInputGyroReader::Target& target,
                                                 ControllerProtocol target_protocol) {
    std::vector<MacHidEntry> entries;
    u16 enum_vid = target.vendor_id;
    u16 enum_pid = target.product_id;
    if (enum_vid == ValveVendorId && enum_pid == SteamVirtualGamepadProductId) {
        enum_vid = 0;
        enum_pid = 0;
    }

    SDL_hid_device_info* list = SDL_hid_enumerate(enum_vid, enum_pid);
    for (auto* cur = list; cur != nullptr; cur = cur->next) {
        if (cur->path == nullptr || *cur->path == '\0') {
            continue;
        }
        ControllerProtocol matched = target_protocol;
        if (enum_vid == 0 && enum_pid == 0) {
            if (!target.allow_unmatched_fallback) {
                continue;
            }
            matched = ClassifyController(cur->vendor_id, cur->product_id, SDL_GAMEPAD_TYPE_UNKNOWN);
            if (matched == ControllerProtocol::None) {
                continue;
            }
        }
        if (cur->vendor_id == ValveVendorId && cur->usage_page < 0xFF00 &&
            !(matched == ControllerProtocol::SteamDeck && cur->interface_number == 2)) {
            continue;
        }
        std::string dev_path{cur->path};
        std::string unique_id = WcharToUtf8(cur->serial_number);
        const std::string norm_uid = NormalizeDeviceIdentifier(unique_id);
        std::string physical_key = !norm_uid.empty() ? norm_uid : dev_path;
        entries.push_back(MacHidEntry{
            .candidate =
                CandidateDevice{
                    .path = dev_path,
                    .physical_key = std::move(physical_key),
                    .unique_id = std::move(unique_id),
                    .protocol = matched,
                    .claimed = IsPathClaimed("mac:" + dev_path),
                    .accessible = true,
                },
            .vid = cur->vendor_id,
            .pid = cur->product_id,
            .interface_number = static_cast<u16>(cur->interface_number),
            .bus_type = cur->bus_type,
        });
    }
    SDL_hid_free_enumeration(list);
    return entries;
}

template <typename Entry>
std::optional<std::size_t> SelectEntryCandidate(const SteamInputGyroReader::Target& target,
                                                const std::vector<Entry>& entries) {
    std::vector<CandidateDevice> candidates;
    candidates.reserve(entries.size());
    for (const auto& entry : entries) {
        candidates.push_back(entry.candidate);
    }
    return SelectPhysicalCandidate(target, candidates);
}

bool HasAvailableImuDevice(const SteamInputGyroReader::Target& target,
                           ControllerProtocol target_protocol) {
    const auto entries = CollectMacHidCandidates(target, target_protocol);
    return SelectEntryCandidate(target, entries).has_value();
}

bool TryReadSdlHid(const SteamInputGyroReader::Target& target, ControllerProtocol target_protocol,
                   const std::atomic<bool>& stop_requested, std::atomic<bool>& attached,
                   const SteamInputGyroReader::SampleCallback& callback) {
    const auto entries = CollectMacHidCandidates(target, target_protocol);
    const auto selected = SelectEntryCandidate(target, entries);
    if (!selected) {
        return false;
    }

    const auto& chosen = entries[*selected];
    ClaimedPathGuard claim;
    if (!claim.TryClaim("mac:" + chosen.candidate.path)) {
        return false;
    }

    SDL_hid_device* device = SDL_hid_open_path(chosen.candidate.path.c_str());
    if (device == nullptr) {
        return false;
    }

    const ControllerProtocol active_protocol = chosen.candidate.protocol;
    const u16 dev_vid = chosen.vid;
    const u16 dev_pid = chosen.pid;
    const u16 interface_number = chosen.interface_number;
    const SDL_hid_bus_type bus_type = chosen.bus_type;

    const bool is_bluetooth = bus_type == SDL_HID_API_BUS_BLUETOOTH;
    SonyImuCalibration sony_cal = DefaultSonyImuCalibration();
    if (active_protocol == ControllerProtocol::DualSense) {
        std::array<u8, 64> cal_buf{};
        cal_buf[0] = 0x05;
        if (SDL_hid_get_feature_report(device, cal_buf.data(), cal_buf.size()) >= 35) {
            sony_cal = ParseDualSenseCalibration(cal_buf);
        }
    } else if (active_protocol == ControllerProtocol::DualShock4) {
        const bool is_dongle = dev_pid == 0x0BA0;
        std::array<u8, 64> cal_buf{};
        cal_buf[0] = is_bluetooth ? 0x05 : 0x02;
        if (SDL_hid_get_feature_report(device, cal_buf.data(), cal_buf.size()) >= 35) {
            sony_cal = ParseDualShock4Calibration(cal_buf, is_bluetooth, is_bluetooth || is_dongle);
        }
    }

    const bool is_valve_wakeable = active_protocol == ControllerProtocol::SteamDeck ||
                                   active_protocol == ControllerProtocol::SteamController;
    const bool is_switch_wakeable = IsSwitchWakeableProtocol(active_protocol);
    auto last_wake_attempt = std::chrono::steady_clock::now();
    auto last_switch_wake_attempt = std::chrono::steady_clock::now() - SwitchImuWakeInterval;
    u8 switch_packet_counter = 0;
    bool switch_wake_logged = false;
    if (is_valve_wakeable) {
        auto wake = BuildValveEnableImuFeatureReport();
        (void)SDL_hid_send_feature_report(device, wake.data(), wake.size());
    }

    LOG_INFO(Input, "Steam Input gyro reading HIDAPI ({:04x}:{:04x}, iface={})", dev_vid, dev_pid,
             interface_number);
    attached.store(true, std::memory_order_release);

    SteamGyroParserState parser_state{};
    std::array<SteamGyroSample, 3> samples{};
    std::array<u8, 128> buffer{};
    bool saw_sample = false;

    while (!stop_requested.load(std::memory_order_relaxed)) {
        const int n = SDL_hid_read_timeout(device, buffer.data(), buffer.size(), PollTimeoutMs);
        if (n < 0) {
            break;
        }
        if (n == 0) {
            continue;
        }
        const std::size_t count = ParseHidReport(
            active_protocol, std::span<const u8>{buffer.data(), static_cast<std::size_t>(n)},
            MonotonicNowNs(), sony_cal, parser_state, samples);
        for (std::size_t i = 0; i < count; ++i) {
            if (!saw_sample) {
                saw_sample = true;
                LOG_INFO(Input,
                         "Steam Input gyro receiving live IMU samples from HIDAPI "
                         "({:04x}:{:04x}, iface={})",
                         dev_vid, dev_pid, interface_number);
                attached.store(true, std::memory_order_release);
            }
            callback(samples[i]);
        }

        if (is_valve_wakeable &&
            parser_state.consecutive_zero_imu_reports >= ValveZeroImuWakeThreshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_wake_attempt >= ValveImuWakeInterval) {
                last_wake_attempt = now;
                auto wake = BuildValveEnableImuFeatureReport();
                (void)SDL_hid_send_feature_report(device, wake.data(), wake.size());
            }
        }
        if (is_switch_wakeable &&
            parser_state.consecutive_zero_imu_reports >= SwitchZeroImuWakeThreshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_switch_wake_attempt >= SwitchImuWakeInterval) {
                last_switch_wake_attempt = now;
                parser_state.consecutive_zero_imu_reports = 0;
                auto wake = BuildSwitchEnableImuReport(switch_packet_counter++);
                if (!switch_wake_logged) {
                    switch_wake_logged = true;
                    LOG_INFO(Input,
                             "Steam Input gyro sending Switch IMU enable subcommand to HIDAPI "
                             "({:04x}:{:04x}, iface={})",
                             dev_vid, dev_pid, interface_number);
                }
                (void)SDL_hid_write(device, wake.data(), wake.size());
            }
        }
    }

    attached.store(false, std::memory_order_release);
    SDL_hid_close(device);
    return saw_sample;
}

#endif

} // Anonymous namespace

SonyImuCalibration DefaultSonyImuCalibration() {
    return {
        .gyro_bias = {0.0f, 0.0f, 0.0f},
        .gyro_scale = {DefaultSonyGyroScale, DefaultSonyGyroScale, DefaultSonyGyroScale},
        .accel_bias = {0.0f, 0.0f, 0.0f},
        .accel_scale = {DefaultSonyAccelScale, DefaultSonyAccelScale, DefaultSonyAccelScale},
    };
}

BasicMotion ToBasicMotion(const SteamGyroSample& sample, u64 delta_us) {
    return {
        .gyro_x = sample.gyro[0] / TwoPi,
        .gyro_y = -sample.gyro[2] / TwoPi,
        .gyro_z = sample.gyro[1] / TwoPi,
        .accel_x = -sample.accel[0] / GravityConstant,
        .accel_y = sample.accel[2] / GravityConstant,
        .accel_z = -sample.accel[1] / GravityConstant,
        .delta_timestamp = delta_us,
    };
}

bool IsSteamVirtualGamepad(u64 steam_handle, u16 vendor_id, u16 product_id) {
    return steam_handle != 0 ||
           (vendor_id == ValveVendorId && product_id == SteamVirtualGamepadProductId);
}

ControllerProtocol ClassifyController(u16 vendor_id, u16 product_id, SDL_GamepadType gamepad_type) {
    switch (vendor_id) {
    case SonyVendorId:
        if (product_id == 0x0CE6 || product_id == 0x0DF2) {
            return ControllerProtocol::DualSense;
        }
        if (product_id == 0x05C4 || product_id == 0x09CC || product_id == 0x0BA0) {
            return ControllerProtocol::DualShock4;
        }
        break;
    case ValveVendorId:
        if (product_id == 0x1205) {
            return ControllerProtocol::SteamDeck;
        }
        if (product_id == 0x1102 || product_id == 0x1142) {
            return ControllerProtocol::SteamController;
        }
        if (product_id == 0x1302 || product_id == 0x1303 || product_id == 0x1304 ||
            product_id == 0x1305) {
            return ControllerProtocol::SteamControllerTriton;
        }
        break;
    case NintendoVendorId:
        if (product_id == 0x2009) {
            return ControllerProtocol::SwitchPro;
        }
        if (product_id == 0x2006) {
            return ControllerProtocol::SwitchJoyConLeft;
        }
        if (product_id == 0x2007) {
            return ControllerProtocol::SwitchJoyConRight;
        }
        break;
    default:
        break;
    }

    switch (gamepad_type) {
    case SDL_GAMEPAD_TYPE_PS5:
        return ControllerProtocol::DualSense;
    case SDL_GAMEPAD_TYPE_PS4:
        return ControllerProtocol::DualShock4;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        return ControllerProtocol::SwitchPro;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        return ControllerProtocol::SwitchJoyConLeft;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        return ControllerProtocol::SwitchJoyConRight;
    default:
        return ControllerProtocol::None;
    }
}

SonyImuCalibration ParseDualSenseCalibration(std::span<const u8> report) {
    if (report.size() < 35 || report[0] != 0x05) {
        return DefaultSonyImuCalibration();
    }
    return ApplySonyCalibration(
        ReadS16LE(report, 1), ReadS16LE(report, 3), ReadS16LE(report, 5),
        ReadS16LE(report, 7), ReadS16LE(report, 9), ReadS16LE(report, 11),
        ReadS16LE(report, 13), ReadS16LE(report, 15), ReadS16LE(report, 17),
        ReadS16LE(report, 19), ReadS16LE(report, 21), ReadS16LE(report, 23),
        ReadS16LE(report, 25), ReadS16LE(report, 27), ReadS16LE(report, 29),
        ReadS16LE(report, 31), ReadS16LE(report, 33));
}

SonyImuCalibration ParseDualShock4Calibration(std::span<const u8> report, bool is_bluetooth,
                                              bool use_grouped_layout) {
    const u8 expected_id = is_bluetooth ? 0x05 : 0x02;
    if (report.size() < 35 || report[0] != expected_id) {
        return DefaultSonyImuCalibration();
    }
    if (use_grouped_layout) {
        // Bluetooth report 0x05 and the 0x0BA0 wireless dongle (report 0x02) group all plus values
        // before all minus values.
        return ApplySonyCalibration(
            ReadS16LE(report, 1), ReadS16LE(report, 3), ReadS16LE(report, 5),
            ReadS16LE(report, 7), ReadS16LE(report, 13), ReadS16LE(report, 9),
            ReadS16LE(report, 15), ReadS16LE(report, 11), ReadS16LE(report, 17),
            ReadS16LE(report, 19), ReadS16LE(report, 21), ReadS16LE(report, 23),
            ReadS16LE(report, 25), ReadS16LE(report, 27), ReadS16LE(report, 29),
            ReadS16LE(report, 31), ReadS16LE(report, 33));
    }
    // Direct USB feature report 0x02 interleaves each axis's plus and minus endpoints.
    return ApplySonyCalibration(
        ReadS16LE(report, 1), ReadS16LE(report, 3), ReadS16LE(report, 5),
        ReadS16LE(report, 7), ReadS16LE(report, 9), ReadS16LE(report, 11),
        ReadS16LE(report, 13), ReadS16LE(report, 15), ReadS16LE(report, 17),
        ReadS16LE(report, 19), ReadS16LE(report, 21), ReadS16LE(report, 23),
        ReadS16LE(report, 25), ReadS16LE(report, 27), ReadS16LE(report, 29),
        ReadS16LE(report, 31), ReadS16LE(report, 33));
}

std::size_t ParseHidReport(ControllerProtocol protocol, std::span<const u8> report,
                           u64 host_timestamp_ns, const SonyImuCalibration& sony_cal,
                           SteamGyroParserState& state,
                           std::array<SteamGyroSample, 3>& out_samples) {
    if (report.empty()) {
        return 0;
    }

    switch (protocol) {
    case ControllerProtocol::DualSense: {
        if (report[0] == 0x01 && report.size() >= 32) {
            const u64 ts =
                AdvanceTimestampU32(ReadU32LE(report, 28), 1000ULL, 3ULL, host_timestamp_ns, state);
            return ParseSonySample(report, 16, 22, ts, sony_cal, state, out_samples);
        }
        if (report[0] == 0x31 && report.size() >= 33) {
            const u64 ts =
                AdvanceTimestampU32(ReadU32LE(report, 29), 1000ULL, 3ULL, host_timestamp_ns, state);
            return ParseSonySample(report, 17, 23, ts, sony_cal, state, out_samples);
        }
        return 0;
    }
    case ControllerProtocol::DualShock4: {
        if (report[0] == 0x01 && report.size() >= 25) {
            const u64 ts = AdvanceTimestampU16(ReadU16LE(report, 10), 16000ULL, 3ULL,
                                               host_timestamp_ns, state);
            return ParseSonySample(report, 13, 19, ts, sony_cal, state, out_samples);
        }
        if (report[0] == 0x11 && report.size() >= 27) {
            const u64 ts = AdvanceTimestampU16(ReadU16LE(report, 12), 16000ULL, 3ULL,
                                               host_timestamp_ns, state);
            return ParseSonySample(report, 15, 21, ts, sony_cal, state, out_samples);
        }
        return 0;
    }
    case ControllerProtocol::SteamDeck: {
        if (report.size() == 65 && report[0] == 0x00) {
            report = report.subspan(1);
        }
        if (report.size() < 64 || report[0] != 0x01 || report[1] != 0x00 || report[2] != 0x09 ||
            report[3] != 0x40) {
            return 0;
        }
        state.timestamp_ns = host_timestamp_ns;
        return ParseValveSample(report, 24, 30, host_timestamp_ns, state, out_samples);
    }
    case ControllerProtocol::SteamController: {
        if (report.size() == 65 && report[0] == 0x00) {
            report = report.subspan(1);
        }
        if (report.size() < 40 || report[0] != 0x01 || report[1] != 0x00 || report[2] != 0x01) {
            return 0;
        }
        state.timestamp_ns = host_timestamp_ns;
        return ParseValveSample(report, 28, 34, host_timestamp_ns, state, out_samples);
    }
    case ControllerProtocol::SteamControllerTriton: {
        if (report[0] == 0x00 && report.size() >= 43 && IsTritonReportId(report[1])) {
            report = report.subspan(1);
        }
        if (report.size() < 42 || !IsTritonReportId(report[0])) {
            return 0;
        }
        const u32 hw_ts = ReadU32LE(report, 26);
        u64 ts = host_timestamp_ns;
        if (hw_ts != 0 && (!state.has_hw_timestamp || hw_ts != state.last_hw_timestamp_u32)) {
            ts = AdvanceTimestampU32(hw_ts, 1000ULL, 1ULL, host_timestamp_ns, state);
        } else {
            state.timestamp_ns = host_timestamp_ns;
        }
        return ParseValveSample(report, 30, 36, ts, state, out_samples);
    }
    case ControllerProtocol::SwitchPro:
    case ControllerProtocol::SwitchJoyConLeft:
    case ControllerProtocol::SwitchJoyConRight: {
        if (report[0] != 0x30 || report.size() < 49) {
            return 0;
        }
        const auto imu_bytes = report.subspan(13, 36);
        if (std::ranges::all_of(imu_bytes, [](u8 b) { return b == 0; })) {
            ++state.consecutive_zero_imu_reports;
            return 0;
        }
        state.consecutive_zero_imu_reports = 0;

        std::array<u64, 3> sample_timestamps{};
        if (state.timestamp_ns == 0) {
            const u64 first_ts = host_timestamp_ns >= 2 * SwitchSampleIntervalNs
                                     ? host_timestamp_ns - 2 * SwitchSampleIntervalNs
                                     : 0;
            sample_timestamps = {first_ts, first_ts + SwitchSampleIntervalNs,
                                 first_ts + 2 * SwitchSampleIntervalNs};
        } else {
            const u64 prev_ts = state.timestamp_ns;
            if (host_timestamp_ns > prev_ts) {
                const u64 gap_ns = host_timestamp_ns - prev_ts;
                if (gap_ns > SwitchMaxReportGapNs) {
                    const u64 first_ts = host_timestamp_ns >= 2 * SwitchSampleIntervalNs
                                             ? host_timestamp_ns - 2 * SwitchSampleIntervalNs
                                             : 0;
                    sample_timestamps = {first_ts, first_ts + SwitchSampleIntervalNs,
                                         host_timestamp_ns};
                } else if (gap_ns >= 3 * MinSwitchSampleStepNs) {
                    sample_timestamps = {prev_ts + gap_ns / 3, prev_ts + (gap_ns * 2) / 3,
                                         host_timestamp_ns};
                } else {
                    sample_timestamps = {prev_ts + MinSwitchSampleStepNs,
                                         prev_ts + 2 * MinSwitchSampleStepNs,
                                         prev_ts + 3 * MinSwitchSampleStepNs};
                }
            } else {
                sample_timestamps = {prev_ts + MinSwitchSampleStepNs,
                                     prev_ts + 2 * MinSwitchSampleStepNs,
                                     prev_ts + 3 * MinSwitchSampleStepNs};
            }
        }

        const bool is_right = protocol == ControllerProtocol::SwitchJoyConRight;
        constexpr std::array<std::size_t, 3> SampleOffsets{13, 25, 37};
        for (std::size_t i = 0; i < 3; ++i) {
            const std::size_t off = SampleOffsets[i];
            const f32 ax = static_cast<f32>(ReadS16LE(report, off)) * SwitchAccelScale;
            const f32 ay = static_cast<f32>(ReadS16LE(report, off + 2)) * SwitchAccelScale;
            const f32 az = static_cast<f32>(ReadS16LE(report, off + 4)) * SwitchAccelScale;
            const f32 gx = static_cast<f32>(ReadS16LE(report, off + 6)) * SwitchGyroScale;
            const f32 gy = static_cast<f32>(ReadS16LE(report, off + 8)) * SwitchGyroScale;
            const f32 gz = static_cast<f32>(ReadS16LE(report, off + 10)) * SwitchGyroScale;
            const u64 sample_ts = sample_timestamps[i];
            if (is_right) {
                out_samples[i] = SteamGyroSample{
                    .accel = {ay, -az, -ax},
                    .gyro = {gy, -gz, -gx},
                    .timestamp_ns = sample_ts,
                };
            } else {
                out_samples[i] = SteamGyroSample{
                    .accel = {-ay, az, -ax},
                    .gyro = {-gy, gz, -gx},
                    .timestamp_ns = sample_ts,
                };
            }
        }
        state.timestamp_ns = sample_timestamps[2];
        return 3;
    }
    case ControllerProtocol::None:
        return 0;
    }
    return 0;
}

std::array<u8, 65> BuildValveEnableImuFeatureReport() {
    std::array<u8, 65> report{};
    report[0] = 0x00;
    report[1] = 0x87;
    report[2] = 0x03;
    report[3] = 0x30;
    report[4] = 0x18;
    report[5] = 0x00;
    return report;
}

std::array<u8, 49> BuildSwitchEnableImuReport(u8 packet_counter) {
    std::array<u8, 49> report{};
    report[0] = 0x01; // RUMBLE_AND_SUBCMD
    report[1] = static_cast<u8>(packet_counter & 0x0F);
    // Neutral rumble payload so waking the IMU never triggers vibration.
    report[2] = 0x00;
    report[3] = 0x01;
    report[4] = 0x40;
    report[5] = 0x40;
    report[6] = 0x00;
    report[7] = 0x01;
    report[8] = 0x40;
    report[9] = 0x40;
    report[10] = 0x40; // ENABLE_IMU
    report[11] = 0x01; // enable
    return report;
}

bool IsGenericDesktopKeyboardOrMouseDescriptor(std::span<const u8> desc) {
    return desc.size() >= 4 && desc[0] == 0x05 && desc[1] == 0x01 && desc[2] == 0x09 &&
           (desc[3] == 0x02 || desc[3] == 0x06);
}

std::optional<SteamGyroSample> ConvertEvdevImuSample(u16 vendor_id,
                                                     [[maybe_unused]] u16 product_id,
                                                     const std::array<s32, 3>& raw_accel,
                                                     const std::array<s32, 3>& accel_res,
                                                     const std::array<s32, 3>& raw_gyro,
                                                     const std::array<s32, 3>& gyro_res,
                                                     u64 timestamp_ns) {
    if (raw_accel[0] == 0 && raw_accel[1] == 0 && raw_accel[2] == 0 && raw_gyro[0] == 0 &&
        raw_gyro[1] == 0 && raw_gyro[2] == 0) {
        return std::nullopt;
    }

    std::array<f32, 3> accel{};
    std::array<f32, 3> gyro{};
    for (std::size_t i = 0; i < 3; ++i) {
        const f32 counts_per_g = accel_res[i] > 0 ? static_cast<f32>(accel_res[i]) : 8192.0f;
        const f32 counts_per_deg_s = gyro_res[i] > 0 ? static_cast<f32>(gyro_res[i]) : 16.0f;
        accel[i] = (static_cast<f32>(raw_accel[i]) / counts_per_g) * GravityConstant;
        gyro[i] = (static_cast<f32>(raw_gyro[i]) / counts_per_deg_s) * DegToRad;
    }

    if (vendor_id == NintendoVendorId) {
        // Linux hid-nintendo already negates Y and Z on the right Joy-Con (0x2007) before emitting
        // evdev events, so all Nintendo devices share this transform.
        return SteamGyroSample{
            .accel = {-accel[1], accel[2], -accel[0]},
            .gyro = {-gyro[1], gyro[2], -gyro[0]},
            .timestamp_ns = timestamp_ns,
        };
    }

    return SteamGyroSample{
        .accel = accel,
        .gyro = gyro,
        .timestamp_ns = timestamp_ns,
    };
}

std::string NormalizeDeviceIdentifier(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (ch == ':' || ch == '-' || ch == '_' || std::isspace(u) != 0) {
            continue;
        }
        if (std::isalnum(u) != 0) {
            out.push_back(static_cast<char>(std::tolower(u)));
        }
    }
    return out;
}

bool MatchesPhysicalInstance(u64 steam_handle, std::string_view target_serial,
                             std::string_view device_unique_id) {
    const std::string norm_uid = NormalizeDeviceIdentifier(device_unique_id);
    if (norm_uid.empty()) {
        return false;
    }
    const std::string norm_serial = NormalizeDeviceIdentifier(target_serial);
    if (!norm_serial.empty() && norm_serial == norm_uid) {
        return true;
    }
    if (steam_handle != 0 && !norm_uid.empty() && norm_uid.size() <= 16) {
        u64 parsed = 0;
        bool all_hex = true;
        for (const char ch : norm_uid) {
            if (std::isxdigit(static_cast<unsigned char>(ch)) == 0) {
                all_hex = false;
                break;
            }
            const u64 digit =
                static_cast<u64>(ch >= '0' && ch <= '9' ? ch - '0' : (ch - 'a') + 10);
            parsed = (parsed << 4) | digit;
        }
        if (all_hex) {
            if (parsed == steam_handle) {
                return true;
            }
            if (norm_uid.size() == 12) {
                u64 reversed = 0;
                for (int i = 0; i < 6; ++i) {
                    reversed = (reversed << 8) | ((parsed >> (i * 8)) & 0xFFULL);
                }
                if (reversed == steam_handle) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool ParseWinHidPathIds(std::string_view lower_path, u16& out_vid, u16& out_pid) {
    const auto parse_token = [&](std::string_view prefix1, std::string_view prefix2,
                                 u16& out) -> bool {
        std::size_t pos = lower_path.find(prefix1);
        std::size_t value_start = pos != std::string_view::npos ? pos + prefix1.size() : 0;
        if (pos == std::string_view::npos) {
            pos = lower_path.find(prefix2);
            if (pos == std::string_view::npos) {
                return false;
            }
            value_start = pos + prefix2.size();
        }
        std::size_t end = value_start;
        while (end < lower_path.size() &&
               std::isxdigit(static_cast<unsigned char>(lower_path[end])) != 0) {
            ++end;
        }
        if (end == value_start) {
            return false;
        }
        const std::size_t start = end - std::min<std::size_t>(end - value_start, 4);
        u16 parsed = 0;
        for (std::size_t i = start; i < end; ++i) {
            const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(lower_path[i])));
            const u16 digit =
                static_cast<u16>(ch >= '0' && ch <= '9' ? ch - '0' : (ch - 'a') + 10);
            parsed = static_cast<u16>((parsed << 4) | digit);
        }
        out = parsed;
        return true;
    };

    u16 vid = 0;
    u16 pid = 0;
    if (!parse_token("vid_", "vid&", vid) || !parse_token("pid_", "pid&", pid)) {
        return false;
    }
    out_vid = vid;
    out_pid = pid;
    return true;
}

std::optional<std::size_t> SelectPhysicalCandidate(const SteamInputGyroReader::Target& target,
                                                   std::span<const CandidateDevice> candidates) {
    if (candidates.empty()) {
        return std::nullopt;
    }

    const auto physical_key_of = [](const CandidateDevice& candidate) -> std::string_view {
        return candidate.physical_key.empty() ? candidate.path : candidate.physical_key;
    };

    std::unordered_set<std::string_view> matched_keys;
    std::vector<std::size_t> matched_indices;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (MatchesPhysicalInstance(target.steam_handle, target.serial, candidates[i].unique_id)) {
            matched_keys.insert(physical_key_of(candidates[i]));
            matched_indices.push_back(i);
        }
    }

    if (matched_keys.size() == 1) {
        for (const std::size_t i : matched_indices) {
            if (candidates[i].accessible && !candidates[i].claimed) {
                return i;
            }
        }
        return std::nullopt;
    }
    if (matched_keys.size() > 1) {
        return std::nullopt;
    }

    std::unordered_set<std::string_view> all_keys;
    for (const auto& candidate : candidates) {
        all_keys.insert(physical_key_of(candidate));
    }
    if (all_keys.size() != 1) {
        return std::nullopt;
    }

    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].accessible && !candidates[i].claimed) {
            return i;
        }
    }
    return std::nullopt;
}

} // namespace InputCommon::SteamInputGyro

namespace InputCommon {

SteamInputGyroReader::~SteamInputGyroReader() {
    Stop();
}

bool SteamInputGyroReader::Start(const Target& target, SampleCallback callback) {
    if (IsActiveFor(target)) {
        return true;
    }
    Stop();

    const auto protocol = SteamInputGyro::ClassifyController(
        target.vendor_id, target.product_id, target.gamepad_type);
    if (protocol == SteamInputGyro::ControllerProtocol::None && !target.allow_unmatched_fallback) {
#ifdef __linux__
        if (!SteamInputGyro::HasMatchingEvdevImu(target, protocol)) {
            return false;
        }
#else
        return false;
#endif
    }

#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
    const bool available = SteamInputGyro::HasAvailableImuDevice(target, protocol);
#else
    const bool available = false;
#endif

    {
        std::scoped_lock lock{target_mutex};
        current_target = target;
    }
    stop_requested.store(false, std::memory_order_release);
    attached.store(available, std::memory_order_release);
    running.store(true, std::memory_order_release);

#ifdef _WIN32
    {
        std::scoped_lock lock{stop_event_mutex};
        stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
#endif

    worker = std::thread([this, target, cb = std::move(callback)]() mutable {
        Run(target, std::move(cb));
    });
    return true;
}

void SteamInputGyroReader::RequestStop() {
    stop_requested.store(true, std::memory_order_release);
#ifdef _WIN32
    std::scoped_lock lock{stop_event_mutex};
    if (stop_event != nullptr) {
        SetEvent(static_cast<HANDLE>(stop_event));
    }
#endif
}

void SteamInputGyroReader::Stop() {
    RequestStop();
    if (worker.joinable()) {
        worker.join();
    }
#ifdef _WIN32
    {
        std::scoped_lock lock{stop_event_mutex};
        if (stop_event != nullptr) {
            CloseHandle(static_cast<HANDLE>(stop_event));
            stop_event = nullptr;
        }
    }
#endif
    running.store(false, std::memory_order_release);
    attached.store(false, std::memory_order_release);
    std::scoped_lock lock{target_mutex};
    current_target = {};
}

void SteamInputGyroReader::Run(Target target, SampleCallback callback) {
    Common::SetCurrentThreadName("SteamInputGyro");
    const auto protocol = SteamInputGyro::ClassifyController(
        target.vendor_id, target.product_id, target.gamepad_type);

#ifdef __linux__
    bool prefer_evdev = SteamInputGyro::PreferEvdevFirst(protocol);
    const bool allow_hidraw = protocol != SteamInputGyro::ControllerProtocol::None ||
                              target.allow_unmatched_fallback;
    while (!stop_requested.load(std::memory_order_relaxed)) {
        if (prefer_evdev) {
            const bool evdev_worked = SteamInputGyro::TryReadEvdev(
                target, protocol, allow_hidraw, stop_requested, attached, callback);
            if (stop_requested.load(std::memory_order_relaxed)) {
                break;
            }
            if (!evdev_worked && allow_hidraw) {
                prefer_evdev = false;
                continue;
            }
        } else if (allow_hidraw) {
            const bool hidraw_worked = SteamInputGyro::TryReadHidraw(
                target, protocol, stop_requested, attached, callback);
            if (stop_requested.load(std::memory_order_relaxed)) {
                break;
            }
            if (!hidraw_worked) {
                prefer_evdev = SteamInputGyro::PreferEvdevFirst(protocol);
            }
        } else {
            attached.store(false, std::memory_order_release);
        }
        SteamInputGyro::SleepInterruptible(SteamInputGyro::ReaderRetryInterval, stop_requested);
    }
#elif defined(_WIN32)
    while (!stop_requested.load(std::memory_order_relaxed)) {
        HANDLE evt = nullptr;
        {
            std::scoped_lock lock{stop_event_mutex};
            evt = static_cast<HANDLE>(stop_event);
        }
        (void)SteamInputGyro::TryReadWin32Hid(target, protocol, evt, stop_requested, attached,
                                              callback);
        if (stop_requested.load(std::memory_order_relaxed)) {
            break;
        }
        if (evt != nullptr) {
            WaitForSingleObject(evt, 1000);
        } else {
            std::this_thread::sleep_for(SteamInputGyro::ReaderRetryInterval);
        }
    }
#elif defined(__APPLE__)
    while (!stop_requested.load(std::memory_order_relaxed)) {
        (void)SteamInputGyro::TryReadSdlHid(target, protocol, stop_requested, attached, callback);
        if (stop_requested.load(std::memory_order_relaxed)) {
            break;
        }
        constexpr auto Step = std::chrono::milliseconds{50};
        auto remaining = std::chrono::milliseconds{1000};
        while (remaining.count() > 0 && !stop_requested.load(std::memory_order_relaxed)) {
            const auto slice = std::min(remaining, Step);
            std::this_thread::sleep_for(slice);
            remaining -= slice;
        }
    }
#else
    (void)protocol;
    (void)callback;
#endif
    attached.store(false, std::memory_order_release);
    running.store(false, std::memory_order_release);
}

} // namespace InputCommon
