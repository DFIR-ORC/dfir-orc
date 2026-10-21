//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include <memory>

#include "Utils/AtomicSharedPtr.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace Orc::Test {
TEST_CLASS(AtomicSharedPtrTest)
{
public:
    TEST_METHOD(DefaultIsNull)
    {
        AtomicSharedPtr<int> slot;
        Assert::IsTrue(slot.load() == nullptr);
    }

    TEST_METHOD(StoreThenLoad)
    {
        AtomicSharedPtr<int> slot;
        std::shared_ptr<int> value = std::make_shared<int>(42);
        slot.store(value, std::memory_order_release);

        std::shared_ptr<int> loaded = slot.load(std::memory_order_acquire);
        Assert::IsTrue(loaded == value);
        Assert::AreEqual(42, *loaded);
    }

    TEST_METHOD(ExchangeReturnsPrevious)
    {
        std::shared_ptr<int> first = std::make_shared<int>(1);
        std::shared_ptr<int> second = std::make_shared<int>(2);
        AtomicSharedPtr<int> slot(first);

        std::shared_ptr<int> previous = slot.exchange(second, std::memory_order_acq_rel);
        Assert::IsTrue(previous == first);
        Assert::IsTrue(slot.load() == second);
    }

    TEST_METHOD(LoadedCopyOutlivesReplacement)
    {
        AtomicSharedPtr<int> slot(std::make_shared<int>(7));
        std::shared_ptr<int> loaded = slot.load();
        std::weak_ptr<int> watcher = loaded;

        slot.store(std::make_shared<int>(8));
        Assert::IsFalse(watcher.expired());
        Assert::AreEqual(7, *loaded);

        loaded.reset();
        Assert::IsTrue(watcher.expired());
    }
};
}  // namespace Orc::Test
