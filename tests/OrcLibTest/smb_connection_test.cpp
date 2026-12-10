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

    // Issue 159: try -> 1219 -> borrow. The add succeeding on a fresh remote is owned, on top of an existing
    // connection it is shared; 1219 borrows, credentials configured or not (the decision takes none)
    TEST_METHOD(DecideSmbConnectionState)
    {
        constexpr DWORD kNtlmBlocked = 1937;  // ERROR_NTLM_BLOCKED, absent from the XP SDK

        Assert::IsTrue(Orc::DecideSmbConnectionState(NO_ERROR, false) == SmbConnectionState::Owned);
        Assert::IsTrue(Orc::DecideSmbConnectionState(NO_ERROR, true) == SmbConnectionState::Shared);
        Assert::IsTrue(
            Orc::DecideSmbConnectionState(ERROR_SESSION_CREDENTIAL_CONFLICT, false) == SmbConnectionState::Borrowed);
        Assert::IsTrue(
            Orc::DecideSmbConnectionState(ERROR_SESSION_CREDENTIAL_CONFLICT, true) == SmbConnectionState::Borrowed);

        // Refused as before
        Assert::IsTrue(Orc::DecideSmbConnectionState(ERROR_ACCESS_DENIED, false) == SmbConnectionState::None);
        Assert::IsTrue(Orc::DecideSmbConnectionState(ERROR_INVALID_PASSWORD, true) == SmbConnectionState::None);
        Assert::IsTrue(Orc::DecideSmbConnectionState(ERROR_LOGON_FAILURE, false) == SmbConnectionState::None);
        Assert::IsTrue(Orc::DecideSmbConnectionState(ERROR_BAD_NETPATH, false) == SmbConnectionState::None);
        Assert::IsTrue(Orc::DecideSmbConnectionState(kNtlmBlocked, false) == SmbConnectionState::None);
    }

    // Only what Open created is deleted: never a connection that existed before, never a borrowed one
    TEST_METHOD(ShouldDeleteSmbConnectionOnClose)
    {
        Assert::IsTrue(Orc::ShouldDeleteSmbConnectionOnClose(SmbConnectionState::Owned));

        Assert::IsFalse(Orc::ShouldDeleteSmbConnectionOnClose(SmbConnectionState::Shared));
        Assert::IsFalse(Orc::ShouldDeleteSmbConnectionOnClose(SmbConnectionState::Borrowed));
        Assert::IsFalse(Orc::ShouldDeleteSmbConnectionOnClose(SmbConnectionState::Conflict));
        Assert::IsFalse(Orc::ShouldDeleteSmbConnectionOnClose(SmbConnectionState::None));
    }

    // The FileCopy errors that open the connection again before one more try
    TEST_METHOD(IsSmbConnectionLostError)
    {
        for (DWORD error : {ERROR_BAD_NETPATH,
                            ERROR_DEV_NOT_EXIST,
                            ERROR_UNEXP_NET_ERR,
                            ERROR_NETNAME_DELETED,
                            ERROR_BAD_NET_NAME,
                            ERROR_SEM_TIMEOUT,
                            ERROR_VC_DISCONNECTED,
                            ERROR_NETWORK_UNREACHABLE,
                            ERROR_CONNECTION_ABORTED})
        {
            Assert::IsTrue(Orc::IsSmbConnectionLostError(error));
        }

        // The share refusing the account, a full disk or a bad file name are not a lost connection
        for (DWORD error : {NO_ERROR,
                            ERROR_ACCESS_DENIED,
                            ERROR_NETWORK_ACCESS_DENIED,
                            ERROR_DISK_FULL,
                            ERROR_HANDLE_DISK_FULL,
                            ERROR_FILE_NOT_FOUND,
                            ERROR_PATH_NOT_FOUND,
                            ERROR_SHARING_VIOLATION,
                            ERROR_SESSION_CREDENTIAL_CONFLICT})
        {
            Assert::IsFalse(Orc::IsSmbConnectionLostError(error));
        }
    }

    // After a borrow, the share refusing the account of the connection gets the explanatory error
    TEST_METHOD(IsSmbAccessDeniedError)
    {
        Assert::IsTrue(Orc::IsSmbAccessDeniedError(ERROR_ACCESS_DENIED));
        Assert::IsTrue(Orc::IsSmbAccessDeniedError(ERROR_NETWORK_ACCESS_DENIED));

        Assert::IsFalse(Orc::IsSmbAccessDeniedError(NO_ERROR));
        Assert::IsFalse(Orc::IsSmbAccessDeniedError(ERROR_NETNAME_DELETED));
        Assert::IsFalse(Orc::IsSmbAccessDeniedError(ERROR_LOGON_FAILURE));
    }

    // An empty user is an unknown account, never guessed
    TEST_METHOD(FormatSmbAccount)
    {
        Assert::AreEqual(std::wstring(L"ORCTEST\\orcupload"), Orc::FormatSmbAccount(L"ORCTEST", L"orcupload"));
        Assert::AreEqual(std::wstring(L"orcupload"), Orc::FormatSmbAccount(L"", L"orcupload"));
        Assert::AreEqual(std::wstring(), Orc::FormatSmbAccount(L"ORCTEST", L""));
        Assert::AreEqual(std::wstring(), Orc::FormatSmbAccount(L"", L""));
    }

    TEST_METHOD(GetSmbServerName)
    {
        Assert::AreEqual(std::wstring(L"192.168.100.109"), Orc::GetSmbServerName(L"\\\\192.168.100.109\\orcauth"));
        Assert::AreEqual(std::wstring(L"server"), Orc::GetSmbServerName(L"\\\\server\\share\\sub\\dir"));
        Assert::AreEqual(std::wstring(L"server"), Orc::GetSmbServerName(L"\\\\server"));
        Assert::AreEqual(std::wstring(), Orc::GetSmbServerName(L"\\server\\share"));
        Assert::AreEqual(std::wstring(), Orc::GetSmbServerName(L"C:\\share"));
        Assert::AreEqual(std::wstring(), Orc::GetSmbServerName(L"\\\\"));
        Assert::AreEqual(std::wstring(), Orc::GetSmbServerName(L""));
    }
};
}  // namespace Orc::Test
