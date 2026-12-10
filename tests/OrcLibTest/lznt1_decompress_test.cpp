//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "NTFSCompression.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace {

// A compressed LZNT1 chunk holding only symbol tokens (at most 8, one tag byte)
void AppendSymbolChunk(std::vector<uint8_t>& unit, const std::string& symbols)
{
    Assert::IsTrue(symbols.size() <= 8);
    const uint16_t size = static_cast<uint16_t>(2 + 1 + symbols.size());
    const uint16_t header = 0xB000 | static_cast<uint16_t>(size - 3);
    unit.push_back(static_cast<uint8_t>(header & 0xFF));
    unit.push_back(static_cast<uint8_t>(header >> 8));
    unit.push_back(0x00);
    unit.insert(unit.end(), symbols.cbegin(), symbols.cend());
}

HRESULT Decompress(std::vector<uint8_t>& unit, std::vector<uint8_t>& output, size_t& decoded)
{
    NTFS_COMP_INFO info;
    info.buf_size_b = output.size();
    info.comp_buf = reinterpret_cast<char*>(unit.data());
    info.comp_len = unit.size();
    info.uncomp_buf = reinterpret_cast<char*>(output.data());
    info.uncomp_idx = 0;
    const HRESULT hr = ntfs_uncompress_compunit(&info);
    decoded = info.uncomp_idx;
    return hr;
}

void AppendHeader(std::vector<uint8_t>& unit, bool compressed, size_t payload)
{
    const uint16_t header = static_cast<uint16_t>((compressed ? 0xB000 : 0x3000) | (payload + 2 - 3));
    unit.push_back(static_cast<uint8_t>(header & 0xFF));
    unit.push_back(static_cast<uint8_t>(header >> 8));
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(Lznt1DecompressTest)
{
public:
    // Each chunk stands for 4096 bytes: a chunk decoded shorter is zero padded and the next one starts 4096 bytes
    // after it
    TEST_METHOD(ShortChunkIsPaddedTo4096Bytes)
    {
        std::vector<uint8_t> unit;
        AppendSymbolChunk(unit, "ABCDEFGH");
        AppendSymbolChunk(unit, "abcdefgh");
        unit.push_back(0);
        unit.push_back(0);

        std::vector<uint8_t> output(16 * 4096, 0xCC);
        NTFS_COMP_INFO info;
        info.buf_size_b = output.size();
        info.comp_buf = reinterpret_cast<char*>(unit.data());
        info.comp_len = unit.size();
        info.uncomp_buf = reinterpret_cast<char*>(output.data());
        info.uncomp_idx = 0;

        Assert::IsTrue(SUCCEEDED(ntfs_uncompress_compunit(&info)));
        Assert::IsTrue(info.uncomp_idx == 4096 + 8);
        Assert::IsTrue(std::string(output.cbegin(), output.cbegin() + 8) == "ABCDEFGH");
        Assert::IsTrue(std::all_of(output.cbegin() + 8, output.cbegin() + 4096, [](uint8_t b) { return b == 0; }));
        Assert::IsTrue(std::string(output.cbegin() + 4096, output.cbegin() + 4096 + 8) == "abcdefgh");
    }

    // The compressed flag is the high bit of the header: a compressed chunk whose payload is exactly 4096 bytes is
    // decoded, not copied raw. Here 455 groups of a tag and 8 symbols, then a last tag with no token.
    TEST_METHOD(CompressedChunkOf4096BytesIsDecoded)
    {
        std::vector<uint8_t> unit;
        AppendHeader(unit, true, 4096);
        for (size_t group = 0; group < 455; ++group)
        {
            unit.push_back(0x00);
            unit.insert(unit.end(), {'0', '1', '2', '3', '4', '5', '6', '7'});
        }
        unit.push_back(0x00);
        Assert::IsTrue(unit.size() == 2 + 4096);

        std::vector<uint8_t> output(16 * 4096, 0xCC);
        size_t decoded = 0;
        Assert::IsTrue(SUCCEEDED(Decompress(unit, output, decoded)));
        Assert::IsTrue(decoded == 455 * 8);
        Assert::IsTrue(std::string(output.cbegin(), output.cbegin() + 8) == "01234567");
    }

    // A chunk stored uncompressed holds 4096 bytes and is copied as is; a shorter one is decoded as compressed (10.4.0)
    TEST_METHOD(UncompressedChunkOf4096BytesIsCopied)
    {
        {
            std::vector<uint8_t> unit;
            AppendHeader(unit, false, 4096);
            for (size_t i = 0; i < 4096; ++i)
            {
                unit.push_back(static_cast<uint8_t>(i));
            }

            std::vector<uint8_t> output(16 * 4096, 0xCC);
            size_t decoded = 0;
            Assert::IsTrue(SUCCEEDED(Decompress(unit, output, decoded)));
            Assert::IsTrue(decoded == 4096);
            Assert::IsTrue(output[4095] == 0xFF);
        }

        {
            // Bytes that would decode if read as compressed: a tag then 8 symbols, 11 times, then a last tag
            std::vector<uint8_t> unit;
            AppendHeader(unit, false, 100);
            for (size_t group = 0; group < 11; ++group)
            {
                unit.push_back(0x00);
                unit.insert(unit.end(), {'0', '1', '2', '3', '4', '5', '6', '7'});
            }
            unit.push_back(0x00);

            std::vector<uint8_t> output(16 * 4096, 0xCC);
            size_t decoded = 0;
            Assert::IsTrue(SUCCEEDED(Decompress(unit, output, decoded)));
            Assert::IsTrue(decoded == 11 * 8);
            Assert::IsTrue(std::string(output.cbegin(), output.cbegin() + 8) == "01234567");
        }
    }

    // #150: a unit whose clusters 3..6 read as zeros from a snapshot. Chunk 0 compressed, chunks 1 and 2 stored, then
    // a header 0x00FF (not flagged compressed, 256 bytes) followed by zeros: the leading chunks are kept.
    TEST_METHOD(ZeroedTailAfterChunksKeepsThem)
    {
        std::vector<uint8_t> unit;
        AppendSymbolChunk(unit, "ABCDEFGH");
        for (size_t chunk = 1; chunk < 3; ++chunk)
        {
            AppendHeader(unit, false, 4096);
            for (size_t i = 0; i < 4096; ++i)
            {
                unit.push_back(static_cast<uint8_t>(chunk));
            }
        }
        unit.push_back(0xFF);
        unit.push_back(0x00);
        unit.resize(16 * 4096, 0x00);

        std::vector<uint8_t> output(16 * 4096, 0xCC);
        size_t decoded = 0;
        Assert::IsTrue(SUCCEEDED(Decompress(unit, output, decoded)));
        Assert::IsTrue(std::string(output.cbegin(), output.cbegin() + 8) == "ABCDEFGH");
        Assert::IsTrue(std::all_of(output.cbegin() + 8, output.cbegin() + 4096, [](uint8_t b) { return b == 0; }));
        Assert::IsTrue(
            std::all_of(output.cbegin() + 4096, output.cbegin() + 2 * 4096, [](uint8_t b) { return b == 1; }));
        Assert::IsTrue(
            std::all_of(output.cbegin() + 2 * 4096, output.cbegin() + 3 * 4096, [](uint8_t b) { return b == 2; }));
        Assert::IsTrue(decoded > 3 * 4096 && decoded <= 4 * 4096);
        Assert::IsTrue(
            std::all_of(output.cbegin() + 3 * 4096, output.cbegin() + decoded, [](uint8_t b) { return b == 0; }));
    }
};
}  // namespace Orc::Test
