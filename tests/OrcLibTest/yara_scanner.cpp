//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//

#include "stdafx.h"

#include "YaraScanner.h"
#include "MemoryStream.h"

#include <algorithm>
#include <cstring>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

using namespace std::string_literals;

namespace {

// Each read stops after 'maxRead' bytes, like a read stopping at the end of an NTFS run, and the stream declares
// 'missing' more bytes than it holds, like a stream with a corrupt or forged size
class ShortReadStream : public MemoryStream
{
public:
    ShortReadStream(size_t maxRead, uint64_t missing)
        : m_maxRead(maxRead)
        , m_missing(missing)
    {
    }

    STDMETHOD(Read_)
    (__out_bcount_part(cbBytes, *pcbBytesRead) PVOID pReadBuffer,
     __in ULONGLONG cbBytes,
     __out_opt PULONGLONG pcbBytesRead) override
    {
        return MemoryStream::Read_(pReadBuffer, std::min<ULONGLONG>(cbBytes, m_maxRead), pcbBytesRead);
    }

    STDMETHOD_(ULONG64, GetSize)() override { return MemoryStream::GetSize() + m_missing; }

    // Like NTFSStream past its runs: the position stops at the end of the data (MemoryStream would grow)
    STDMETHOD(SetFilePointer)
    (__in LONGLONG DistanceToMove, __in DWORD dwMoveMethod, __out_opt PULONG64 pCurrPointer) override
    {
        if (dwMoveMethod == FILE_BEGIN)
        {
            const LONGLONG dataSize = static_cast<LONGLONG>(MemoryStream::GetSize());
            return MemoryStream::SetFilePointer(std::min(DistanceToMove, dataSize), FILE_BEGIN, pCurrPointer);
        }

        return MemoryStream::SetFilePointer(DistanceToMove, dwMoveMethod, pCurrPointer);
    }

private:
    size_t m_maxRead;
    uint64_t m_missing;
};

std::shared_ptr<ShortReadStream> MakeShortReadStream(const std::vector<uint8_t>& data, size_t maxRead, uint64_t missing)
{
    auto stream = std::make_shared<ShortReadStream>(maxRead, missing);
    ULONGLONG written = 0;
    Assert::IsTrue(SUCCEEDED(stream->OpenForReadWrite()));
    Assert::IsTrue(SUCCEEDED(stream->Write(const_cast<uint8_t*>(data.data()), data.size(), &written)));
    Assert::IsTrue(SUCCEEDED(stream->SetFilePointer(0, FILE_BEGIN, nullptr)));
    return stream;
}

void AddRules(YaraScanner& scanner, const std::string& rules)
{
    CBinaryBuffer buffer;
    buffer.SetData((LPBYTE)rules.c_str(), rules.size());
    Assert::IsTrue(SUCCEEDED(scanner.AddRules(buffer)));
}

bool HasMatched(const MatchingRuleCollection& matchingRules, const std::string& rule)
{
    return std::find(std::begin(matchingRules), std::end(matchingRules), rule) != std::end(matchingRules);
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(YaraScannerTest)
{
private:
    UnitTestHelper helper;

public:
    TEST_METHOD_INITIALIZE(Initialize) {}

    TEST_METHOD_CLEANUP(Finalize) {}

    TEST_METHOD(SimpleScan)
    {
        YaraScanner scanner;

        Assert::IsTrue(SUCCEEDED(scanner.Initialize()));

        auto yaraConfig = std::make_unique<YaraConfig>();
        Assert::IsTrue(SUCCEEDED(scanner.Configure(yaraConfig)));

        auto rules = R"(
				import "pe"
				import "hash"
				/*
				This is a simple string lookup rule ...
				*/
				rule simple_string{
					strings:
						$text_string = "HelloWorld"
					condition :
						$text_string
				}
				rule single_section
				{
				condition:
					pe.number_of_sections == 1
				}

				rule control_panel_applet
				{
				condition:
					pe.exports("CPlApplet")
				}

				rule is_dll
				{
				condition:
					pe.characteristics & pe.DLL
				}
			)"s;

        {
            CBinaryBuffer buffer;
            buffer.SetData((LPBYTE)rules.c_str(), rules.size());
            Assert::IsTrue(SUCCEEDED(scanner.AddRules(buffer)));
        }

        {
            auto strText = "This is a text with HelloWorld inside it"s;
            CBinaryBuffer buffer;
            buffer.SetData((LPBYTE)strText.c_str(), strText.size());

            {
                MatchingRuleCollection matchingRules;
                Assert::IsTrue(SUCCEEDED(scanner.Scan(buffer, matchingRules)));
                Assert::AreEqual(matchingRules.size(), static_cast<size_t>(1), L"we expect exactly one rule to match");
            }

            {
                scanner.DisableRule("simple_string");
                MatchingRuleCollection matchingRules;
                Assert::IsTrue(SUCCEEDED(scanner.Scan(buffer, matchingRules)));
                Assert::AreEqual(matchingRules.size(), static_cast<size_t>(0), L"we expect exactly no rule to match");
            }

            {
                scanner.EnableRule("simple_string");
                MatchingRuleCollection matchingRules;
                Assert::IsTrue(SUCCEEDED(scanner.Scan(buffer, matchingRules)));
                Assert::AreEqual(matchingRules.size(), static_cast<size_t>(1), L"we expect exactly no rule to match");
            }
        }
    }

    // A read stopping at the end of a run (NTFSStream) must not shorten the block: YARA checks the offset of
    // uint32() against the block size before it fetches the block, and read what the buffer held before
    TEST_METHOD(ScanBlocksWithShortReads)
    {
        YaraScanner scanner;
        Assert::IsTrue(SUCCEEDED(scanner.Initialize()));
        auto yaraConfig = std::make_unique<YaraConfig>();
        Assert::IsTrue(SUCCEEDED(scanner.Configure(yaraConfig)));
        AddRules(scanner, R"(
            rule marker_string { strings: $a = "ORCMARKER" condition: $a at 100000 }
            rule marker_uint { condition: uint32be(100000) == 0x4F52434D }
        )"s);

        std::vector<uint8_t> data(3 * 65536, 0x55);
        std::memcpy(data.data() + 100000, "ORCMARKER", 9);
        auto stream = MakeShortReadStream(data, 4096, 0);

        MatchingRuleCollection matchingRules;
        Assert::IsTrue(SUCCEEDED(scanner.ScanBlocks(stream, matchingRules)));
        Assert::IsTrue(HasMatched(matchingRules, "marker_string"), L"String not found");
        Assert::IsTrue(HasMatched(matchingRules, "marker_uint"), L"uint32() did not read the stream");
    }

    // A stream holding less than its size is scanned to the end of its data, zeroes after it
    TEST_METHOD(ScanBlocksEndingBeforeItsSize)
    {
        YaraScanner scanner;
        Assert::IsTrue(SUCCEEDED(scanner.Initialize()));
        auto yaraConfig = std::make_unique<YaraConfig>();
        Assert::IsTrue(SUCCEEDED(scanner.Configure(yaraConfig)));
        AddRules(scanner, R"(
            rule tail_string { strings: $a = "ORCTAIL" condition: $a at 9993 }
            rule zero_past_the_data { condition: uint32(10000) == 0 }
        )"s);

        std::vector<uint8_t> data(10000, 0x55);
        std::memcpy(data.data() + 9993, "ORCTAIL", 7);
        auto stream = MakeShortReadStream(data, 4096, 65536);

        MatchingRuleCollection matchingRules;
        Assert::IsTrue(SUCCEEDED(scanner.ScanBlocks(stream, matchingRules)));
        Assert::IsTrue(HasMatched(matchingRules, "tail_string"), L"End of the data not scanned");
        Assert::IsTrue(HasMatched(matchingRules, "zero_past_the_data"), L"Not zeroes past the end of the data");
    }
};
}  // namespace Orc::Test
