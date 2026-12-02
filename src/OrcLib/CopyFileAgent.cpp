//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//

#include "stdafx.h"

#include "CopyFileAgent.h"

#include <sstream>

using namespace std;
using namespace Orc;

HRESULT CopyFileAgent::Initialize()
{
    if (m_config.Method != OutputSpec::UploadMethod::FileCopy)
    {
        Log::Error("CopyFileAgent failed to initialize because of invalid method");
        return E_UNEXPECTED;
    }

    if (m_config.Mode != OutputSpec::UploadMode::Synchronous)
    {
        Log::Error("CopyFileAgent failed to initialize because of unsupported upload mode");
        // FileCopy only supports synchronous operation. Upload::Configure switches mode="async" to it
        // (ApplyFileCopySyncMode): fail closed for an Upload built without Configure.
        return E_UNEXPECTED;
    }

    // Always: without 'user' and 'password' the connection is anonymous, never ORC's own identity
    return OpenUploadSmbConnection(m_config, L"CopyFileAgent", m_connection);
}

static DWORD WINAPI CopyProgressRoutine(
    _In_ LARGE_INTEGER TotalFileSize,
    _In_ LARGE_INTEGER TotalBytesTransferred,
    _In_ LARGE_INTEGER StreamSize,
    _In_ LARGE_INTEGER StreamBytesTransferred,
    _In_ DWORD dwStreamNumber,
    _In_ DWORD dwCallbackReason,
    _In_ HANDLE hSourceFile,
    _In_ HANDLE hDestinationFile,
    _In_opt_ LPVOID lpData)
{
    DBG_UNREFERENCED_PARAMETER(TotalFileSize);
    DBG_UNREFERENCED_PARAMETER(TotalBytesTransferred);
    DBG_UNREFERENCED_PARAMETER(StreamSize);
    DBG_UNREFERENCED_PARAMETER(StreamBytesTransferred);
    DBG_UNREFERENCED_PARAMETER(dwStreamNumber);
    DBG_UNREFERENCED_PARAMETER(dwCallbackReason);
    DBG_UNREFERENCED_PARAMETER(hSourceFile);
    DBG_UNREFERENCED_PARAMETER(hDestinationFile);
    DBG_UNREFERENCED_PARAMETER(lpData);
    return PROGRESS_CONTINUE;
}

namespace {

// NO_ERROR, or the error of CopyFileEx
DWORD CopyToShare(const std::wstring& source, const std::wstring& destination)
{
    BOOL bCancelled = FALSE;
    if (!CopyFileEx(
            source.c_str(),
            destination.c_str(),
            CopyProgressRoutine,
            NULL,
            &bCancelled,
            COPY_FILE_ALLOW_DECRYPTED_DESTINATION))
    {
        const DWORD error = GetLastError();
        Log::Debug(L"Failed CopyFileEx of '{}' to '{}' [{}]", source, destination, Win32Error(error));
        return error;
    }

    return NO_ERROR;
}

}  // namespace

HRESULT
CopyFileAgent::UploadFile(
    const std::wstring& source,
    const std::wstring& strRemoteName,
    bool bDeleteWhenCopied,
    const std::shared_ptr<const UploadMessage>& request)
{
    HRESULT hr = E_FAIL;

    wstring strFullPath = GetRemoteFullPath(strRemoteName);

    DWORD error = ::CopyToShare(source, strFullPath);

    // The borrowed connection went away: one more try through a connection opened again (SmbConnection::Open, its own
    // connection first). Nothing touches the share in between: an access with no connection would make Windows sign
    // in as the account running DFIR-ORC.
    if (error != NO_ERROR && m_connection.IsBorrowed() && IsSmbConnectionLostError(error))
    {
        Log::Warn(
            L"CopyFileAgent: the connection borrowed for '{}' failed, opening the connection again [{}]",
            strFullPath,
            Win32Error(error));

        if (hr = OpenUploadSmbConnection(m_config, L"CopyFileAgent", m_connection); FAILED(hr))
        {
            Log::Error(L"Failed to copy '{}' to '{}' [{}]", source, strFullPath, Win32Error(error));
            return hr;
        }

        error = ::CopyToShare(source, strFullPath);
    }

    if (error != NO_ERROR)
    {
        hr = HRESULT_FROM_WIN32(error);
        Log::Error(L"Failed to copy '{}' to '{}' [{}]", source, strFullPath, SystemError(hr));
        if (m_connection.IsBorrowed() && IsSmbAccessDeniedError(error))
        {
            LogSmbConnectionConflict(
                m_config, L"CopyFileAgent", L"the share refuses the account of that connection", Win32Error(error));
        }

        return hr;
    }

    Log::Debug(L"Successfully copied '{}' to '{}'", source, strFullPath);

    if (bDeleteWhenCopied)
    {
        if (!DeleteFile(source.c_str()))
        {
            if (GetLastError() != ERROR_FILE_NOT_FOUND)
            {
                hr = HRESULT_FROM_WIN32(GetLastError());
                Log::Error(L"Failed to delete file '{}' after upload [{}]", source, SystemError(hr));
                return hr;
            }
        }
    }

    return S_OK;
}

HRESULT CopyFileAgent::IsComplete(bool bReadyToExit, bool& hasFailure)
{
    DBG_UNREFERENCED_PARAMETER(bReadyToExit);
    hasFailure = false;
    return S_OK;
}

HRESULT CopyFileAgent::Cancel()
{
    return S_OK;
}

HRESULT CopyFileAgent::UnInitialize()
{
    m_connection.Close();
    return S_OK;
}

HRESULT CopyFileAgent::CheckFileUpload(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize)
{
    std::wstring strFullPath = GetRemoteFullPath(strRemoteName);

    WIN32_FILE_ATTRIBUTE_DATA fileData;
    if (!GetFileAttributesEx(strFullPath.c_str(), GetFileExInfoStandard, &fileData))
    {
        DWORD lastError = GetLastError();
        Log::Error("Failed GetFileAttributesEx in CheckFileUpload [{}]", SystemError(lastError));
        if (lastError == ERROR_FILE_NOT_FOUND)
        {
            return S_FALSE;
        }

        // Any other error leaves 'fileSize' unset, which the caller would read as an existing file
        return HRESULT_FROM_WIN32(lastError);
    }
    else
    {
        fileSize = (static_cast<uint64_t>(fileData.nFileSizeHigh) << 32) | fileData.nFileSizeLow;
    }

    return S_OK;
}

std::wstring CopyFileAgent::GetRemoteFullPath(const std::wstring& strRemoteName)
{
    wstringstream stream;

    stream << L"\\\\" << m_config.ServerName << m_config.RootPath;
    if (m_config.RootPath.empty()
        || (m_config.RootPath[m_config.RootPath.size() - 1] != L'\\'
            && m_config.RootPath[m_config.RootPath.size() - 1] != L'/'))
    {
        stream << L"\\";
    }

    stream << strRemoteName;

    return stream.str();
}

std::wstring CopyFileAgent::GetRemotePath(const std::wstring& strRemoteName)
{
    wstringstream stream;

    stream << L"\\\\" << m_config.ServerName << m_config.RootPath << L"\\" << strRemoteName;

    return stream.str();
}

CopyFileAgent::~CopyFileAgent() {}
