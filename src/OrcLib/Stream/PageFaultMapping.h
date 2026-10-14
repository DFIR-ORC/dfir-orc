//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#pragma once

#include <cstdint>
#include <memory>
#include <system_error>
#include <vector>

#include "Utils/BufferView.h"
#include "Utils/Result.h"

#pragma managed(push, off)

namespace Orc {

class ByteStream;

//
// Maps a stream into one contiguous range of memory read on first access, for consumers which want the content as
// memory (YARA, PE parsing) without loading it whole. The range is only reserved: an access to a window not read yet
// raises an access violation that a vectored exception handler turns into a read of that window. Past the memory
// budget the windows read first are released, a later access reads them again.
//
// The mapping owns the reads of the stream (it moves its file pointer) until it is destroyed.
//
// BEWARE: a debugger reports each window read as a first chance access violation.
//
class PageFaultMapping final
{
public:
    // 'windowSize' is rounded up to the allocation granularity. The budget holds at least two windows: an access can
    // span two windows, both must stay to complete it.
    static Result<std::unique_ptr<PageFaultMapping>>
    Create(std::shared_ptr<ByteStream> stream, size_t windowSize, size_t memoryBudget);

    ~PageFaultMapping();

    PageFaultMapping(const PageFaultMapping&) = delete;
    PageFaultMapping& operator=(const PageFaultMapping&) = delete;

    BufferView Data() const;

    // Bytes the stream failed to read, left as zeroes, and the first error
    uint64_t UnreadableBytes() const;
    std::error_code FirstReadError() const;

    // End of the data read: the size, unless the stream ended before it and the rest of the mapping is zeroes
    uint64_t DataEnd() const;

    // Entry point of the exception handler, under its lock: true when 'address' is in a window not read yet which is
    // now readable, so the faulting access can be retried
    bool OnReadFault(uintptr_t address);

private:
    PageFaultMapping(
        std::shared_ptr<ByteStream> stream,
        uint8_t* base,
        uint64_t size,
        size_t windowSize,
        size_t maxWindows);

    bool ReadWindow(size_t index);
    void ReleaseOldestWindow();

    std::shared_ptr<ByteStream> m_stream;
    uint8_t* m_base;
    uint64_t m_size;
    size_t m_windowSize;

    std::vector<bool> m_isRead;
    std::vector<bool> m_isUnreadable;  // failed at least once: its bytes are already in m_unreadableBytes

    // The windows read, oldest first, in a ring allocated up front: the exception handler does not allocate for it
    std::vector<size_t> m_readOrder;
    size_t m_readOrderStart;
    size_t m_readOrderCount;

    uint64_t m_unreadableBytes;
    std::error_code m_firstReadError;
    uint64_t m_dataEnd;  // lowered to where a read found the end of the data: no read past it
};

}  // namespace Orc

#pragma managed(pop)
