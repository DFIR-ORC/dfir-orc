//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Filesystem/Ntfs/ShadowCopy/Catalog.h"
#include "Filesystem/Ntfs/ShadowCopy/CatalogEntry.h"

#include <cstdint>
#include <cstring>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Ntfs::ShadowCopy;

namespace {

void SetInt64(uint8_t (&field)[8], int64_t value)
{
    std::memcpy(field, &value, sizeof(value));
}

// A DiffAreaInfo entry whose mandatory offsets are valid
CatalogEntry::DiffAreaInfo::Layout MakeDiffAreaInfo(int64_t previousBitmapOffset)
{
    CatalogEntry::DiffAreaInfo::Layout layout = {};
    layout.type[0] = 0x3;
    SetInt64(layout.firstDiffTableOffset, 1 * Catalog::kBlockSize);
    SetInt64(layout.applicationInfoOffset, 2 * Catalog::kBlockSize);
    SetInt64(layout.diffLocationTableOffset, 3 * Catalog::kBlockSize);
    SetInt64(layout.bitmapOffset, 4 * Catalog::kBlockSize);
    SetInt64(layout.previousBitmapOffset, previousBitmapOffset);
    return layout;
}

uint64_t ParsePreviousBitmapOffset(const CatalogEntry::DiffAreaInfo::Layout& layout)
{
    std::error_code ec;
    CatalogEntry::DiffAreaInfo entry;
    CatalogEntry::DiffAreaInfo::Parse(BufferView(reinterpret_cast<const uint8_t*>(&layout), sizeof(layout)), entry, ec);
    Assert::IsFalse(static_cast<bool>(ec));
    return entry.PreviousBitmapOffset();
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(VssCatalogEntryTest)
{
public:
    TEST_METHOD(DiffAreaInfoKeepsAValidPreviousBitmapOffset)
    {
        Assert::AreEqual(uint64_t(0), ParsePreviousBitmapOffset(MakeDiffAreaInfo(0)));
        Assert::AreEqual(
            uint64_t(5 * Catalog::kBlockSize), ParsePreviousBitmapOffset(MakeDiffAreaInfo(5 * Catalog::kBlockSize)));
    }

    TEST_METHOD(DiffAreaInfoIgnoresAnInvalidPreviousBitmapOffset)
    {
        // The entry still parses: only the previous bitmap is dropped
        Assert::AreEqual(uint64_t(0), ParsePreviousBitmapOffset(MakeDiffAreaInfo(-Catalog::kBlockSize)));
        Assert::AreEqual(uint64_t(0), ParsePreviousBitmapOffset(MakeDiffAreaInfo(5 * Catalog::kBlockSize + 512)));
    }
};
}  // namespace Orc::Test
