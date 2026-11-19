//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//

#pragma once

#include "OrcLib.h"

#include "NtfsDataStructures.h"

#include "VolumeReader.h"
#include "DataDetails.h"
#include "MFTUtils.h"
#include "CryptoHashStream.h"
#include "Filesystem/Ntfs/Attribute/ReparsePoint/WofReparsePoint.h"
#include "Filesystem/Ntfs/Compression/WofAlgorithm.h"
#include "Utils/BufferView.h"

#include <vector>
#include <boost/dynamic_bitset/dynamic_bitset.hpp>

#pragma managed(push, off)

namespace Orc {

class MFTRecord;
class AttributeList;
class AttributeListEntry;

// The value of a resident attribute, bounded by its ValueLength and by the attribute's RecordLength; empty for a
// null or nonresident header or a value running past the attribute. A fixed struct may only be read from the value
// when its size fits in it: bytes past ValueLength belong to padding or to the next attribute.
BufferView GetResidentValue(const ATTRIBUTE_RECORD_HEADER* pHeader);

class MftRecordAttribute : public std::enable_shared_from_this<MftRecordAttribute>
{
    friend class MFTWalker;
    friend class MFTRecord;
    friend class AttributeList;
    friend class AttributeListEntry;

protected:
    PATTRIBUTE_RECORD_HEADER m_pHeader;
    MFTRecord* m_pHostRecord;

    std::unique_ptr<MFTUtils::NonResidentDataAttrInfo> m_pNonResidentInfo;

    std::weak_ptr<MftRecordAttribute> m_pContinuationAttribute;
    std::unique_ptr<DataDetails> m_Details;
    bool m_bNonResidentInfoPresent;
    LONGLONG m_LowestVcn;

public:
    MftRecordAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pHostingRecord)
        : m_pHeader(pHeader)
        , m_pHostRecord(pHostingRecord)
        , m_bNonResidentInfoPresent(false)
        , m_LowestVcn(0)
    {
        if (pHeader != NULL)
            if (pHeader->FormCode == NONRESIDENT_FORM)
            {
                if (pHeader->Form.Nonresident.LowestVcn)
                    m_LowestVcn = pHeader->Form.Nonresident.LowestVcn;
            }
    }

    MftRecordAttribute()
    {
        m_pHostRecord = NULL;
        m_pHeader = NULL;
        m_bNonResidentInfoPresent = false;
        m_pNonResidentInfo = NULL;
        m_LowestVcn = 0;
        m_pContinuationAttribute.reset();
    }
    bool operator==(const MftRecordAttribute&) = delete;

    PATTRIBUTE_RECORD_HEADER Header() const { return m_pHeader; };

    ATTRIBUTE_TYPE_CODE TypeCode() const
    {
        if (m_pHeader)
            return m_pHeader->TypeCode;
        return $UNUSED;
    }

    UCHAR NameLength() const { return m_pHeader != NULL ? m_pHeader->NameLength : 0; };
    WCHAR* NamePtr() const { return m_pHeader != NULL ? (WCHAR*)(((BYTE*)m_pHeader) + m_pHeader->NameOffset) : NULL; };

    bool NameEquals(LPCWSTR szAttrName)
    {
        size_t other_namelen = wcslen(szAttrName);
        size_t my_nnamelen = NameLength();

        if (other_namelen != my_nnamelen)
            return false;
        else
            return !wcsncmp(NamePtr(), szAttrName, std::max(my_nnamelen, other_namelen));
    }

    bool IsResident() const
    {
        if (m_pHeader == nullptr)
            return true;
        if (m_pHeader->FormCode == RESIDENT_FORM)
            return true;
        return false;
    };

    bool IsNonResident() const
    {
        if (m_pHeader == nullptr)
            return true;
        if (m_pHeader->FormCode == NONRESIDENT_FORM)
            return true;
        return false;
    };

    MFTUtils::NonResidentDataAttrInfo* GetNonResidentInformation(const std::shared_ptr<VolumeReader>& pVolReader);

    bool IsContinuation() const
    {
        if (m_pHeader->FormCode == RESIDENT_FORM)
            return false;
        if (m_pHeader->Form.Nonresident.LowestVcn == 0)
            return false;
        return true;
    };

    HRESULT GetNonResidentSegmentsToRead(
        const std::shared_ptr<VolumeReader>& VolReader,
        ULONGLONG ullStartOffset,
        ULONGLONG ullBytesToRead,
        ULONGLONG ullBlockSize,
        std::vector<MFTUtils::DataSegment>& ListOfSegments);

    // Size Information
    HRESULT DataSize(const std::shared_ptr<VolumeReader>& pVolReader, DWORDLONG& DataSize);
    HRESULT AllocatedSize(const std::shared_ptr<VolumeReader>& pVolReader, DWORDLONG& AllocSize);

    const std::unique_ptr<DataDetails>& GetDetails()
    {
        if (m_Details == nullptr)
            m_Details.reset(new DataDetails());
        return m_Details;
    }

    HRESULT GetStreams(
        const std::shared_ptr<VolumeReader>& pVolReader,
        std::shared_ptr<ByteStream>& rawStream,
        std::shared_ptr<ByteStream>& dataStream);
    HRESULT GetStreams(const std::shared_ptr<VolumeReader>& pVolReader);

    std::shared_ptr<ByteStream> GetDataStream(const std::shared_ptr<VolumeReader>& pVolReader);
    std::shared_ptr<ByteStream> GetRawStream(const std::shared_ptr<VolumeReader>& pVolReader);

    HRESULT GetHashInformation(const std::shared_ptr<VolumeReader>& pVolReader, CryptoHashStream::Algorithm required);

    HRESULT AddContinuationAttribute(const std::shared_ptr<MftRecordAttribute>& pMftRecordAttribute);

    const MFTRecord* GetBaseRecord() const;

    virtual HRESULT CleanCachedData();

    virtual ~MftRecordAttribute() { m_pNonResidentInfo.reset(); };

private:
    void LogStreamRequest(const MFTRecord* baseRecord) const;
};

class AttributeListAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

private:
    AttributeListAttribute() = delete;
    bool operator==(const AttributeListAttribute&) const = delete;

public:
    AttributeListAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord) {};

    virtual ~AttributeListAttribute() { CleanCachedData(); }
};

class DataAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

private:
    DataAttribute() = delete;
    bool operator==(const DataAttribute&) const = delete;

public:
    DataAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord) {};

    virtual ~DataAttribute() { CleanCachedData(); }
};

class IndexRootAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

private:
    PINDEX_ROOT m_pRoot;

    IndexRootAttribute() = delete;
    bool operator==(const IndexRootAttribute&) const = delete;

public:
    IndexRootAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord)
    {
        // Every accessor dereferences m_pRoot: map it only over a value that holds a whole INDEX_ROOT.
        const BufferView value = GetResidentValue(m_pHeader);
        if (value.size() >= sizeof(INDEX_ROOT))
        {
            m_pRoot = reinterpret_cast<PINDEX_ROOT>(const_cast<uint8_t*>(value.data()));
        }
        else
            m_pRoot = nullptr;
    };

    virtual HRESULT Open();

    ATTRIBUTE_TYPE_CODE IndexedAttributeType() const
    {
        if (m_pRoot != nullptr)
            return m_pRoot->IndexedAttributeType;
        return $UNUSED;
    };

    ULONG SizePerIndex() const
    {
        if (m_pRoot != nullptr)
            return m_pRoot->BytesPerIndexBuffer;
        return 0L;
    }
    ULONG BlocksPerIndex() const
    {
        if (m_pRoot != nullptr)
            return m_pRoot->BlocksPerIndexBuffer;
        return 0L;
    }

    // m_pRoot is null for a (malformed) nonresident $INDEX_ROOT
    PINDEX_ENTRY FirstIndexEntry() const
    {
        if (m_pRoot == nullptr)
        {
            return nullptr;
        }

        return (PINDEX_ENTRY)NtfsFirstIndexEntry(&m_pRoot->IndexHeader);
    }

    LPBYTE IndexEntriesEnd() const
    {
        LPBYTE recordEnd = ((LPBYTE)m_pHeader) + m_pHeader->RecordLength;
        if (m_pRoot == nullptr)
            return recordEnd;

        LPBYTE valueEnd =
            ((LPBYTE)m_pHeader) + m_pHeader->Form.Resident.ValueOffset + m_pHeader->Form.Resident.ValueLength;
        return valueEnd < recordEnd ? valueEnd : recordEnd;
    }

    LPBYTE FirstFreeByte()
    {
        if (m_pRoot == nullptr)
        {
            return nullptr;
        }

        return ((LPBYTE)NtfsFirstIndexEntry(&m_pRoot->IndexHeader)) + m_pRoot->IndexHeader.FirstFreeByte;
    }
    virtual ~IndexRootAttribute() { CleanCachedData(); }
};

class IndexAllocationAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

private:
    IndexAllocationAttribute() = delete;
    bool operator==(const IndexAllocationAttribute&) const = delete;

public:
    IndexAllocationAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord) {};

    virtual ~IndexAllocationAttribute() { CleanCachedData(); }
};

class BitmapAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

public:
    // BEWARE: boost::dynamic_bitset<T>::append will complete the missing bytes if type is smaller
    // BEWARE: this is the bitset's STORAGE unit, it must not be used to index the bitset
    using block_type = uint8_t;

    BitmapAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord) {

        };

    HRESULT LoadBitField(const std::shared_ptr<VolumeReader>& volreader);

    bool operator[](size_t index) const { return m_bitset[index]; }

    const boost::dynamic_bitset<block_type>& Bits() const { return m_bitset; }

    virtual ~BitmapAttribute() { CleanCachedData(); }

private:
    BitmapAttribute() = delete;
    bool operator==(const IndexRootAttribute&) const = delete;

    boost::dynamic_bitset<block_type> m_bitset;
};

class ReparsePointAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

private:
    REPARSE_POINT_TYPE_AND_FLAGS m_Flags;
    std::wstring strSubstituteName;
    std::wstring strPrintName;

    // The value of a non resident attribute, read from the volume by MFTRecord::ParseAttribute (empty if it failed)
    std::vector<uint8_t> m_nonResidentValue;

public:
    ReparsePointAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord) {};

    const std::wstring PrintName() const { return strPrintName; }
    const std::wstring SubstituteName() const { return strSubstituteName; }

    static REPARSE_POINT_TYPE_AND_FLAGS GetReparsePointType(PATTRIBUTE_RECORD_HEADER pHeader);
    static REPARSE_POINT_TYPE_AND_FLAGS GetReparsePointType(BufferView value);

    static bool IsJunction(REPARSE_POINT_TYPE_AND_FLAGS flags) { return flags == IO_REPARSE_TAG_MOUNT_POINT; }
    static bool IsSymbolicLink(REPARSE_POINT_TYPE_AND_FLAGS flags) { return flags == IO_REPARSE_TAG_SYMLINK; }
    static bool IsWindowsOverlayFile(REPARSE_POINT_TYPE_AND_FLAGS flags) { return flags == 0x80000017; }

    REPARSE_POINT_TYPE_AND_FLAGS Flags() const { return m_Flags; }

    HRESULT Parse();
    HRESULT CleanCachedData();
    virtual ~ReparsePointAttribute() { CleanCachedData(); }
};

class JunctionReparseAttribute : public ReparsePointAttribute
{
public:
    JunctionReparseAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : ReparsePointAttribute(pHeader, pRecord) {};
};

class SymlinkReparseAttribute : public ReparsePointAttribute
{
public:
    SymlinkReparseAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : ReparsePointAttribute(pHeader, pRecord) {};
};

class WOFReparseAttribute : public ReparsePointAttribute
{
public:
    WOFReparseAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord, std::error_code& ec);

    // 'value' is the $REPARSE_POINT value, read from the volume when the attribute is non resident
    WOFReparseAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord, BufferView value, std::error_code& ec);

    Ntfs::WofProviderType Provider() const { return m_provider; }
    Ntfs::WofAlgorithm Algorithm() const { return m_algorithm; }

    HRESULT GetStreams(
        const std::shared_ptr<VolumeReader>& pVolReader,
        std::shared_ptr<ByteStream>& rawStream,
        std::shared_ptr<ByteStream>& dataStream);

private:
    Ntfs::WofProviderType m_provider;
    Ntfs::WofAlgorithm m_algorithm;
};

class ExtendedAttribute : public MftRecordAttribute
{
    friend class MFTRecord;

public:
    typedef std::pair<std::wstring, CBinaryBuffer> Item;

private:
    CBinaryBuffer m_RawData;

    bool m_bParsed;
    std::vector<Item> m_Items;

    ExtendedAttribute() = delete;
    bool operator==(const ExtendedAttribute&) const = delete;

public:
    ExtendedAttribute(PATTRIBUTE_RECORD_HEADER pHeader, MFTRecord* pRecord)
        : MftRecordAttribute(pHeader, pRecord)
        , m_bParsed(false) {};

    PFILE_FULL_EA_INFORMATION EAInformation() { return (PFILE_FULL_EA_INFORMATION)m_RawData.GetData(); }
    size_t EASize() { return m_RawData.GetCount(); }

    HRESULT ReadData(const std::shared_ptr<VolumeReader>& VolReader);

    HRESULT Parse(const std::shared_ptr<VolumeReader>& VolReader);

    const std::vector<std::pair<std::wstring, CBinaryBuffer>>& Items() const { return m_Items; };

    HRESULT CleanCachedData();
    virtual ~ExtendedAttribute() { CleanCachedData(); }
};

}  // namespace Orc
#pragma managed(pop)
