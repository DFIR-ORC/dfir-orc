//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Archive/7z/Archive7z.h"
#include "Archive/Item.h"
#include "CryptoHashStream.h"
#include "MemoryStream.h"
#include "BinaryBuffer.h"

#include <memory>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace {

std::vector<uint8_t> GetMD5(CryptoHashStream& stream)
{
    CBinaryBuffer md5;
    Assert::IsTrue(SUCCEEDED(stream.GetMD5(md5)));
    return std::vector<uint8_t>(md5.GetData(), md5.GetData() + md5.GetCount());
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(ArchiveSharedStreamTest)
{
public:
    // Two items over one stream (GetThis: an alternate stream collected by two samples) are both archived from the
    // start of the stream: each item's hash stream sees every byte
    TEST_METHOD(ArchiveItemsSharingAStream)
    {
        std::vector<uint8_t> data(5000);
        for (size_t i = 0; i < data.size(); ++i)
        {
            data[i] = static_cast<uint8_t>(i * 7 + i / 256);
        }

        auto expected = std::make_shared<CryptoHashStream>();
        Assert::IsTrue(SUCCEEDED(expected->OpenToWrite(CryptoHashStream::Algorithm::MD5, nullptr)));
        ULONGLONG written = 0;
        Assert::IsTrue(SUCCEEDED(expected->Write(data.data(), data.size(), &written)));

        auto shared = std::make_shared<MemoryStream>();
        Assert::IsTrue(SUCCEEDED(shared->OpenForReadWrite()));
        Assert::IsTrue(SUCCEEDED(shared->Write(data.data(), data.size(), &written)));
        Assert::IsTrue(SUCCEEDED(shared->SetFilePointer(0, FILE_BEGIN, nullptr)));

        auto first = std::make_shared<CryptoHashStream>();
        Assert::IsTrue(SUCCEEDED(first->OpenToRead(CryptoHashStream::Algorithm::MD5, shared)));
        auto second = std::make_shared<CryptoHashStream>();
        Assert::IsTrue(SUCCEEDED(second->OpenToRead(CryptoHashStream::Algorithm::MD5, shared)));

        Archive::Archive7z archive(Archive::Format::k7z, Archive::CompressionLevel::kNone, L"");
        archive.Add(std::make_unique<Archive::Item>(first, L"first"));
        archive.Add(std::make_unique<Archive::Item>(second, L"second"));

        auto output = std::make_shared<MemoryStream>();
        Assert::IsTrue(SUCCEEDED(output->OpenForReadWrite()));
        std::error_code ec;
        archive.Compress(output, ec);
        Assert::IsFalse(static_cast<bool>(ec), L"Compress failed");

        Assert::IsTrue(GetMD5(*expected) == GetMD5(*first), L"First item not archived whole");
        Assert::IsTrue(GetMD5(*expected) == GetMD5(*second), L"Second item read from where the first left the stream");
    }
};
}  // namespace Orc::Test
