//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Text/Hex.h"

#include <cstdint>
#include <string_view>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace {

template <typename T>
bool ParsesTo(std::wstring_view text, T expected)
{
    const Result<T> value = Text::FromHexToLittleEndian<T>(text);
    return value.has_value() && *value == expected;
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(HexTest)
{
public:
    TEST_METHOD(FromHexToLittleEndianParsesHexDigits)
    {
        Assert::IsTrue(ParsesTo<uint64_t>(L"0x10000", 0x10000u));
        Assert::IsTrue(ParsesTo<uint32_t>(L"040904B0", 0x040904B0u));
        Assert::IsTrue(ParsesTo<uint32_t>(L"0xabcDEF", 0xABCDEFu));
        Assert::IsTrue(ParsesTo<uint16_t>(L"0x000", 0u));
    }

    TEST_METHOD(FromHexToLittleEndianRejectsInvalidDigits)
    {
        Assert::IsTrue(!Text::FromHexToLittleEndian<uint64_t>(std::wstring_view(L"0xZZ")).has_value());
        Assert::IsTrue(!Text::FromHexToLittleEndian<uint64_t>(std::wstring_view(L"12g4")).has_value());
        Assert::IsTrue(!Text::FromHexToLittleEndian<uint64_t>(std::wstring_view(L"0x")).has_value());

        // Its low byte is 'A': it must not be read as 0xA
        Assert::IsTrue(!Text::FromHexToLittleEndian<uint64_t>(std::wstring_view(L"Ł")).has_value());
    }

    TEST_METHOD(FromHexToLittleEndianRejectsTooLongValues)
    {
        Assert::IsTrue(!Text::FromHexToLittleEndian<uint16_t>(std::wstring_view(L"0x10000")).has_value());
    }
};
}  // namespace Orc::Test
