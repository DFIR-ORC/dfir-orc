//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "MFTOnline.h"
#include "NtfsDataStructures.h"
#include "VolumeReaderTest.h"

#include <map>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace Orc::Test {

// Gives the tests the $MFT layout Initialize() would read from a real volume.
class MFTOnlineTestAccess
{
public:
    static void Load(
        MFTOnline& mft,
        const std::shared_ptr<VolumeReader>& reader,
        const MFTUtils::NonResidentAttributeExtentVector& extents)
    {
        mft.m_MFT0Info.ExtentsVector = extents;
        mft.m_pFetchReader = reader;
    }
};

namespace {

constexpr ULONG kBytesPerFRS = 1024;
constexpr ULONG kBytesPerCluster = 512;

// A volume image served from memory, with 512 byte clusters and 1 KB records.
class MemoryVolumeReader : public VolumeReaderTest
{
public:
    explicit MemoryVolumeReader(std::vector<BYTE> image)
        : VolumeReaderTest(nullptr, nullptr)
        , m_image(std::move(image))
    {
        m_BytesPerFRS = kBytesPerFRS;
        m_BytesPerCluster = kBytesPerCluster;
        m_BytesPerSector = kBytesPerCluster;
        m_fsType = FSVBR::FSType::NTFS;
    }

    // Serves 'bootSector' as the one LoadDiskProperties() would have read.
    void SetBootSector(const PackedBootSector& bootSector)
    {
        m_BoostSector.SetCount(sizeof(bootSector));
        memcpy(m_BoostSector.GetData(), &bootSector, sizeof(bootSector));
    }

    using VolumeReaderTest::Read;

    HRESULT Read(ULONGLONG offset, CBinaryBuffer& data, ULONGLONG ullBytesToRead, ULONGLONG& ullBytesRead) override
    {
        ullBytesRead = 0;
        if (offset >= m_image.size())
        {
            return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        }

        ullBytesRead = std::min<ULONGLONG>(ullBytesToRead, m_image.size() - offset);
        if (!data.SetCount(static_cast<size_t>(ullBytesRead)))
        {
            return E_OUTOFMEMORY;
        }

        memcpy(data.GetData(), m_image.data() + offset, static_cast<size_t>(ullBytesRead));
        return S_OK;
    }

private:
    std::vector<BYTE> m_image;
};

// The record 'index' as on disk: a FILE header numbering it, then a byte pattern of its own.
std::vector<BYTE> MakeRecord(ULONG index)
{
    std::vector<BYTE> record(kBytesPerFRS, static_cast<BYTE>(0x40 + index));
    FILE_RECORD_SEGMENT_HEADER header = {};
    memcpy(header.MultiSectorHeader.Signature, "FILE", 4);
    header.SequenceNumber = 1;
    header.SegmentNumberLowPart = index;
    memcpy(record.data(), &header, sizeof(header));
    return record;
}

// Writes 'recordCount' records in the $MFT laid out in 'extents' (none sparse) into a zeroed volume image.
std::vector<BYTE> MakeImage(const MFTUtils::NonResidentAttributeExtentVector& extents, ULONG recordCount)
{
    std::vector<BYTE> mft;
    for (ULONG index = 0; index < recordCount; ++index)
    {
        const std::vector<BYTE> record = MakeRecord(index);
        mft.insert(std::end(mft), std::cbegin(record), std::cend(record));
    }

    std::vector<BYTE> image(0x50000, BYTE(0));
    size_t extentStart = 0;
    for (const auto& extent : extents)
    {
        const size_t length = std::min<size_t>(static_cast<size_t>(extent.DataSize), mft.size() - extentStart);
        memcpy(image.data() + extent.DiskOffset, mft.data() + extentStart, length);
        extentStart += static_cast<size_t>(extent.DataSize);
    }

    return image;
}

// Two extents whose boundary falls 512 bytes inside record 3: records 0 to 2 and the head of 3, then 3 to 7.
MFTUtils::NonResidentAttributeExtentVector StraddlingExtents()
{
    return {
        MFTUtils::NonResidentAttributeExtent(0x10000, 3584, 3584, 0, false),
        MFTUtils::NonResidentAttributeExtent(0x40000, 4608, 4608, 7, false)};
}

std::map<ULONGLONG, std::vector<BYTE>>
Enumerate(const MFTUtils::NonResidentAttributeExtentVector& extents, ULONG recordCount, HRESULT& hr)
{
    auto reader = std::make_shared<MemoryVolumeReader>(MakeImage(extents, recordCount));
    MFTOnline mft(reader);
    MFTOnlineTestAccess::Load(mft, reader, extents);

    std::map<ULONGLONG, std::vector<BYTE>> records;
    hr = mft.EnumMFTRecord([&](MFTUtils::SafeMFTSegmentNumber& index, CBinaryBuffer& data) -> HRESULT {
        records[index].assign(data.GetData(), data.GetData() + data.GetCount());
        return S_OK;
    });
    return records;
}

// A nonresident $DATA attribute record covering 'lowestVcn' to 'highestVcn' whose mapping pairs are 'pairs'.
std::vector<BYTE> MakeData(LONGLONG lowestVcn, LONGLONG highestVcn, const std::vector<BYTE>& pairs)
{
    constexpr USHORT kMappingPairsOffset = 0x48;
    std::vector<BYTE> bytes(0x50, BYTE(0));
    ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(bytes.data());
    header->TypeCode = $DATA;
    header->RecordLength = static_cast<ULONG>(bytes.size());
    header->FormCode = NONRESIDENT_FORM;
    header->Form.Nonresident.LowestVcn = lowestVcn;
    header->Form.Nonresident.HighestVcn = highestVcn;
    header->Form.Nonresident.MappingPairsOffset = kMappingPairsOffset;
    header->Form.Nonresident.AllocatedLength = 8 * kBytesPerFRS;
    header->Form.Nonresident.FileSize = 8 * kBytesPerFRS;
    header->Form.Nonresident.ValidDataLength = 8 * kBytesPerFRS;
    memcpy(bytes.data() + kMappingPairsOffset, pairs.data(), pairs.size());
    return bytes;
}

// A resident $DATA attribute record holding 'value' at offset 0x18.
std::vector<BYTE> MakeResidentData(const std::vector<BYTE>& value)
{
    constexpr USHORT kValueOffset = 0x18;
    std::vector<BYTE> bytes(kValueOffset + ((value.size() + 7) & ~size_t(7)), BYTE(0));
    ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(bytes.data());
    header->TypeCode = $DATA;
    header->RecordLength = static_cast<ULONG>(bytes.size());
    header->FormCode = RESIDENT_FORM;
    header->Form.Resident.ValueLength = static_cast<ULONG>(value.size());
    header->Form.Resident.ValueOffset = kValueOffset;
    memcpy(bytes.data() + kValueOffset, value.data(), value.size());
    return bytes;
}

// $MFT record 0 holding 'attributes', its update sequence stamped so that MultiSectorFixup() accepts it.
std::vector<BYTE> MakeMftRecord0(const std::vector<std::vector<BYTE>>& attributes)
{
    constexpr USHORT kUpdateSequenceOffset = 48;
    constexpr USHORT kUpdateSequenceNumber = 0x0101;
    constexpr ULONG kSectorsPerFRS = kBytesPerFRS / kBytesPerCluster;

    std::vector<BYTE> record(kBytesPerFRS, BYTE(0));
    FILE_RECORD_SEGMENT_HEADER* header = reinterpret_cast<FILE_RECORD_SEGMENT_HEADER*>(record.data());
    memcpy(header->MultiSectorHeader.Signature, "FILE", 4);
    header->MultiSectorHeader.UpdateSequenceArrayOffset = kUpdateSequenceOffset;
    header->MultiSectorHeader.UpdateSequenceArraySize = static_cast<USHORT>(1 + kSectorsPerFRS);
    header->SequenceNumber = 1;
    header->FirstAttributeOffset = 56;
    header->Flags = FILE_RECORD_SEGMENT_IN_USE;

    size_t offset = header->FirstAttributeOffset;
    for (const std::vector<BYTE>& attribute : attributes)
    {
        memcpy(record.data() + offset, attribute.data(), attribute.size());
        offset += attribute.size();
    }
    *reinterpret_cast<ULONG*>(record.data() + offset) = $END;

    USHORT* updateSequenceArray = reinterpret_cast<USHORT*>(record.data() + kUpdateSequenceOffset);
    updateSequenceArray[0] = kUpdateSequenceNumber;
    for (ULONG sector = 0; sector < kSectorsPerFRS; ++sector)
    {
        *reinterpret_cast<USHORT*>(record.data() + (sector + 1) * kBytesPerCluster - 2) = kUpdateSequenceNumber;
    }

    return record;
}

}  // namespace

TEST_CLASS(MFTOnlineTest)
{
public:
    // Before the fix records 0 to 2 were read, then the second extent was read as a record start: 3 to 6 were garbage
    // and 7 was lost.
    TEST_METHOD(EnumReadsRecordStraddlingTwoExtents)
    {
        HRESULT hr = E_FAIL;
        const auto records = Enumerate(StraddlingExtents(), 8, hr);

        Assert::AreEqual(S_OK, hr);
        Assert::AreEqual(size_t(8), records.size());
        for (ULONG index = 0; index < 8; ++index)
        {
            Assert::IsTrue(records.count(index) == 1);
            Assert::IsTrue(records.at(index) == MakeRecord(index));
        }
    }

    // Before the fix the record was read past the end of its extent.
    TEST_METHOD(FetchReadsRecordStraddlingTwoExtents)
    {
        const MFTUtils::NonResidentAttributeExtentVector extents = StraddlingExtents();
        auto reader = std::make_shared<MemoryVolumeReader>(MakeImage(extents, 8));
        MFTOnline mft(reader);
        MFTOnlineTestAccess::Load(mft, reader, extents);

        std::vector<MFT_SEGMENT_REFERENCE> frns(2);
        frns[0].SegmentNumberLowPart = 3;
        frns[0].SequenceNumber = 1;
        frns[1].SegmentNumberLowPart = 5;
        frns[1].SequenceNumber = 1;

        std::map<ULONGLONG, std::vector<BYTE>> records;
        const HRESULT hr =
            mft.FetchMFTRecord(frns, [&](MFTUtils::SafeMFTSegmentNumber& index, CBinaryBuffer& data) -> HRESULT {
                records[index].assign(data.GetData(), data.GetData() + data.GetCount());
                return S_OK;
            });

        Assert::AreEqual(S_OK, hr);
        Assert::AreEqual(size_t(2), records.size());
        Assert::IsTrue(records.at(3) == MakeRecord(3));
        Assert::IsTrue(records.at(5) == MakeRecord(5));
    }

    // A $MFT ending inside a record: the complete records are delivered, the cut one is skipped.
    TEST_METHOD(EnumSkipsRecordCutByEndOfMft)
    {
        HRESULT hr = E_FAIL;
        const MFTUtils::NonResidentAttributeExtentVector extents = {
            MFTUtils::NonResidentAttributeExtent(0x10000, 3584, 3584, 0, false)};
        const auto records = Enumerate(extents, 4, hr);

        Assert::AreEqual(S_OK, hr);
        Assert::AreEqual(size_t(3), records.size());
        for (ULONG index = 0; index < 3; ++index)
        {
            Assert::IsTrue(records.at(index) == MakeRecord(index));
        }
    }

    // Record 0 of $MFT: a base $DATA with a valid run list then, in the same record, a continuation whose run list
    // cannot be decoded. Only the base one is decoded before GetNonResidentInformation(), which used to return null
    // and be dereferenced.
    TEST_METHOD(InitializeFailsOnUndecodableContinuationRunList)
    {
        constexpr ULONGLONG kMftLcn = 0x20;
        const std::vector<BYTE> base = MakeData(0, 0x0F, {0x11, 0x10, static_cast<BYTE>(kMftLcn), 0x00});
        const std::vector<BYTE> continuation = MakeData(0x10, 0x10, {0x09, 0x00});  // a 9 byte run length is invalid

        std::vector<BYTE> image(0x50000, BYTE(0));
        const std::vector<BYTE> record0 = MakeMftRecord0({base, continuation});
        memcpy(image.data() + kMftLcn * kBytesPerCluster, record0.data(), record0.size());
        for (ULONG index = 1; index < 8; ++index)
        {
            const std::vector<BYTE> record = MakeRecord(index);
            memcpy(image.data() + kMftLcn * kBytesPerCluster + index * kBytesPerFRS, record.data(), record.size());
        }

        PackedBootSector bootSector = {};
        bootSector.MftStartLcn = kMftLcn;
        bootSector.Mft2StartLcn = kMftLcn;  // $MFTMirr is $MFT: the four records match
        auto reader = std::make_shared<MemoryVolumeReader>(std::move(image));
        reader->SetBootSector(bootSector);

        MFTOnline mft(reader);
        Assert::AreEqual(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), mft.Initialize());

        // The base run list was decoded: the failure is the continuation's, not GetAttributeNRExtents() on the base
        Assert::AreEqual(size_t(1), mft.GetMftInfo().ExtentsVector.size());
    }

    // Record 0 of $MFT with a resident $DATA: Initialize() must refuse it before any run list decode, which only an
    // _ASSERT (compiled out in release) guarded.
    TEST_METHOD(InitializeFailsOnResidentMftData)
    {
        // The value, misread as nonresident fields, holds MappingPairsOffset 0x40 and a valid run list there: without
        // the guard GetAttributeNRExtents() decodes it into an extent
        constexpr ULONGLONG kMftLcn = 0x20;
        std::vector<BYTE> value(0x30, BYTE(0));
        value[0x20 - 0x18] = 0x40;
        const std::vector<BYTE> pairs = {0x11, 0x10, static_cast<BYTE>(kMftLcn), 0x00};
        std::copy(std::cbegin(pairs), std::cend(pairs), std::begin(value) + (0x40 - 0x18));
        const std::vector<BYTE> data = MakeResidentData(value);

        std::vector<BYTE> image(0x50000, BYTE(0));
        const std::vector<BYTE> record0 = MakeMftRecord0({data});
        memcpy(image.data() + kMftLcn * kBytesPerCluster, record0.data(), record0.size());
        for (ULONG index = 1; index < 8; ++index)
        {
            const std::vector<BYTE> record = MakeRecord(index);
            memcpy(image.data() + kMftLcn * kBytesPerCluster + index * kBytesPerFRS, record.data(), record.size());
        }

        PackedBootSector bootSector = {};
        bootSector.MftStartLcn = kMftLcn;
        bootSector.Mft2StartLcn = kMftLcn;  // $MFTMirr is $MFT: the four records match
        auto reader = std::make_shared<MemoryVolumeReader>(std::move(image));
        reader->SetBootSector(bootSector);

        MFTOnline mft(reader);
        Assert::AreEqual(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), mft.Initialize());
        Assert::IsTrue(mft.GetMftInfo().ExtentsVector.empty());
    }
};

}  // namespace Orc::Test
