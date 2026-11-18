//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include <cstring>
#include <vector>

#include "FileFormat/PeParser.h"
#include "MemoryStream.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace {

constexpr LONG kNtHeaderOffset = 0x40;
constexpr size_t kOptionalHeaderOffset = kNtHeaderOffset + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
constexpr size_t kFileSize = 0x1000;

bool IsRangeValid(size_t bufferSize, size_t offset, size_t size)
{
    return offset <= bufferSize && size <= bufferSize - offset;
}

IMAGE_SECTION_HEADER MakeSection(DWORD virtualAddress, DWORD rawOffset)
{
    IMAGE_SECTION_HEADER section = {};
    std::memcpy(section.Name, ".rsrc", 5);
    section.VirtualAddress = virtualAddress;
    section.Misc.VirtualSize = 0x100;
    section.PointerToRawData = rawOffset;
    section.SizeOfRawData = 0x100;
    return section;
}

void Place(std::vector<uint8_t>& image, size_t offset, const void* data, size_t size)
{
    Assert::IsTrue(IsRangeValid(image.size(), offset, size));
    std::memcpy(image.data() + offset, data, size);
}

// A PE32 whose section table is at 'sizeOfOptionalHeader' past the optional header, holding one section mapping RVA
// 0x1000 to file offset 0x400. A decoy section mapping the same RVA to 0x200 sits right after the optional header
// structure when it does not overlap the real one.
std::vector<uint8_t> MakePe32(WORD sizeOfOptionalHeader)
{
    std::vector<uint8_t> image(kFileSize, 0);

    IMAGE_DOS_HEADER dos = {};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = kNtHeaderOffset;
    Place(image, 0, &dos, sizeof(dos));

    const DWORD signature = IMAGE_NT_SIGNATURE;
    Place(image, kNtHeaderOffset, &signature, sizeof(signature));

    IMAGE_FILE_HEADER file = {};
    file.Machine = IMAGE_FILE_MACHINE_I386;
    file.NumberOfSections = 1;
    file.SizeOfOptionalHeader = sizeOfOptionalHeader;
    Place(image, kNtHeaderOffset + sizeof(signature), &file, sizeof(file));

    IMAGE_OPTIONAL_HEADER32 optional = {};
    optional.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    optional.SizeOfHeaders = 0x200;
    optional.NumberOfRvaAndSizes =
        (sizeOfOptionalHeader - FIELD_OFFSET(IMAGE_OPTIONAL_HEADER32, DataDirectory)) / sizeof(IMAGE_DATA_DIRECTORY);
    Place(image, kOptionalHeaderOffset, &optional, sizeof(optional));

    const size_t sectionOffset = kOptionalHeaderOffset + sizeOfOptionalHeader;
    if (sectionOffset >= kOptionalHeaderOffset + sizeof(optional) + sizeof(IMAGE_SECTION_HEADER))
    {
        const IMAGE_SECTION_HEADER decoy = MakeSection(0x1000, 0x200);
        Place(image, kOptionalHeaderOffset + sizeof(optional), &decoy, sizeof(decoy));
    }

    const IMAGE_SECTION_HEADER section = MakeSection(0x1000, 0x400);
    Place(image, sectionOffset, &section, sizeof(section));
    return image;
}

// The file offset the parser maps 'rva' to, through the sections it read
uint64_t RvaToOffset(std::vector<uint8_t>& image, uint32_t rva)
{
    std::shared_ptr<MemoryStream> stream = std::make_shared<MemoryStream>();
    Assert::IsTrue(SUCCEEDED(stream->OpenForReadOnly(image.data(), image.size())));

    std::error_code ec;
    PeParser parser(*stream, ec);
    Assert::IsFalse(static_cast<bool>(ec));

    const Result<uint64_t> offset = parser.ImageRvaToOffset(rva);
    Assert::IsTrue(offset.has_value());
    return *offset;
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(PeParserTest)
{
public:
    // The sections are where the loader takes them, at SizeOfOptionalHeader: a padded optional header does not hide
    // them behind a decoy table placed right after the structure
    TEST_METHOD(SectionsAfterPaddedOptionalHeader)
    {
        std::vector<uint8_t> image = MakePe32(sizeof(IMAGE_OPTIONAL_HEADER32) + 0x40);
        Assert::AreEqual(uint64_t(0x410), RvaToOffset(image, 0x1010));
    }

    // A short optional header (10 data directories) has its sections over the directories it does not have
    TEST_METHOD(SectionsAfterShortOptionalHeader)
    {
        std::vector<uint8_t> image =
            MakePe32(FIELD_OFFSET(IMAGE_OPTIONAL_HEADER32, DataDirectory) + 10 * sizeof(IMAGE_DATA_DIRECTORY));
        Assert::AreEqual(uint64_t(0x410), RvaToOffset(image, 0x1010));
    }

    TEST_METHOD(SectionsAfterUsualOptionalHeader)
    {
        std::vector<uint8_t> image = MakePe32(sizeof(IMAGE_OPTIONAL_HEADER32));
        Assert::AreEqual(uint64_t(0x410), RvaToOffset(image, 0x1010));
    }
};
}  // namespace Orc::Test
