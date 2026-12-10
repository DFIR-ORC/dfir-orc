//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include <array>

#include "Utils/BigEndian.h"
#include "BinaryBuffer.h"
#include "WideAnsi.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace Orc::Test {
TEST_CLASS(BigEndianTest)
{
public:
    // The RegFind 'data_hex' search of a DWORD: the bytes as written, most significant first
    TEST_METHOD(FullDword)
    {
        const std::array<uint8_t, 4> bytes = {0x12, 0x34, 0x56, 0x78};
        Assert::IsTrue(BigEndianValue<DWORD>(bytes) == 0x12345678);
    }

    TEST_METHOD(FullQword)
    {
        const std::array<uint8_t, 8> bytes = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
        Assert::IsTrue(BigEndianValue<DWORDLONG>(bytes) == 0x0123456789ABCDEFull);
    }

    // A value shorter than the type is its low bytes, and nothing is read past it
    TEST_METHOD(ShortValueIsTheLowBytes)
    {
        const std::array<uint8_t, 2> bytes = {0x12, 0x34};
        Assert::IsTrue(BigEndianValue<DWORD>(bytes) == 0x1234);

        const std::array<uint8_t, 1> byte = {0xAB};
        Assert::IsTrue(BigEndianValue<DWORDLONG>(byte) == 0xAB);
    }

    TEST_METHOD(EmptyValueIsZero)
    {
        Assert::IsTrue(BigEndianValue<DWORD>(BufferView()) == 0);
    }

    // The RegFind 'data' text: the whole UTF-8 conversion, without a NUL, when the length is explicit
    TEST_METHOD(NonAsciiTextKeepsAllItsUtf8Bytes)
    {
        const std::wstring text = L"caf\x00e9";

        CBinaryBuffer utf8;
        Assert::IsTrue(SUCCEEDED(WideToAnsi(text.c_str(), static_cast<DWORD>(text.size()), utf8)));

        const std::array<uint8_t, 5> expected = {'c', 'a', 'f', 0xC3, 0xA9};
        Assert::AreEqual(expected.size(), utf8.GetCount());
        Assert::IsTrue(memcmp(utf8.GetData(), expected.data(), expected.size()) == 0);
    }
};
}  // namespace Orc::Test
