//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Filesystem/Ntfs/ShadowCopy/ApplicationInformation.h"
#include "Filesystem/Ntfs/ShadowCopy/Catalog.h"
#include "Filesystem/Ntfs/ShadowCopy/CatalogEntry.h"
#include "Filesystem/Ntfs/ShadowCopy/CatalogEntryType.h"
#include "Filesystem/Ntfs/ShadowCopy/CatalogHeader.h"
#include "Filesystem/Ntfs/ShadowCopy/SnapshotsIndex.h"
#include "Filesystem/Ntfs/ShadowCopy/SnapshotsIndexHeader.h"
#include "Stream/BufferStreamReader.h"

#include <cstdint>
#include <cstring>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Ntfs::ShadowCopy;

namespace {

const GUID kGoodSnapshotGuid = {0x11111111, 0x1111, 0x1111, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11};
const GUID kBadSnapshotGuid = {0x22222222, 0x2222, 0x2222, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22};
const GUID kGoodShadowCopyGuid = {0x33333333, 0x3333, 0x3333, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33};

template <size_t N, typename T>
void SetField(uint8_t (&field)[N], const T& value)
{
    static_assert(sizeof(T) == N);
    std::memcpy(field, &value, sizeof(value));
}

template <typename T>
void WriteAt(std::vector<uint8_t>& image, size_t offset, const T& layout)
{
    std::memcpy(image.data() + offset, &layout, sizeof(layout));
}

Node::Layout MakeNode(NodeType type, uint64_t offset)
{
    Node::Layout node = {};
    SetField(node.guid, Node::kMicrosoftVssIdentifier);
    SetField(node.version, uint32_t(1));
    SetField(node.type, static_cast<uint32_t>(type));
    SetField(node.offset, offset);
    return node;
}

CatalogEntry::SnapshotInfo::Layout MakeSnapshotInfo(const GUID& guid, int64_t position)
{
    CatalogEntry::SnapshotInfo::Layout layout = {};
    SetField(layout.type, static_cast<uint32_t>(CatalogEntryType::kSnapshotInfo));
    SetField(layout.size, int64_t(1024 * 1024));
    SetField(layout.guid, guid);
    SetField(layout.position, position);
    return layout;
}

CatalogEntry::DiffAreaInfo::Layout MakeDiffAreaInfo(const GUID& guid, int64_t applicationInfoOffset)
{
    CatalogEntry::DiffAreaInfo::Layout layout = {};
    SetField(layout.type, static_cast<uint32_t>(CatalogEntryType::kDiffAreaInfo));
    SetField(layout.guid, guid);
    SetField(layout.firstDiffTableOffset, int64_t(Catalog::kBlockSize));
    SetField(layout.applicationInfoOffset, applicationInfoOffset);
    SetField(layout.diffLocationTableOffset, int64_t(Catalog::kBlockSize));
    SetField(layout.bitmapOffset, int64_t(Catalog::kBlockSize));
    return layout;
}

const GUID kVolumeGuid = {0x44444444, 0x4444, 0x4444, 0x44, 0x44, 0x44, 0x44, 0x44, 0x44, 0x44, 0x44};
const GUID kOtherVolumeGuid = {0x55555555, 0x5555, 0x5555, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};

// A volume holding two snapshots: the first one of the catalog has a zeroed ApplicationInformation block. Its shadow
// copy storage is on the volume with guid 'storageGuid'.
std::vector<uint8_t> MakeVolumeWithOneBadApplicationInformation(const GUID& storageGuid = kVolumeGuid)
{
    const size_t catalogOffset = 1 * Catalog::kBlockSize;
    const size_t goodApplicationInfoOffset = 2 * Catalog::kBlockSize;
    const size_t badApplicationInfoOffset = 3 * Catalog::kBlockSize;
    std::vector<uint8_t> image(4 * Catalog::kBlockSize, 0);

    SnapshotsIndexHeader::Layout header = {};
    header.node = MakeNode(NodeType::kVolumeHeader, SnapshotsIndexHeader::kVolumeOffset);
    SetField(header.firstCatalogOffset, uint64_t(catalogOffset));
    SetField(header.volumeGuid, kVolumeGuid);
    SetField(header.storageGuid, storageGuid);
    WriteAt(image, SnapshotsIndexHeader::kVolumeOffset, header);

    CatalogHeader::Layout catalogHeader = {};
    catalogHeader.node = MakeNode(NodeType::kCatalog, catalogOffset);
    WriteAt(image, catalogOffset, catalogHeader);

    size_t entryOffset = catalogOffset + sizeof(CatalogHeader::Layout);
    WriteAt(image, entryOffset, MakeSnapshotInfo(kBadSnapshotGuid, 0));
    entryOffset += CatalogEntry::kLayoutSize;
    WriteAt(image, entryOffset, MakeDiffAreaInfo(kBadSnapshotGuid, badApplicationInfoOffset));
    entryOffset += CatalogEntry::kLayoutSize;
    WriteAt(image, entryOffset, MakeSnapshotInfo(kGoodSnapshotGuid, 1));
    entryOffset += CatalogEntry::kLayoutSize;
    WriteAt(image, entryOffset, MakeDiffAreaInfo(kGoodSnapshotGuid, goodApplicationInfoOffset));

    ApplicationInformation::Layout applicationInfo = {};
    applicationInfo.node = MakeNode(NodeType::kApplicationInfo, goodApplicationInfoOffset);
    SetField(applicationInfo.applicationInfoSize, uint64_t(sizeof(ApplicationInformation::VssLocalInfo::Layout) + 4));
    WriteAt(image, goodApplicationInfoOffset, applicationInfo);

    // The machine and service strings are empty: their two 16-bit lengths stay zero
    ApplicationInformation::VssLocalInfo::Layout vssLocalInfo = {};
    SetField(vssLocalInfo.guid, ApplicationInformation::VssLocalInfo::kMicrosoftGuid);
    SetField(vssLocalInfo.shadowCopyGuid, kGoodShadowCopyGuid);
    WriteAt(image, goodApplicationInfoOffset + sizeof(ApplicationInformation::Layout), vssLocalInfo);
    return image;
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(VssSnapshotsIndexTest)
{
public:
    // A snapshot whose ApplicationInformation cannot be parsed is skipped, the others are still listed
    TEST_METHOD(BadApplicationInformationOnlyDropsItsSnapshot)
    {
        const std::vector<uint8_t> image = MakeVolumeWithOneBadApplicationInformation();
        BufferStreamReader stream {BufferView(image)};

        SnapshotsIndex index;
        std::error_code ec;
        SnapshotsIndex::Parse(stream, index, ec);
        Assert::IsFalse(static_cast<bool>(ec));
        Assert::AreEqual(size_t(1), index.Items().size());
        Assert::IsTrue(index.Items()[0].ShadowCopyId() == kGoodShadowCopyGuid);
    }

    // With its storage on another volume, the catalog offsets are those of that volume: nothing is read from this one
    TEST_METHOD(ShadowCopiesStoredOnAnotherVolumeAreRefused)
    {
        const std::vector<uint8_t> image = MakeVolumeWithOneBadApplicationInformation(kOtherVolumeGuid);
        BufferStreamReader stream {BufferView(image)};

        SnapshotsIndex index;
        std::error_code ec;
        SnapshotsIndex::Parse(stream, index, ec);
        Assert::IsTrue(ec == std::errc::not_supported);
        Assert::IsTrue(index.Items().empty());
    }
};
}  // namespace Orc::Test
