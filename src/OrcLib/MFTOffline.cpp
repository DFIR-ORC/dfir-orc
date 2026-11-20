//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#include "StdAfx.h"

#include "MFTOffline.h"

#include "OfflineMFTReader.h"

#include "Log/Log.h"

using namespace Orc;

MFTOffline::MFTOffline(std::shared_ptr<OfflineMFTReader>& volReader)
    : m_pVolReader(volReader)
{
    m_RootUSN = $ROOT_FILE_REFERENCE_NUMBER;
}

MFTOffline::~MFTOffline() {}

HRESULT MFTOffline::Initialize()
{
    // The fetch reader has its own handle: EnumMFTRecord reads sequentially, so a fetch must not move its file pointer
    m_pFetchReader = std::dynamic_pointer_cast<OfflineMFTReader>(m_pVolReader->ReOpen(
        FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE | FILE_SHARE_WRITE, FILE_RANDOM_ACCESS));
    if (m_pFetchReader == nullptr)
    {
        Log::Debug(L"Failed to open the fetch reader of the offline MFT [{}]", SystemError(E_FAIL));
        return E_FAIL;
    }

    return S_OK;
}

HRESULT MFTOffline::EnumMFTRecord(MFTUtils::EnumMFTRecordCall pCallBack)
{
    HRESULT hr = E_FAIL;

    if (pCallBack == NULL)
        return E_POINTER;

    LARGE_INTEGER Start = {0};
    LARGE_INTEGER End = {0};

    GetFileSizeEx(m_pVolReader->GetHandle(), &End);

    if (INVALID_SET_FILE_POINTER
        == SetFilePointer(m_pVolReader->GetHandle(), Start.LowPart, &Start.HighPart, FILE_BEGIN))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Error(L"Could not seek to offset {} in MFT file [{}]", Start.LowPart, SystemError(hr));
        return hr;
    }

    CBinaryBuffer buffer;
    if (!buffer.SetCount(m_pVolReader->GetBytesPerFRS()))
        return E_OUTOFMEMORY;

    ZeroMemory(buffer.GetData(), m_pVolReader->GetBytesPerFRS());

    ULONGLONG ullCurrentIndex = 0;
    ULONGLONG ullCurrentMftIndex = 0;
    ULONGLONG ullLastIndex = (End.QuadPart - Start.QuadPart) / m_pVolReader->GetBytesPerFRS();

    while (ullCurrentIndex < ullLastIndex)
    {
        DWORD dwBytesRead = 0;

        if (!ReadFile(m_pVolReader->GetHandle(), buffer.GetData(), m_pVolReader->GetBytesPerFRS(), &dwBytesRead, NULL))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Error("Could not read in MFT file [{}]", SystemError(hr));
            return hr;
        }

        if (dwBytesRead != m_pVolReader->GetBytesPerFRS())
        {
            Log::Debug("Reached end of offline MFT [{}]", SystemError(hr));
            return S_OK;
        }

        PFILE_RECORD_SEGMENT_HEADER pHeader = (PFILE_RECORD_SEGMENT_HEADER)buffer.GetData();

        if ((pHeader->MultiSectorHeader.Signature[0] != 'F') || (pHeader->MultiSectorHeader.Signature[1] != 'I')
            || (pHeader->MultiSectorHeader.Signature[2] != 'L') || (pHeader->MultiSectorHeader.Signature[3] != 'E'))
        {
            Log::Debug(
                L"Skipping... MultiSectorHeader.Signature is not FILE - '{}{}{}{}'",
                pHeader->MultiSectorHeader.Signature[0],
                pHeader->MultiSectorHeader.Signature[1],
                pHeader->MultiSectorHeader.Signature[2],
                pHeader->MultiSectorHeader.Signature[3]);

            // The file pointer has already moved to the next slot: keep the indexes tracking the physical record slot
            ullCurrentIndex++;
            ullCurrentMftIndex++;
            continue;
        }

        if (FAILED(hr = pCallBack(ullCurrentMftIndex, buffer)))
        {
            if (hr == HRESULT_FROM_WIN32(ERROR_NO_MORE_FILES))
            {
                Log::Debug("INFO: stopping enumeration [{}]", SystemError(hr));
                return hr;
            }

            Log::Warn("Add Record Callback failed [{}]", SystemError(hr));
        }

        ullCurrentIndex++;
        ullCurrentMftIndex++;
    }

    return S_OK;
}

HRESULT MFTOffline::FetchMFTRecord(std::vector<MFT_SEGMENT_REFERENCE>& frn, MFTUtils::EnumMFTRecordCall pCallBack)
{
    HRESULT hr = E_FAIL;

    if (pCallBack == nullptr)
        return E_POINTER;
    if (frn.empty())
        return S_OK;

    std::sort(
        begin(frn), end(frn), [](const MFT_SEGMENT_REFERENCE& leftRFN, const MFT_SEGMENT_REFERENCE& rigthRFN) -> bool {
            if (leftRFN.SegmentNumberHighPart != rigthRFN.SegmentNumberHighPart)
                return leftRFN.SegmentNumberHighPart < rigthRFN.SegmentNumberHighPart;
            return leftRFN.SegmentNumberLowPart < rigthRFN.SegmentNumberLowPart;
        });

    ULONGLONG ullCurrentIndex = 0;
    // go through each extent of mft and search for the files

    ULONGLONG ullCorrection = 0LL;

    ULONG ulBytesPerFRS = m_pVolReader->GetBytesPerFRS();

    CBinaryBuffer localReadBuffer(true);

    if (!localReadBuffer.CheckCount(ulBytesPerFRS))
        return E_OUTOFMEMORY;

    for (const auto& idx : frn)
    {
        const ULONGLONG segmentNumber = SegmentNumberOf(idx);
        if (ulBytesPerFRS == 0 || segmentNumber > static_cast<ULONGLONG>(MAXLONGLONG) / ulBytesPerFRS)
        {
            Log::Debug(
                L"Record {} is out of reach of the MFT file, skipped [{}]",
                segmentNumber,
                SystemError(HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW)));
            continue;
        }

        LARGE_INTEGER Index;
        Index.QuadPart = static_cast<LONGLONG>(segmentNumber * ulBytesPerFRS);

        if (INVALID_SET_FILE_POINTER
            == SetFilePointer(m_pFetchReader->GetHandle(), Index.LowPart, &Index.HighPart, FILE_BEGIN))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Error(L"Could not seek to offset {} in MFT file [{}]", Index.QuadPart, SystemError(hr));
            continue;
        }

        DWORD dwBytesRead = 0LL;
        if (!ReadFile(
                m_pFetchReader->GetHandle(),
                localReadBuffer.GetData(),
                m_pFetchReader->GetBytesPerFRS(),
                &dwBytesRead,
                NULL))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Error(L"Could not read {} bytes in MFT file [{}]", m_pFetchReader->GetBytesPerFRS(), SystemError(hr));
            continue;
        }

        PFILE_RECORD_SEGMENT_HEADER pHeader = (PFILE_RECORD_SEGMENT_HEADER)localReadBuffer.GetData();

        if ((pHeader->MultiSectorHeader.Signature[0] != 'F') || (pHeader->MultiSectorHeader.Signature[1] != 'I')
            || (pHeader->MultiSectorHeader.Signature[2] != 'L') || (pHeader->MultiSectorHeader.Signature[3] != 'E'))
        {
            Log::Debug(
                L"Skipping... MultiSectorHeader.Signature is not FILE - '{}{}{}{}'",
                pHeader->MultiSectorHeader.Signature[0],
                pHeader->MultiSectorHeader.Signature[1],
                pHeader->MultiSectorHeader.Signature[2],
                pHeader->MultiSectorHeader.Signature[3]);
            continue;
        }

        MFT_SEGMENT_REFERENCE read_record_frn = {0};
        read_record_frn.SegmentNumberHighPart = pHeader->SegmentNumberHighPart;
        read_record_frn.SegmentNumberLowPart = pHeader->SegmentNumberLowPart;
        read_record_frn.SequenceNumber = pHeader->SequenceNumber;

        if (NtfsSegmentNumber(&read_record_frn) != NtfsSegmentNumber(&idx))
        {
            Log::Debug(
                L"Skipping... {} does not match the expected {}",
                NtfsSegmentNumber(&read_record_frn),
                NtfsSegmentNumber(&idx));
            continue;
        }
        if (read_record_frn.SequenceNumber != idx.SequenceNumber)
        {
            Log::Debug(
                L"Skipping... Sequence numbed {} does not match the expected {}",
                read_record_frn.SequenceNumber,
                idx.SequenceNumber);
            continue;
        }

        // The walker matches the index against the header's segment number: it is the segment, not the file offset
        MFTUtils::SafeMFTSegmentNumber safeFRN = segmentNumber;
        if (FAILED(hr = pCallBack(safeFRN, localReadBuffer)))
        {
            if (hr == E_OUTOFMEMORY)
            {
                Log::Error(L"Add Record Callback failed, not enough memory to continue [{}]", SystemError(hr));
                return hr;
            }
            else if (hr == HRESULT_FROM_WIN32(ERROR_NO_MORE_FILES))
            {
                Log::Debug("Add Record Callback asks for enumeration to stop... [{}]", SystemError(hr));
                return hr;
            }
            Log::Debug("WARNING: Add Record Callback failed");
        }
    }

    return S_OK;
}

ULONG MFTOffline::GetMFTRecordCount() const
{
    LARGE_INTEGER FileSize;

    FileSize.LowPart = GetFileSize(m_pVolReader->GetHandle(), (LPDWORD)&FileSize.HighPart);

    if (FileSize.QuadPart % m_pVolReader->GetBytesPerFRS())
    {
        Log::Debug("Weird, MFT size is not a multiple of records...");
    }

    return FileSize.LowPart / m_pVolReader->GetBytesPerFRS();
}

MFTUtils::SafeMFTSegmentNumber MFTOffline::GetUSNRoot() const
{
    return m_RootUSN;
}
