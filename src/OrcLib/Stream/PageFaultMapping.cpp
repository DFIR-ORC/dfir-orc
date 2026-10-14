//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Stream/PageFaultMapping.h"

#include <algorithm>
#include <limits>

#include "ByteStream.h"
#include "CriticalSection.h"
#include "Log/Log.h"
#include "Text/Fmt/std_error_code.h"
#include "Utils/Round.h"

using namespace Orc;

namespace {

// Guards the mapping list, the handler registration and every window read. Namespace scope on purpose: no thread
// safe static initialization is needed (not available with the XP toolset). Recursive, so a stream read under it
// can fault in another mapping.
CriticalSection g_lock;
std::vector<PageFaultMapping*> g_mappings;
PVOID g_handler = nullptr;

size_t GetAllocationGranularity()
{
    SYSTEM_INFO info = {};
    GetSystemInfo(&info);
    return info.dwAllocationGranularity;
}

// Only the reads of a mapped window not read yet are handled. A write, an execution or a fault elsewhere goes on to
// the next handler (YARA's own __except catches the accesses out of its block).
LONG CALLBACK OnException(PEXCEPTION_POINTERS info)
{
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const bool isRead = record.ExceptionInformation[0] == 0;  // 1 is a write, 8 an execution
    if (!isRead)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const uintptr_t address = static_cast<uintptr_t>(record.ExceptionInformation[1]);

    ScopedLock lock(g_lock);
    for (PageFaultMapping* mapping : g_mappings)
    {
        if (mapping->OnReadFault(address))
        {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

std::error_code Register(PageFaultMapping& mapping)
{
    ScopedLock lock(g_lock);

    if (g_handler == nullptr)
    {
        // First in the chain: before any frame based handler, a window read is invisible to the code that faulted
        g_handler = AddVectoredExceptionHandler(1, OnException);
        if (g_handler == nullptr)
        {
            auto ec = LastWin32Error();
            Log::Debug("Failed AddVectoredExceptionHandler [{}]", ec);
            return ec;
        }
    }

    g_mappings.push_back(&mapping);
    return {};
}

void Unregister(PageFaultMapping& mapping)
{
    ScopedLock lock(g_lock);

    g_mappings.erase(std::remove(std::begin(g_mappings), std::end(g_mappings), &mapping), std::end(g_mappings));
    if (g_mappings.empty() && g_handler != nullptr)
    {
        RemoveVectoredExceptionHandler(g_handler);
        g_handler = nullptr;
    }
}

// Bytes of the window at 'offset' which hold data: none past the end of the data
size_t DataLengthInWindow(uint64_t dataEnd, uint64_t offset, size_t length)
{
    if (dataEnd <= offset)
    {
        return 0;
    }

    return static_cast<size_t>(std::min<uint64_t>(length, dataEnd - offset));
}

}  // namespace

Result<std::unique_ptr<PageFaultMapping>>
PageFaultMapping::Create(std::shared_ptr<ByteStream> stream, size_t windowSize, size_t memoryBudget)
{
    if (stream == nullptr)
    {
        Log::Debug("Failed to map stream: no stream");
        return std::make_error_code(std::errc::invalid_argument);
    }

    const uint64_t size = stream->GetSize();
    if (size == 0)
    {
        Log::Debug("Failed to map stream: empty stream");
        return std::make_error_code(std::errc::invalid_argument);
    }

    const size_t granularity = GetAllocationGranularity();
    if (size > std::numeric_limits<size_t>::max() - granularity)
    {
        Log::Debug("Failed to map stream: too large for the address space (size: {})", size);
        return std::make_error_code(std::errc::value_too_large);
    }

    windowSize = RoundUp(std::max(windowSize, granularity), granularity);
    const size_t maxWindows = std::max<size_t>(2, memoryBudget / windowSize);

    // A large stream may not find that much contiguous address space, above all in a 32 bits process
    const size_t reservedSize = RoundUp(static_cast<size_t>(size), granularity);
    auto base = static_cast<uint8_t*>(VirtualAlloc(nullptr, reservedSize, MEM_RESERVE, PAGE_NOACCESS));
    if (base == nullptr)
    {
        auto ec = LastWin32Error();
        Log::Debug("Failed to reserve memory to map stream (size: {}) [{}]", size, ec);
        return ec;
    }

    std::unique_ptr<PageFaultMapping> mapping(
        new PageFaultMapping(std::move(stream), base, size, windowSize, maxWindows));

    auto ec = ::Register(*mapping);
    if (ec)
    {
        Log::Debug("Failed to register stream mapping [{}]", ec);
        return ec;
    }

    return mapping;
}

PageFaultMapping::PageFaultMapping(
    std::shared_ptr<ByteStream> stream,
    uint8_t* base,
    uint64_t size,
    size_t windowSize,
    size_t maxWindows)
    : m_stream(std::move(stream))
    , m_base(base)
    , m_size(size)
    , m_windowSize(windowSize)
    , m_isRead(static_cast<size_t>((size + windowSize - 1) / windowSize), false)
    , m_isUnreadable(m_isRead.size(), false)
    , m_readOrder(maxWindows)
    , m_readOrderStart(0)
    , m_readOrderCount(0)
    , m_unreadableBytes(0)
    , m_firstReadError()
    , m_dataEnd(size)
{
}

PageFaultMapping::~PageFaultMapping()
{
    ::Unregister(*this);

    if (!VirtualFree(m_base, 0, MEM_RELEASE))
    {
        Log::Debug("Failed to release stream mapping [{}]", LastWin32Error());
    }
}

BufferView PageFaultMapping::Data() const
{
    return BufferView(m_base, static_cast<size_t>(m_size));
}

uint64_t PageFaultMapping::UnreadableBytes() const
{
    ScopedLock lock(g_lock);
    return m_unreadableBytes;
}

std::error_code PageFaultMapping::FirstReadError() const
{
    ScopedLock lock(g_lock);
    return m_firstReadError;
}

uint64_t PageFaultMapping::DataEnd() const
{
    ScopedLock lock(g_lock);
    return m_dataEnd;
}

bool PageFaultMapping::OnReadFault(uintptr_t address)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(m_base);
    if (address < base || address - base >= m_size)
    {
        return false;
    }

    const size_t index = (address - base) / m_windowSize;
    if (m_isRead[index])
    {
        // Read by another thread while this one waited for the lock: the access can be retried
        return true;
    }

    while (m_readOrderCount >= m_readOrder.size())
    {
        ReleaseOldestWindow();
    }

    return ReadWindow(index);
}

// Commits the window and fills it from the stream. A failed read leaves zeroes, counted as unreadable: the faulting
// access cannot fail, the consumer gets the window as read.
bool PageFaultMapping::ReadWindow(size_t index)
{
    const uint64_t offset = static_cast<uint64_t>(index) * m_windowSize;
    const size_t length = static_cast<size_t>(std::min<uint64_t>(m_windowSize, m_size - offset));
    uint8_t* window = m_base + offset;

    if (VirtualAlloc(window, length, MEM_COMMIT, PAGE_READWRITE) == nullptr)
    {
        // Without memory the access cannot be satisfied: it goes on as a plain access violation
        auto ec = LastWin32Error();
        Log::Debug("Failed to commit stream mapping window (offset: {:#x}) [{}]", offset, ec);
        return false;
    }

    // Past the end of the data the window stays zeroes, without a read
    const size_t dataLength = ::DataLengthInWindow(m_dataEnd, offset, length);
    size_t filled = 0;
    HRESULT hr = S_OK;
    if (dataLength != 0)
    {
        hr = m_stream->SetFilePointer(offset, FILE_BEGIN, nullptr);
    }

    while (SUCCEEDED(hr) && filled < dataLength)
    {
        ULONGLONG bytesRead = 0;
        hr = m_stream->Read(window + filled, dataLength - filled, &bytesRead);
        if (SUCCEEDED(hr) && bytesRead == 0)
        {
            // A stream holding less than its size (a corrupt or forged size, a truncated image): zeroes up to its size
            m_dataEnd = offset + filled;
            Log::Debug("Stream to map ends before its size (end: {:#x}, size: {})", m_dataEnd, m_size);
            break;
        }

        filled += static_cast<size_t>(bytesRead);
    }

    const size_t readable = ::DataLengthInWindow(m_dataEnd, offset, length);
    if (filled < readable)
    {
        if (!m_firstReadError)
        {
            m_firstReadError = SystemError(hr);
        }

        // A window released and read again would be counted twice
        if (!m_isUnreadable[index])
        {
            m_isUnreadable[index] = true;
            m_unreadableBytes += readable - filled;
        }

        Log::Debug(
            "Failed to read stream mapping window (offset: {:#x}, read: {}/{}) [{}]",
            offset,
            filled,
            readable,
            SystemError(hr));
    }

    // Read only: a write in the mapping is a bug of the consumer, it must fault as one
    DWORD oldProtection = 0;
    if (!VirtualProtect(window, length, PAGE_READONLY, &oldProtection))
    {
        Log::Debug("Failed to protect stream mapping window (offset: {:#x}) [{}]", offset, LastWin32Error());
    }

    m_isRead[index] = true;
    m_readOrder[(m_readOrderStart + m_readOrderCount) % m_readOrder.size()] = index;
    ++m_readOrderCount;
    return true;
}

void PageFaultMapping::ReleaseOldestWindow()
{
    const size_t index = m_readOrder[m_readOrderStart];
    m_readOrderStart = (m_readOrderStart + 1) % m_readOrder.size();
    --m_readOrderCount;

    const uint64_t offset = static_cast<uint64_t>(index) * m_windowSize;
    const size_t length = static_cast<size_t>(std::min<uint64_t>(m_windowSize, m_size - offset));
    if (!VirtualFree(m_base + offset, length, MEM_DECOMMIT))
    {
        Log::Debug("Failed to release stream mapping window (offset: {:#x}) [{}]", offset, LastWin32Error());
    }

    m_isRead[index] = false;
}
