//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Pierre-Sébastien BOST
//
#include "stdafx.h"

#include "RegistryWalker.h"
#include "Utils/Guard.h"

using namespace Orc;

namespace {

bool IsRangeValid(size_t bufferSize, uint32_t rangeOffset, size_t rangeSize)
{
    if (rangeOffset == 0xFFFFFFFF)
        return false;

    const int signedOffset = static_cast<int>(rangeOffset);
    if (signedOffset < 0)
        return false;

    const uint64_t start = static_cast<uint64_t>(signedOffset) + 0x1000;
    return start <= bufferSize && rangeSize <= bufferSize - start;
};

// Byte size of an allocated registry cell. Cell sizes are stored as a negative int32 for
// allocated cells (positive means free); the cell size is the magnitude. Computing it in the
// unsigned domain avoids signed-overflow UB when a forged BlockSize is INT_MIN.
size_t AllocatedCellSize(DWORD blockSize)
{
    return static_cast<size_t>(0u - blockSize);
}

// Windows nests subkey lists one level deep ('ri' of 'li'/'lf'/'lh'). The bound keeps the recursion on
// a chain of distinct crafted 'ri' cells from exhausting the stack.
constexpr DWORD kMaxSubkeyListDepth = 8;

}  // namespace

RegistryValue::RegistryValue(
    std::string&& ValueName,
    const RegistryKey* const ParentKey,
    ValueType Type,
    const BYTE* const pDatas,
    DWORD DatasLen,
    WORD wFlags,
    bool bDataIsResident)
    : m_ParentKey(ParentKey)
    , m_Type(Type)
    , m_pDatas(pDatas)
    , m_DatasLen(DatasLen)
    , m_wFlags(wFlags)
    , m_bDataIsResident(bDataIsResident)
{
    m_strValueName = std::move(ValueName);
}

ValueType RegistryValue::GetType() const
{
    return m_Type;
}

const std::string& RegistryValue::GetValueName() const
{
    return m_strValueName;
}

size_t RegistryValue::GetDatas(const BYTE** const pDatas) const
{
    *pDatas = m_pDatas;
    return m_DatasLen;
}

const RegistryKey* RegistryValue::GetParentKey() const
{
    return m_ParentKey;
}

const std::string& RegistryKey::GetKeyClassName() const
{
    return m_strClassName;
}

const FILETIME RegistryKey::GetKeyLastModificationTime() const
{
    return m_LastModificationTime;
}

bool RegistryValue::IsDataResident() const
{
    return m_bDataIsResident;
}

KeyType RegistryKey::GetKeyType() const
{
    return m_Type;
}

RegistryKey::RegistryKey(
    std::string&& KeyName,
    std::string&& ShortKeyName,
    std::string&& ClassName,
    const KeyHeader* const pRegKey,
    RegistryKey* const ParentKey,
    DWORD SubKeysCount,
    DWORD ValuesCount,
    FILETIME LastModificationTime,
    KeyType Type,
    bool bSukeyListIsResident,
    bool bValueListIsresident,
    bool bSkHeaderIsResident,
    bool bHasClassName)
    : m_ParentKey(ParentKey)
    , m_dwSubKeysCount(SubKeysCount)
    , m_dwValuesCount(ValuesCount)
    , m_Type(Type)
    , m_pRegKey(pRegKey)
    , m_bTreated(false)
    , m_dwSubKeysSeen(0)
    , m_bSubkeyListIsResident(bSukeyListIsResident)
    , m_bHasNonResidentSubkeys(false)
    , m_bValueListIsResident(bValueListIsresident)
    , m_bHasNonResidentValues(false)
    , m_bSkHeaderIsResident(true)
    , m_bHasClassName(bHasClassName)
{
    DBG_UNREFERENCED_PARAMETER(bSkHeaderIsResident);
    m_LastModificationTime = LastModificationTime;
    m_strKeyName = std::move(KeyName);
    m_strShortKeyName = std::move(ShortKeyName);
    m_strClassName = std::move(ClassName);
}
const std::string& RegistryKey::GetKeyName() const
{
    return m_strKeyName;
}

const std::string& RegistryKey::GetShortKeyName() const
{
    return m_strShortKeyName;
}

DWORD RegistryKey::GetSeenSubKeysCount() const
{
    return m_dwSubKeysSeen;
}

DWORD RegistryKey::GetSubKeysCount() const
{
    return m_dwSubKeysCount;
}

DWORD RegistryKey::GetValuesCount() const
{
    return m_dwValuesCount;
}

const RegistryKey* RegistryKey::GetParentKey() const
{
    return m_ParentKey;
}

RegistryKey* RegistryKey::GetAlterableParentKey()
{
    return m_ParentKey;
}

void RegistryKey::GetKeyResidencyState(
    bool* bSubkeyListIsresident,
    bool* bHasNonResidentSubkeys,
    bool* bValueListIsResident,
    bool* bHasNonResidentValues,
    bool* bSkHeaderIsResident) const
{
    if (bSubkeyListIsresident != nullptr)
        *bSubkeyListIsresident = m_bSubkeyListIsResident;
    if (bHasNonResidentSubkeys != nullptr)
        *bHasNonResidentSubkeys = m_bHasNonResidentSubkeys;
    if (bValueListIsResident != nullptr)
        *bValueListIsResident = m_bValueListIsResident;
    if (bHasNonResidentValues != nullptr)
        *bHasNonResidentValues = m_bHasNonResidentValues;
    if (bSkHeaderIsResident != nullptr)
        *bSkHeaderIsResident = m_bSkHeaderIsResident;
}

void RegistryKey::GetNamesState(bool* bHasName, bool* bHasClassName) const
{
    if (bHasName != nullptr)
        *bHasName = m_bHasName;
    if (bHasClassName != nullptr)
        *bHasClassName = m_bHasClassName;
}

void RegistryKey::SetHasNonResidentValues()
{
    m_bHasNonResidentValues = true;
}
void RegistryKey::SetHasNonResidentSubkeys()
{
    m_bHasNonResidentSubkeys = true;
}

void RegistryKey::IncrementSubKeysSeenCount(void)
{
    m_dwSubKeysSeen += 1;
}

const KeyHeader* RegistryKey::GetKeyHeader() const
{
    return m_pRegKey;
}

bool RegistryKey::GetKeyStatus() const
{
    return m_bTreated;
}

HRESULT RegistryKey::SetAsTreated()
{
    m_bTreated = true;
    return S_OK;
}

RegistryHive::RegistryHive(const std::wstring& HiveName)
    : m_strHiveName(HiveName)
    , m_bIsComplete(true)
{
    m_pHiveBuffer = nullptr;
    m_ulHiveBufferSize = 0;
    m_pLastModificationTime = nullptr;
    m_dwDataBlockSize = 0;
    m_dwRootKeyOffset = 0;
}

RegistryHive::RegistryHive()
    : m_bIsComplete(true)
{
    m_pHiveBuffer = nullptr;
    m_ulHiveBufferSize = 0;
    m_pLastModificationTime = nullptr;
    m_dwDataBlockSize = 0;
    m_dwRootKeyOffset = 0;
}

void RegistryHive::SetHiveIsNotComplete()
{
    m_bIsComplete = false;
}

bool RegistryHive::IsHiveComplete() const
{
    return m_bIsComplete;
}

HRESULT RegistryHive::LoadHive(ByteStream& HiveStream)
{

    HRESULT hr = E_FAIL;

    if ((hr = HiveStream.IsOpen()) != S_OK)
    {
        Log::Error("Hive stream seems to be closed");
        return hr;
    }
    if ((hr = HiveStream.CanRead()) != S_OK)
    {
        Log::Error("Can't read hive stream");
        return hr;
    }

    ULONG64 ulSize = HiveStream.GetSize();
    if (ulSize == 0)
    {
        Log::Error("Hive size is 0");
        return E_FAIL;
    }

    constexpr ULONG64 kMaxHiveSize = 4ULL * 1024 * 1024 * 1024;
    if (ulSize > kMaxHiveSize || ulSize > (ULONG64)SIZE_MAX)
    {
        Log::Error("Hive size is too large ({} bytes)", ulSize);
        return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    }

    m_pHiveBuffer = (BYTE*)malloc((size_t)ulSize);
    if (m_pHiveBuffer == NULL)
    {
        Log::Error("Not enough memory to read hive");
        return E_OUTOFMEMORY;
    }
    m_ulHiveBufferSize = ulSize;

    ULONG64 ulRead = 0LL;
    ULONG64 ulTmp = 0LL;
    while (ulRead != ulSize)
    {

        hr = HiveStream.Read((PVOID)(m_pHiveBuffer + ulRead), ulSize - ulRead, &ulTmp);

        if (ulTmp == 0)
        {
            // A hive shorter than its size must fail: returning the read's S_OK left the walk without a hive
            if (SUCCEEDED(hr))
            {
                hr = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
            }

            Log::Error("Read error, aborting read operation (read: {}/{}) [{}]", ulRead, ulSize, SystemError(hr));
            free(m_pHiveBuffer);
            m_pHiveBuffer = nullptr;
            m_ulHiveBufferSize = 0LL;
            return hr;
        }
        ulRead += ulTmp;
    }
    if ((hr = ParseHiveHeader()) != S_OK)
    {
        free(m_pHiveBuffer);
        m_pHiveBuffer = nullptr;
        m_ulHiveBufferSize = 0L;
        Log::Error("Error during hive header parsing [{}]", SystemError(hr));
        return hr;
    }

    if ((hr = ParseHBinHeader()) != S_OK)
    {
        free(m_pHiveBuffer);
        m_pHiveBuffer = nullptr;
        m_ulHiveBufferSize = 0;
        Log::Error("Error during hive hbin header parsing [{}]", SystemError(hr));
        return hr;
    }
    return S_OK;
}

HRESULT RegistryHive::CheckBlockHeader(const BlockHeader* const pBlockHeader) const
{
    HRESULT hr = E_FAIL;
    if (pBlockHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckBlockHeader()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    const BYTE* const pHeaderBytes = reinterpret_cast<const BYTE*>(pBlockHeader);
    if (pHeaderBytes < m_pHiveBuffer)
    {
        Log::Error("Block header is before hive buffer start");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const size_t headerOffset = static_cast<size_t>(pHeaderBytes - m_pHiveBuffer);
    if (headerOffset > m_ulHiveBufferSize || sizeof(BlockHeader) > m_ulHiveBufferSize - headerOffset)
    {
        Log::Error("Block header is outside of hive buffer boundary");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if ((int)(pBlockHeader->BlockSize) > 0)
    {
        Log::Error("BlockSize is negative (should be positive)");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if ((UINT_PTR)(pBlockHeader) + AllocatedCellSize(pBlockHeader->BlockSize)
        > m_ulHiveBufferSize + (UINT_PTR)m_pHiveBuffer)
    {
        Log::Error("Block end is outside of hive buffer boundary");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    return S_OK;
}

HRESULT RegistryHive::CheckVkHeader(const ValueHeader* const pHeader, bool* bValueDataIsResident) const
{
    HRESULT hr = E_FAIL;

    if (pHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckVkHeader()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    if ((hr = CheckBlockHeader(&pHeader->Header)) != S_OK)
    {
        return hr;
    }

    // CheckBlockHeader only proves the BlockSize field and that the declared cell extent ends inside
    // the hive buffer: no field past BlockSize may be read until the cell is known to cover it.
    // FIELD_OFFSET, not sizeof: the trailing Name[1] and the tail padding are not part of the prefix.
    const size_t prefixSize = static_cast<size_t>(FIELD_OFFSET(ValueHeader, Name));
    const size_t cellSize = AllocatedCellSize(pHeader->Header.BlockSize);
    if (cellSize < prefixSize)
    {
        Log::Error("Vk-block is too small to hold a value header");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (_strnicmp(pHeader->Signature, "vk", 2))
    {
        Log::Error("Vk-block signature mismatch");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (static_cast<size_t>(pHeader->NameLength) > cellSize - prefixSize)
    {
        Log::Error("Vk-block size and computed size does not match");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    *bValueDataIsResident = true;
    /* If the sign bit (31st bit) in the length field is set, the value is
     * stored inline this struct, and not in a seperate data chunk */
    if (!(pHeader->DataLength & 0x80000000))
    {
        if ((pHeader->DataLength == 0) && (pHeader->OffsetToData != 0xFFFFFFFF))
        {
            Log::Error("Vk header: data offset/length incoherence");
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        else if (!IsOffsetValid(pHeader->OffsetToData))
        {
            Log::Debug("Vk header: offset to data is invalid. Either vk header is corrupt or data is not resident");
            *bValueDataIsResident = false;
        }
    }

    if (pHeader->Type >= ValueType::RegMaxType)
    {
        Log::Debug("Value type is unknown");
    }

    return S_OK;
}

HRESULT RegistryHive::CheckLfHeader(const LF_LH_Header* const pHeader) const
{
    HRESULT hr = E_FAIL;

    if (pHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckLfHeader()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    if ((hr = CheckBlockHeader(&pHeader->Header)) != S_OK)
    {
        return hr;
    }

    // See CheckVkHeader: the cell must cover the fixed prefix before NumberOfKeys can be read.
    const size_t prefixSize = static_cast<size_t>(FIELD_OFFSET(LF_LH_Header, Records));
    const size_t cellSize = AllocatedCellSize(pHeader->Header.BlockSize);
    if (cellSize < prefixSize)
    {
        Log::Error("Lf/Lh-block is too small to hold a subkey list header");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (_strnicmp(pHeader->Signature, "lf", 2) && _strnicmp(pHeader->Signature, "lh", 2))
    {
        Log::Error("Lf/Lh-block signature mismatch");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const size_t lfRecordsSize = static_cast<size_t>(pHeader->NumberOfKeys) * sizeof(HashRecord);
    if (lfRecordsSize > cellSize - prefixSize)
    {
        Log::Error("Lf/Lh-block size and computed size does not match");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    return S_OK;
}

HRESULT RegistryHive::CheckNkHeader(
    const KeyHeader* const pHeader,
    bool* bSubkeyListIsResident,
    bool* bValueListIsResident,
    bool* bSkHeaderIsResident,
    bool* bHasClassName) const
{
    HRESULT hr = S_OK;

    if (pHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckNkHeader()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    if ((hr = CheckBlockHeader(&pHeader->Header)) != S_OK)
    {
        return hr;
    }

    // See CheckVkHeader: NameLength lives at 0x4C, far past the range CheckBlockHeader proves, so the
    // cell must be known to cover the whole fixed prefix before any field below is read.
    const size_t prefixSize = static_cast<size_t>(FIELD_OFFSET(KeyHeader, Name));
    const size_t cellSize = AllocatedCellSize(pHeader->Header.BlockSize);
    if (cellSize < prefixSize)
    {
        Log::Error("Nk-block is too small to hold a key header");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (_strnicmp(pHeader->Signature, "nk", 2))
    {
        Log::Error("Nk-block signature mismatch");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (static_cast<size_t>(pHeader->NameLength) > cellSize - prefixSize)
    {
        Log::Error("Nk-block size and computed size does not match");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    *bHasClassName = true;
    if ((pHeader->ClassNameLength == 0) && (pHeader->OffsetToClassName != 0xFFFFFFFF))
    {
        Log::Debug("Nk header: Class name incoherence");
        *bHasClassName = false;
    }
    else if (!IsOffsetValid(pHeader->OffsetToClassName))
    {
        Log::Debug("Nk header: Class name offset is invalid");
        *bHasClassName = false;
    }
    else
    {
        const BYTE* hiveBegin = m_pHiveBuffer;
        const BYTE* hiveEnd = m_pHiveBuffer + m_ulHiveBufferSize;
        const BYTE* pClassName = FixOffset(pHeader->OffsetToClassName);
        if (pClassName < hiveBegin || pClassName > hiveEnd || (size_t)(hiveEnd - pClassName) < pHeader->ClassNameLength)
        {
            Log::Debug("Nk header: class name length is out of bounds");
            *bHasClassName = false;
        }
    }

    *bSubkeyListIsResident = true;
    if ((pHeader->NumberOfSubKeys == 0) && (pHeader->OffsetToLFHeader != 0xFFFFFFFF))
    {
        Log::Debug("Nk header: number of subkeys incoherence");
    }
    else if (!IsOffsetValid(pHeader->OffsetToLFHeader))
    {
        Log::Debug(
            "Nk header: subkey list offset is invalid. Either nk header is corrupt or subkey list is not resident");
        *bSubkeyListIsResident = false;
    }

    // check for all keys execpt root key!
    if (pHeader->Type == KeyType::key)
    {
        if (!::IsRangeValid(m_ulHiveBufferSize, pHeader->OffsetToParent, sizeof(KeyHeader)))
        {
            Log::Debug("Nk header: ParentKey offset is invalid");
        }
        else if (_strnicmp(((KeyHeader*)FixOffset(pHeader->OffsetToParent))->Signature, "nk", 2))
        {
            Log::Debug("Nk header: ParentKey signature mismatch");
        }
    }
    else if ((pHeader->Type != KeyType::rootkey) && (pHeader->Type != KeyType::rootkeyAlternate))
    {
        Log::Debug("Key type is unknown");
    }

    if (!IsOffsetValid(pHeader->OffsetToSKHeader))
    {
        Log::Debug("Nk header: sk-header offset is invalid. Either nk header is corrupt or sk-header is not resident");
        *bSkHeaderIsResident = false;
    }

    *bValueListIsResident = true;
    if ((pHeader->NumberOfValues == 0) && (pHeader->OffsetToValueList != 0xFFFFFFFF))
    {
        Log::Debug("Number of values incoherence");
    }
    else if (!IsOffsetValid(pHeader->OffsetToValueList))
    {
        Log::Debug(
            "Nk header: value list offset is invalid. Either nk header is corrupt or value list is not resident");
        *bValueListIsResident = false;
    }

    return hr;
}

HRESULT RegistryHive::CheckHashRecord(const HashRecord* const pHeader, bool* bSubkeyIsResident) const
{
    HRESULT hr = E_FAIL;
    if (pHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckHashRecord()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    *bSubkeyIsResident = true;
    if (!IsOffsetValid(pHeader->OffsetToKeyHeader))
    {
        Log::Debug("HashRecord: subkey offset is invalid. Either hashrecord is corrupt or subkey is not resident");
        *bSubkeyIsResident = false;
    }

    return S_OK;
}

HRESULT RegistryHive::CheckLiHeader(const LI_RI_Header* const pHeader) const
{
    HRESULT hr = E_FAIL;
    if (pHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckLiHeader()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    if ((hr = CheckBlockHeader(&pHeader->Header)) != S_OK)
    {
        return hr;
    }

    // See CheckVkHeader: the cell must cover the fixed prefix before NumberOfKeys can be read.
    const size_t prefixSize = static_cast<size_t>(FIELD_OFFSET(LI_RI_Header, Records));
    const size_t cellSize = AllocatedCellSize(pHeader->Header.BlockSize);
    if (cellSize < prefixSize)
    {
        Log::Error("Li/ri-block is too small to hold a subkey list header");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (_strnicmp(pHeader->Signature, "li", 2) && _strnicmp(pHeader->Signature, "ri", 2))
    {
        Log::Error("Li/ri-block signature mismatch");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const size_t liRecordsSize = static_cast<size_t>(pHeader->NumberOfKeys) * sizeof(NoHashRecord);
    if (liRecordsSize > cellSize - prefixSize)
    {
        Log::Error("Li/ri-block size and computed size does not match ");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    return S_OK;
}

HRESULT RegistryHive::CheckDataHeader(const BlockHeader* const pHeader) const
{
    if (pHeader == nullptr)
    {
        Log::Error("Null pointer passed as parameter to CheckDataHeader()");
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    // BlockSize is itself read from the hive, so the fixed header has to be proven resident before it is
    // dereferenced. Working in offsets rather than in raw addresses also keeps the cell extent check free
    // of the pointer overflow the address arithmetic allowed.
    const BYTE* const pHeaderBytes = reinterpret_cast<const BYTE*>(pHeader);
    if (pHeaderBytes < m_pHiveBuffer)
    {
        Log::Debug("Data block header is before hive buffer start");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const size_t headerOffset = static_cast<size_t>(pHeaderBytes - m_pHiveBuffer);
    if (headerOffset > m_ulHiveBufferSize || sizeof(BlockHeader) > m_ulHiveBufferSize - headerOffset)
    {
        Log::Debug("Data block header is outside of hive buffer boundary");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (AllocatedCellSize(pHeader->BlockSize) > m_ulHiveBufferSize - headerOffset)
    {
        Log::Debug("Data block end is outside of hive buffer boundary");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    return S_OK;
}

HRESULT RegistryHive::ParseValues(
    RegistryKey* const pCurrentKey,
    std::function<void(const RegistryValue* const)> RegistryValueCallback)
{
    DWORD dwCount;
    HRESULT hr;
    bool bIsDataResident;
    bool bValueListIsResident;
    bIsDataResident = true;
    bValueListIsResident = true;

    if (pCurrentKey == nullptr)
    {
        return S_OK;
    }

    pCurrentKey->GetKeyResidencyState(nullptr, nullptr, &bValueListIsResident, nullptr, nullptr);

    if (((dwCount = pCurrentKey->GetValuesCount()) <= 0) || (bValueListIsResident == false))
    {
        return S_OK;
    }

    const KeyHeader* const pCurrentKeyHeader = pCurrentKey->GetKeyHeader();
    ValuesArray* pValuesList = (ValuesArray*)FixOffset(pCurrentKeyHeader->OffsetToValueList);

    if (!::IsRangeValid(m_ulHiveBufferSize, pCurrentKeyHeader->OffsetToValueList, sizeof(BlockHeader))
        || CheckDataHeader(&pValuesList->Header) != S_OK)
    {
        Log::Debug("Key '{}': value list cell is out of bounds", pCurrentKey->GetKeyName());
        return S_OK;
    }

    const size_t valueListCellSize = AllocatedCellSize(pValuesList->Header.BlockSize);
    const size_t maxValueOffsets =
        valueListCellSize > sizeof(BlockHeader) ? (valueListCellSize - sizeof(BlockHeader)) / sizeof(DWORD) : 0;
    if (dwCount > maxValueOffsets)
    {
        Log::Debug(
            "Key '{}': value count {} exceeds value-list cell capacity {}",
            pCurrentKey->GetKeyName(),
            dwCount,
            maxValueOffsets);
        dwCount = (DWORD)maxValueOffsets;
    }

    DWORD i;
    const ValueHeader* pCurrentValue;
    for (i = 0; i < dwCount; i++)
    {

        if (!IsOffsetValid(pValuesList->ValueOffsets[i]))
        {
            Log::Debug("Key '{}': value offset in values list is invalid", pCurrentKey->GetKeyName());
            pCurrentKey->SetHasNonResidentValues();
            continue;
        }

        pCurrentValue = (ValueHeader*)FixOffset(pValuesList->ValueOffsets[i]);

        if ((hr = CheckVkHeader(pCurrentValue, &bIsDataResident)) == S_OK)
        {
            WORD wNameLen, wFlag;
            ValueType Type;
            const DataHeader* pDataHeader;
            DWORD dwDatasLen;

            wNameLen = pCurrentValue->NameLength;
            std::string Name(pCurrentValue->Name, wNameLen);

            BYTE* pData = nullptr;
            if (bIsDataResident)
            {
                // Check for in place datas
                if (pCurrentValue->DataLength & 0x80000000)
                {
                    const DWORD dwInlineLen = pCurrentValue->DataLength ^ 0x80000000;

                    // Inline data is stored in the 4-byte OffsetToData field; reject a forged larger length.
                    if (dwInlineLen > sizeof(pCurrentValue->OffsetToData))
                    {
                        Log::Debug("Key '{}': inline value data length out of bounds", pCurrentKey->GetKeyName());
                        continue;
                    }

                    pData = (BYTE*)&(pCurrentValue->OffsetToData);
                    dwDatasLen = dwInlineLen;
                }
                // Datas is too large to fit, using an offset
                else
                {
                    // Do not build the pointer at all until the offset is known to name a resident cell:
                    // this no longer leans on CheckVkHeader() having flagged the value as non resident.
                    if (!IsOffsetValid(pCurrentValue->OffsetToData))
                    {
                        Log::Debug("Key '{}': Value data offset is invalid", pCurrentKey->GetKeyName());
                        continue;
                    }

                    pDataHeader = (DataHeader*)FixOffset(pCurrentValue->OffsetToData);
                    if ((hr = CheckDataHeader(&pDataHeader->Header)) != S_OK)
                    {
                        Log::Debug("Key '{}': Value data header is invalid", pCurrentKey->GetKeyName());
                        continue;
                    }

                    // Clamp the declared length to the bytes actually available in the (in-buffer) data cell so a
                    // forged DataLength cannot drive an out-of-bounds read in the value consumers.
                    const size_t cellSize = (size_t)(-(int)pDataHeader->Header.BlockSize);
                    const size_t avail =
                        cellSize > offsetof(DataHeader, Data) ? cellSize - offsetof(DataHeader, Data) : 0;
                    const DWORD dwCellDataLen =
                        (pCurrentValue->DataLength > avail) ? (DWORD)avail : pCurrentValue->DataLength;
                    if (dwCellDataLen != pCurrentValue->DataLength)
                    {
                        Log::Debug(
                            "Keys '{}': size mismatch for data inside value '{}'", pCurrentKey->GetKeyName(), Name);
                    }

                    pData = (BYTE*)&(pDataHeader->Data);
                    dwDatasLen = dwCellDataLen;
                }
            }

            // Only carry a length when the data is actually resident in the hive buffer; otherwise the consumers
            // would copy from a null/foreign pointer.
            if (pData == nullptr)
            {
                dwDatasLen = 0;
            }

            wFlag = pCurrentValue->Flag;
            Type = pCurrentValue->Type;

            // unique_ptr so the value is freed even if the user callback throws.
            const std::unique_ptr<const RegistryValue> CurrentRegValue = std::make_unique<RegistryValue>(
                std::move(Name), pCurrentKey, Type, pData, dwDatasLen, wFlag, bIsDataResident);

            RegistryValueCallback(CurrentRegValue.get());
        }
        else
        {
            Log::Debug("Key '{}': Vk structure is invalid", pCurrentKey->GetKeyName());
            continue;
        }
    }
    return S_OK;
}

HRESULT RegistryHive::ParseLfLh(
    LF_LH_Header* const pLfLhHeader,
    std::vector<RegistryKey*>& CurrentKeySet,
    RegistryKey* const CurrentKey,
    DWORD* pSubKeyCount,
    std::unordered_set<const void*>& visitedCells)
{
    HRESULT hr = S_OK;
    DWORD dwCount;
    bool bSubkeyListIsResident;
    bool bCurrentSubKeySubkeyListIsResident;
    bool bCurrentSubKeyValueListIsResident;
    bool bSubkeyIsResident;
    bool bSkHeaderIsResident;
    bool bHasClassName;

    bCurrentSubKeySubkeyListIsResident = true;
    bCurrentSubKeyValueListIsResident = true;
    bSubkeyIsResident = true;
    bSubkeyListIsResident = true;
    bSkHeaderIsResident = true;

    if ((hr = CheckLfHeader(pLfLhHeader)) != S_OK)
    {
        Log::Error("Key '{}': lf/lh header is invalid", CurrentKey->GetKeyName());
        return hr;
    }

    // Check if there is subkeys to process
    CurrentKey->GetKeyResidencyState(&bSubkeyListIsResident, nullptr, nullptr, nullptr, nullptr);
    dwCount = pLfLhHeader->NumberOfKeys;
    if ((dwCount == 0) || (bSubkeyListIsResident == false))
    {  // no subkeys, call KeyCallback with current key
        return S_OK;
    }

    HashRecord* pHashRecords = pLfLhHeader->Records;
    DWORD i;
    i = 0;

    for (i = 0; i < dwCount; i++)
    {
        HashRecord pCurrentHashRecord = pHashRecords[i];

        *pSubKeyCount += 1;

        if ((hr = CheckHashRecord(&pCurrentHashRecord, &bSubkeyIsResident)) != S_OK)
        {
            continue;
        }

        // Key is resident
        if (bSubkeyIsResident)
        {
            if (!::IsRangeValid(m_ulHiveBufferSize, pCurrentHashRecord.OffsetToKeyHeader, sizeof(BlockHeader) + 2))
            {
                Log::Debug("Key '{}': lf/lh hash record points outside of the hive", CurrentKey->GetKeyName());
                continue;
            }

            KeyHeader* pCurrentSubKeyHeader = (KeyHeader*)FixOffset(pCurrentHashRecord.OffsetToKeyHeader);

            if ((hr = CheckNkHeader(
                     pCurrentSubKeyHeader,
                     &bCurrentSubKeySubkeyListIsResident,
                     &bCurrentSubKeyValueListIsResident,
                     &bSkHeaderIsResident,
                     &bHasClassName))
                != S_OK)
            {
                Log::Debug("Key '{}': lf/lh hash record point to an invalid nk header", CurrentKey->GetKeyName());
                continue;
            }

            if (!visitedCells.insert(pCurrentSubKeyHeader).second)
            {
                Log::Debug(
                    "Key '{}': lf/lh hash record points to an already visited key (offset: {:#x})",
                    CurrentKey->GetKeyName(),
                    pCurrentHashRecord.OffsetToKeyHeader);
                continue;
            }

            std::string ClassName;
            if (bHasClassName)
            {
                ClassName.assign(
                    (CHAR*)FixOffset(pCurrentSubKeyHeader->OffsetToClassName), pCurrentSubKeyHeader->ClassNameLength);
            }
            else
            {
                ClassName.assign("NO CLASS NAME");
            }

            std::string Name;
            std::string ShortName(pCurrentSubKeyHeader->Name, pCurrentSubKeyHeader->NameLength);

            Name.reserve(CurrentKey->GetKeyName().length() + 1 + pCurrentSubKeyHeader->NameLength + 1);
            Name.append(CurrentKey->GetKeyName());
            Name.append("\\");
            Name.append(pCurrentSubKeyHeader->Name, pCurrentSubKeyHeader->NameLength);

            if (pCurrentSubKeyHeader->Type != KeyType::key)
            {
                Log::Debug(
                    "Key '{}': subkey with invalid key type (0x%x)",
                    CurrentKey->GetKeyName(),
                    static_cast<size_t>(pCurrentSubKeyHeader->Type));
            }

            RegistryKey* const RegistrySubKey = new RegistryKey(
                std::move(Name),
                std::move(ShortName),
                std::move(ClassName),
                pCurrentSubKeyHeader,
                CurrentKey,
                pCurrentSubKeyHeader->NumberOfSubKeys,
                pCurrentSubKeyHeader->NumberOfValues,
                pCurrentSubKeyHeader->LastModificationDate,
                pCurrentSubKeyHeader->Type,
                bCurrentSubKeySubkeyListIsResident,
                bCurrentSubKeyValueListIsResident,
                bSkHeaderIsResident,
                bHasClassName);

            // Add key to key set for further treatment
            CurrentKeySet.push_back(RegistrySubKey);
        }
        else
        {  // SubKey is or is not resident
            CurrentKey->SetHasNonResidentSubkeys();
            // MAY ADD SOMETHING IN FUTURE (got at lesat a hash/the 4th first chars of the key name...)
        }
    }

    return S_OK;
}

HRESULT RegistryHive::ParseLiRi(
    LI_RI_Header* const pRiLiHeader,
    std::vector<RegistryKey*>& CurrentKeySet,
    RegistryKey* const CurrentKey,
    DWORD* pSubKeyCount,
    std::unordered_set<const void*>& visitedCells,
    DWORD depth)
{
    HRESULT hr = S_OK;
    DWORD dwCount, i;

    bool bCurrentSubKeySubkeyListIsResident;
    bool bCurrentSubKeyValueListIsResident;
    bool bSubkeyIsResident;
    bool bSkHeaderIsResident;
    bool bHasClassName;

    bHasClassName = true;
    bCurrentSubKeySubkeyListIsResident = true;
    bCurrentSubKeyValueListIsResident = true;
    bSubkeyIsResident = true;
    bSkHeaderIsResident = true;

    bSubkeyIsResident = true;
    if ((hr = CheckLiHeader(pRiLiHeader)) != S_OK)
    {
        Log::Error("Key '{}': Li/ri header is invalid [{}]", CurrentKey->GetKeyName(), SystemError(hr));
        return hr;
    }

    dwCount = pRiLiHeader->NumberOfKeys;

    for (i = 0; i < dwCount; i++)
    {

        if (!::IsRangeValid(m_ulHiveBufferSize, pRiLiHeader->Records[i].OffsetToKeyHeader, sizeof(BlockHeader) + 2))
        {
            Log::Debug(
                "Key '{}': Li/Ri record: offset to key is invalid. Either Li/Ri record is invalid or key is not "
                "resident",
                CurrentKey->GetKeyName());
            CurrentKey->SetHasNonResidentSubkeys();
            continue;
        }

        DataHeader* pHeader = (DataHeader*)FixOffset(pRiLiHeader->Records[i].OffsetToKeyHeader);

        if (!visitedCells.insert(pHeader).second)
        {
            Log::Debug(
                "Key '{}': li/ri record points to an already visited cell (offset: {:#x})",
                CurrentKey->GetKeyName(),
                pRiLiHeader->Records[i].OffsetToKeyHeader);
            continue;
        }

        // Check if subkey list is of type LF/LH
        if (!_strnicmp((CHAR*)pHeader->Data, "lh", 2) || !_strnicmp((CHAR*)pHeader->Data, "lf", 2))
        {
            if (FAILED(
                    hr =
                        ParseLfLh((LF_LH_Header* const)pHeader, CurrentKeySet, CurrentKey, pSubKeyCount, visitedCells)))
            {
                Log::Debug(
                    "Key '{}': failed to parse lf/lh subkey list [{}]", CurrentKey->GetKeyName(), SystemError(hr));
            }
        }
        // Check if subkey list is of type LI/RI
        else if (!_strnicmp((CHAR*)pHeader->Data, "li", 2) || !_strnicmp((CHAR*)pHeader->Data, "ri", 2))
        {
            if (depth >= kMaxSubkeyListDepth)
            {
                Log::Debug(
                    "Key '{}': li/ri subkey lists nested deeper than {} levels (offset: {:#x})",
                    CurrentKey->GetKeyName(),
                    kMaxSubkeyListDepth,
                    pRiLiHeader->Records[i].OffsetToKeyHeader);
                CurrentKey->SetHasNonResidentSubkeys();
                continue;
            }

            hr = ParseLiRi(
                (LI_RI_Header* const)pHeader, CurrentKeySet, CurrentKey, pSubKeyCount, visitedCells, depth + 1);
            if (FAILED(hr))
            {
                Log::Debug(
                    "Key '{}': failed to parse nested li/ri subkey list [{}]",
                    CurrentKey->GetKeyName(),
                    SystemError(hr));
            }
        }
        // Check if subkey list is of type NK
        else if (!_strnicmp((CHAR*)pHeader->Data, "nk", 2))
        {

            *pSubKeyCount += 1;

            KeyHeader* pCurrentSubKeyHeader = (KeyHeader*)pHeader;
            if ((hr = CheckNkHeader(
                     pCurrentSubKeyHeader,
                     &bCurrentSubKeySubkeyListIsResident,
                     &bCurrentSubKeyValueListIsResident,
                     &bSkHeaderIsResident,
                     &bHasClassName))
                != S_OK)
            {
                // continue if key is invalid
                continue;
            }

            // std::string Name(pCurrentSubKeyHeader->Name,pCurrentSubKeyHeader->NameLength);
            std::string Name;
            Name.reserve(CurrentKey->GetKeyName().length() + 1 + 1 + pCurrentSubKeyHeader->NameLength);
            Name.append(CurrentKey->GetKeyName());
            Name.append("\\");
            Name.append(pCurrentSubKeyHeader->Name, pCurrentSubKeyHeader->NameLength);

            std::string ShortName(pCurrentSubKeyHeader->Name, pCurrentSubKeyHeader->NameLength);

            std::string ClassName;
            if (bHasClassName)
            {
                ClassName.assign(
                    (CHAR*)FixOffset(pCurrentSubKeyHeader->OffsetToClassName), pCurrentSubKeyHeader->ClassNameLength);
            }
            else
            {
                ClassName.assign("NO CLASS NAME");
            }

            RegistryKey* const RegistrySubKey = new RegistryKey(
                std::move(Name),
                std::move(ShortName),
                std::move(ClassName),
                pCurrentSubKeyHeader,
                CurrentKey,
                pCurrentSubKeyHeader->NumberOfSubKeys,
                pCurrentSubKeyHeader->NumberOfValues,
                pCurrentSubKeyHeader->LastModificationDate,
                pCurrentSubKeyHeader->Type,
                bCurrentSubKeySubkeyListIsResident,
                bCurrentSubKeyValueListIsResident,
                bSkHeaderIsResident,
                bHasClassName);

            CurrentKeySet.push_back(RegistrySubKey);
        }
        // else error
        else
        {
            Log::Debug(
                "Key '{}': Unknown signature for subkeys list! Should be 'nk','lf','lh,'ri' or 'li' and is '{}{}'",
                CurrentKey->GetKeyName(),
                (char)pHeader->Data[0],
                (char)pHeader->Data[1]);
            continue;
        }
    }
    return S_OK;
}

HRESULT RegistryHive::ParseNks(
    RegistryKey* const CurrentKey,
    std::vector<RegistryKey*>& CurrentKeySet,
    std::unordered_set<const void*>& visitedCells)
{
    HRESULT hr = S_OK;
    DWORD dwCount;

    dwCount = 0;

    const KeyHeader* const pCurrentKeyHeader = CurrentKey->GetKeyHeader();
    bool bSubKeyListIsResident;
    bSubKeyListIsResident = true;

    CurrentKey->GetKeyResidencyState(&bSubKeyListIsResident, nullptr, nullptr, nullptr, nullptr);

    if ((pCurrentKeyHeader->NumberOfSubKeys == 0) || (bSubKeyListIsResident == false))
    {
        return S_OK;
    }
    DataHeader* pHeader;

    if (!::IsRangeValid(m_ulHiveBufferSize, pCurrentKeyHeader->OffsetToLFHeader, sizeof(BlockHeader) + 2))
    {
        Log::Debug("Key '{}': subkey-list cell offset is out of bounds", CurrentKey->GetKeyName());
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    pHeader = (DataHeader*)FixOffset(pCurrentKeyHeader->OffsetToLFHeader);

    if (!visitedCells.insert(pHeader).second)
    {
        Log::Debug(
            "Key '{}': subkey-list cell was already parsed for another key (offset: {:#x})",
            CurrentKey->GetKeyName(),
            pCurrentKeyHeader->OffsetToLFHeader);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (!_strnicmp((CHAR*)pHeader->Data, "lh", 2) || !_strnicmp((CHAR*)pHeader->Data, "lf", 2))
    {
        hr = ParseLfLh((LF_LH_Header* const)pHeader, CurrentKeySet, CurrentKey, &dwCount, visitedCells);
    }
    else if (!_strnicmp((CHAR*)pHeader->Data, "li", 2) || !_strnicmp((CHAR*)pHeader->Data, "ri", 2))
    {
        hr = ParseLiRi((LI_RI_Header* const)pHeader, CurrentKeySet, CurrentKey, &dwCount, visitedCells, 0);
    }
    else
    {
        LPCSTR pHead = (CHAR*)pHeader;
        Log::Error(
            "Unknown signature for subkeys list! Should be 'lf','lh,'ri' or 'li' and is {:#x}{:x}", pHead[0], pHead[1]);
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    if (dwCount != pCurrentKeyHeader->NumberOfSubKeys)
    {
        Log::Debug(
            L"Invalid number of subkeys. Some subkeys might be non resident, if it's not the case, something went "
            L"wrong",
            dwCount,
            pCurrentKeyHeader->NumberOfSubKeys);
    }

    return hr;
}

HRESULT RegistryHive::ParseHiveHeader()
{
    // Hive are at least 0x1000 in size
    if (m_ulHiveBufferSize < 0x1000)
    {
        Log::Error("Hive invalid (too small)");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    // Verify header
    RegistryFile* pRegFile;
    pRegFile = (RegistryFile*)m_pHiveBuffer;
    if (strncmp(pRegFile->Signature, "regf", 4))
    {
        Log::Error("Hive signature 'regf' mismatch");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    if (pRegFile->Reserved1 != pRegFile->Reserved2)
    {
        Log::Debug("Some values of hive header are inconsistant (not fatal)");
    }

    if (pRegFile->DataBlockSize + 0x1000 >= m_ulHiveBufferSize)
    {
        SetHiveIsNotComplete();
        Log::Debug("Hive size mismatch. Either Hive is incomplete or some parts are not resident");
    }

    m_dwRootKeyOffset = pRegFile->OffsetToKeyRecord;
    if (!IsOffsetValid(m_dwRootKeyOffset))
    {
        m_dwRootKeyOffset = 0;
        Log::Error("Hive rootKey seems to be outside of hive");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    m_dwDataBlockSize = pRegFile->DataBlockSize;
    if (!IsOffsetValid(m_dwDataBlockSize))
    {
        SetHiveIsNotComplete();
        Log::Debug("Hive data block is bigger than hive. Either Hive is incomplete or some parts are not resident");
    }

    m_pLastModificationTime = &pRegFile->LastModificationDate;

    return S_OK;
}

HRESULT RegistryHive::ParseHBinHeader()
{

    HRESULT hr = E_FAIL;

    if (m_ulHiveBufferSize < 0x1004)
    {
        Log::Error("Hive invalid (too small)");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    HBINHeader* pHBinHeader = (HBINHeader*)(m_pHiveBuffer + 0x1000);
    if (strncmp(pHBinHeader->Signature, "hbin", 4))
    {
        Log::Error(L"Hive '{}': bad hbin header", m_strHiveName);
        return E_FAIL;
    }

    // TODO: check hbin chains consistancy
    return S_OK;
}

HRESULT RegistryHive::Walk(
    std::function<void(const RegistryKey* const)> RegistryKeyCallBack,
    std::function<void(const RegistryValue* const)> RegistryValueCallback)
{
    HRESULT hr = E_FAIL;

    bool bSubkeyListIsResident;
    bool bValueListIsResident;
    bool bSkHeaderIsResident;
    bool bHasClassName;

    bSubkeyListIsResident = true;
    bValueListIsResident = true;
    bSkHeaderIsResident = true;

    if (!m_dwDataBlockSize || !m_ulHiveBufferSize || !m_dwRootKeyOffset)
    {
        Log::Error(L"Hive '{}': hive is not loaded", m_strHiveName);
        return E_UNEXPECTED;
    }

    if (!::IsRangeValid(m_ulHiveBufferSize, m_dwRootKeyOffset, sizeof(BlockHeader) + 2))
    {
        Log::Error(L"Hive '{}': root key cell offset is out of bounds", m_strHiveName);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    // Get Root key
    KeyHeader* pRegKey;
    pRegKey = (KeyHeader*)FixOffset(m_dwRootKeyOffset);

    if (CheckNkHeader(pRegKey, &bSubkeyListIsResident, &bValueListIsResident, &bSkHeaderIsResident, &bHasClassName)
        != S_OK)
    {
        Log::Error(L"Hive '{}': root key is invalid", m_strHiveName);
        return ERROR_INVALID_DATA;
    }

    if ((pRegKey->Type != KeyType::rootkey) && (pRegKey->Type != KeyType::rootkeyAlternate))
    {
        Log::Debug(L"Hive '{}': root key is not of type RootKey", m_strHiveName);
    }

    std::string ClassName;
    if (bHasClassName)
    {
        ClassName.assign((CHAR*)FixOffset(pRegKey->OffsetToClassName), pRegKey->ClassNameLength);
    }
    else
    {
        ClassName.assign("NO CLASS NAME");
    }

    // RootKey name is empty by convention
    std::string Name("");
    std::string ShortName(pRegKey->Name, pRegKey->NameLength);

    // Build rootkey
    RegistryKey* const RootKeyRegistryKey = new RegistryKey(
        std::move(Name),
        std::move(ShortName),
        std::move(ClassName),
        (const KeyHeader* const)FixOffset(m_dwRootKeyOffset),
        NULL,
        pRegKey->NumberOfSubKeys,
        pRegKey->NumberOfValues,
        pRegKey->LastModificationDate,
        pRegKey->Type,
        bSubkeyListIsResident,
        bValueListIsResident,
        bSkHeaderIsResident,
        bHasClassName);

    std::vector<RegistryKey*> CurrentKeySet;
    CurrentKeySet.push_back(RootKeyRegistryKey);

    std::unordered_set<const void*> visitedCells;
    visitedCells.insert(pRegKey);
    auto keySetGuard = Guard::CreateScopeGuard([&CurrentKeySet]() {
        for (RegistryKey* pKey : CurrentKeySet)
            delete pKey;
    });

    RegistryKey* CurrentKey;
    while (!CurrentKeySet.empty())
    {
        CurrentKey = CurrentKeySet.back();

        // check if this key as already been treated
        if (CurrentKey->GetKeyStatus())
        {
            CurrentKeySet.pop_back();
            if (CurrentKey->GetSubKeysCount() != CurrentKey->GetSeenSubKeysCount())
                Log::Debug(
                    "Key '{}': number of subkeys parsed is different from number of subkeys announced.({} announced, "
                    "{} parsed)",
                    CurrentKey->GetKeyName(),
                    CurrentKey->GetSubKeysCount(),
                    CurrentKey->GetSeenSubKeysCount());

            delete CurrentKey;
            continue;
        }

        RegistryKey* const pParentKey = CurrentKey->GetAlterableParentKey();

        // Increment counter of treated subkeys
        if (pParentKey != nullptr)
            pParentKey->IncrementSubKeysSeenCount();

        if ((hr = ParseNks(CurrentKey, CurrentKeySet, visitedCells)) != S_OK)
        {
            Log::Debug("Error during parsing of '{}' subkeys", CurrentKey->GetKeyName());
        }
        if ((hr = ParseValues(CurrentKey, RegistryValueCallback)) != S_OK)
        {
            Log::Debug("Error during parsing of '{}' values", CurrentKey->GetKeyName());
        }
        // Set key as treated!

        CurrentKey->SetAsTreated();
        // call key callback
        RegistryKeyCallBack(CurrentKey);
    }
    return S_OK;
}
