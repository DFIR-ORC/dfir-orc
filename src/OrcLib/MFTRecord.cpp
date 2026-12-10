//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#include "stdafx.h"

#include <vector>
#include <algorithm>

#include "MFTRecord.h"
#include "MftRecordAttribute.h"
#include "AttributeList.h"
#include "VolumeReader.h"
#include "Text/Fmt/Offset.h"
#include "Log/Log.h"
#include "Utils/BufferSpan.h"

using namespace std;

using namespace Orc;

namespace {

// Bytes an attribute record must span before the fields of the form it declares can be read. The caller only
// guarantees the fixed header, which stops at Form, so a record too short for its own form is rejected before any
// Form field is touched.
DWORD MinimumAttributeLength(UCHAR formCode)
{
    if (formCode == RESIDENT_FORM)
        return RTL_SIZEOF_THROUGH_FIELD(ATTRIBUTE_RECORD_HEADER, Form.Resident.Reserved);

    if (formCode == NONRESIDENT_FORM)
        return RTL_SIZEOF_THROUGH_FIELD(ATTRIBUTE_RECORD_HEADER, Form.Nonresident.TotalAllocated);

    return FIELD_OFFSET(ATTRIBUTE_RECORD_HEADER, Form);
}

bool IsAttributeInBounds(const ATTRIBUTE_RECORD_HEADER* pAttribute, DWORD dwAttributeLen)
{
    const DWORD recordLength = pAttribute->RecordLength;
    if (recordLength > dwAttributeLen)
        return false;

    if (recordLength < MinimumAttributeLength(pAttribute->FormCode))
        return false;

    if (pAttribute->NameLength != 0)
    {
        const DWORD nameOffset = pAttribute->NameOffset;
        const DWORD nameBytes = static_cast<DWORD>(pAttribute->NameLength) * sizeof(WCHAR);
        if (nameOffset > recordLength || nameBytes > recordLength - nameOffset)
            return false;
    }

    if (pAttribute->FormCode == RESIDENT_FORM)
    {
        const DWORD valueOffset = pAttribute->Form.Resident.ValueOffset;
        const DWORD valueLength = pAttribute->Form.Resident.ValueLength;
        if (valueOffset > recordLength || valueLength > recordLength - valueOffset)
            return false;
    }
    else if (pAttribute->FormCode == NONRESIDENT_FORM)
    {
        if (pAttribute->Form.Nonresident.MappingPairsOffset > recordLength)
            return false;
    }

    return true;
}

// An NTFS 1.2 $STANDARD_INFORMATION stops before OwnerId; NTFS 3.x appends OwnerId, SecurityId, QuotaCharged and USN.
const size_t kLegacyStandardInformationSize = FIELD_OFFSET(STANDARD_INFORMATION, OwnerId);

// IndexRootAttribute only maps m_pRoot for a resident form, and its accessors dereference it unconditionally.
// IsAttributeInBounds() has already checked the resident value lies inside the record, so a value long enough
// for an INDEX_ROOT is entirely dereferenceable.
bool IsUsableIndexRoot(const ATTRIBUTE_RECORD_HEADER* pAttribute)
{
    if (pAttribute->FormCode != RESIDENT_FORM)
    {
        return false;
    }

    return pAttribute->Form.Resident.ValueLength >= sizeof(INDEX_ROOT);
}

// What a record with no attribute list has: one is allocated only when there is an attribute to register, so a
// record holding none - an incomplete or forged one - never gets a list at all, and every reader of it would
// otherwise dereference a null pointer.
const std::vector<AttributeListEntry> kNoAttributes;

// The value of a non resident $REPARSE_POINT, at most the 16 KB a reparse point can hold
HRESULT ReadNonResidentReparseValue(
    const std::shared_ptr<VolumeReader>& volume,
    PATTRIBUTE_RECORD_HEADER header,
    MFTRecord& record,
    std::vector<uint8_t>& value)
{
    constexpr ULONGLONG kMaxReparseValueSize = 16 * 1024;

    if (header->Form.Nonresident.LowestVcn != 0)
    {
        Log::Debug("Non resident $REPARSE_POINT starting at vcn {}", header->Form.Nonresident.LowestVcn);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const ULONGLONG size = header->Form.Nonresident.FileSize;
    if (size > kMaxReparseValueSize)
    {
        Log::Debug("Non resident $REPARSE_POINT too large (size: {})", size);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const auto attribute = std::make_shared<MftRecordAttribute>(header, &record);
    CBinaryBuffer buffer;
    ULONGLONG read = 0;
    HRESULT hr = record.ReadData(volume, attribute, 0, size, buffer, &read);
    if (FAILED(hr))
    {
        Log::Debug("Failed to read a non resident $REPARSE_POINT [{}]", SystemError(hr));
        return hr;
    }

    if (read != size || buffer.GetCount() != size)
    {
        Log::Debug("Short read of a non resident $REPARSE_POINT (read: {}, size: {})", read, size);
        return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
    }

    value.assign(buffer.GetData(), buffer.GetData() + buffer.GetCount());
    return S_OK;
}

}  // namespace

HRESULT MFTRecord::ParseRecord(
    const std::shared_ptr<VolumeReader>& VolReader,
    PFILE_RECORD_SEGMENT_HEADER pRecord,
    DWORD dwRecordLen,
    MFTRecord* pBaseRecord)
{
    HRESULT hr = E_FAIL;

    if (pRecord == NULL)
        return E_POINTER;

    m_pRecord = pRecord;

    if (m_pBaseFileRecord == nullptr && pBaseRecord != nullptr)
        m_pBaseFileRecord = pBaseRecord;

    if (m_pBaseFileRecord != nullptr && !m_pBaseFileRecord->IsParsed())
    {
        if (FAILED(
                hr = m_pBaseFileRecord->ParseRecord(
                    VolReader, m_pBaseFileRecord->m_pRecord, VolReader->GetBytesPerFRS(), NULL)))
        {
            Log::Debug(
                L"Skipping... Base Record could not be parsed... (FRN: {:#x}, [{}])",
                NtfsFullSegmentNumber(&(m_pBaseFileRecord->m_FileReferenceNumber)),
                SystemError(hr));
            return hr;
        }
    }
    if (IsParsed())
        return S_OK;

    if ((pRecord->MultiSectorHeader.Signature[0] != 'F') || (pRecord->MultiSectorHeader.Signature[1] != 'I')
        || (pRecord->MultiSectorHeader.Signature[2] != 'L') || (pRecord->MultiSectorHeader.Signature[3] != 'E'))
    {
        Log::Debug(
            L"Skipping... MultiSectorHeader.Signature is not FILE - \"{}{}{}{}\".",
            pRecord->MultiSectorHeader.Signature[0],
            pRecord->MultiSectorHeader.Signature[1],
            pRecord->MultiSectorHeader.Signature[2],
            pRecord->MultiSectorHeader.Signature[3]);
        return S_FALSE;
    }

    if (!m_bIsMultiSectorFixed)
    {
        if (FAILED(hr = MFTUtils::MultiSectorFixup(pRecord, VolReader)))
        {
            return hr;
        }
        m_bIsMultiSectorFixed = true;
    }

    // check if this is not a base file record segment
    if (0 != NtfsFullSegmentNumber(&(pRecord->BaseFileRecordSegment)) && pBaseRecord == NULL)
    {
        Log::Debug(
            L"Skipping child record (no base File Record yet) (frn: {:#x})",
            NtfsFullSegmentNumber(&(pRecord->BaseFileRecordSegment)));
        m_bParsed = false;
        return S_OK;
    }

    if (pRecord->FirstAttributeOffset > dwRecordLen)
    {
        Log::Info(
            L"Skipping record which length is smaller than first attribute offset (length: {}, offset: {:#x})",
            dwRecordLen,
            pRecord->FirstAttributeOffset);
        return S_FALSE;
    }

    PATTRIBUTE_RECORD_HEADER pFirstAttr = (PATTRIBUTE_RECORD_HEADER)((LPBYTE)pRecord + pRecord->FirstAttributeOffset);
    DWORD dwAllAttrLength = dwRecordLen - pRecord->FirstAttributeOffset;

    //
    // Go through each attribute
    //
    PATTRIBUTE_RECORD_HEADER pCurAttr = pFirstAttr;
    DWORD dwAttrLeftToParse = dwAllAttrLength;

    while (dwAttrLeftToParse > 0)
    {

        shared_ptr<MftRecordAttribute> pNewAttr;

        // Only the fixed part of the header has to be readable: it carries the TypeCode and RecordLength the walk
        // needs, and IsAttributeInBounds() validates the attribute's own extents. Demanding a whole
        // sizeof(ATTRIBUTE_RECORD_HEADER) would require the Form union too, which an attribute chain filling the
        // segment exactly has no room for - a large directory's trailing resident $BITMAP ends up unparsed and its
        // whole $I30 index is then dropped.
        const DWORD dwBytesToRecordEnd = (DWORD)((LPBYTE)pFirstAttr + dwAllAttrLength - (LPBYTE)pCurAttr);
        if (dwBytesToRecordEnd < FIELD_OFFSET(ATTRIBUTE_RECORD_HEADER, Form))
        {
            Log::Debug("Stopping attribute walk: remaining bytes smaller than an attribute header");
            break;
        }

        if (FAILED(hr = ParseAttribute(VolReader, pCurAttr, dwBytesToRecordEnd, pNewAttr)))
            return hr;

        if (pNewAttr != nullptr)
        {
            if (m_pBaseFileRecord != NULL)
            {
                AttributeListEntry ale(pNewAttr);
                if (m_pAttributeList == nullptr)
                    m_pAttributeList = make_shared<AttributeList>();
                m_pAttributeList->m_AttList.push_back(ale);

                // A base record normally brings its list from its own $ATTRIBUTE_LIST, which is what makes it the
                // base of anything. One that parsed no attribute at all has none, and the registration below
                // would dereference it. Give it an empty list rather than lose the child record: an incomplete
                // base list is a case this already handles a few lines down.
                if (m_pBaseFileRecord->m_pAttributeList == nullptr)
                {
                    Log::Debug(
                        L"Base record carries no attribute list (frn: {:#x})",
                        NtfsFullSegmentNumber(&(m_pBaseFileRecord->m_FileReferenceNumber)));
                    m_pBaseFileRecord->m_pAttributeList = make_shared<AttributeList>();
                }

                bool bFound = false;
                for (auto& item : m_pBaseFileRecord->m_pAttributeList->m_AttList)
                {
                    if (!bFound && item == ale)
                    {
                        _ASSERT(item.m_Attribute == NULL);
                        item.m_Attribute = pNewAttr;
                        bFound = true;
                    }
                }

                if (!bFound)
                {
                    // For some reason (like incomplete MFT and/or offline MFT, base records may miss appropriate
                    // AttrList.
                    // --> Adding entry to parent
                    m_pBaseFileRecord->m_pAttributeList->m_AttList.push_back(ale);
                }
            }
            else
            {
                AttributeListEntry ale(pNewAttr);

                bool bFound = false;
                if (m_pAttributeList == nullptr)
                    m_pAttributeList = make_shared<AttributeList>();

                for (auto& item : m_pAttributeList->m_AttList)
                {
                    if (!bFound && item == ale)
                    {
                        _ASSERT(item.m_Attribute == NULL);
                        item.m_Attribute = pNewAttr;
                        bFound = true;
                    }
                }

                if (!bFound)
                {
                    m_pAttributeList->m_AttList.push_back(ale);
                }
            }

            if (pNewAttr->m_LowestVcn != 0)
            {
                // adding continuation attribute.
                if (m_pBaseFileRecord != NULL)
                    m_pBaseFileRecord->m_pAttributeList->AddContinuationAttribute(pNewAttr);
                else
                    m_pAttributeList->AddContinuationAttribute(pNewAttr);
            }
            else
            {
                // with a LowestVcn == 0, it is very possible that continuation attributes are waiting to be added to
                // pNewAttr. checking for this condition here.

                MFTRecord* pRefRecord = (m_pBaseFileRecord != NULL) ? m_pBaseFileRecord : this;

                for (const auto& attrEntry : pRefRecord->m_pAttributeList->m_AttList)
                {
                    // without the MftRecordAttribute, no need to continue this entry
                    if (attrEntry.m_Attribute != NULL)
                    {
                        // testing if this one is 'the' one
                        if (attrEntry.m_Attribute->m_pHeader->TypeCode == pNewAttr->m_pHeader->TypeCode
                            && attrEntry.m_Attribute->m_pHeader->NameLength == pNewAttr->m_pHeader->NameLength
                            && !wcsncmp(
                                (WCHAR*)((BYTE*)attrEntry.m_Attribute->m_pHeader
                                         + attrEntry.m_Attribute->m_pHeader->NameOffset),
                                (WCHAR*)((BYTE*)pNewAttr->m_pHeader + pNewAttr->m_pHeader->NameOffset),
                                pNewAttr->m_pHeader->NameLength)
                            && attrEntry.m_Attribute->m_pHeader->FormCode == NONRESIDENT_FORM
                            && attrEntry.m_Attribute->m_pHeader->Form.Nonresident.LowestVcn != 0)
                        {
                            pNewAttr->AddContinuationAttribute(attrEntry.m_Attribute);
                        }
                    }
                }
            }
        }

        if (pCurAttr->TypeCode == $END)
            break;

        // RecordLength belongs to the attribute being left behind, so it has to be read and accounted for
        // before the cursor moves: subtracting the *next* attribute's length let dwAttrLeftToParse drift
        // away from the real remaining size. A length that lands the cursor exactly on the end of the
        // segment used to be accepted too, and the header was then re-read one past the end.
        const DWORD dwCurrentRecordLength = pCurAttr->RecordLength;

        if (dwCurrentRecordLength == 0)
        {
            Log::Debug("Invalid null MFT attribute length. Skipped");
            break;
        }

        if (dwCurrentRecordLength > dwAttrLeftToParse)
        {
            Log::Debug("Invalid MFT attribute length. Skipped");
            break;
        }

        dwAttrLeftToParse -= dwCurrentRecordLength;

        // dwAttrLeftToParse and the distance to the end of the segment stay equal, so the guard at the top of the loop
        // is what decides whether a header is readable at the new cursor.
        pCurAttr = (PATTRIBUTE_RECORD_HEADER)((LPBYTE)pCurAttr + dwCurrentRecordLength);
    }

    m_bParsed = true;
    return S_OK;
}

PFILE_NAME MFTRecord::GetMain_PFILE_NAME() const
{
    PFILE_NAME pLeastPreferedFileName = nullptr;

    for (auto iter = m_FileNames.begin(); iter != m_FileNames.end(); ++iter)
    {
        PFILE_NAME pFile = *iter;
        if (pFile)
        {
            if (pFile->Flags == FILE_NAME_WIN32 || pFile->Flags == FILE_NAME_POSIX)
            {
                return pFile;
            }
            if (pFile->Flags & FILE_NAME_WIN32)
            {
                pLeastPreferedFileName = pFile;  //
            }
        }
    }
    if (pLeastPreferedFileName != nullptr)
    {
        return pLeastPreferedFileName;
    }
    else
    {
        // if no name was found, return last (null if none)
        return m_FileNames.empty() ? NULL : m_FileNames.back();
    }
}

// Sets on one record what a $REPARSE_POINT says the file is. Flags are only ever turned on, never off, so a
// record cannot be un-marked by a second call or by being marked from both itself and a child.
void MFTRecord::SetReparsePointFlags(bool isJunction, bool isSymLink, bool isOverlayFile)
{
    m_bHasReparsePoint = true;

    if (isJunction)
    {
        m_bIsJunction = true;
    }

    if (isSymLink)
    {
        m_bIsSymLink = true;
    }

    if (isOverlayFile)
    {
        m_bIsOverlayFile = true;
    }
}

// Records what a $REPARSE_POINT says this file is, on this record and on its base record.
//
// The base record is marked because every consumer asks it what kind of file this is, while a file big enough to
// spill over several records can keep its $REPARSE_POINT in a child. ParseRecord() registers a child's attributes
// with its base, so the attribute itself is always reachable from the base and only these flags were missing: a
// base record then reported no reparse point while its own attribute list held one, and for a wof file the sparse
// unnamed $DATA was read as the zeros it holds on disk instead of being decompressed, collecting a sample of the
// right size full of zeros with no error at all.
//
// Only the base record, deliberately, and never a walk up the chain: the pointer comes from a
// BaseFileRecordSegment read off the volume, which a corrupt or forged MFT can make loop back on itself, so
// following it would hang or overflow the stack on a crafted volume.
void MFTRecord::MarkReparsePoint(bool isJunction, bool isSymLink, bool isOverlayFile)
{
    SetReparsePointFlags(isJunction, isSymLink, isOverlayFile);

    if (m_pBaseFileRecord != nullptr)
    {
        m_pBaseFileRecord->SetReparsePointFlags(isJunction, isSymLink, isOverlayFile);
    }
}

HRESULT MFTRecord::ParseAttribute(
    const std::shared_ptr<VolumeReader>& VolReader,
    PATTRIBUTE_RECORD_HEADER pAttribute,
    DWORD dwAttributeLen,
    std::shared_ptr<MftRecordAttribute>& pNewAttr)
{
    HRESULT hr = E_FAIL;

    pNewAttr = nullptr;

    if (!IsAttributeInBounds(pAttribute, dwAttributeLen))
    {
        Log::Debug(L"Skipping MFT attribute (type {:#x}) with out-of-record extents", pAttribute->TypeCode);
        return S_OK;  // pNewAttr stays null: the walk continues with the next attribute
    }

    switch (pAttribute->TypeCode)
    {
        case $STANDARD_INFORMATION: {
            Log::Trace(L"Add $STANDARD_INFORMATION");
            if (m_pStandardInformation != NULL)
            {
                // A record has one: keep the first rather than drop the record, so the file stays in the output
                Log::Error(
                    "Ignored a second $STANDARD_INFORMATION attribute, the first one is kept (frn: {:#x})",
                    GetSafeMFTSegmentNumber());
                return S_OK;  // pNewAttr stays null: the walk continues with the next attribute
            }
            if (pAttribute->FormCode != RESIDENT_FORM)
            {
                // NTFS never writes it non resident ($AttrDef): skip it rather than drop the record and its names
                Log::Error(
                    "Ignored a non resident $STANDARD_INFORMATION attribute (frn: {:#x})", GetSafeMFTSegmentNumber());
                return S_OK;  // pNewAttr stays null: the walk continues with the next attribute
            }
            const BufferView value = GetResidentValue(pAttribute);
            if (value.size() < kLegacyStandardInformationSize)
            {
                Log::Debug("Skipping $STANDARD_INFORMATION with a value of {} bytes", value.size());
                break;
            }

            if (value.size() < sizeof(STANDARD_INFORMATION))
            {
                // An NTFS 1.2 value ends before OwnerId: read those fields as zero from a padded copy, never from the
                // bytes that follow the value.
                m_pPaddedStandardInformation = std::make_unique<STANDARD_INFORMATION>();

                // Copy through a span over the padded struct: the destination bound is then the struct's own
                // size, so a value longer than it is refused here rather than written past it. The shorter
                // NTFS 1.2 case leaves the tail at the zero make_unique value-initialised it to.
                const BufferSpan padded(
                    reinterpret_cast<uint8_t*>(m_pPaddedStandardInformation.get()), sizeof(STANDARD_INFORMATION));
                std::copy(value.begin(), value.end(), padded.begin());
                m_pStandardInformation = m_pPaddedStandardInformation.get();
            }
            else
            {
                m_pStandardInformation = reinterpret_cast<PSTANDARD_INFORMATION>(const_cast<uint8_t*>(value.data()));
            }

            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $ATTRIBUTE_LIST: {
            // Attribute List
            Log::Trace(L"Add $ATTRIBUTE_LIST");
            std::shared_ptr<AttributeList> NewAttributeList = make_shared<AttributeList>(pAttribute, this);

            if (SUCCEEDED(hr = NewAttributeList->ParseAttributeList(VolReader, m_FileReferenceNumber, this)))
            {
                // m_pAttributeList is still null when $ATTRIBUTE_LIST is the record's first attribute
                if (m_pAttributeList != nullptr)
                {
                    std::for_each(
                        begin(m_pAttributeList->m_AttList),
                        end(m_pAttributeList->m_AttList),
                        [&NewAttributeList](const AttributeListEntry& entry) {
                            if (entry.Attribute() != nullptr)
                            {

                                AttributeListEntry* pEntry = NewAttributeList->FindEntryToContinue(entry.Attribute());

                                if (pEntry && pEntry->m_Attribute == nullptr)
                                    pEntry->m_Attribute = entry.Attribute();
                            }
                        });
                }

                m_pAttributeList = std::move(NewAttributeList);

                m_ChildRecords.reserve(m_pAttributeList->m_AttList.size());
                std::for_each(
                    begin(m_pAttributeList->m_AttList),
                    end(m_pAttributeList->m_AttList),
                    [this](const AttributeListEntry& entry) {
                        m_ChildRecords.push_back(
                            pair<MFTUtils::SafeMFTSegmentNumber, MFTRecord*>(entry.HostRecordSegmentNumber(), nullptr));
                    });
                std::sort(
                    begin(m_ChildRecords),
                    end(m_ChildRecords),
                    [](const pair<MFTUtils::SafeMFTSegmentNumber, MFTRecord*>& entryA,
                       const pair<MFTUtils::SafeMFTSegmentNumber, MFTRecord*>& entryB) -> bool {
                        return entryA.first < entryB.first;
                    });
                auto new_end = std::unique(
                    begin(m_ChildRecords),
                    end(m_ChildRecords),
                    [](const pair<MFTUtils::SafeMFTSegmentNumber, MFTRecord*>& entryA,
                       const pair<MFTUtils::SafeMFTSegmentNumber, MFTRecord*>& entryB) -> bool {
                        return entryA.first == entryB.first;
                    });
                m_ChildRecords.erase(new_end, end(m_ChildRecords));
                m_ChildRecords.shrink_to_fit();
                pNewAttr = std::make_shared<AttributeListAttribute>(pAttribute, this);
            }
            else
            {
                Log::Error("Failed to parse $ATTRIBUTE_LIST [{}]", SystemError(hr));
            }
        }
        break;

        case $FILE_NAME: {
            if (pAttribute->FormCode != RESIDENT_FORM)
            {
                // NTFS never writes it non resident ($AttrDef): skip it rather than drop the record and its other names
                Log::Error("Ignored a non resident $FILE_NAME attribute (frn: {:#x})", GetSafeMFTSegmentNumber());
                return S_OK;  // pNewAttr stays null: the walk continues with the next attribute
            }
            const BufferView value = GetResidentValue(pAttribute);
            if (value.size() < FIELD_OFFSET(FILE_NAME, FileName))
            {
                Log::Debug("Skipping $FILE_NAME with a value of {} bytes", value.size());
                break;
            }

            PFILE_NAME pParsedFileName = reinterpret_cast<PFILE_NAME>(const_cast<uint8_t*>(value.data()));
            if (FIELD_OFFSET(FILE_NAME, FileName) + static_cast<size_t>(pParsedFileName->FileNameLength) * sizeof(WCHAR)
                > value.size())
            {
                Log::Debug("Skipping $FILE_NAME whose name runs past its value");
                break;
            }

            if (m_pBaseFileRecord != NULL)
            {
                m_pBaseFileRecord->m_FileNames.push_back(pParsedFileName);
            }
            m_FileNames.push_back(pParsedFileName);

            Log::Debug(
                L"FileName: '{}', frn: {:#x}, parent: {:#x}, flags: {:#x}",
                std::wstring_view(m_FileNames.back()->FileName, m_FileNames.back()->FileNameLength),
                NtfsFullSegmentNumber(&(m_FileReferenceNumber)),
                NtfsFullSegmentNumber(&(m_FileNames.back()->ParentDirectory)),
                m_FileNames.back()->Flags);

            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $OBJECT_ID: {
            Log::Trace(L"Add $OBJECT_ID");
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $SECURITY_DESCRIPTOR: {
            Log::Trace(L"Add $SECURITY_DESCRIPTOR");
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $VOLUME_NAME: {
            Log::Trace(L"Add $VOLUME_NAME");
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $VOLUME_INFORMATION: {
            Log::Trace(L"Add $VOLUME_INFORMATION");
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $DATA: {
            Log::Trace(
                L"Add '$DATA:{}'",
                pAttribute->NameLength
                    ? std::wstring_view((WCHAR*)((BYTE*)pAttribute + pAttribute->NameOffset), pAttribute->NameLength)
                    : L"$DATA");

            shared_ptr<DataAttribute> pNewDataAttr = make_shared<DataAttribute>(pAttribute, this);
            pNewAttr = pNewDataAttr;

            if (pNewAttr->m_LowestVcn == 0)
            {
                m_DataAttrList.push_back(pNewDataAttr);
                if (m_pBaseFileRecord != NULL)
                {
                    m_pBaseFileRecord->m_DataAttrList.push_back(pNewDataAttr);
                }
            }

            if (pAttribute->NameLength > 0)
                m_bHasNamedDataAttr = true;
        }
        break;
        case $INDEX_ROOT:
            if (!IsUsableIndexRoot(pAttribute))
            {
                Log::Debug(L"Skipping nonresident or truncated $INDEX_ROOT");
                break;
            }

            // check if this is a directory
            if (pAttribute->NameLength)
            {
                if (pAttribute->NameLength == 4
                    && 0 == wcsncmp((PWSTR)((LPBYTE)pAttribute + pAttribute->NameOffset), L"$I30", 4))
                {
                    // we need to add the file names as directories since this record is
                    // determined to be a directory.
                    if (m_pBaseFileRecord != NULL)
                    {
                        m_pBaseFileRecord->m_bIsDirectory = true;
                    }
                    m_bIsDirectory = true;

                    Log::Trace(L"Add directory");
                    pNewAttr = make_shared<IndexRootAttribute>(pAttribute, this);
                }
                else
                {
                    Log::Trace(L"Add $INDEX_ROOT (whose name is NOT $I30)");
                    pNewAttr = make_shared<IndexRootAttribute>(pAttribute, this);
                }
            }
            else
            {
                Log::Trace(L"Add $INDEX_ROOT (no name)");
                pNewAttr = make_shared<IndexRootAttribute>(pAttribute, this);
            }

            break;
        case $INDEX_ALLOCATION: {
            Log::Trace(L"Add $INDEX_ALLOCATION");

            if (pAttribute->NameLength == 4
                && 0 == wcsncmp((PWSTR)((LPBYTE)pAttribute + pAttribute->NameOffset), L"$I30", 4))
            {
                // we need to add the file names as directories since this record is
                // determined to be a directory.
                if (m_pBaseFileRecord != NULL)
                {
                    m_pBaseFileRecord->m_bIsDirectory = true;
                }
                m_bIsDirectory = true;

                pNewAttr = make_shared<IndexAllocationAttribute>(pAttribute, this);
            }
            else
            {
                Log::Debug("Add $INDEX_ROOT (whose name is NOT $I30)");
                pNewAttr = make_shared<IndexAllocationAttribute>(pAttribute, this);
            }

            pNewAttr = make_shared<IndexAllocationAttribute>(pAttribute, this);
        }
        break;
        case $BITMAP: {
            Log::Trace(L"Add $BITMAP");
            pNewAttr = make_shared<BitmapAttribute>(pAttribute, this);
        }
        break;
        case $REPARSE_POINT: {
            // A non resident value is read from the volume: its tag tells a WOF file, whose $DATA alone reads as zeros
            std::vector<uint8_t> nonResidentValue;
            BufferView value = GetResidentValue(pAttribute);
            if (pAttribute->FormCode == NONRESIDENT_FORM)
            {
                if (FAILED(hr = ::ReadNonResidentReparseValue(VolReader, pAttribute, *this, nonResidentValue)))
                {
                    Log::Error(
                        "Failed to read a non resident $REPARSE_POINT, kept as a generic reparse point (frn: {:#x}) "
                        "[{}]",
                        GetSafeMFTSegmentNumber(),
                        SystemError(hr));
                    nonResidentValue.clear();
                }

                value = BufferView(nonResidentValue);
            }

            const REPARSE_POINT_TYPE_AND_FLAGS flags = ReparsePointAttribute::GetReparsePointType(value);
            const bool isJunction = ReparsePointAttribute::IsJunction(flags);
            const bool isSymLink = ReparsePointAttribute::IsSymbolicLink(flags);
            const bool isOverlayFile = ReparsePointAttribute::IsWindowsOverlayFile(flags);

            std::shared_ptr<ReparsePointAttribute> reparsePoint;
            if (isJunction)
            {
                Log::Trace(L"Add $REPARSE_POINT (junction)");
                reparsePoint = make_shared<JunctionReparseAttribute>(pAttribute, this);
            }
            else if (isSymLink)
            {
                Log::Trace(L"Add $REPARSE_POINT (symlink)");
                reparsePoint = make_shared<SymlinkReparseAttribute>(pAttribute, this);
            }
            else if (isOverlayFile)
            {
                Log::Trace(L"Add $REPARSE_POINT (overlay)");

                // A bad WOF header must not drop the record: it is kept as a generic reparse point and still marked
                // as an overlay, so its $DATA read fails instead of reading the sparse stream as zeros.
                std::error_code ec;
                reparsePoint = make_shared<WOFReparseAttribute>(pAttribute, this, value, ec);
                if (ec)
                {
                    Log::Error(
                        "Failed to parse wof reparse point, kept as a generic reparse point (frn: {:#x}) [{}]",
                        GetSafeMFTSegmentNumber(),
                        ec);
                    reparsePoint = make_shared<ReparsePointAttribute>(pAttribute, this);
                }
            }
            else
            {
                Log::Trace(L"Add $REPARSE_POINT (generic)");
                reparsePoint = make_shared<ReparsePointAttribute>(pAttribute, this);
            }

            // Kept for ReparsePointAttribute::Parse (names of a symlink or junction), which has no volume to read
            reparsePoint->m_nonResidentValue = std::move(nonResidentValue);
            pNewAttr = std::move(reparsePoint);

            MarkReparsePoint(isJunction, isSymLink, isOverlayFile);
        }
        break;
        case $EA_INFORMATION: {
            Log::Trace(L"Add $EA_INFORMATION");
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $EA: {
            Log::Trace(L"Add $EA");

            pNewAttr = make_shared<ExtendedAttribute>(pAttribute, this);
            m_bHasExtendedAttr = true;
        }
        break;
        case $LOGGED_UTILITY_STREAM: {
            Log::Trace(L"Add $LOGGED_UTILITY_STREAM");
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
        break;
        case $END: {
            Log::Trace(L"Add $END");
            pNewAttr = nullptr;
        }
        break;
        default: {
            Log::Warn("Unknown attribute {:#x}", pAttribute->TypeCode);
            pNewAttr = make_shared<MftRecordAttribute>(pAttribute, this);
        }
    }
    return S_OK;
}

const std::shared_ptr<DataAttribute> MFTRecord::GetDataAttribute(LPCWSTR szAttrName) const
{
    std::shared_ptr<DataAttribute> retval;
    auto cbName = wcslen(szAttrName);
    auto attr_it = std::find_if(
        begin(m_DataAttrList),
        end(m_DataAttrList),
        [cbName, szAttrName](const std::shared_ptr<DataAttribute>& entry) -> bool {
            return entry->NameLength() == cbName && !_wcsnicmp(entry->NamePtr(), szAttrName, entry->NameLength());
        });
    if (attr_it == end(m_DataAttrList))
        return nullptr;

    return *attr_it;
}

// The list a record holds, or an empty one when it has none. Every caller treats this as "the attributes of this
// record", and a record that parsed none has no list to show them.
const std::vector<AttributeListEntry>& MFTRecord::GetAttributeList() const
{
    return m_pAttributeList != nullptr ? m_pAttributeList->m_AttList : kNoAttributes;
}

const std::shared_ptr<IndexAllocationAttribute> MFTRecord::GetIndexAllocationAttribute(LPCWSTR szAttrName) const
{
    const std::vector<AttributeListEntry>& attributes = GetAttributeList();
    std::shared_ptr<IndexAllocationAttribute> retval;
    auto cbName = wcslen(szAttrName);
    auto attr_it =
        std::find_if(begin(attributes), end(attributes), [cbName, szAttrName](const AttributeListEntry& entry) -> bool {
            return entry.TypeCode() == $INDEX_ALLOCATION && entry.AttributeNameLength() == cbName
                && !_wcsnicmp(entry.AttributeName(), szAttrName, entry.AttributeNameLength());
        });
    if (attr_it == end(attributes))
        return nullptr;

    return std::dynamic_pointer_cast<IndexAllocationAttribute>(attr_it->Attribute());
}
const std::shared_ptr<IndexRootAttribute> MFTRecord::GetIndexRootAttribute(LPCWSTR szAttrName) const
{
    const std::vector<AttributeListEntry>& attributes = GetAttributeList();
    std::shared_ptr<IndexRootAttribute> retval;
    auto cbName = wcslen(szAttrName);
    auto attr_it =
        std::find_if(begin(attributes), end(attributes), [cbName, szAttrName](const AttributeListEntry& entry) -> bool {
            return entry.TypeCode() == $INDEX_ROOT && entry.AttributeNameLength() == cbName
                && !_wcsnicmp(entry.AttributeName(), szAttrName, entry.AttributeNameLength());
        });
    if (attr_it == end(attributes))
        return nullptr;

    return std::dynamic_pointer_cast<IndexRootAttribute>(attr_it->Attribute());
}

const std::shared_ptr<BitmapAttribute> MFTRecord::GetBitmapAttribute(LPCWSTR szAttrName) const
{
    const std::vector<AttributeListEntry>& attributes = GetAttributeList();
    std::shared_ptr<BitmapAttribute> retval;
    auto cbName = wcslen(szAttrName);
    auto attr_it =
        std::find_if(begin(attributes), end(attributes), [cbName, szAttrName](const AttributeListEntry& entry) -> bool {
            return entry.TypeCode() == $BITMAP && entry.AttributeNameLength() == cbName
                && !_wcsnicmp(entry.AttributeName(), szAttrName, entry.AttributeNameLength());
        });
    if (attr_it == end(attributes))
        return nullptr;

    return std::dynamic_pointer_cast<BitmapAttribute>(attr_it->Attribute());
}

HRESULT MFTRecord::GetIndexAttributes(
    const std::shared_ptr<VolumeReader>& VolReader,
    LPCWSTR szAttrName,
    std::shared_ptr<IndexRootAttribute>& pIndexRootAttr,
    std::shared_ptr<IndexAllocationAttribute>& pIndexAllocationAttr,
    std::shared_ptr<BitmapAttribute>& pBitmapAttr) const
{
    HRESULT hr = E_FAIL;

    pIndexRootAttr = nullptr;
    pIndexAllocationAttr = nullptr;
    pBitmapAttr = nullptr;

    const std::vector<AttributeListEntry>& attributes = GetAttributeList();

    std::for_each(
        begin(attributes),
        end(attributes),
        [szAttrName, &pIndexRootAttr, &pIndexAllocationAttr, &pBitmapAttr](const AttributeListEntry& entry) {
            if (_wcsnicmp(entry.AttributeName(), szAttrName, entry.AttributeNameLength()))
                return;
            switch (entry.TypeCode())
            {
                case $INDEX_ROOT:
                    if (pIndexRootAttr == nullptr)
                        pIndexRootAttr = std::dynamic_pointer_cast<IndexRootAttribute>(entry.Attribute());
                    break;
                case $INDEX_ALLOCATION:
                    if (pIndexAllocationAttr == nullptr)
                        pIndexAllocationAttr = std::dynamic_pointer_cast<IndexAllocationAttribute>(entry.Attribute());
                    break;
                case $BITMAP:
                    if (pBitmapAttr == nullptr)
                        pBitmapAttr = std::dynamic_pointer_cast<BitmapAttribute>(entry.Attribute());
                    break;
            }
        });

    if (pBitmapAttr != nullptr)
    {
        if (FAILED(hr = pBitmapAttr->LoadBitField(VolReader)))
            return hr;
    }
    if (pIndexAllocationAttr != nullptr && pBitmapAttr != nullptr && pIndexRootAttr != nullptr)
        return S_OK;
    if (pIndexAllocationAttr == nullptr && pBitmapAttr == nullptr && pIndexRootAttr != nullptr)
        return S_OK;
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

USHORT MFTRecord::GetAttributeIndex(const std::shared_ptr<MftRecordAttribute>& one_attr) const
{
    const auto& attrs = GetAttributeList();

    if (one_attr == nullptr)
        return (USHORT)-1;

    USHORT usInstanceIdx = 0L;
    for (const auto& attr : attrs)
    {
        if (attr.TypeCode() == one_attr->TypeCode())
        {
            if (attr.AttributeNameLength() == one_attr->NameLength())
            {
                if (attr.AttributeNameLength() == 0)
                    return usInstanceIdx;
                else
                {
                    if (!wcsncmp(attr.AttributeName(), one_attr->NamePtr(), one_attr->NameLength()))
                    {
                        return usInstanceIdx;
                    }
                }
            }
            usInstanceIdx++;
        }
    }
    return (USHORT)-1;
}

USHORT MFTRecord::GetFileNameIndex(const PFILE_NAME pFileName) const
{
    const auto& attrs = GetAttributeList();

    USHORT usInstanceIdx = 0L;
    for (const auto& attr : attrs)
    {
        if (attr.TypeCode() == $FILE_NAME)
        {
            const auto& attribute = attr.Attribute();
            if (attribute)
            {
                auto header = attribute->Header();
                if (pFileName == (PFILE_NAME)((LPBYTE)header + header->Form.Resident.ValueOffset))
                {
                    return usInstanceIdx;
                }
            }
            usInstanceIdx++;
        }
    }
    return (USHORT)-1;
}

USHORT MFTRecord::GetDataIndex(const std::shared_ptr<DataAttribute>& pDataAttr) const
{
    return GetAttributeIndex(pDataAttr);
}

HRESULT MFTRecord::EnumData(
    const std::shared_ptr<VolumeReader>& VolReader,
    const std::shared_ptr<MftRecordAttribute>& pAttr,
    ULONGLONG ullStartOffset,
    ULONGLONG ullBytesToRead,
    MFTRecordEnumDataCallBack pCallBack)
{
    HRESULT hr = E_FAIL;

    if (VolReader == NULL)
        return E_POINTER;

    if (pAttr == NULL)
        return HRESULT_FROM_WIN32(ERROR_NO_DATA);

    PATTRIBUTE_RECORD_HEADER pHeader = pAttr->m_pHeader;

    if (pHeader->FormCode == RESIDENT_FORM)
    {
        if (ullStartOffset < pHeader->Form.Resident.ValueLength)
        {
            ullBytesToRead = min(ullBytesToRead, pHeader->Form.Resident.ValueLength - ullStartOffset);

            CBinaryBuffer Data;
            if (!Data.SetCount(static_cast<rsize_t>(ullBytesToRead)))
                return E_OUTOFMEMORY;

            CopyMemory(
                Data.GetData(),
                ((BYTE*)pHeader) + pHeader->Form.Resident.ValueOffset,
                static_cast<rsize_t>(ullBytesToRead));

            hr = pCallBack(0, Data);
        }
    }
    else
    {
        std::vector<MFTUtils::DataSegment> SegmentArray;

        if (FAILED(
                hr = pAttr->GetNonResidentSegmentsToRead(
                    VolReader, ullStartOffset, ullBytesToRead, DEFAULT_READ_SIZE, SegmentArray)))
            return hr;

        for (auto iter = SegmentArray.begin(); iter != SegmentArray.end(); ++iter)
        {
            CBinaryBuffer buffer;

            if (!buffer.SetCount(static_cast<size_t>(iter->ullSize)))
                return E_OUTOFMEMORY;

            if (iter->bUnallocated)
            {
                ZeroMemory(buffer.GetData(), static_cast<size_t>(iter->ullSize));
            }
            else
            {
                ULONGLONG ullBytesRead = 0LL;
                if (FAILED(hr = VolReader->Read(iter->ullDiskBasedOffset, buffer, iter->ullSize, ullBytesRead)))
                    return hr;

                // a failed shrink would leave the uninitialized tail exposed to the callback
                if (ullBytesRead < iter->ullSize && !buffer.SetCount(static_cast<size_t>(ullBytesRead)))
                    return E_OUTOFMEMORY;
            }

            if (FAILED(hr = pCallBack(iter->ullFileBasedOffset, buffer)))
                return hr;
        }
    }
    return S_OK;
}

HRESULT MFTRecord::EnumData(
    const std::shared_ptr<VolumeReader>& VolReader,
    const std::shared_ptr<MftRecordAttribute>& pAttr,
    ULONGLONG ullStartOffset,
    ULONGLONG ullBytesToRead,
    ULONGLONG ullBytesChunks,
    MFTRecordEnumDataCallBack pCallBack)
{
    HRESULT hr = E_FAIL;

    if (VolReader == NULL)
        return E_POINTER;

    if (pAttr == NULL)
        return HRESULT_FROM_WIN32(ERROR_NO_DATA);

    PATTRIBUTE_RECORD_HEADER pHeader = pAttr->m_pHeader;

    if (pHeader->FormCode == RESIDENT_FORM)
    {
        if (ullStartOffset < pHeader->Form.Resident.ValueLength)
        {
            ullBytesToRead = min(ullBytesToRead, pHeader->Form.Resident.ValueLength - ullStartOffset);

            CBinaryBuffer Data;
            if (!Data.SetCount(static_cast<rsize_t>(ullBytesToRead)))
                return E_OUTOFMEMORY;

            CopyMemory(
                Data.GetData(),
                ((BYTE*)pHeader) + pHeader->Form.Resident.ValueOffset,
                static_cast<DWORD>(ullBytesToRead));

            hr = pCallBack(0, Data);
        }
    }
    else
    {
        std::vector<MFTUtils::DataSegment> SegmentArray;

        if (FAILED(
                hr = pAttr->GetNonResidentSegmentsToRead(
                    VolReader, ullStartOffset, ullBytesToRead, ullBytesChunks, SegmentArray)))
            return hr;

        for (auto iter = SegmentArray.begin(); iter != SegmentArray.end(); ++iter)
        {
            CBinaryBuffer buffer;

            if (!buffer.SetCount(static_cast<size_t>(iter->ullSize)))
                return E_OUTOFMEMORY;

            if (iter->bUnallocated)
            {
                ZeroMemory(buffer.GetData(), static_cast<size_t>(iter->ullSize));
            }
            else
            {
                ULONGLONG ullBytesRead = 0LL;
                if (FAILED(hr = VolReader->Read(iter->ullDiskBasedOffset, buffer, iter->ullSize, ullBytesRead)))
                    return hr;

                // a failed shrink would leave the uninitialized tail exposed to the callback
                if (ullBytesRead < iter->ullSize && !buffer.SetCount(static_cast<size_t>(ullBytesRead)))
                    return E_OUTOFMEMORY;
            }

            if (FAILED(hr = pCallBack(iter->ullFileBasedOffset, buffer)))
                return hr;
        }
    }
    return S_OK;
}

HRESULT MFTRecord::ReadData(
    const std::shared_ptr<VolumeReader>& VolReader,
    const std::shared_ptr<MftRecordAttribute>& pAttr,
    ULONGLONG ullStartOffset,
    ULONGLONG ullBytesToRead,
    CBinaryBuffer& AllData,
    ULONGLONG* pullBytesRead)
{
    HRESULT hr = E_FAIL;

    ULONGLONG ullBytesRead = 0ULL;

    // BEWARE: the lambda below will append data to the buffer so it must be 0
    AllData.SetCount(0);

    hr = EnumData(
        VolReader,
        pAttr,
        ullStartOffset,
        ullBytesToRead,
        [&AllData, &ullBytesRead](ULONGLONG ullBufferStartOffset, CBinaryBuffer& Data) {
            DBG_UNREFERENCED_PARAMETER(ullBufferStartOffset);
            // The end of the buffer is past our area of interest, we still need data
            const size_t prevBufSize = AllData.GetCount();
            if (!AllData.SetCount(prevBufSize + Data.GetCount()))
                return E_OUTOFMEMORY;

            const PBYTE pCur = AllData.GetData() + prevBufSize;

            CopyMemory(pCur, Data.GetData(), Data.GetCount());
            ullBytesRead += Data.GetCount();

            return S_OK;
        });

    if (pullBytesRead != nullptr)
        *pullBytesRead = ullBytesRead;
    return hr;
}

HRESULT MFTRecord::CleanCachedData()
{
    // base records own these attributes, they are responsible for their deletion, not the child records
    if (!m_DataAttrList.empty())
    {
        for (const auto& pItem : m_DataAttrList)
            pItem->CleanCachedData();
    }

    m_DataAttrList.clear();
    return S_OK;
}

HRESULT MFTRecord::CleanAttributeList()
{
    if (m_pAttributeList != nullptr)
        m_pAttributeList->DeleteAttributesForThisRecord();
    m_pAttributeList.reset();
    return S_OK;
}
