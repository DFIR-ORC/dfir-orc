//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//

#include "StdAfx.h"

#include <limits>
#include <sstream>

#include "MFTRecord.h"
#include "MftRecordAttribute.h"

#include "VolumeReader.h"
#include "WideAnsi.h"

#include "BufferStream.h"
#include "NTFSStream.h"
#include "UncompressNTFSStream.h"
#include "UncompressWofStream.h"
#include "Filesystem/Ntfs/Attribute/ReparsePoint/WofReparsePoint.h"
#include "SystemDetails.h"
#include "Log/Log.h"

using namespace std;

using namespace Orc;

namespace {

//
// The boost::dynamic_bitset class is tricky to use. The method append will
// pad the data if smaller than block_type (the T type its built on).
//
// BitmapAttribute::block_type was size_t while 'append' was called with
// ULONG leading to corruption of the bitmap. Use now uint8_t as block_type
// and added an helper to initialize byte to byte from a container. But be
// careful to container inner type and endianness.
//
template <typename T, typename Container>
boost::dynamic_bitset<T> BitsetFromContainer(const Container& data)
{
    const std::basic_string_view<uint8_t> bytes {
        reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(typename Container::value_type)};

    boost::dynamic_bitset<T> bitset;
    bitset.resize(bytes.size() * 8);

    for (size_t i = 0; i < bytes.size(); ++i)
    {
        uint8_t b = static_cast<uint8_t>(bytes[i]);
        for (size_t bit = 0; bit < 8; ++bit)
        {
            if (b & (1 << bit))
            {
                bitset.set(i * 8 + bit);
            }
        }
    }

    return bitset;
}

template <typename T>
inline boost::dynamic_bitset<T> BitsetFromContainer(const CBinaryBuffer& buffer)
{
    return BitsetFromContainer<T>(std::string_view(reinterpret_cast<const char*>(buffer.GetData()), buffer.GetCount()));
}

const std::shared_ptr<Orc::DataAttribute> GetWofDataAttribute(const Orc::MFTRecord& record)
{
    const auto si = record.GetStandardInformation();
    if (!si)
    {
        Log::Error(L"Invalid WOF record: expect $DATA with Standard Information");
        return nullptr;
    }

    if ((si->FileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) != FILE_ATTRIBUTE_SPARSE_FILE)
    {
        Log::Error(L"Invalid WOF record: expect FILE_ATTRIBUTE_SPARSE_FILE");
        return nullptr;
    }

    auto attribute = record.GetDataAttribute(L"");
    if (!attribute)
    {
        Log::Error("Invalid WOF record: missing '$DATA' attribute");
        return nullptr;
    }

    if (!attribute->IsNonResident())
    {
        Log::Error(L"Invalid WOF record: expect 'non resident' $DATA attribute");
        return nullptr;
    }

    if (attribute->Header()->Form.Nonresident.TotalAllocated != 0)
    {
        Log::Error(L"Invalid WOF record: expect $DATA's 'TotalAllocated = 0'");
        return nullptr;
    }

    if ((attribute->Header()->Flags & ATTRIBUTE_FLAG_SPARSE) != ATTRIBUTE_FLAG_SPARSE)
    {
        Log::Error(L"Invalid WOF record: expect $DATA with ATTRIBUTE_FLAG_SPARSE");
        return nullptr;
    }

    return attribute;
}

std::shared_ptr<WOFReparseAttribute> GetWofReparsePoint(const Orc::MFTRecord& record)
{
    assert(record.IsParsed());  // This is 'ParseRecord' which populate 'm_pAttributeList'

    for (const auto& attribute : record.GetAttributeList())
    {
        const auto wofReparsePoint =
            std::dynamic_pointer_cast<WOFReparseAttribute, MftRecordAttribute>(attribute.Attribute());
        if (wofReparsePoint)
        {
            return wofReparsePoint;
        }
    }

    return nullptr;
}

}  // namespace

BufferView Orc::GetResidentValue(const ATTRIBUTE_RECORD_HEADER* pHeader)
{
    if (pHeader == nullptr || pHeader->FormCode != RESIDENT_FORM)
    {
        return {};
    }

    const DWORD recordLength = pHeader->RecordLength;
    const DWORD valueOffset = pHeader->Form.Resident.ValueOffset;
    const DWORD valueLength = pHeader->Form.Resident.ValueLength;
    if (valueOffset > recordLength || valueLength > recordLength - valueOffset)
    {
        Log::Debug(
            "Resident value out of its attribute (type: {:#x}, record length: {}, value offset: {}, value length: {})",
            pHeader->TypeCode,
            recordLength,
            valueOffset,
            valueLength);
        return {};
    }

    return BufferView(reinterpret_cast<const uint8_t*>(pHeader) + valueOffset, valueLength);
}

HRESULT MftRecordAttribute::AddContinuationAttribute(const shared_ptr<MftRecordAttribute>& pMftRecordAttribute)
{
    if (m_pHeader == NULL || pMftRecordAttribute == NULL)
        return E_POINTER;

    _ASSERT(m_pHeader->TypeCode == pMftRecordAttribute->m_pHeader->TypeCode);
    _ASSERT(m_pHeader->NameLength == pMftRecordAttribute->m_pHeader->NameLength);
    _ASSERT(!wcsncmp(
        (LPCWSTR)(((BYTE*)m_pHeader) + m_pHeader->NameOffset),
        (LPCWSTR)(((BYTE*)pMftRecordAttribute->m_pHeader) + pMftRecordAttribute->m_pHeader->NameOffset),
        m_pHeader->NameLength));

    // moving pCur to the 'rigth' place
    shared_ptr<MftRecordAttribute> pCur = shared_from_this();

    // need to continue until next is 'bigger' than the one to insert
    auto pContAttr = pCur->m_pContinuationAttribute.lock();
    while (pContAttr != nullptr)
    {
        if (pContAttr->m_LowestVcn == pMftRecordAttribute->m_LowestVcn)
            return S_OK;  // for some reason, this continuation attribute is already added
        if (pContAttr->m_LowestVcn > pMftRecordAttribute->m_LowestVcn)
            break;

        pCur = pContAttr;
        pContAttr = pContAttr->m_pContinuationAttribute.lock();
    }

    // we 'insert' this attribute
    pMftRecordAttribute->m_pContinuationAttribute = pCur->m_pContinuationAttribute;
    pCur->m_pContinuationAttribute = pMftRecordAttribute;

    if (m_pNonResidentInfo != NULL)
    {
        m_pNonResidentInfo.reset();
        m_pNonResidentInfo = NULL;
        m_bNonResidentInfoPresent = false;
    }

    return S_OK;
}

HRESULT MftRecordAttribute::DataSize(const std::shared_ptr<VolumeReader>& VolReader, DWORDLONG& dwDataSize)
{
    dwDataSize = 0;

    if (m_pHeader->FormCode == RESIDENT_FORM)
    {
        dwDataSize = m_pHeader->Form.Resident.ValueLength;
    }
    else
    {
        if (m_pHeader->Form.Nonresident.LowestVcn == 0)
            dwDataSize = m_pHeader->Form.Nonresident.FileSize;
        else
        {
            if (!IsContinuation())
            {
                MFTUtils::NonResidentDataAttrInfo* pNRDAI = GetNonResidentInformation(VolReader);
                if (pNRDAI != nullptr)
                    dwDataSize = pNRDAI->DataSize;
                else
                    return E_FAIL;
            }
            else
            {
                dwDataSize = 0;
            }
        }
    }
    return S_OK;
}

HRESULT MftRecordAttribute::AllocatedSize(const std::shared_ptr<VolumeReader>& VolReader, DWORDLONG& dwAllocSize)
{
    dwAllocSize = 0;

    if (m_pHeader->FormCode == RESIDENT_FORM)
    {
        dwAllocSize = m_pHeader->Form.Resident.ValueLength;
    }
    else
    {
        if (m_pHeader->Form.Nonresident.LowestVcn == 0)
            dwAllocSize = m_pHeader->Form.Nonresident.FileSize;
        else
        {
            if (!IsContinuation())
            {
                MFTUtils::NonResidentDataAttrInfo* pNRDAI = GetNonResidentInformation(VolReader);
                if (pNRDAI != nullptr)
                    dwAllocSize = pNRDAI->DataSize;
                else
                    return E_FAIL;
            }
            else
            {
                dwAllocSize = 0;
            }
        }
    }
    return S_OK;
}

MFTUtils::NonResidentDataAttrInfo*
MftRecordAttribute::GetNonResidentInformation(const std::shared_ptr<VolumeReader>& pVolReader)
{
    HRESULT hr = E_FAIL;

    if (m_bNonResidentInfoPresent)
        return m_pNonResidentInfo.get();

    if (m_pHeader == NULL)
        return NULL;

    if (m_pHeader->FormCode == RESIDENT_FORM)
        return NULL;

    _ASSERT(m_pHeader->FormCode == NONRESIDENT_FORM);

    _ASSERT(m_pHeader->Form.Nonresident.LowestVcn == 0);

    m_pNonResidentInfo = std::make_unique<MFTUtils::NonResidentDataAttrInfo>();
    if (m_pNonResidentInfo == NULL)
        return NULL;

    shared_ptr<MftRecordAttribute> pCurAttr = shared_from_this();

    if (pCurAttr->m_pHeader->Form.Nonresident.LowestVcn == 0)
        m_pNonResidentInfo->DataSize = pCurAttr->m_pHeader->Form.Nonresident.FileSize;

    const ULONGLONG clusterSize = pVolReader->GetBytesPerCluster();
    while (pCurAttr != NULL)
    {
        // A continuation's extents start at its lowest vcn, whatever came before: an extension record missing before
        // it leaves a gap, kept as zeros so the extents after it stay at their offsets
        const LONGLONG lowestVcn = pCurAttr->m_pHeader->Form.Nonresident.LowestVcn;
        if (clusterSize != 0 && lowestVcn >= 0
            && static_cast<ULONGLONG>(lowestVcn) <= (std::numeric_limits<ULONGLONG>::max)() / clusterSize)
        {
            const ULONGLONG start = static_cast<ULONGLONG>(lowestVcn) * clusterSize;
            if (start < m_pNonResidentInfo->ExtentsSize)
            {
                Log::Error(
                    "Skipped a continuation attribute overlapping the extents before it (lowest vcn: {}, expected: {})",
                    lowestVcn,
                    m_pNonResidentInfo->ExtentsSize / clusterSize);
                pCurAttr = pCurAttr->m_pContinuationAttribute.lock();
                continue;
            }

            if (start > m_pNonResidentInfo->ExtentsSize)
            {
                // No ReadReport on this branch: the gap is read as zeros, this line is all that tells it
                const ULONGLONG gapSize = start - m_pNonResidentInfo->ExtentsSize;
                Log::Error(
                    "Missing extents before a continuation attribute, read as zeros (lowest vcn: {}, missing: {} "
                    "bytes)",
                    lowestVcn,
                    gapSize);
                m_pNonResidentInfo->ExtentsVector.push_back(MFTUtils::NonResidentAttributeExtent(
                    0, gapSize, gapSize, m_pNonResidentInfo->ExtentsSize / clusterSize, true));
                m_pNonResidentInfo->ExtentsSize = start;
            }
        }

        if (FAILED(hr = MFTUtils::GetAttributeNRExtents(pCurAttr->m_pHeader, *m_pNonResidentInfo, pVolReader)))
        {
            Log::Debug(
                "Failed to decode the run list (lowest vcn: {}) [{}]",
                pCurAttr->m_pHeader->Form.Nonresident.LowestVcn,
                SystemError(hr));
            return NULL;
        }

        auto contAttr = pCurAttr->m_pContinuationAttribute.lock();
        std::swap(pCurAttr, contAttr);
    }

    if (m_pNonResidentInfo->DataSize > m_pNonResidentInfo->ExtentsSize)
    {
        // pad zeros at the end of all continuation attributes
        //
        // The trailing 'true' is the bZero flag: it must be passed as the fifth argument. Passing it
        // fourth binds it to LowestVCN (as 1) and silently leaves bZero defaulted to false, which makes
        // NTFSStream read this synthetic gap from disk offset 0 (the boot sector) instead of zero-filling
        // it.
        const auto ullGapSize = m_pNonResidentInfo->DataSize - m_pNonResidentInfo->ExtentsSize;
        const auto ulBytesPerCluster = pVolReader->GetBytesPerCluster();
        const ULONGLONG ullGapVcn =
            ulBytesPerCluster ? m_pNonResidentInfo->ExtentsSize / ulBytesPerCluster : 0ULL;

        m_pNonResidentInfo->ExtentsVector.push_back(
            MFTUtils::NonResidentAttributeExtent(0, ullGapSize, ullGapSize, ullGapVcn, true));
        m_pNonResidentInfo->ExtentsSize += m_pNonResidentInfo->DataSize - m_pNonResidentInfo->ExtentsSize;
    }
    else if (m_pNonResidentInfo->DataSize < m_pNonResidentInfo->ExtentsSize)
    {
        // remove slack space...
        // From the end of the segments, we decrement DataSize to reflect the portion of the allocated segments actually
        // hold data
        ULONGLONG ullSlackSpace = m_pNonResidentInfo->ExtentsSize - m_pNonResidentInfo->DataSize;
        ULONGLONG ullSlacked = 0LL;
        std::for_each(
            m_pNonResidentInfo->ExtentsVector.rbegin(),
            m_pNonResidentInfo->ExtentsVector.rend(),
            [ullSlackSpace, &ullSlacked](MFTUtils::NonResidentAttributeExtent& extent) {
                if (extent.DiskAlloc > (ullSlackSpace - ullSlacked))
                {
                    extent.DataSize -= ullSlackSpace - ullSlacked;
                    ullSlacked += extent.DiskAlloc - extent.DataSize;
                }
                else
                {
                    extent.DataSize = 0LL;
                    extent.bZero = true;
                    ullSlacked += extent.DiskAlloc - extent.DataSize;
                }
            });
    }

    _ASSERT(m_pNonResidentInfo->DataSize <= m_pNonResidentInfo->ExtentsSize);

    m_bNonResidentInfoPresent = true;
    return m_pNonResidentInfo.get();
}

HRESULT MftRecordAttribute::GetNonResidentSegmentsToRead(
    const std::shared_ptr<VolumeReader>& VolReader,
    ULONGLONG ullStartOffset,
    ULONGLONG ullBytesToRead,
    ULONGLONG ullBlockSize,
    std::vector<MFTUtils::DataSegment>& ListOfSegments)
{
    HRESULT hr = E_FAIL;

    if (VolReader == NULL)
        return E_POINTER;

    _ASSERT(m_pHeader != nullptr);

    if (m_pHeader->FormCode == NONRESIDENT_FORM)
    {
        MFTUtils::NonResidentDataAttrInfo* DataAttrInfo = GetNonResidentInformation(VolReader);

        if (DataAttrInfo == NULL)
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

        hr = S_OK;

        return MFTUtils::GetDataSegmentsToRead(
            *DataAttrInfo, ullStartOffset, ullBytesToRead, ListOfSegments, ullBlockSize);
    }
    return S_OK;
}

const MFTRecord* MftRecordAttribute::GetBaseRecord() const
{
    if (m_pHostRecord == nullptr)
    {
        return nullptr;
    }

    return m_pHostRecord->IsBaseRecord() ? m_pHostRecord : m_pHostRecord->GetFileBaseRecord();
}

HRESULT MftRecordAttribute::GetStreams(const std::shared_ptr<VolumeReader>& pVolReader)
{
    std::shared_ptr<ByteStream> rawStream, dataStream;
    return GetStreams(pVolReader, rawStream, dataStream);
}

void MftRecordAttribute::LogStreamRequest(const MFTRecord* baseRecord) const
{
    if (!baseRecord)
    {
        return;
    }

    std::wstring_view filename;
    auto pFileName = baseRecord->GetDefaultFileName();
    if (pFileName)
    {
        filename = std::wstring_view(pFileName->FileName, pFileName->FileNameLength);
    }

    std::wstring_view attributeName(NamePtr(), NameLength());
    if (attributeName.empty())
    {
        Log::Debug(
            L"Getting new streams for '{}' (base frn: {:#x}, frn: {:#x})",
            filename,
            baseRecord ? NtfsFullSegmentNumber(&baseRecord->GetFileReferenceNumber()) : 0,
            m_pHostRecord ? NtfsFullSegmentNumber(&m_pHostRecord->GetFileReferenceNumber()) : 0);
    }
    else
    {
        Log::Debug(
            L"Getting new streams for '{}:{}' (base frn: {:#x}, frn: {:#x})",
            filename,
            attributeName,
            baseRecord ? NtfsFullSegmentNumber(&baseRecord->GetFileReferenceNumber()) : 0,
            m_pHostRecord ? NtfsFullSegmentNumber(&m_pHostRecord->GetFileReferenceNumber()) : 0);
    }
}

HRESULT MftRecordAttribute::GetStreams(
    const std::shared_ptr<VolumeReader>& pVolReader,
    std::shared_ptr<ByteStream>& rawStream,
    std::shared_ptr<ByteStream>& dataStream)
{
    HRESULT hr = E_FAIL;

    // BEWARE: I am not sure what is the purpose of this
    if (m_Details && m_Details->GetDataStream() && m_Details->GetRawStream()
        && m_Details->GetDataStream()->IsOpen() == S_OK && m_Details->GetRawStream()->IsOpen() == S_OK)
    {
        rawStream = m_Details->GetRawStream();
        dataStream = m_Details->GetDataStream();
        return S_OK;
    }

    _ASSERT(pVolReader);
    _ASSERT(m_pHeader != nullptr);

    std::wstring_view filename;

    const auto baseRecord = GetBaseRecord();
    LogStreamRequest(baseRecord);

    if (m_pHeader->FormCode == NONRESIDENT_FORM)
    {
        if (m_pHeader->NameLength == 0 && baseRecord && baseRecord->IsOverlayFile())
        {
            // Handle transparently $DATA for WofCompressedData files
            const auto wofReparsePoint = ::GetWofReparsePoint(*baseRecord);
            if (!wofReparsePoint)
            {
                Log::Error("Invalid WOF record: missing WOF reparse point");
                return E_FAIL;
            }

            hr = wofReparsePoint->GetStreams(pVolReader, rawStream, dataStream);
            if (FAILED(hr))
            {
                Log::Error(
                    L"Failed to retrieve wof stream (algorithm: {}, id: {}) [{}]",
                    Ntfs::ToWString(wofReparsePoint->Algorithm()),
                    std::underlying_type_t<Ntfs::WofAlgorithm>(wofReparsePoint->Algorithm()),
                    SystemError(hr));
                return hr;
            }

            if (m_Details == nullptr)
            {
                m_Details = std::make_unique<DataDetails>();
            }

            m_Details->SetDataStream(dataStream);
            m_Details->SetRawStream(rawStream);
            return S_OK;
        }

        switch (m_pHeader->Form.Nonresident.CompressionUnit)
        {
            case 0: {
                auto stream = make_shared<NTFSStream>();
                if (FAILED(hr = stream->OpenStream(pVolReader, shared_from_this())))
                {
                    Log::Error("Failed to open NTFSStream [{}]", SystemError(hr));
                    return hr;
                }
                dataStream = rawStream = stream;
                if (m_Details == nullptr)
                    m_Details = std::make_unique<DataDetails>();
                if (m_Details != nullptr)
                {
                    m_Details->SetDataStream(dataStream);
                    m_Details->SetRawStream(rawStream);
                }
                return S_OK;
            }
            case 1:
            case 2:
            case 3: {
                Log::Info(
                    "Collect record with unsupported compression unit value: {}",
                    m_pHeader->Form.Nonresident.CompressionUnit);

                auto stream = make_shared<NTFSStream>();
                if (FAILED(hr = stream->OpenAllocatedDataStream(pVolReader, shared_from_this())))
                {
                    Log::Error(L"Failed to open NTFSStream [{}]", SystemError(hr));
                    return hr;
                }
                dataStream = rawStream = stream;
                if (m_Details == nullptr)
                    m_Details = std::make_unique<DataDetails>();
                if (m_Details != nullptr)
                {
                    m_Details->SetDataStream(dataStream);
                    m_Details->SetRawStream(rawStream);
                }
                return S_OK;
            }
            case 4: {
                auto rawdata = make_shared<NTFSStream>();
                if (FAILED(hr = rawdata->OpenAllocatedDataStream(pVolReader, shared_from_this())))
                {
                    Log::Error("Failed to open NTFSStream [{}]", SystemError(hr));
                    return hr;
                }

                auto datastream = make_shared<UncompressNTFSStream>();
                if (FAILED(hr = datastream->OpenAllocatedDataStream(pVolReader, shared_from_this())))
                {
                    Log::Error("Failed to open UncompressNTFSStream [{}]", SystemError(hr));
                    return hr;
                }
                else if (hr == S_FALSE && baseRecord == nullptr)
                {
                    Log::Debug("Issues when opening compressed file without base record");
                }
                else if (hr == S_FALSE)
                {
                    auto pFN = baseRecord->GetDefaultFileName();
                    if (pFN != nullptr && pFN->FileNameLength <= pVolReader->MaxComponentLength())
                    {
                        std::wstring_view fileName(pFN->FileName, pFN->FileNameLength);
                        Log::Debug(
                            L"Issues when opening compressed file: '{}' with record {:#x})",
                            fileName,
                            baseRecord->GetSafeMFTSegmentNumber());
                    }
                    else
                    {
                        Log::Debug(
                            L"Issues when opening compressed file with record {:#x})",
                            baseRecord->GetSafeMFTSegmentNumber());
                    }
                }
                dataStream = datastream;
                rawStream = rawdata;
                if (m_Details == nullptr)
                    m_Details = std::make_unique<DataDetails>();
                if (m_Details != nullptr)
                {
                    m_Details->SetDataStream(dataStream);
                    m_Details->SetRawStream(rawStream);
                }
                return S_OK;
            }
        }
    }
    else if (m_pHeader->FormCode == RESIDENT_FORM)
    {
        auto stream = make_shared<BufferStream<ORC_MAX_PATH>>();

        if (FAILED(hr = stream->Open()))
            return hr;

        const BufferView value = GetResidentValue(m_pHeader);
        if (value.size() != m_pHeader->Form.Resident.ValueLength)
        {
            Log::Debug("Invalid resident attribute: value out of its attribute");
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        ULONGLONG ullBytesWritten = 0LL;
        if (FAILED(hr = stream->Write(const_cast<uint8_t*>(value.data()), value.size(), &ullBytesWritten)))
        {
            Log::Debug("Failed to copy the resident value [{}]", SystemError(hr));
            return hr;
        }

        if (ullBytesWritten != value.size())
        {
            Log::Debug("Failed to copy the resident value (written: {})", ullBytesWritten);
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        rawStream = dataStream = stream;
        if (m_Details == nullptr)
            m_Details = std::make_unique<DataDetails>();
        if (m_Details != nullptr)
        {
            m_Details->SetDataStream(dataStream);
            m_Details->SetRawStream(rawStream);
        }
        return S_OK;
    }
    return E_FAIL;
}

HRESULT MftRecordAttribute::CleanCachedData()
{
    if (m_pNonResidentInfo != NULL)
    {
        m_pNonResidentInfo.reset();
        m_pNonResidentInfo = NULL;
    }
    m_Details.reset();
    return S_OK;
}

std::shared_ptr<ByteStream> MftRecordAttribute::GetDataStream(const std::shared_ptr<VolumeReader>& pVolReader)
{
    HRESULT hr = E_FAIL;

    if (!m_Details)
        m_Details = std::make_unique<DataDetails>();

    const auto stream = m_Details->GetDataStream();
    if (stream)
    {
        if (stream->IsOpen() == S_OK)
        {
            return stream;
        }

        Log::Debug("A cached data stream was closed and is being reopened");
    }

    std::shared_ptr<ByteStream> rawStream, dataStream;

    if (SUCCEEDED(hr = GetStreams(pVolReader, rawStream, dataStream)))
        return dataStream;
    return nullptr;
}

std::shared_ptr<ByteStream> MftRecordAttribute::GetRawStream(const std::shared_ptr<VolumeReader>& pVolReader)
{
    HRESULT hr = E_FAIL;

    if (!m_Details)
        m_Details = std::make_unique<DataDetails>();

    const auto stream = m_Details->GetRawStream();
    if (stream)
    {
        if (stream->IsOpen() == S_OK)
        {
            return stream;
        }

        Log::Debug("A cached raw stream was closed and is being reopened");
    }

    std::shared_ptr<ByteStream> rawStream, dataStream;

    if (SUCCEEDED(hr = GetStreams(pVolReader, rawStream, dataStream)))
        return rawStream;
    return nullptr;
}

HRESULT MftRecordAttribute::GetHashInformation(
    const std::shared_ptr<VolumeReader>& pVolReader,
    CryptoHashStream::Algorithm required)
{
    HRESULT hr = E_FAIL;

    if (!m_Details)
        m_Details = std::make_unique<DataDetails>();

    CryptoHashStream::Algorithm needed = CryptoHashStream::Algorithm::Undefined;

    if (HasFlag(required, CryptoHashStream::Algorithm::MD5) && m_Details->MD5().empty())
        needed |= CryptoHashStream::Algorithm::MD5;
    if (HasFlag(required, CryptoHashStream::Algorithm::SHA1) && m_Details->SHA1().empty())
        needed |= CryptoHashStream::Algorithm::SHA1;
    if (HasFlag(required, CryptoHashStream::Algorithm::SHA256) && m_Details->SHA256().empty())
        needed |= CryptoHashStream::Algorithm::SHA256;

    if (needed == CryptoHashStream::Algorithm::Undefined)
        return S_OK;

    auto stream = GetDataStream(pVolReader);
    if (!stream)
        return E_FAIL;

    if (FAILED(hr = stream->SetFilePointer(0LL, SEEK_SET, nullptr)))
    {
        Log::Debug("Failed to seek pointer to 0 for data attribute [{}]", SystemError(hr));
        return hr;
    }

    shared_ptr<CryptoHashStream> pHashStream = make_shared<CryptoHashStream>();
    if (!pHashStream)
        return E_OUTOFMEMORY;

    if (FAILED(hr = pHashStream->OpenToWrite(needed, nullptr)))
        return hr;

    ULONGLONG ullWritten = 0LL;
    if (FAILED(hr = stream->CopyTo(pHashStream, &ullWritten)))
        return hr;

    if (FAILED(hr = stream->SetFilePointer(0LL, SEEK_SET, nullptr)))
    {
        Log::Debug("Failed to seek pointer to 0 for data attribute [{}]", SystemError(hr));
        return hr;
    }

    if (HasFlag(needed, CryptoHashStream::Algorithm::MD5))
    {
        CBinaryBuffer md5;
        if (FAILED(hr = pHashStream->GetMD5(md5)))
            return hr;
        m_Details->SetMD5(std::move(md5));
    }
    if (HasFlag(needed, CryptoHashStream::Algorithm::SHA1))
    {
        CBinaryBuffer sha1;
        if (FAILED(hr = pHashStream->GetSHA1(sha1)))
            return hr;
        m_Details->SetSHA1(std::move(sha1));
    }
    if (HasFlag(needed, CryptoHashStream::Algorithm::SHA256))
    {
        CBinaryBuffer sha256;
        if (FAILED(hr = pHashStream->GetSHA256(sha256)))
            return hr;
        m_Details->SetSHA256(std::move(sha256));
    }

    return S_OK;
}

HRESULT IndexRootAttribute::Open()
{
    if (m_pRoot != nullptr)
        return S_OK;
    if (m_pHeader->FormCode == NONRESIDENT_FORM)
    {
        switch (m_pHeader->Form.Nonresident.CompressionUnit)
        {
            case 0: {
                Log::Error("NON RESIDENT $INDEX_ROOT attribute are not supported");
                return E_NOTIMPL;
            }
            default: {
                Log::Error("Compressed $INDEX_ROOT attribute are not supported");
                return E_NOTIMPL;
            }
        }
    }
    else if (m_pHeader->FormCode == RESIDENT_FORM)
    {
        // The cast applies to the value's address: casting the header first scaled ValueOffset by sizeof(INDEX_ROOT).
        const BufferView value = GetResidentValue(m_pHeader);
        if (value.size() < sizeof(INDEX_ROOT))
        {
            Log::Debug("Invalid $INDEX_ROOT: value of {} bytes is too short", value.size());
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        m_pRoot = reinterpret_cast<PINDEX_ROOT>(const_cast<uint8_t*>(value.data()));
        if (m_pRoot->BytesPerIndexBuffer == 0)
        {
            Log::Debug("Invalid $INDEX_ROOT: BytesPerIndexBuffer is zero");
            m_pRoot = nullptr;
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        return S_OK;
    }
    return S_OK;
}

HRESULT BitmapAttribute::LoadBitField(const std::shared_ptr<VolumeReader>& volreader)
{
    if (!m_bitset.empty())
        return S_OK;

    if (m_pHeader->FormCode == RESIDENT_FORM)
    {
        // An empty view is legitimate only for a zero-length value, otherwise the value lies out of its attribute
        const BufferView value = GetResidentValue(m_pHeader);
        if (value.empty() && m_pHeader->Form.Resident.ValueLength != 0)
        {
            Log::Debug("Invalid $BITMAP: resident value out of its attribute");
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        m_bitset = BitsetFromContainer<decltype(m_bitset)::block_type>(
            std::string_view(reinterpret_cast<const char*>(value.data()), value.size()));

        return S_OK;
    }
    else
    {
        HRESULT hr = S_OK;
        ULONGLONG ullBytesToRead = 0;
        ULONGLONG ullBytesRead = 0;

        if (FAILED(hr = DataSize(volreader, ullBytesToRead)))
            return hr;

        std::shared_ptr<MftRecordAttribute> attr = shared_from_this();

        CBinaryBuffer pData;

        // BEWARE: Do not reserve space because the ReadData function will append bytes to the buffer.
        // To be sure there is no issue the ReadData function now set the buffer to 0 at the beginning.
        // pData.SetCount(static_cast<size_t>(ullBytesToRead));

        if (FAILED(hr = m_pHostRecord->ReadData(volreader, attr, 0, ullBytesToRead, pData, &ullBytesRead)))
            return hr;

        if (ullBytesToRead != ullBytesRead)
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

        m_bitset = BitsetFromContainer<decltype(m_bitset)::block_type>(pData);
        return S_OK;
    }
}

HRESULT ExtendedAttribute::ReadData(const std::shared_ptr<VolumeReader>& VolReader)
{
    HRESULT hr = E_FAIL;
    ULONGLONG ullBytesToRead = 0;
    ULONGLONG ullBytesRead = 0;

    if (FAILED(hr = DataSize(VolReader, ullBytesToRead)))
        return hr;

    std::shared_ptr<MftRecordAttribute> attr = shared_from_this();

    if (FAILED(hr = m_pHostRecord->ReadData(VolReader, attr, 0, ullBytesToRead, m_RawData, &ullBytesRead)))
        return hr;

    if (ullBytesToRead == ullBytesRead)
        return S_OK;
    return E_FAIL;
}

HRESULT ExtendedAttribute::Parse(const std::shared_ptr<VolumeReader>& VolReader)
{
    if (m_bParsed)
        return S_OK;
    HRESULT hr = E_FAIL;
    if (FAILED(hr = ReadData(VolReader)))
        return hr;

    PFILE_FULL_EA_INFORMATION pEAInfo = EAInformation();
    PFILE_FULL_EA_INFORMATION pBase = pEAInfo;
    const BYTE* bufEnd = reinterpret_cast<const BYTE*>(pBase) + EASize();

    wstringstream EANameStream;

    while (true)
    {
        const BYTE* pEntry = reinterpret_cast<const BYTE*>(pEAInfo);

        // The fixed entry header must fit before any forged length field is read.
        if (pEntry < reinterpret_cast<const BYTE*>(pBase) || pEntry > bufEnd
            || static_cast<size_t>(bufEnd - pEntry) < FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName))
        {
            break;
        }

        // The name, its separating NUL, and the value must all fit within the buffer.
        const BYTE* pName = reinterpret_cast<const BYTE*>(pEAInfo->EaName);
        if (static_cast<size_t>(bufEnd - pName)
            < static_cast<size_t>(pEAInfo->EaNameLength) + 1 + pEAInfo->EaValueLength)
        {
            Log::Debug("Forged $EA: name/value length out of bounds");
            break;
        }

        WCHAR szName[ORC_MAX_PATH];

        if (FAILED(hr = AnsiToWide(pEAInfo->EaName, pEAInfo->EaNameLength, szName, ORC_MAX_PATH)))
            return hr;

        m_Items.push_back(pair<wstring, CBinaryBuffer>(
            wstring(szName),
            CBinaryBuffer(((BYTE*)pEAInfo->EaName) + pEAInfo->EaNameLength + 1, pEAInfo->EaValueLength)));

        if (pEAInfo->NextEntryOffset == 0)
        {
            break;
        }

        // Advance strictly forward and stay within the buffer to avoid OOB / infinite loops on forged offsets.
        const BYTE* pNext = pEntry + pEAInfo->NextEntryOffset;
        if (pNext <= pEntry || pNext > bufEnd)
        {
            break;
        }

        pEAInfo = (PFILE_FULL_EA_INFORMATION)pNext;
    }

    m_bParsed = true;
    return S_OK;
}

HRESULT ExtendedAttribute::CleanCachedData()
{
    MftRecordAttribute::CleanCachedData();
    m_Items.clear();
    m_RawData.RemoveAll();
    m_bParsed = false;
    return S_OK;
}

REPARSE_POINT_TYPE_AND_FLAGS Orc::ReparsePointAttribute::GetReparsePointType(PATTRIBUTE_RECORD_HEADER pHeader)
{
    return GetReparsePointType(GetResidentValue(pHeader));
}

REPARSE_POINT_TYPE_AND_FLAGS Orc::ReparsePointAttribute::GetReparsePointType(BufferView value)
{
    if (value.size() < sizeof(REPARSE_POINT_ATTRIBUTE::TypeAndFlags))
        return (REPARSE_POINT_TYPE_AND_FLAGS)0L;

    const REPARSE_POINT_ATTRIBUTE* pReparse = reinterpret_cast<const REPARSE_POINT_ATTRIBUTE*>(value.data());
    return (REPARSE_POINT_TYPE_AND_FLAGS)pReparse->TypeAndFlags;
}

HRESULT ReparsePointAttribute::Parse()
{
    // Bounded by the value, not the attribute record: the bytes after ValueLength are not reparse data.
    const BufferView value =
        m_pHeader->FormCode == RESIDENT_FORM ? GetResidentValue(m_pHeader) : BufferView(m_nonResidentValue);

    m_Flags = GetReparsePointType(value);

    if (value.size() < FIELD_OFFSET(REPARSE_POINT_ATTRIBUTE, Data))
    {
        Log::Debug("Forged $REPARSE_POINT: header out of bounds");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const BYTE* valueEnd = value.data() + value.size();
    PREPARSE_POINT_ATTRIBUTE pReparse = (PREPARSE_POINT_ATTRIBUTE)value.data();
    const BYTE* pReparseData = reinterpret_cast<const BYTE*>(pReparse->Data);

    const BYTE* reparseEnd = pReparseData + pReparse->DataLength;
    if (reparseEnd > valueEnd)
        reparseEnd = valueEnd;

    if (reparseEnd < pReparseData
        || static_cast<size_t>(reparseEnd - pReparseData) < FIELD_OFFSET(REPARSE_POINT_DATA, Data))
    {
        Log::Debug("Forged $REPARSE_POINT: reparse data out of bounds");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    PREPARSE_POINT_DATA pData = (PREPARSE_POINT_DATA)pReparseData;
    const BYTE* namesBase = reinterpret_cast<const BYTE*>(pData->Data);

    auto nameInBounds = [namesBase, reparseEnd](USHORT offset, USHORT length) -> bool {
        const BYTE* start = namesBase + offset;
        return start >= namesBase && start <= reparseEnd && static_cast<size_t>(reparseEnd - start) >= length;
    };

    if (!nameInBounds(pData->SubstituteNameOffset, pData->SubstituteNameLength)
        || !nameInBounds(pData->PrintNameOffset, pData->PrintNameLength))
    {
        Log::Debug("Forged $REPARSE_POINT: name offset/length out of bounds");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    strSubstituteName.assign(
        (WCHAR*)(namesBase + pData->SubstituteNameOffset), pData->SubstituteNameLength / sizeof(WCHAR));
    strPrintName.assign((WCHAR*)(namesBase + pData->PrintNameOffset), pData->PrintNameLength / sizeof(WCHAR));

    return S_OK;
}

HRESULT ReparsePointAttribute::CleanCachedData()
{
    strSubstituteName.clear();
    strPrintName.clear();
    return S_OK;
}

WOFReparseAttribute::WOFReparseAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord, std::error_code& ec)
    : WOFReparseAttribute(pHeader, pRecord, GetResidentValue(pHeader), ec)
{
}

WOFReparseAttribute::WOFReparseAttribute(
    PATTRIBUTE_RECORD_HEADER pHeader,
    MFTRecord* pRecord,
    BufferView value,
    std::error_code& ec)
    : ReparsePointAttribute(pHeader, pRecord)
    , m_provider(Ntfs::WofProviderType::kFile)
    , m_algorithm(Ntfs::WofAlgorithm::kUnknown)
{
    // DataLength is read from disk: the WOF header it announces must lie inside the attribute value.
    if (value.size() < FIELD_OFFSET(REPARSE_POINT_ATTRIBUTE, Data))
    {
        Log::Debug("Forged wof $REPARSE_POINT: header out of bounds (value length: {})", value.size());
        ec = std::make_error_code(std::errc::bad_message);
        return;
    }

    const REPARSE_POINT_ATTRIBUTE* pReparse = reinterpret_cast<const REPARSE_POINT_ATTRIBUTE*>(value.data());
    if (pReparse->DataLength > value.size() - FIELD_OFFSET(REPARSE_POINT_ATTRIBUTE, Data))
    {
        Log::Debug(
            "Forged wof $REPARSE_POINT: data length {} out of the value (value length: {})",
            pReparse->DataLength,
            value.size());
        ec = std::make_error_code(std::errc::bad_message);
        return;
    }

    BufferView repasePointView(reinterpret_cast<const uint8_t*>(pReparse->Data), pReparse->DataLength);

    const auto wofHeader = Ntfs::WofReparsePoint::Parse(repasePointView);
    if (!wofHeader)
    {
        Log::Debug("Invalid wof header [{}]", wofHeader.error());
        ec = wofHeader.error();
        return;
    }

    m_provider = wofHeader.value().Provider();
    m_algorithm = wofHeader.value().CompressionFormat();
};

HRESULT WOFReparseAttribute::GetStreams(
    const std::shared_ptr<VolumeReader>& pVolReader,
    std::shared_ptr<ByteStream>& rawStream,
    std::shared_ptr<ByteStream>& dataStream)
{
    if (m_provider != Ntfs::WofProviderType::kFile)
    {
        Log::Debug("WOF WIM provider: the content is in a WIM file outside the volume, not read");
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }

    auto baseRecord = GetBaseRecord();
    if (!baseRecord)
    {
        Log::Error("Invalid WOF base record: nullptr");
        return E_FAIL;
    }

    auto dataAttribute = ::GetWofDataAttribute(*baseRecord);
    if (!dataAttribute)
    {
        Log::Error("Failed to retrieve wof $DATA attribute");
        return E_FAIL;
    }

    auto wofAttribute = baseRecord->GetDataAttribute(L"WofCompressedData");
    if (!wofAttribute)
    {
        Log::Error("Invalid WOF record: missing 'WofCompressedData' attribute");
        return E_FAIL;
    }

    // Valid data length of the WofCompressedData attribute (NOT the cluster-rounded allocated size).
    // The last WOF chunk's size is derived from this; using the allocated size would append trailing
    // padding to the last chunk and break its decompression.
    uint64_t wofCompressedSize = 0;

    if (wofAttribute->IsResident())
    {
        auto bufferStream = make_shared<BufferStream<2048>>();
        HRESULT hr = bufferStream->Open();
        if (FAILED(hr))
        {
            return hr;
        }

        const BufferView value = GetResidentValue(wofAttribute->Header());
        if (value.size() != wofAttribute->Header()->Form.Resident.ValueLength)
        {
            Log::Error("Invalid WOF record: 'WofCompressedData' value out of its attribute");
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        ULONGLONG ullBytesWritten = 0LL;
        hr = bufferStream->Write(const_cast<uint8_t*>(value.data()), value.size(), &ullBytesWritten);
        if (FAILED(hr))
        {
            Log::Debug("Failed to copy the resident 'WofCompressedData' value [{}]", SystemError(hr));
            return hr;
        }

        if (ullBytesWritten != value.size())
        {
            Log::Debug("Failed to copy the resident 'WofCompressedData' value (written: {})", ullBytesWritten);
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        wofCompressedSize = value.size();
        rawStream = bufferStream;
    }
    else
    {
        auto stream = make_shared<NTFSStream>();
        HRESULT hr = stream->OpenAllocatedDataStream(pVolReader, wofAttribute);
        if (FAILED(hr))
        {
            Log::Error(L"Failed to open NTFSStream [{}]", SystemError(hr));
            return hr;
        }

        // Nonresident: checked in '::GetWofDataAttribute()'
        Log::Debug(
            "Open WOF stream (algorithm: {}, compressed size: {} uncompressed size: {})",
            ToString(m_algorithm),
            stream->GetSize(),
            dataAttribute->Header()->Form.Nonresident.FileSize);

        wofCompressedSize = wofAttribute->Header()->Form.Nonresident.FileSize;
        rawStream = stream;
    }

    auto wofStream = make_shared<UncompressWofStream>();
    HRESULT hr = wofStream->Open(
        rawStream, m_algorithm, dataAttribute->Header()->Form.Nonresident.FileSize, wofCompressedSize);
    if (FAILED(hr))
    {
        Log::Debug("Failed to open wof stream [{}]", SystemError(hr));
        return hr;
    }

    dataStream = wofStream;
    return S_OK;
}
