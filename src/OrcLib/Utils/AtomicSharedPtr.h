//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#pragma once

#include <atomic>
#include <memory>
#include <utility>

// AtomicSharedPtr<T>: a shared_ptr slot with atomic load/store/exchange.
//
// std::atomic<std::shared_ptr<T>> is C++20 but the v141_xp toolset is C++17, and the std::atomic_* free functions
// that C++17 offers are deprecated in C++20. So this is the std type when the library has it, otherwise a minimal
// wrapper over the free functions. Once v141_xp is dropped, replace it with std::atomic<std::shared_ptr<T>>.

namespace Orc {

#ifdef __cpp_lib_atomic_shared_ptr

template <typename T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;

#else

template <typename T>
class AtomicSharedPtr
{
public:
    AtomicSharedPtr() noexcept = default;
    AtomicSharedPtr(std::shared_ptr<T> desired) noexcept
        : m_ptr(std::move(desired))
    {
    }

    AtomicSharedPtr(const AtomicSharedPtr&) = delete;
    AtomicSharedPtr& operator=(const AtomicSharedPtr&) = delete;

    std::shared_ptr<T> load(std::memory_order order = std::memory_order_seq_cst) const noexcept
    {
        return std::atomic_load_explicit(&m_ptr, order);
    }

    void store(std::shared_ptr<T> desired, std::memory_order order = std::memory_order_seq_cst) noexcept
    {
        std::atomic_store_explicit(&m_ptr, std::move(desired), order);
    }

    std::shared_ptr<T>
    exchange(std::shared_ptr<T> desired, std::memory_order order = std::memory_order_seq_cst) noexcept
    {
        return std::atomic_exchange_explicit(&m_ptr, std::move(desired), order);
    }

private:
    std::shared_ptr<T> m_ptr;
};

#endif

}  // namespace Orc
