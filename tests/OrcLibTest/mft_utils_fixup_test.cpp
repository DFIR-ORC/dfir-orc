//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "MFTUtils.h"
#include "NtfsDataStructures.h"
#include "VolumeReaderTest.h"

#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace Orc::Test {

namespace {

constexpr USHORT kFileUpdateSequenceOffset = 48;
constexpr USHORT kIndxUpdateSequenceOffset = 40;
constexpr USHORT kUpdateSequenceNumber = 0x0101;

// A reader carrying nothing but the geometry MultiSectorFixup() reads off it.
class GeometryReader : public VolumeReaderTest
{
public:
    GeometryReader(ULONG bytesPerSector, ULONG bytesPerFRS)
        : VolumeReaderTest(nullptr, nullptr)
    {
        m_BytesPerFRS = bytesPerFRS;
        m_BytesPerSector = bytesPerSector;
        m_BytesPerCluster = 4096;
        m_fsType = FSVBR::FSType::NTFS;
    }
};

// The value the update sequence array holds for the stride 'index': what the tail of that stride really holds.
USHORT FixupValue(size_t index)
{
    return static_cast<USHORT>(0x1111 * (index + 1));
}

// A multi sector block of 'size' bytes as read from disk: the update sequence array at 'arrayOffset', the last two
// bytes of every 512 byte stride replaced by the update sequence number.
std::vector<BYTE> MakeProtectedBlock(const char* signature, size_t size, USHORT arrayOffset)
{
    const size_t strides = size / SEQUENCE_NUMBER_STRIDE;
    std::vector<BYTE> block(size, BYTE(0));
    memcpy(block.data(), signature, 4);

    MULTI_SECTOR_HEADER* header = reinterpret_cast<MULTI_SECTOR_HEADER*>(block.data());
    header->UpdateSequenceArrayOffset = arrayOffset;
    header->UpdateSequenceArraySize = static_cast<USHORT>(1 + strides);

    USHORT* updateSequenceArray = reinterpret_cast<USHORT*>(block.data() + arrayOffset);
    updateSequenceArray[0] = kUpdateSequenceNumber;
    for (size_t stride = 0; stride < strides; ++stride)
    {
        updateSequenceArray[1 + stride] = FixupValue(stride);
    }

    // After the array, as on disk: an array overlapping a stride tail loses that word to the sequence number.
    for (size_t stride = 0; stride < strides; ++stride)
    {
        *reinterpret_cast<USHORT*>(block.data() + (stride + 1) * SEQUENCE_NUMBER_STRIDE - 2) = kUpdateSequenceNumber;
    }

    return block;
}

void AssertEveryStrideIsFixed(const std::vector<BYTE>& block)
{
    for (size_t stride = 0; stride < block.size() / SEQUENCE_NUMBER_STRIDE; ++stride)
    {
        const size_t offset = (stride + 1) * SEQUENCE_NUMBER_STRIDE - 2;
        const USHORT value = *reinterpret_cast<const USHORT*>(block.data() + offset);
        Assert::AreEqual(
            static_cast<int>(FixupValue(stride)),
            static_cast<int>(value),
            (L"stride tail at offset " + std::to_wstring(offset) + L" was not fixed").c_str());
    }
}

HRESULT FixupFileRecord(std::vector<BYTE>& record, ULONG bytesPerSector)
{
    const std::shared_ptr<VolumeReader> reader =
        std::make_shared<GeometryReader>(bytesPerSector, static_cast<ULONG>(record.size()));
    return MFTUtils::MultiSectorFixup(reinterpret_cast<PFILE_RECORD_SEGMENT_HEADER>(record.data()), reader);
}

}  // namespace

// MultiSectorFixup() restores the last two bytes of every 512 byte stride (SEQUENCE_NUMBER_STRIDE) whatever the sector
// size. Applied every sector, a 4Kn volume got one fixup per 4 KB and the other stride tails kept the sequence number.
TEST_CLASS(MFTUtilsFixupTest)
{
public:
    // 512 byte sectors: stride and sector coincide, the behaviour before and after the port.
    TEST_METHOD(FileRecordOn512ByteSectorsIsFixedEvery512Bytes)
    {
        std::vector<BYTE> record = MakeProtectedBlock("FILE", 1024, kFileUpdateSequenceOffset);

        Assert::AreEqual(S_OK, FixupFileRecord(record, 512));
        AssertEveryStrideIsFixed(record);
    }

    // 4Kn with 1 KB records: per sector, the record held zero fixups and the tails at 510 and 1022 kept 0x0101.
    TEST_METHOD(FileRecordOn4096ByteSectorsIsFixedEvery512Bytes)
    {
        std::vector<BYTE> record = MakeProtectedBlock("FILE", 1024, kFileUpdateSequenceOffset);

        Assert::AreEqual(S_OK, FixupFileRecord(record, 4096));
        AssertEveryStrideIsFixed(record);
    }

    // 4Kn with 4 KB records: per sector, only the tail at 4094 was fixed and the 7 others kept 0x0101.
    TEST_METHOD(FourKilobyteFileRecordOn4096ByteSectorsGetsEightFixups)
    {
        std::vector<BYTE> record = MakeProtectedBlock("FILE", 4096, kFileUpdateSequenceOffset);

        Assert::AreEqual(S_OK, FixupFileRecord(record, 4096));
        AssertEveryStrideIsFixed(record);
    }

    // The INDX overload has the same stride.
    TEST_METHOD(IndexBlockOn4096ByteSectorsGetsEightFixups)
    {
        std::vector<BYTE> block = MakeProtectedBlock("INDX", 4096, kIndxUpdateSequenceOffset);
        const std::shared_ptr<VolumeReader> reader = std::make_shared<GeometryReader>(4096, 4096);

        const DWORD size = static_cast<DWORD>(block.size());
        Assert::AreEqual(
            S_OK,
            MFTUtils::MultiSectorFixup(reinterpret_cast<PINDEX_ALLOCATION_BUFFER>(block.data()), size, size, reader));
        AssertEveryStrideIsFixed(block);
    }

    // The array bound counts the signature word: 9 words at 494 end at 512, over the first fixup slot at 510. Counting
    // the 8 fixup words only (494 + 16 = 510) let it through.
    TEST_METHOD(UpdateSequenceArrayOverlappingTheFirstFixupSlotIsRefused)
    {
        std::vector<BYTE> record = MakeProtectedBlock("FILE", 4096, 494);

        Assert::AreEqual(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), FixupFileRecord(record, 4096));
    }
};

}  // namespace Orc::Test
