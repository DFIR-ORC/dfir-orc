//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#pragma once

#include "OrcLib.h"

#include "ByteStreamVisitor.h"

#include <atomic>
#include <cstdint>
#include <memory>

#pragma managed(push, off)

struct IInStream;
struct IStream;
struct ISequentialStream;

namespace Orc {

class OutputSpec;
class CryptoHashStream;

class ByteStreamVisitor;

/**
 * Base class of every stream.
 *
 * Threading contract
 *
 * - Read, Write, SetFilePointer, SetSize, the Open* methods, Close, Clone, CopyTo and ShrinkContext are
 *   one thread at a time per object. Distinct objects may always be used concurrently.
 * - ReadAt and WriteAt never read or change the stream's logical position. Offsets are absolute from
 *   the start of the stream (for SubStream, from the start of its sub-range). When CanReadAt() returns
 *   S_OK, concurrent ReadAt calls on one object are safe with each other. When CanWriteAt() returns
 *   S_OK, concurrent WriteAt calls on disjoint ranges inside the current GetSize() are safe with each
 *   other and with ReadAt on non-overlapping ranges; a WriteAt that extends the stream is a structural
 *   change and is one thread at a time, like SetSize.
 * - A short read at the end of the data is S_OK with fewer bytes; an offset at or past the end is S_OK
 *   with zero bytes. E_NOTIMPL from ReadAt/WriteAt means the stream is not positional; callers that need
 *   a fallback consult CanReadAt()/CanWriteAt() instead of parsing the error.
 * - Reentrancy is only as good as the stream underneath: a delegating stream (SubStream, CacheStream,
 *   TemporaryStream) reports CanReadAt() from its inner stream.
 * - FileStream on a synchronous handle: Windows moves the handle's file pointer on a positional read or
 *   write. So on one FileStream object (directly or through a delegating stream) concurrent sequential
 *   and positional use is unsupported, and after any ReadAt/WriteAt a sequential Read/Write that does
 *   not seek first is unsupported. A sequential phase that precedes positional use is fine.
 * - Close racing any read on the same object is unsupported.
 * - Streams are not copyable: the counters are atomics, and a copy would alias or slice a stream.
 */
class ByteStream
{
    friend class ChainingStream;

protected:
    virtual std::shared_ptr<ByteStream> _GetHashStream();

    STDMETHOD(Read_)
    (__out_bcount_part(cbBytes, *pcbBytesRead) PVOID pBuffer, __in ULONGLONG cbBytes, __out_opt PULONGLONG pcbBytesRead)
        PURE;

    STDMETHOD(Write_)
    (__in_bcount(cbBytes) const PVOID pBuffer, __in ULONGLONG cbBytes, __out_opt PULONGLONG pcbBytesWritten) PURE;

    // Positional hooks. The public ReadAt/WriteAt wrappers always pass a non-null count pointer. The
    // defaults make a stream "not positional"; an override must also return S_OK from CanReadAt/CanWriteAt.
    STDMETHOD(ReadAt_)
    (__in ULONG64 offset,
     __out_bcount_part(cbBytes, *pcbBytesRead) PVOID pBuffer,
     __in ULONGLONG cbBytes,
     __out PULONGLONG pcbBytesRead)
    {
        DBG_UNREFERENCED_PARAMETER(offset);
        DBG_UNREFERENCED_PARAMETER(pBuffer);
        DBG_UNREFERENCED_PARAMETER(cbBytes);
        *pcbBytesRead = 0;
        return E_NOTIMPL;
    }

    STDMETHOD(WriteAt_)
    (__in ULONG64 offset,
     __in_bcount(cbBytes) const PVOID pBuffer,
     __in ULONGLONG cbBytes,
     __out PULONGLONG pcbBytesWritten)
    {
        DBG_UNREFERENCED_PARAMETER(offset);
        DBG_UNREFERENCED_PARAMETER(pBuffer);
        DBG_UNREFERENCED_PARAMETER(cbBytes);
        *pcbBytesWritten = 0;
        return E_NOTIMPL;
    }

public:
    ByteStream()
        : m_readCount(0)
        , m_totalRead(0)
        , m_writeCount(0)
        , m_totalWritten(0)
    {
    }

    ByteStream(const ByteStream&) = delete;
    ByteStream& operator=(const ByteStream&) = delete;

    virtual ~ByteStream();

    virtual void Accept(ByteStreamVisitor& visitor) { return visitor.Visit(*this); };

    STDMETHOD(IsOpen)() PURE;
    STDMETHOD(CanRead)() PURE;
    STDMETHOD(CanWrite)() PURE;
    STDMETHOD(CanSeek)() PURE;

    // S_OK when ReadAt_/WriteAt_ are implemented and honour the threading contract above.
    STDMETHOD(CanReadAt)() { return S_FALSE; }
    STDMETHOD(CanWriteAt)() { return S_FALSE; }

    HRESULT Read(
        __out_bcount_part(cbBytes, *pcbBytesRead) PVOID pBuffer,
        __in ULONGLONG cbBytes,
        __out_opt PULONGLONG pcbBytesRead)
    {
        uint64_t read = 0;
        const auto hr = Read_(pBuffer, cbBytes, &read);
        if (pcbBytesRead)
        {
            *pcbBytesRead = read;
        }

        m_readCount.fetch_add(1, std::memory_order_relaxed);
        m_totalRead.fetch_add(read, std::memory_order_relaxed);
        return hr;
    }

    // Positional read: see the threading contract. Never touches the logical position.
    HRESULT ReadAt(
        __in ULONG64 offset,
        __out_bcount_part(cbBytes, *pcbBytesRead) PVOID pBuffer,
        __in ULONGLONG cbBytes,
        __out_opt PULONGLONG pcbBytesRead)
    {
        uint64_t read = 0;
        const auto hr = ReadAt_(offset, pBuffer, cbBytes, &read);
        if (pcbBytesRead)
        {
            *pcbBytesRead = read;
        }

        m_readCount.fetch_add(1, std::memory_order_relaxed);
        m_totalRead.fetch_add(read, std::memory_order_relaxed);
        return hr;
    }

    uint64_t TotalRead() const { return m_totalRead.load(std::memory_order_relaxed); }
    uint64_t TotalWritten() const { return m_totalWritten.load(std::memory_order_relaxed); }

    HRESULT
    Write(__in_bcount(cbBytes) const PVOID pBuffer, __in ULONGLONG cbBytes, __out_opt PULONGLONG pcbBytesWritten)
    {
        uint64_t write = 0;
        const auto hr = Write_(pBuffer, cbBytes, &write);
        if (pcbBytesWritten)
        {
            *pcbBytesWritten = write;
        }

        m_writeCount.fetch_add(1, std::memory_order_relaxed);
        m_totalWritten.fetch_add(write, std::memory_order_relaxed);
        return hr;
    }

    // Positional write: see the threading contract. Never touches the logical position.
    HRESULT WriteAt(
        __in ULONG64 offset,
        __in_bcount(cbBytes) const PVOID pBuffer,
        __in ULONGLONG cbBytes,
        __out_opt PULONGLONG pcbBytesWritten)
    {
        uint64_t write = 0;
        const auto hr = WriteAt_(offset, pBuffer, cbBytes, &write);
        if (pcbBytesWritten)
        {
            *pcbBytesWritten = write;
        }

        m_writeCount.fetch_add(1, std::memory_order_relaxed);
        m_totalWritten.fetch_add(write, std::memory_order_relaxed);
        return hr;
    }

    STDMETHOD(SetFilePointer)
    (__in LONGLONG DistanceToMove, __in DWORD dwMoveMethod, __out_opt PULONG64 pCurrPointer) PURE;

    STDMETHOD(CopyTo)(__in const std::shared_ptr<ByteStream>& pOutStream, __out_opt PULONGLONG pcbBytesWritten);

    STDMETHOD(CopyTo)(__in ByteStream& pOutStream, __out_opt PULONGLONG pcbBytesWritten);

    STDMETHOD(CopyTo)
    (__in const std::shared_ptr<ByteStream>& pOutStream,
     __in const ULONGLONG ullChunk,
     __out_opt PULONGLONG pcbBytesWritten);

    STDMETHOD(CopyTo)
    (__in ByteStream& pOutStream, __in const ULONGLONG ullChunk, __out_opt PULONGLONG pcbBytesWritten);

    STDMETHOD_(ULONG64, GetSize)() PURE;
    STDMETHOD(SetSize)(ULONG64) PURE;

    STDMETHOD(Clone)(std::shared_ptr<ByteStream>& clone) { return E_NOTIMPL; }

    STDMETHOD(Close)() PURE;

    static std::shared_ptr<ByteStream> GetStream(const OutputSpec& output);
    static std::shared_ptr<ByteStream> GetHashStream(const std::shared_ptr<ByteStream>& aStream);

    static HRESULT Get_IInStream(const std::shared_ptr<ByteStream>& aStream, ::IInStream** pInStream);
    static HRESULT Get_IStream(const std::shared_ptr<ByteStream>& aStream, ::IStream** pStream);
    static HRESULT
    Get_ISequentialStream(const std::shared_ptr<ByteStream>& aStream, ::ISequentialStream** pSequentialStream);

    // This is a workaround over the size being use by some streams which could get huge while the stream is queue
    // for later use. A better way to handle this would be to easily Close then Open the stream back. Unfortunately the
    // design does not allow this currently.
    virtual HRESULT ShrinkContext() { return S_OK; }

private:
    std::atomic<uint64_t> m_readCount;
    std::atomic<uint64_t> m_totalRead;
    std::atomic<uint64_t> m_writeCount;
    std::atomic<uint64_t> m_totalWritten;
};

constexpr auto DEFAULT_READ_SIZE = (0x0200000);

}  // namespace Orc

#pragma managed(pop)
