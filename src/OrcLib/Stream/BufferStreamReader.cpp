//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "Stream/BufferStreamReader.h"

#include <algorithm>
#include <limits>

#include "Log/Log.h"

namespace Orc {
namespace Stream {

BufferStreamReader::BufferStreamReader(BufferView buffer)
    : m_buffer(buffer)
    , m_position(0)
{
}

size_t BufferStreamReader::Read(BufferSpan output, std::error_code& ec)
{
    if (m_position >= m_buffer.size())
    {
        return 0;
    }

    const size_t available = m_buffer.size() - static_cast<size_t>(m_position);
    const size_t processed = std::min(output.size(), available);
    std::copy_n(m_buffer.data() + static_cast<size_t>(m_position), processed, output.data());
    m_position += processed;
    return processed;
}

uint64_t BufferStreamReader::Seek(SeekDirection direction, int64_t value, std::error_code& ec)
{
    int64_t origin = 0;
    switch (direction)
    {
        case SeekDirection::kBegin:
            origin = 0;
            break;
        case SeekDirection::kCurrent:
            origin = static_cast<int64_t>(m_position);
            break;
        case SeekDirection::kEnd:
            origin = static_cast<int64_t>(m_buffer.size());
            break;
        default:
            Log::Debug("Failed to seek buffer reader: invalid seek direction");
            ec = std::make_error_code(std::errc::invalid_argument);
            return m_position;
    }

    // Overflow-safe check of 'origin + value' against [0, INT64_MAX]: 'origin' is never negative
    if (value < -origin || (value > 0 && value > std::numeric_limits<int64_t>::max() - origin))
    {
        Log::Debug("Failed to seek buffer reader to {} from {}: out of range", value, origin);
        ec = std::make_error_code(std::errc::invalid_seek);
        return m_position;
    }

    m_position = static_cast<uint64_t>(origin + value);
    return m_position;
}

}  // namespace Stream
}  // namespace Orc
