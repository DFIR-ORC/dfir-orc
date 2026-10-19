//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Stream/PageFaultMapping.h"
#include "MemoryStream.h"

#include "BinaryBuffer.h"
#include "YaraScanner.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace {

size_t GetAllocationGranularity()
{
    SYSTEM_INFO info = {};
    GetSystemInfo(&info);
    return info.dwAllocationGranularity;
}

std::vector<uint8_t> ReadSystemFile(const std::wstring& name)
{
    wchar_t directory[MAX_PATH] = {};
    Assert::IsTrue(GetSystemDirectoryW(directory, MAX_PATH) != 0);

    std::ifstream file(std::wstring(directory) + L"\\" + name, std::ios::binary);
    Assert::IsTrue(file.is_open(), L"Failed to open the system file");
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

MatchingRuleCollection ScanMemory(YaraScanner& scanner, const uint8_t* data, size_t size)
{
    CBinaryBuffer view(const_cast<uint8_t*>(data), size);  // does not own nor copy the memory
    MatchingRuleCollection matchingRules;
    Assert::IsTrue(SUCCEEDED(scanner.Scan(view, matchingRules)));
    std::sort(std::begin(matchingRules), std::end(matchingRules));
    return matchingRules;
}

std::vector<uint8_t> MakePattern(size_t size)
{
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<uint8_t>(i * 7 + i / 251);
    }

    return data;
}

void OpenWith(MemoryStream& stream, const std::vector<uint8_t>& data)
{
    ULONGLONG written = 0;
    Assert::IsTrue(SUCCEEDED(stream.OpenForReadWrite()));
    Assert::IsTrue(SUCCEEDED(stream.Write(const_cast<uint8_t*>(data.data()), data.size(), &written)));
    Assert::IsTrue(SUCCEEDED(stream.SetFilePointer(0, FILE_BEGIN, nullptr)));
}

std::shared_ptr<MemoryStream> MakeStream(const std::vector<uint8_t>& data)
{
    auto stream = std::make_shared<MemoryStream>();
    OpenWith(*stream, data);
    return stream;
}

// Counts its reads
class CountingStream : public MemoryStream
{
public:
    STDMETHOD(Read_)
    (__out_bcount_part(cbBytes, *pcbBytesRead) PVOID pReadBuffer,
     __in ULONGLONG cbBytes,
     __out_opt PULONGLONG pcbBytesRead) override
    {
        ++m_reads;
        return MemoryStream::Read_(pReadBuffer, cbBytes, pcbBytesRead);
    }

    size_t Reads() const { return m_reads; }

private:
    size_t m_reads = 0;
};

// Declares more bytes than it holds, as a stream with a corrupt or forged size
class LongerSizeStream : public MemoryStream
{
public:
    explicit LongerSizeStream(uint64_t missing)
        : m_missing(missing)
    {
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

    STDMETHOD(Read_)
    (__out_bcount_part(cbBytes, *pcbBytesRead) PVOID pReadBuffer,
     __in ULONGLONG cbBytes,
     __out_opt PULONGLONG pcbBytesRead) override
    {
        ULONGLONG bytesRead = 0;
        const HRESULT hr = MemoryStream::Read_(pReadBuffer, cbBytes, &bytesRead);
        if (SUCCEEDED(hr) && bytesRead == 0)
        {
            ++m_endReads;
        }

        if (pcbBytesRead != nullptr)
        {
            *pcbBytesRead = bytesRead;
        }

        return hr;
    }

    size_t EndReads() const { return m_endReads; }

private:
    uint64_t m_missing;
    size_t m_endReads = 0;
};

// Fails every read starting in [failedBegin, failedEnd), as a stream over bad sectors
class FailingRangeStream : public MemoryStream
{
public:
    FailingRangeStream(uint64_t failedBegin, uint64_t failedEnd)
        : m_failedBegin(failedBegin)
        , m_failedEnd(failedEnd)
    {
    }

    STDMETHOD(Read_)
    (__out_bcount_part(cbBytes, *pcbBytesRead) PVOID pReadBuffer,
     __in ULONGLONG cbBytes,
     __out_opt PULONGLONG pcbBytesRead) override
    {
        ULONG64 position = 0;
        if (SUCCEEDED(SetFilePointer(0, FILE_CURRENT, &position)) && position >= m_failedBegin
            && position < m_failedEnd)
        {
            if (pcbBytesRead != nullptr)
            {
                *pcbBytesRead = 0;
            }

            return HRESULT_FROM_WIN32(ERROR_CRC);
        }

        return MemoryStream::Read_(pReadBuffer, cbBytes, pcbBytesRead);
    }

private:
    uint64_t m_failedBegin;
    uint64_t m_failedEnd;
};

}  // namespace

namespace Orc::Test {
TEST_CLASS(PageFaultMappingTest)
{
public:
    // An unaligned access from a window already read into one not read yet: the fault must be reported in the unread
    // window, or the handler would retry the access without reading anything
    TEST_METHOD(ReadAcrossWindows)
    {
        const size_t granularity = GetAllocationGranularity();
        const auto data = MakePattern(3 * granularity + 100);

        auto mapping = PageFaultMapping::Create(MakeStream(data), granularity, 2 * granularity);
        Assert::IsTrue(mapping.has_value(), L"Failed to map the stream");
        const uint8_t* base = (*mapping)->Data().data();

        Assert::AreEqual(data[0], base[0]);

        const size_t offset = granularity - 3;
        const uint64_t actual = *reinterpret_cast<const uint64_t UNALIGNED*>(base + offset);
        uint64_t expected = 0;
        std::memcpy(&expected, data.data() + offset, sizeof(expected));
        Assert::IsTrue(expected == actual, L"Unaligned read across two windows");
        Assert::IsTrue((*mapping)->UnreadableBytes() == 0);
    }

    // With a budget of two windows, reading the whole mapping releases windows: one read again is still its content
    TEST_METHOD(ReadAgainAfterRelease)
    {
        const size_t granularity = GetAllocationGranularity();
        const auto data = MakePattern(4 * granularity + 100);

        auto mapping = PageFaultMapping::Create(MakeStream(data), granularity, 2 * granularity);
        Assert::IsTrue(mapping.has_value(), L"Failed to map the stream");
        const BufferView view = (*mapping)->Data();

        Assert::IsTrue(view.size() == data.size());
        Assert::IsTrue(std::memcmp(view.data(), data.data(), data.size()) == 0, L"Mapping differs from the stream");
        Assert::AreEqual(data[1], view.data()[1], L"First window read again after its release");
        Assert::IsTrue((*mapping)->UnreadableBytes() == 0);
    }

    // A stream holding less than its size (a corrupt or forged size, a truncated image) is zeroes past its data, up to
    // its size: the end is read once, the windows past it are not read
    TEST_METHOD(ZeroesPastTheEndOfTheData)
    {
        const size_t granularity = GetAllocationGranularity();
        const auto data = MakePattern(granularity + 100);
        const uint64_t missing = 3 * granularity;

        auto stream = std::make_shared<LongerSizeStream>(missing);
        OpenWith(*stream, data);

        auto mapping = PageFaultMapping::Create(stream, granularity, 2 * granularity);
        Assert::IsTrue(mapping.has_value(), L"Failed to map a stream holding less than its size");
        const BufferView view = (*mapping)->Data();
        Assert::IsTrue(view.size() == data.size() + missing);

        Assert::IsTrue(std::memcmp(view.data(), data.data(), data.size()) == 0, L"Mapping differs from the data");
        for (size_t i = data.size(); i < view.size(); ++i)
        {
            if (view.data()[i] != 0)
            {
                Assert::Fail(L"Not zeroes past the end of the data");
            }
        }

        Assert::IsTrue((*mapping)->DataEnd() == data.size());
        Assert::IsTrue(stream->EndReads() == 1, L"Windows past the end of the data were read");
        Assert::IsTrue((*mapping)->UnreadableBytes() == 0, L"The end of the data counted as unreadable");
    }

    // The pe module reads the headers, sections, imports and exports here and there: with the smallest windows and a
    // budget of two, it reads them through page faults and windows released and read again, as a large PE is scanned
    TEST_METHOD(PeModuleOverSmallWindows)
    {
        YaraScanner scanner;
        Assert::IsTrue(SUCCEEDED(scanner.Initialize()));
        auto yaraConfig = std::make_unique<YaraConfig>();
        Assert::IsTrue(SUCCEEDED(scanner.Configure(yaraConfig)));

        const std::string rules = R"(
            import "pe"
            rule pe_dll { condition: pe.is_pe and pe.is_dll() }
            rule pe_sections { condition: pe.number_of_sections > 3 }
            rule pe_export { condition: pe.exports("CreateFileW") }
            rule pe_dos_stub { strings: $a = "This program cannot be run in DOS mode" condition: $a }
            rule pe_none { condition: pe.exports("OrcNoSuchExport") }
        )";
        CBinaryBuffer rulesBuffer;
        rulesBuffer.SetData((LPBYTE)rules.c_str(), rules.size());
        Assert::IsTrue(SUCCEEDED(scanner.AddRules(rulesBuffer)));

        const size_t granularity = GetAllocationGranularity();
        const auto data = ReadSystemFile(L"kernel32.dll");
        Assert::IsTrue(data.size() > 4 * granularity, L"The PE spans too few windows");

        auto stream = std::make_shared<CountingStream>();
        OpenWith(*stream, data);
        auto mapping = PageFaultMapping::Create(stream, granularity, 2 * granularity);
        Assert::IsTrue(mapping.has_value(), L"Failed to map the PE");
        const BufferView view = (*mapping)->Data();

        const auto expected = ScanMemory(scanner, data.data(), data.size());
        const auto actual = ScanMemory(scanner, view.data(), view.size());

        const std::vector<std::string> pe = {"pe_dll", "pe_dos_stub", "pe_export", "pe_sections"};
        Assert::IsTrue(expected == pe, L"Unexpected rules on the PE loaded whole");
        Assert::IsTrue(actual == expected, L"The mapping does not match the rules of the PE loaded whole");
        Assert::IsTrue((*mapping)->UnreadableBytes() == 0);

        // More window reads than windows: released windows were read again
        const size_t windows = (data.size() + granularity - 1) / granularity;
        Assert::IsTrue(stream->Reads() > windows, L"No window released and read again");
    }

    // A window which fails to read is zeroes, and its bytes are counted once even when it is released and read again
    TEST_METHOD(UnreadableWindowCountedOnce)
    {
        const size_t granularity = GetAllocationGranularity();
        const auto data = MakePattern(4 * granularity);

        auto stream = std::make_shared<FailingRangeStream>(granularity, 2 * granularity);
        OpenWith(*stream, data);

        auto mapping = PageFaultMapping::Create(stream, granularity, 2 * granularity);
        Assert::IsTrue(mapping.has_value(), L"Failed to map the stream");
        const uint8_t* base = (*mapping)->Data().data();

        Assert::AreEqual(uint8_t(0), base[granularity], L"Unreadable window not zeroes");
        Assert::AreEqual(data[0], base[0]);
        Assert::AreEqual(data[2 * granularity], base[2 * granularity]);  // releases the unreadable window
        Assert::AreEqual(uint8_t(0), base[granularity + 1], L"Unreadable window read again not zeroes");

        Assert::IsTrue((*mapping)->UnreadableBytes() == granularity, L"Unreadable bytes counted again");
        Assert::IsTrue(static_cast<bool>((*mapping)->FirstReadError()));
    }
};
}  // namespace Orc::Test
