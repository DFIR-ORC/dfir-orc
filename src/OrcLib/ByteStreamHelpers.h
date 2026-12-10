//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2021 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl
//

#pragma once

#include "ByteStream.h"

#include <cassert>
#include <system_error>

#include "Log/Log.h"
#include "Text/Fmt/Offset.h"
#include "Utils/BufferView.h"
#include "Utils/BufferSpan.h"
#include "Utils/TypeTraits.h"

namespace Orc {

namespace Detail {

/*!
 * \brief Positional read of as many bytes as the stream returns in one call.
 */
inline size_t ReadAtNative(ByteStream& stream, uint64_t offset, Orc::BufferSpan output, std::error_code& ec)
{
    ULONGLONG processed = 0;
    const HRESULT hr = stream.ReadAt(offset, output.data(), output.size(), &processed);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed positional read at {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }
    assert(processed <= output.size() && "Stream read more bytes than the buffer can hold");
    return static_cast<size_t>(processed);
}

/*!
 * \brief Positional read until 'output' is completely filled; running out of data before that is 'message_size'.
 */
inline size_t ReadChunkAtNative(ByteStream& stream, uint64_t offset, Orc::BufferSpan output, std::error_code& ec)
{
    size_t processed = 0;
    while (processed != output.size())
    {
        Orc::BufferSpan remaining(output.data() + processed, output.size() - processed);
        const size_t got = ReadAtNative(stream, offset + processed, remaining, ec);
        if (ec)
        {
            return processed;
        }
        if (got == 0)
        {
            Log::Debug("Input stream does not provide enough bytes to fill buffer");
            ec = std::make_error_code(std::errc::message_size);
            return processed;
        }
        processed += got;
    }
    return processed;
}

/*!
 * \brief Positional write of as many bytes as the stream accepts in one call.
 */
inline size_t WriteAtNative(ByteStream& stream, uint64_t offset, Orc::BufferView input, std::error_code& ec)
{
    ULONGLONG processed = 0;
    const HRESULT hr = stream.WriteAt(offset, const_cast<uint8_t*>(input.data()), input.size(), &processed);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed positional write at {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }
    return static_cast<size_t>(processed);
}

/*!
 * \brief Positional write until 'input' is completely written.
 */
inline size_t WriteChunkAtNative(ByteStream& stream, uint64_t offset, Orc::BufferView input, std::error_code& ec)
{
    size_t processed = 0;
    while (processed != input.size())
    {
        Orc::BufferView remaining(input.data() + processed, input.size() - processed);
        const size_t wrote = WriteAtNative(stream, offset + processed, remaining, ec);
        if (ec)
        {
            return processed;
        }
        if (wrote == 0)
        {
            ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
            return processed;
        }
        processed += wrote;
    }
    return processed;
}

}  // namespace Detail

/*!
 * \brief Read 'stream' and shrink output to read size.
 */
template <typename CharT>
size_t Read(ByteStream& stream, BasicBufferSpan<CharT> output, std::error_code& ec)
{
    uint64_t cbBytesRead = 0;

    HRESULT hr = stream.Read(output.data(), output.size() * sizeof(CharT), &cbBytesRead);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to read stream [{}]", ec);
        assert(cbBytesRead <= std::numeric_limits<size_t>::max() && "Stream read more bytes than the buffer can hold");
        return static_cast<size_t>(cbBytesRead);
    }
    assert(cbBytesRead <= std::numeric_limits<size_t>::max() && "Stream read more bytes than the buffer can hold");
    return static_cast<size_t>(cbBytesRead);
}

/*!
 * \brief Read 'stream' until 'output' is completely filled.
 */
template <typename CharT>
size_t ReadChunk(ByteStream& stream, BasicBufferSpan<CharT> output, std::error_code& ec)
{
    size_t processed = 0;

    while (processed != output.size())
    {
        BufferSpan span(
            reinterpret_cast<uint8_t*>(output.data() + processed), output.size() * sizeof(CharT) - processed);

        const auto lastReadSize = Read(stream, span, ec);
        if (ec)
        {
            return processed;
        }

        if (lastReadSize == 0)
        {
            Log::Debug("Input stream does not provide enough bytes to fill buffer");
            ec = std::make_error_code(std::errc::message_size);
            return processed;
        }

        processed += lastReadSize;
    }

    return processed;
}

/*!
 * \brief Read 'stream' until 'output' is completely filled.
 */
template <typename ContainerT>
size_t Read(ByteStream& stream, ContainerT& output, std::error_code& ec)
{
    BufferSpan span(reinterpret_cast<uint8_t*>(output.data()), output.size() * sizeof(typename ContainerT::value_type));

    ULONGLONG processed = 0;
    HRESULT hr = stream.Read(span.data(), span.size(), &processed);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        return 0;
    }
    assert(processed <= std::numeric_limits<size_t>::max() && "Stream read more bytes than the container can hold");
    output.resize(static_cast<size_t>(processed) / sizeof(typename ContainerT::value_type));
    return static_cast<size_t>(processed);
}

/*!
 * \brief Read 'stream' until 'output' is completely filled.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename ContainerT>
size_t ReadChunk(ByteStream& stream, ContainerT& output, std::error_code& ec)
{
    BufferSpan span(reinterpret_cast<uint8_t*>(output.data()), output.size() * sizeof(typename ContainerT::value_type));
    return ReadChunk(stream, span, ec);
}

/*!
 * \brief Read at specified position the available bytes and store them in container of type ContainerT
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename ContainerT>
size_t ReadAt(ByteStream& stream, uint64_t offset, ContainerT& output, std::error_code& ec)
{
    if (stream.CanReadAt() == S_OK)
    {
        BufferSpan span(
            reinterpret_cast<uint8_t*>(output.data()), output.size() * sizeof(typename ContainerT::value_type));
        const size_t processed = Detail::ReadAtNative(stream, offset, span, ec);
        if (ec)
        {
            return 0;
        }
        output.resize(processed / sizeof(typename ContainerT::value_type));
        return processed;
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    // TODO: check all underlying streams and ensure there is no side effect.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return 0;
    }

    return Read(stream, output, ec);
}

/*!
 * \brief Read at specified position in 'stream' until 'output' is completely filled.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename ContainerT>
size_t ReadChunkAt(ByteStream& stream, uint64_t offset, size_t count, ContainerT& output, std::error_code& ec)
{
    try
    {
        output.resize(count);
    }
    catch (...)
    {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return 0;
    }

    if (stream.CanReadAt() == S_OK)
    {
        BufferSpan span(
            reinterpret_cast<uint8_t*>(output.data()), output.size() * sizeof(typename ContainerT::value_type));
        return Detail::ReadChunkAtNative(stream, offset, span, ec);
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return 0;
    }

    BufferSpan span(reinterpret_cast<uint8_t*>(output.data()), output.size() * sizeof(typename ContainerT::value_type));
    return ReadChunk(stream, span, ec);
}

/*!
 * \brief Read at specified position in 'stream' until 'output' is completely filled.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename ContainerT>
size_t ReadChunkAt(ByteStream& stream, uint64_t offset, ContainerT& output, std::error_code& ec)
{
    return ReadChunkAt(stream, offset, output.size(), output, ec);
}

/*!
 * \brief Read at specified position in 'stream' until 'output' is completely filled.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename CharT>
size_t ReadChunkAt(ByteStream& stream, uint64_t offset, BasicBufferSpan<CharT> output, std::error_code& ec)
{
    if (stream.CanReadAt() == S_OK)
    {
        BufferSpan span(reinterpret_cast<uint8_t*>(output.data()), output.size() * sizeof(CharT));
        return Detail::ReadChunkAtNative(stream, offset, span, ec);
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return 0;
    }

    return ReadChunk(stream, output, ec);
}

/*!
 * \brief Fill an item of type 'T' and fail if there is not enough data to read.
 */
template <typename ItemT>
size_t ReadItem(ByteStream& stream, ItemT& output, std::error_code& ec)
{
    size_t processed = Read(stream, BufferSpan(reinterpret_cast<uint8_t*>(&output), sizeof(output)), ec);
    if (ec)
    {
        return processed;
    }

    if (processed != sizeof(output))
    {
        ec = std::make_error_code(std::errc::message_size);
        Log::Trace("Failed to read expected size ({}/{})", processed, sizeof(ItemT));
        return processed;
    }

    return processed;
}

/*!
 * \brief Fill an item of type 'T' and fail if there is not enough data to read.
 */
template <typename ItemT>
void ReadItemAt(ByteStream& stream, uint64_t offset, ItemT& output, std::error_code& ec)
{
    if (stream.CanReadAt() == S_OK)
    {
        BufferSpan span(reinterpret_cast<uint8_t*>(&output), sizeof(output));
        const size_t processed = Detail::ReadChunkAtNative(stream, offset, span, ec);
        if (!ec && processed != sizeof(output))
        {
            ec = std::make_error_code(std::errc::message_size);
            Log::Trace("Failed to read expected size ({}/{})", processed, sizeof(ItemT));
        }
        return;
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return;
    }

    ReadItem(stream, output, ec);
}

/*!
 * \brief Write 'input' into 'output' stream.
 */
template <typename CharT>
size_t Write(ByteStream& stream, BasicBufferView<CharT> input, std::error_code& ec)
{
    uint64_t cbWritten = 0;

    HRESULT hr = stream.Write(const_cast<uint8_t*>(input.data()), input.size() * sizeof(CharT), &cbWritten);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to write stream [{}]", ec);
        return cbWritten;
    }

    return cbWritten;
}

/*!
 * \brief Write fully 'input' into output 'stream'.
 */
template <typename CharT>
size_t WriteChunk(ByteStream& stream, BasicBufferView<CharT> input, std::error_code& ec)
{
    uint64_t processed = 0;

    while (processed != input.size())
    {
        // TODO: subview
        BufferView span(
            reinterpret_cast<const uint8_t*>(input.data() + processed), input.size() * sizeof(CharT) - processed);

        const auto lastWriteSize = Write(stream, span, ec);
        if (ec)
        {
            return processed;
        }

        if (lastWriteSize == 0)
        {
            ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
            return processed;
        }

        processed += lastWriteSize;
    }

    return processed;
}

/*!
 * \brief Write 'input' into output 'stream'.
 */
template <typename ContainerT>
size_t Write(ByteStream& stream, const ContainerT& input, std::error_code& ec)
{
    const auto byteSize = input.size() * sizeof(typename ContainerT::value_type);
    ULONGLONG bytesWritten = 0;
    const HRESULT hr =
        stream.Write(const_cast<PVOID>(reinterpret_cast<const void*>(input.data())), byteSize, &bytesWritten);
    if (FAILED(hr))
    {
        ec.assign(hr, std::system_category());
        return 0;
    }
    return static_cast<size_t>(bytesWritten);
}

/*!
 * \brief Write at specified position in the output 'stream'.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename ContainerT>
size_t WriteAt(ByteStream& stream, uint64_t offset, const ContainerT& input, std::error_code& ec)
{
    if (stream.CanWriteAt() == S_OK)
    {
        BufferView view(
            reinterpret_cast<const uint8_t*>(input.data()), input.size() * sizeof(typename ContainerT::value_type));
        return Detail::WriteAtNative(stream, offset, view, ec);
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return 0;
    }

    return Write(stream, input, ec);
}

/*!
 * \brief Read at specified position in 'stream' until 'output' is completely filled.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename ContainerT>
size_t WriteChunkAt(ByteStream& stream, uint64_t offset, const ContainerT& input, std::error_code& ec)
{
    BufferView view(
        reinterpret_cast<const uint8_t*>(input.data()), input.size() * sizeof(typename ContainerT::value_type));
    if (stream.CanWriteAt() == S_OK)
    {
        return Detail::WriteChunkAtNative(stream, offset, view, ec);
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return 0;
    }

    return WriteChunk(stream, view, ec);
}

/*!
 * \brief Write at specified position in 'stream' until 'input' is completely filled.
 *
 * TODO: C++20: use std::is_contiguous_iterator
 */
template <typename CharT>
size_t
WriteChunkAt(ByteStream& stream, uint64_t offset, size_t chunkSizeCb, BasicBufferView<CharT> input, std::error_code& ec)
{
    if (stream.CanWriteAt() == S_OK)
    {
        return Detail::WriteChunkAtNative(
            stream, offset, BufferView(reinterpret_cast<const uint8_t*>(input.data()), chunkSizeCb), ec);
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return 0;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return 0;
    }

    return WriteChunk(stream, BasicBufferView(input.data(), chunkSizeCb), ec);
}

/*!
 * \brief Write fully an item of type 'T'.
 */
template <typename ItemT>
void WriteItem(ByteStream& stream, const ItemT& input, std::error_code& ec)
{
    uint64_t processed = Write(stream, BufferView(reinterpret_cast<const uint8_t*>(&input), sizeof(input)), ec);
    if (ec)
    {
        return;
    }

    if (processed != sizeof(input))
    {
        ec = std::make_error_code(std::errc::interrupted);
        Log::Debug("Failed to write expected size ({}/{})", processed, sizeof(ItemT));
        return;
    }
}

/*!
 * \brief Write full an item of type 'ItemT' at specified offset.
 */
template <typename ItemT>
void WriteItemAt(ByteStream& stream, uint64_t offset, ItemT& output, std::error_code& ec)
{
    if (stream.CanWriteAt() == S_OK)
    {
        BufferView view(reinterpret_cast<const uint8_t*>(&output), sizeof(output));
        const size_t processed = Detail::WriteChunkAtNative(stream, offset, view, ec);
        if (!ec && processed != sizeof(output))
        {
            ec = std::make_error_code(std::errc::interrupted);
            Log::Debug("Failed to write expected size ({}/{})", processed, sizeof(ItemT));
        }
        return;
    }

    ULONG64 currPointer = 0;
    HRESULT hr = stream.SetFilePointer(offset, FILE_BEGIN, &currPointer);
    if (FAILED(hr))
    {
        ec = SystemError(hr);
        Log::Debug("Failed to seek to position: {} [{}]", Traits::Offset(offset), ec);
        return;
    }

    // The usual behavior when seeking past a file is to successfuly update file position then read length will be 0
    // bytes. Some stream implentations may successfully seek but with wrong position.
    if (currPointer != offset)
    {
        ec = SystemError(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        Log::Debug(
            "Failed to seek to position: {} (current position: {})",
            Traits::Offset(offset),
            Traits::Offset(currPointer));
        return;
    }

    WriteItem(stream, output, ec);
}

}  // namespace Orc
