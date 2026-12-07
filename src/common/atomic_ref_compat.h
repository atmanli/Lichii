// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#ifndef __cpp_lib_atomic_ref
#include <type_traits>

// Old libc++ (including NDK r28c) lacks atomic_ref. Provide only the integral
// operations used here; do not advertise this subset via the library feature macro.
namespace std {

template <typename T>
struct atomic_ref {
    static_assert(is_integral_v<T> && !is_same_v<remove_cv_t<T>, bool>);
    static constexpr bool is_always_lock_free = __atomic_always_lock_free(sizeof(T), nullptr);

    explicit atomic_ref(T& value) noexcept : value{value} {}

    T load(memory_order order = memory_order_seq_cst) const noexcept {
        return __atomic_load_n(&value, static_cast<int>(order));
    }

    void store(T desired, memory_order order = memory_order_seq_cst) const noexcept {
        __atomic_store_n(&value, desired, static_cast<int>(order));
    }

    T fetch_add(T operand, memory_order order = memory_order_seq_cst) const noexcept {
        return __atomic_fetch_add(&value, operand, static_cast<int>(order));
    }

    bool compare_exchange_strong(T& expected, T desired,
                                 memory_order order = memory_order_seq_cst) const noexcept {
        const auto failure = order == memory_order_acq_rel   ? memory_order_acquire
                             : order == memory_order_release ? memory_order_relaxed
                                                             : order;
        return __atomic_compare_exchange_n(&value, &expected, desired, false,
                                           static_cast<int>(order), static_cast<int>(failure));
    }

private:
    T& value;
};

} // namespace std
#endif
