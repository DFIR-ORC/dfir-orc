//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Network/Smb/SmbConnection.h"

#include <lm.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace {

constexpr DWORD kWindows10Major = 10;
constexpr DWORD kWindows81Major = 6;
constexpr DWORD kWindows11_23H2Build = 22631;
constexpr DWORD kWindows11InsiderBuild = 26300;

// The option as NetUseAdd reads it: 'NolB' tag (little endian), length of header and payload, BlockNTLM set
constexpr size_t kOptionHeaderSize = 8;
constexpr size_t kBlockNtlmInfoSize = 8;
constexpr size_t kTagOffset = 0;
constexpr size_t kLengthOffset = 4;
constexpr size_t kReservedOffset = 6;
constexpr size_t kBlockNtlmOffset = kOptionHeaderSize;

bool IsRangeValid(size_t bufferSize, size_t offset, size_t size)
{
    return offset <= bufferSize && size <= bufferSize - offset;
}

// The trivially copyable value stored at 'offset' of 'source': the whole value must fit
template <typename T>
T GetValue(const std::vector<uint8_t>& source, size_t offset)
{
    Assert::IsTrue(IsRangeValid(source.size(), offset, sizeof(T)));

    T value;
    std::memcpy(&value, source.data() + offset, sizeof(T));
    return value;
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(SmbConnectionTest)
{
public:
    // Windows 11 24H2 and Windows Server 2025 share build 26100, the first to block NTLM per SMB connection
    TEST_METHOD(IsSmbNtlmBlockSupported)
    {
        Assert::IsTrue(Orc::IsSmbNtlmBlockSupported(kWindows10Major, kSmbBlockNtlmMinimumBuild));
        Assert::IsTrue(Orc::IsSmbNtlmBlockSupported(kWindows10Major, kWindows11InsiderBuild));
        Assert::IsFalse(Orc::IsSmbNtlmBlockSupported(kWindows10Major, kSmbBlockNtlmMinimumBuild - 1));
        Assert::IsFalse(Orc::IsSmbNtlmBlockSupported(kWindows10Major, kWindows11_23H2Build));
        Assert::IsFalse(Orc::IsSmbNtlmBlockSupported(kWindows81Major, kWindows11InsiderBuild));
    }

    // Only an unknown level or option falls back to WNetAddConnection2: a refused connection never does
    TEST_METHOD(IsNetUseOptionUnsupported)
    {
        constexpr DWORD kUseOptionsParmNum = 10;
        constexpr DWORD kUseUserNameParmNum = 5;
        constexpr DWORD kNtlmBlocked = 1937;  // ERROR_NTLM_BLOCKED, absent from the XP SDK

        Assert::IsTrue(Orc::IsNetUseOptionUnsupported(ERROR_INVALID_LEVEL, 0));
        Assert::IsTrue(Orc::IsNetUseOptionUnsupported(ERROR_NOT_SUPPORTED, 0));
        Assert::IsTrue(Orc::IsNetUseOptionUnsupported(ERROR_INVALID_PARAMETER, kUseOptionsParmNum));

        Assert::IsFalse(Orc::IsNetUseOptionUnsupported(ERROR_INVALID_PARAMETER, kUseUserNameParmNum));
        Assert::IsFalse(Orc::IsNetUseOptionUnsupported(kNtlmBlocked, 0));
        Assert::IsFalse(Orc::IsNetUseOptionUnsupported(ERROR_LOGON_FAILURE, 0));
        Assert::IsFalse(Orc::IsNetUseOptionUnsupported(ERROR_BAD_NETPATH, 0));
    }

    TEST_METHOD(SplitSmbUserName)
    {
        using Split = std::pair<std::wstring, std::wstring>;

        Assert::IsTrue(Orc::SplitSmbUserName(L"ORCTEST\\orcupload") == Split(L"ORCTEST", L"orcupload"));
        Assert::IsTrue(Orc::SplitSmbUserName(L"orcupload@ORCTEST.LOCAL") == Split(L"", L"orcupload@ORCTEST.LOCAL"));
        Assert::IsTrue(Orc::SplitSmbUserName(L"orcupload") == Split(L"", L"orcupload"));
        Assert::IsTrue(Orc::SplitSmbUserName(L"\\orcupload") == Split(L"", L"orcupload"));
    }

    // No credentials at all is a null session; half of them is refused, never completed by the logon session's
    TEST_METHOD(AreSmbCredentialsValid)
    {
        Assert::IsTrue(Orc::AreSmbCredentialsValid(L"", L""));
        Assert::IsTrue(Orc::AreSmbCredentialsValid(L"ORCTEST\\orcupload", L"secret"));
        Assert::IsTrue(Orc::AreSmbCredentialsValid(L"orcupload@ORCTEST.LOCAL", L"secret"));

        Assert::IsFalse(Orc::AreSmbCredentialsValid(L"ORCTEST\\orcupload", L""));
        Assert::IsFalse(Orc::AreSmbCredentialsValid(L"", L"secret"));
        Assert::IsFalse(Orc::AreSmbCredentialsValid(L"ORCTEST\\", L"secret"));
        Assert::IsFalse(Orc::AreSmbCredentialsValid(L"ORCTEST\\", L""));
    }

    TEST_METHOD(MakeSmbBlockNtlmOption)
    {
        const std::vector<uint8_t> option = Orc::MakeSmbBlockNtlmOption();
        Assert::AreEqual(kOptionHeaderSize + kBlockNtlmInfoSize, option.size());

        Assert::IsTrue(GetValue<uint32_t>(option, kTagOffset) == 0x4E6F6C42);  // 'N' 'o' 'l' 'B'
        Assert::IsTrue(GetValue<uint16_t>(option, kLengthOffset) == kOptionHeaderSize + kBlockNtlmInfoSize);
        Assert::IsTrue(GetValue<uint16_t>(option, kReservedOffset) == 0);
        Assert::IsTrue(option[kBlockNtlmOffset] == 1);

        // The reserved fields of the payload stay zero
        for (size_t i = kBlockNtlmOffset + 1; i < option.size(); ++i)
        {
            Assert::IsTrue(option[i] == 0);
        }
    }
};
}  // namespace Orc::Test
