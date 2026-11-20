//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//

#include "StdAfx.h"

#include "OfflineMFTReader.h"

#include "Log/Log.h"
#include "Utils/WinApi.h"

using namespace Orc;

OfflineMFTReader::OfflineMFTReader(const WCHAR* szMFTFileName)
    : VolumeReader(szMFTFileName)
{
    m_hMFT = INVALID_HANDLE_VALUE;
    wcsncpy_s(m_szMFTFileName, szMFTFileName, ORC_MAX_PATH);
    m_cOriginalName = L'C';
    m_BytesPerCluster = 0x1000;
    m_BytesPerSector = 0x200;
    m_BytesPerFRS = 0x400;
    m_llVolumeSerialNumber = 0L;
    m_dwMaxComponentLength = 255;
    m_fsType = FSVBR::FSType::NTFS;
}

HRESULT OfflineMFTReader::SetCharacteristics(
    WCHAR VolumeOriginalName,
    ULONG ulBytesPerSector,
    ULONG ulBytesPerCluster,
    ULONG ulBytesPerFRS)
{
    m_cOriginalName = VolumeOriginalName;
    m_BytesPerCluster = ulBytesPerCluster;
    m_BytesPerSector = ulBytesPerSector;
    m_BytesPerFRS = ulBytesPerFRS;
    return S_OK;
}

HRESULT OfflineMFTReader::SetCharacteristics(const CBinaryBuffer& buffer)
{
    ParseBootSector(buffer);
    return S_OK;
}

HRESULT OfflineMFTReader::LoadDiskProperties()
{
    HRESULT hr = E_FAIL;

    if (m_hMFT != INVALID_HANDLE_VALUE)
    {
        return S_OK;
    }

    auto hMFT = CreateFileApi(
        m_szMFTFileName,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        NULL);
    if (!hMFT)
    {
        Log::Error(L"Could not open offline MFT file '{}' [{}]", m_szMFTFileName, hMFT.error());
        return ToHRESULT(hMFT.error());
    }

    m_hMFT = hMFT->release();
    return S_OK;
}

HRESULT OfflineMFTReader::Seek(ULONGLONG offset)
{
    DBG_UNREFERENCED_PARAMETER(offset);
    return HRESULT_FROM_WIN32(ERROR_INVALID_OPERATION);
}

uint64_t OfflineMFTReader::Position() const
{
    return -1;
}

HRESULT OfflineMFTReader::Read(ULONGLONG offset, CBinaryBuffer& data, ULONGLONG ullBytesToRead, ULONGLONG& ullBytesRead)
{
    DBG_UNREFERENCED_PARAMETER(offset);
    DBG_UNREFERENCED_PARAMETER(data);
    DBG_UNREFERENCED_PARAMETER(ullBytesToRead);
    DBG_UNREFERENCED_PARAMETER(ullBytesRead);

    return HRESULT_FROM_WIN32(ERROR_INVALID_OPERATION);
}

HRESULT OfflineMFTReader::Read(CBinaryBuffer& data, ULONGLONG ullBytesToRead, ULONGLONG& ullBytesRead)
{
    DBG_UNREFERENCED_PARAMETER(data);
    DBG_UNREFERENCED_PARAMETER(ullBytesToRead);
    DBG_UNREFERENCED_PARAMETER(ullBytesRead);
    return HRESULT_FROM_WIN32(ERROR_INVALID_OPERATION);
}

std::shared_ptr<VolumeReader> OfflineMFTReader::ReOpen(DWORD dwDesiredAccess, DWORD dwShareMode, DWORD dwFlags)
{
    return DuplicateReader();
}

std::shared_ptr<VolumeReader> OfflineMFTReader::DuplicateReader()
{
    // The file is opened again rather than its handle duplicated: a duplicated handle shares the file pointer, and
    // MFTOffline reads its enumeration and its fetches with ReadFile at the current position of their own handle.
    auto retval = std::make_shared<OfflineMFTReader>(m_szMFTFileName);

    retval->m_cOriginalName = m_cOriginalName;
    retval->m_BytesPerCluster = m_BytesPerCluster;
    retval->m_BytesPerSector = m_BytesPerSector;
    retval->m_BytesPerFRS = m_BytesPerFRS;
    retval->m_llVolumeSerialNumber = m_llVolumeSerialNumber;
    retval->m_dwMaxComponentLength = m_dwMaxComponentLength;
    retval->m_fsType = m_fsType;

    if (FAILED(retval->LoadDiskProperties()))  // already logged with its error code
    {
        return nullptr;
    }

    return retval;
}

OfflineMFTReader::~OfflineMFTReader(void)
{
    if (m_hMFT != INVALID_HANDLE_VALUE)
        CloseHandle(m_hMFT);
}
