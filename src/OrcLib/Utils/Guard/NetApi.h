//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): DFIR-ORC Team
//

#pragma once

#include "Utils/Guard.h"

#include <lm.h>

namespace Orc {
namespace Guard {

// RAII for a buffer the network management functions allocate (NetUseEnum, NetUseGetInfo, ...), released with
// NetApiBufferFree. Pass data() as the output buffer: it is the LPBYTE* those functions expect.
class NetApiBuffer final : public PointerGuard<BYTE>
{
public:
    NetApiBuffer(BYTE* data = nullptr)
        : PointerGuard<BYTE>(data)
    {
    }

    NetApiBuffer(NetApiBuffer&& o) noexcept = default;

    NetApiBuffer& operator=(NetApiBuffer&& o) noexcept
    {
        if (this == &o)
        {
            return *this;
        }

        Free();
        m_data = o.m_data;
        o.m_data = nullptr;
        return *this;
    }

    ~NetApiBuffer() { Free(); }

private:
    void Free()
    {
        if (m_data == nullptr)
        {
            return;
        }

        const NET_API_STATUS status = ::NetApiBufferFree(m_data);
        if (status != NERR_Success)
        {
            Log::Warn("Failed NetApiBufferFree [{}]", Win32Error(status));
        }

        m_data = nullptr;
    }
};

}  // namespace Guard
}  // namespace Orc
