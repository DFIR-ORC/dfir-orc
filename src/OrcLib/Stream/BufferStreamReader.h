//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#pragma once

#include "Stream/StreamReader.h"
#include "Utils/BufferView.h"

namespace Orc {
namespace Stream {

// A StreamReader over a buffer it does not own: the buffer must outlive the reader
class BufferStreamReader final : public StreamReader
{
public:
    explicit BufferStreamReader(BufferView buffer);

    // A read at or past the end returns 0 bytes, not an error
    size_t Read(BufferSpan output, std::error_code& ec) override;

    // The position can be set past the end, not before the start
    uint64_t Seek(SeekDirection direction, int64_t value, std::error_code& ec) override;

private:
    BufferView m_buffer;
    uint64_t m_position;
};

}  // namespace Stream

using BufferStreamReader = Stream::BufferStreamReader;

}  // namespace Orc
