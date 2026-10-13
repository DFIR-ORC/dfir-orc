//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//

#include "stdafx.h"

#include "FileStream.h"

#include "Temporary.h"

#include "SecurityDescriptor.h"
#include "Kernel32Extension.h"
#include "Utils/WinApi.h"

#include <algorithm>
#include <limits>

using namespace Orc;

STDMETHODIMP Orc::FileStream::Clone(std::shared_ptr<ByteStream>& clone)
{
    auto new_stream = std::make_shared<Orc::FileStream>();
    if (auto hr = new_stream->Duplicate(*this); FAILED(hr))
        return hr;

    ULONG64 ullCurPos = 0LLU;
    if (auto hr = SetFilePointer(0LL, FILE_CURRENT, &ullCurPos); FAILED(hr))
        return hr;

    ULONG64 ullDupCurPos = 0LLU;
    if (auto hr = new_stream->SetFilePointer(ullCurPos, FILE_BEGIN, &ullDupCurPos); FAILED(hr))
        return hr;

    clone = new_stream;
    return S_OK;
}

/*
    CFileStream::Close

    Frees opened file handle, if any
*/
HRESULT FileStream::Close()
{
    HANDLE hFile = INVALID_HANDLE_VALUE;
    {
        ScopedLock sl(m_cs);
        std::swap(m_hFile, hFile);
    }

    if (hFile != INVALID_HANDLE_VALUE)
    {
        CloseHandle(hFile);
        Log::Trace(L"CloseHandle (hFile: {:p})", hFile);
        hFile = INVALID_HANDLE_VALUE;
    }
    return S_OK;
}

/*
    CFileStream::CreateNew

    Creates a file for the stream. All subsequent calls to stream functions will
    then operate on the opened file
*/
HRESULT FileStream::CreateNew(
    __in_opt PCWSTR pwszExt,
    __in DWORD dwSharedMode,
    __in DWORD dwFlags,
    __in_opt PSECURITY_ATTRIBUTES pSecurityAttributes)
{
    WCHAR wszFilePath[ORC_MAX_PATH];
    HRESULT hr = E_FAIL;

    wszFilePath[0] = 0;

    if (FAILED(
            hr =
                UtilGetTempFile(NULL, NULL, pwszExt ? pwszExt : L".txt", wszFilePath, ARRAYSIZE(wszFilePath), NULL, 0)))
        return hr;

    if (FAILED(
            hr = OpenFile(
                wszFilePath,
                GENERIC_READ | GENERIC_WRITE,
                dwSharedMode,
                pSecurityAttributes,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL | dwFlags | FILE_FLAG_OPEN_REPARSE_POINT,
                NULL)))
        return hr;

    return S_OK;
}

/*
    OpenFile

    Opens up a file for the stream. All subsequent calls to stream functions
    will then operate on the opened file

    Parameters:
        See CreateFile() documentation
*/
__data_entrypoint(File) HRESULT FileStream::OpenFile(
    __in PCWSTR pwszPath,
    __in DWORD dwDesiredAccess,
    __in DWORD dwSharedMode,
    __in_opt PSECURITY_ATTRIBUTES pSecurityAttributes,
    __in DWORD dwCreationDisposition,
    __in DWORD dwFlagsAndAttributes,
    __in_opt HANDLE hTemplate,
    BOOL ReplaceNullSecurityAttributes)
{
    HRESULT hr = E_FAIL;

    if (m_hFile != INVALID_HANDLE_VALUE)
        Close();

    auto hFile = CreateFileApi(
        pwszPath,
        dwDesiredAccess,
        dwSharedMode,
        pSecurityAttributes,
        dwCreationDisposition,
        dwFlagsAndAttributes,
        hTemplate,
        ReplaceNullSecurityAttributes);

    if (!hFile)
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(L"Failed CreateFile for '{}' [{}]", pwszPath, SystemError(hr));
        return hr;
    }

    Log::Trace(L"CreateFile({}) succeeded (hFile={:p})", pwszPath, hFile->value());
    {
        ScopedLock sl(m_cs);
        auto handle = hFile->release();
        std::swap(m_hFile, handle);
        m_strPath.assign(pwszPath);
    }

    return S_OK;
}

__data_entrypoint(File) HRESULT FileStream::OpenFile(
    __in const std::filesystem::path& path,
    __in DWORD dwDesiredAccess,
    __in DWORD dwSharedMode,
    __in_opt PSECURITY_ATTRIBUTES pSecurityAttributes,
    __in DWORD dwCreationDisposition,
    __in DWORD dwFlagsAndAttributes,
    __in_opt HANDLE hTemplate,
    BOOL ReplaceNullSecurityAttributes)
{
    return OpenFile(
        path.c_str(),
        dwDesiredAccess,
        dwSharedMode,
        pSecurityAttributes,
        dwCreationDisposition,
        dwFlagsAndAttributes,
        hTemplate,
        ReplaceNullSecurityAttributes);
}

HRESULT FileStream::CopyHandle(HANDLE hFile)
{
    if (m_hFile != INVALID_HANDLE_VALUE)
        Close();

    if (hFile == INVALID_HANDLE_VALUE)
    {
        Log::Error("Failed CopyHandle (hFile: {:p}, [{}])", hFile, LastWin32Error());
        return E_INVALIDARG;
    }
    HANDLE hDupHandle = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(
            GetCurrentProcess(), hFile, GetCurrentProcess(), &hDupHandle, 0L, FALSE, DUPLICATE_SAME_ACCESS))
    {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    {
        ScopedLock sl(m_cs);
        std::swap(m_hFile, hDupHandle);
    }
    return S_OK;
}

HRESULT FileStream::OpenHandle(HANDLE hFile)
{
    if (m_hFile != INVALID_HANDLE_VALUE)
        Close();

    if (hFile == INVALID_HANDLE_VALUE)
    {
        Log::Error("Failed OpenHandle (hFile: {:p}, [{}])", hFile, LastWin32Error());
        return E_INVALIDARG;
    }

    {
        ScopedLock sl(m_cs);
        std::swap(m_hFile, hFile);
    }
    return S_OK;
}

HRESULT FileStream::Duplicate(const FileStream& other, DWORD dwFlags)
{
    if (m_hFile != INVALID_HANDLE_VALUE)
        Close();

    if (other.m_hFile == INVALID_HANDLE_VALUE)
    {
        Log::Error("Failed Duplicate (hFile: {:p}, [{}])", other.m_hFile, LastWin32Error());
        return E_INVALIDARG;
    }

    const auto pk32 = ExtensionLibrary::GetLibrary<Kernel32Extension>();

    HANDLE hFile = pk32->ReOpenFile(other.m_hFile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, dwFlags);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        // Fallback: the duplicate shares the original's file object, position included.
        if (!DuplicateHandle(
                GetCurrentProcess(), other.m_hFile, GetCurrentProcess(), &hFile, 0L, FALSE, DUPLICATE_SAME_ACCESS))
        {
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }
    {
        ScopedLock sl(m_cs);
        std::swap(m_hFile, hFile);
    }

    return S_OK;
}

/*
    CFileStream::Read

    Reads data from the stream

    Parameters:
        pBuffer         -   Pointer to buffer the recieves the data
        cbBytesToRead   -   Number of bytes to read into pBuffer
        pcbBytesRead    -   Will receive the number of bytes placed in pBuffer
*/
__data_entrypoint(File) HRESULT FileStream::Read_(
    __out_bcount_part(cbBytesToRead, *pcbBytesRead) PVOID pBuffer,
    __in ULONGLONG cbBytesToRead,
    __out_opt PULONGLONG pcbBytesRead)
{
    HRESULT hr = E_FAIL;

    *pcbBytesRead = 0;

    if (cbBytesToRead > MAXDWORD)
        return E_INVALIDARG;

    DWORD dwBytesRead = 0;
    if (!ReadFile(m_hFile, pBuffer, (DWORD)cbBytesToRead, &dwBytesRead, NULL))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error("Failed ReadFile [{}]", SystemError(hr));
        return hr;
    }

    *pcbBytesRead = dwBytesRead;
    return S_OK;
}

/*
    CFileStream::Write

    Writes data to the stream

    Parameters:
        pBuffer         -   Pointer to buffer to write from
        cbBytes         -   Number of bytes to write from pBuffer to the stream
        pcbBytesRead    -   Will recieve the number of bytes placed in pBuffer
*/
HRESULT
FileStream::Write_(__in_bcount(cbBytes) const PVOID pBuffer, __in ULONGLONG cbBytes, __out PULONGLONG pcbBytesWritten)
{
    HRESULT hr = E_FAIL;

    DWORD cbBytesWritten = 0;
    if (cbBytes > MAXDWORD)
    {
        Log::Error("Write: Too many bytes to Write");
        return E_INVALIDARG;
    }

    if (!WriteFile(m_hFile, pBuffer, static_cast<DWORD>(cbBytes), &cbBytesWritten, NULL))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error("Failed WriteFile [{}]", SystemError(hr));
        return hr;
    }

    *pcbBytesWritten = cbBytesWritten;
    return S_OK;
}

STDMETHODIMP FileStream::CanReadAt()
{
    return m_hFile != INVALID_HANDLE_VALUE ? S_OK : S_FALSE;
}

STDMETHODIMP FileStream::CanWriteAt()
{
    return m_hFile != INVALID_HANDLE_VALUE ? S_OK : S_FALSE;
}

namespace {

void SetOverlappedOffset(OVERLAPPED& overlapped, ULONG64 offset)
{
    overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFull);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
}

// Win32 file offsets are signed 64-bit: the I/O manager rejects a negative LARGE_INTEGER offset and
// 0xFFFFFFFFFFFFFFFE means "use the current file pointer", so nothing above MAXLONGLONG may reach
// ReadFile/WriteFile. Largest byte count from 'offset' whose last byte still sits at or below MAXLONGLONG.
ULONGLONG ClipToOffsetSpace(ULONG64 offset, ULONGLONG cbBytes)
{
    constexpr ULONG64 kMaxOffset = static_cast<ULONG64>(MAXLONGLONG);
    if (offset > kMaxOffset)
        return 0;
    const ULONG64 room = kMaxOffset - offset + 1;
    return cbBytes < room ? cbBytes : room;
}

}  // namespace

/*
    FileStream::ReadAt_

    Positional read: the OVERLAPPED carries the offset, so no seek is issued. On a handle opened without
    FILE_FLAG_OVERLAPPED the call completes synchronously and Windows also moves the handle's file pointer,
    which is why sequential Read and ReadAt must not be mixed on one FileStream.
*/
HRESULT FileStream::ReadAt_(
    __in ULONG64 offset,
    __out_bcount_part(cbBytes, *pcbBytesRead) PVOID pBuffer,
    __in ULONGLONG cbBytes,
    __out PULONGLONG pcbBytesRead)
{
    *pcbBytesRead = 0;

    if (m_hFile == INVALID_HANDLE_VALUE)
        return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
    if (pBuffer == nullptr && cbBytes != 0)
        return E_INVALIDARG;

    const ULONGLONG wanted = ClipToOffsetSpace(offset, cbBytes);
    ULONGLONG total = 0;
    while (total < wanted)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<ULONGLONG>(wanted - total, MAXDWORD));
        OVERLAPPED overlapped {};
        SetOverlappedOffset(overlapped, offset + total);

        DWORD got = 0;
        if (!ReadFile(m_hFile, static_cast<BYTE*>(pBuffer) + total, chunk, &got, &overlapped))
        {
            const DWORD error = GetLastError();
            if (error == ERROR_HANDLE_EOF)
                break;  // at or past the end: a short or empty read, not a failure

            const HRESULT hr = HRESULT_FROM_WIN32(error);
            Log::Debug(
                "Failed positional ReadFile (offset: {:#x}, bytes: {}) [{}]", offset + total, chunk, SystemError(hr));
            return hr;
        }

        total += got;
        if (got < chunk)
            break;  // the end of the file fell inside this chunk
    }

    *pcbBytesRead = total;
    return S_OK;
}

/*
    FileStream::WriteAt_

    Positional write; a write past the end extends the file.
*/
HRESULT FileStream::WriteAt_(
    __in ULONG64 offset,
    __in_bcount(cbBytes) const PVOID pBuffer,
    __in ULONGLONG cbBytes,
    __out PULONGLONG pcbBytesWritten)
{
    *pcbBytesWritten = 0;

    if (m_hFile == INVALID_HANDLE_VALUE)
        return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
    if (pBuffer == nullptr && cbBytes != 0)
        return E_INVALIDARG;
    if (offset > static_cast<ULONG64>(MAXLONGLONG))
        return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);  // see ClipToOffsetSpace: not a valid Win32 file offset

    const ULONGLONG wanted = ClipToOffsetSpace(offset, cbBytes);
    ULONGLONG total = 0;
    while (total < wanted)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<ULONGLONG>(wanted - total, MAXDWORD));
        OVERLAPPED overlapped {};
        SetOverlappedOffset(overlapped, offset + total);

        DWORD written = 0;
        if (!WriteFile(m_hFile, static_cast<const BYTE*>(pBuffer) + total, chunk, &written, &overlapped))
        {
            const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(
                "Failed positional WriteFile (offset: {:#x}, bytes: {}) [{}]", offset + total, chunk, SystemError(hr));
            return hr;
        }

        total += written;
        if (written < chunk)
            break;
    }

    *pcbBytesWritten = total;
    return S_OK;
}

/*
    CFileStream:SetFilePointer

    Seeks the to the specified location in the file
*/
HRESULT
FileStream::SetFilePointer(__in LONGLONG lDistanceToMove, __in DWORD dwMoveMethod, __out_opt PULONG64 pqwCurrPointer)
{
    LARGE_INTEGER liDistanceToMove = {0};
    LARGE_INTEGER liNewFilePointer = {0};

    liDistanceToMove.QuadPart = lDistanceToMove;

    if (!SetFilePointerEx(m_hFile, liDistanceToMove, &liNewFilePointer, dwMoveMethod))
    {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error("Failed SetFilePointerEx [{}]", SystemError(hr));
        return hr;
    }

    if (pqwCurrPointer)
    {
        *pqwCurrPointer = liNewFilePointer.QuadPart;
    }

    Log::Trace("SetFilePointer succeeded (hFile: {:p}, pointer: {:#x})", m_hFile, liNewFilePointer.QuadPart);
    return S_OK;
}

/*
    CFileStream::GetSize

    Returns the length of the file

    Return:
        The file size or -1 if there was an error
*/
ULONG64 FileStream::GetSize()
{
    LARGE_INTEGER Size = {0};

    if (!GetFileSizeEx(m_hFile, &Size))
    {

        Log::Error("Failed GetFileSizeEx [{}]", LastWin32Error());
        return ULONG64(-1);
    }

    Log::Trace("GetFileSizeEx succeeded (hFile: {:p}, filesize: {})", m_hFile, Size.QuadPart);
    return Size.QuadPart;
}

HRESULT FileStream::SetSize(ULONG64 ullNewSize)
{
    LARGE_INTEGER liCurrentFilePointer = {0};
    LARGE_INTEGER liDistanceToMove = {0};
    liDistanceToMove.QuadPart = 0;

    // Saving current position
    if (!(SetFilePointerEx(m_hFile, liDistanceToMove, &liCurrentFilePointer, FILE_CURRENT)))
    {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error(L"Failed SetFilePointerEx [{}]", SystemError(hr));
        return hr;
    }

    // Setting position to new file end
    LARGE_INTEGER liNewFileEnd = {0};
    liNewFileEnd.QuadPart = ullNewSize;
    if (!(SetFilePointerEx(m_hFile, liNewFileEnd, &liCurrentFilePointer, FILE_BEGIN)))
    {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error(L"Failed SetFilePointerEx [{}]", SystemError(hr));
        return hr;
    }

    // Setting the file size at this position
    if (!(SetEndOfFile(m_hFile)))
    {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error(L"Failed SetEndOfFile [{}]", SystemError(hr));
        return hr;
    }

    // Restoring the file position
    if (!(SetFilePointerEx(m_hFile, liCurrentFilePointer, &liCurrentFilePointer, FILE_BEGIN)))
    {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error(L"Failed SetFilePointerEx [{}]", SystemError(hr));
        return hr;
    }
    return S_OK;
}

FileStream::~FileStream()
{
    Close();
}
