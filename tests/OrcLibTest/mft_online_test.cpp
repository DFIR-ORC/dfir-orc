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
};

}  // namespace Orc::Test
