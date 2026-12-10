//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2020 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl
//

#include "stdafx.h"

#include "Log.h"

#include "Utils/AtomicSharedPtr.h"

namespace Orc {
namespace Log {

namespace {

AtomicSharedPtr<Logger>& DefaultLoggerSlot() noexcept
{
    static AtomicSharedPtr<Logger> slot;  // function-local: initialised on first use, thread-safely
    return slot;
}

}  // namespace

std::shared_ptr<Logger> DefaultLogger()
{
    return DefaultLoggerSlot().load(std::memory_order_acquire);
}

void SetDefaultLogger(std::shared_ptr<Logger> instance)
{
    std::shared_ptr<Logger> previous = DefaultLoggerSlot().exchange(std::move(instance), std::memory_order_acq_rel);
    // 'previous' is released here, outside the slot; callers that loaded it keep it alive until they return.
}

SpdlogLogger::Ptr Get(Facility id)
{
    if (auto instance = DefaultLogger())
    {
        return instance->Get(id);
    }

    return {};
}

}  // namespace Log
}  // namespace Orc
