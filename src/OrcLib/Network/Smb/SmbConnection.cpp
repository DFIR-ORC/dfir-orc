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
#include <winnetwk.h>

#include "Log/Log.h"
#include "SystemDetails.h"
#include "Text/Fmt/std_error_code.h"

// NetUseAdd and NetUseDel come from netapi32.dll, which exports both since Windows 2000: the import table keeps
// running on XP. Level 5 and its options are only a request structure, sent where Windows supports them.
#pragma comment(lib, "netapi32.lib")
#pragma comment(lib, "mpr.lib")

using namespace Orc;

namespace {

// The SDK of the XP toolset (7.1A) has neither USE_INFO_5 nor the use options: same layouts, declared here
struct UseInfo5
{
    USE_INFO_4 ui4;
    DWORD securityDescriptorLength;
    PBYTE securityDescriptor;
    DWORD useOptionsLength;
    PBYTE useOptions;
};

struct UseOptionHeader
{
    ULONG tag;
    USHORT length;
    USHORT reserved;
};

struct BlockNtlmInfo
{
    BOOLEAN blockNtlm;
    BYTE reserved1;
    USHORT reserved2;
    ULONG reserved3;
};

// USE_OPTION_BLOCK_NTLM_PARAMS is the multi-character constant 'NolB', which MSVC encodes first character high
constexpr ULONG kUseOptionBlockNtlmTag =
    (static_cast<ULONG>('N') << 24) | (static_cast<ULONG>('o') << 16) | (static_cast<ULONG>('l') << 8) | 'B';

constexpr DWORD kNetUseLevel5 = 5;
constexpr DWORD kUseOptionsParmNum = 10;  // USE_OPTIONS_PARMNUM
constexpr DWORD kWindows10MajorVersion = 10;

#ifdef USE_OPTION_BLOCK_NTLM_PARAMS
static_assert(kUseOptionBlockNtlmTag == USE_OPTION_BLOCK_NTLM_PARAMS, "BLOCK_NTLM tag differs from the SDK");
static_assert(kUseOptionsParmNum == USE_OPTIONS_PARMNUM, "USE_OPTIONS_PARMNUM differs from the SDK");
static_assert(sizeof(UseInfo5) == sizeof(USE_INFO_5), "USE_INFO_5 layout differs from the SDK");
static_assert(sizeof(UseOptionHeader) == sizeof(USE_OPTION_BLOCK_NTLM_PARAMETERS), "option header differs");
static_assert(sizeof(BlockNtlmInfo) == sizeof(BLOCK_NTLM_INFO), "BLOCK_NTLM_INFO layout differs from the SDK");
#endif

// A copy of a secret wiped when it goes out of scope: NetUseAdd takes non-const strings
class SecretCopy
{
public:
    explicit SecretCopy(const std::wstring& secret)
        : m_value(secret)
    {
    }

    SecretCopy(const SecretCopy&) = delete;
    SecretCopy& operator=(const SecretCopy&) = delete;

    ~SecretCopy() { SecureZeroMemory(&m_value[0], m_value.size() * sizeof(wchar_t)); }

    LPWSTR Get() { return &m_value[0]; }

private:
    std::wstring m_value;
};

struct NetUseStatus
{
    NET_API_STATUS status;
    DWORD parameterError;
};

bool IsNtlmBlockAvailable()
{
    DWORD major = 0;
    DWORD minor = 0;
    DWORD build = 0;
    if (HRESULT hr = SystemDetails::GetOSVersion(major, minor, build); FAILED(hr))
    {
        Log::Debug(L"Failed to read the Windows version, NTLM is not blocked [{}]", SystemError(hr));
        return false;
    }

    return IsSmbNtlmBlockSupported(major, build);
}

bool IsAnonymous(const std::wstring& user, const std::wstring& password)
{
    return user.empty() && password.empty();
}

// Fail closed on the identity: an anonymous connection (null session, 'net use \\server\share "" /user:""') is
// asked with EMPTY strings for the user name, the domain and the password, never NULL. NULL makes NetUseAdd and
// WNetAddConnection2 sign in with the logon session's credentials: the user running ORC, or the computer account for
// SYSTEM on a domain-joined host, whose NTLM response a rogue or relaying server would receive.
NetUseStatus AddWithNetUse(const std::wstring& remote, const std::wstring& user, const std::wstring& password)
{
    std::wstring remoteName = remote;
    auto [domain, userName] = SplitSmbUserName(user);
    SecretCopy secret(password);
    std::vector<uint8_t> options = MakeSmbBlockNtlmOption();

    UseInfo5 use = {};
    USE_INFO_2& connection = use.ui4.ui4_ui3.ui3_ui2;
    connection.ui2_remote = &remoteName[0];
    connection.ui2_password = secret.Get();
    connection.ui2_asg_type = USE_DISKDEV;
    // Never empty with credentials (see AreSmbCredentialsValid), empty for a null session
    connection.ui2_username = &userName[0];
    // A configured 'user' without a domain keeps NULL, as before; a null session takes the empty string
    connection.ui2_domainname = (domain.empty() && !IsAnonymous(user, password)) ? nullptr : &domain[0];
    use.useOptionsLength = static_cast<DWORD>(options.size());
    use.useOptions = options.data();

    NetUseStatus result = {};
    result.status = NetUseAdd(nullptr, kNetUseLevel5, reinterpret_cast<LPBYTE>(&use), &result.parameterError);
    return result;
}

DWORD AddWithWNetAddConnection2(const std::wstring& remote, const std::wstring& user, const std::wstring& password)
{
    std::wstring remoteName = remote;

    NETRESOURCEW resource = {};
    resource.dwType = RESOURCETYPE_DISK;
    resource.lpRemoteName = &remoteName[0];

    // Never NULL (see AddWithNetUse): empty strings ask for a null session, NULL for the logon session's credentials
    return WNetAddConnection2W(&resource, password.c_str(), user.c_str(), CONNECT_TEMPORARY);
}

}  // namespace

bool Orc::IsSmbNtlmBlockSupported(DWORD majorVersion, DWORD buildNumber)
{
    return majorVersion == kWindows10MajorVersion && buildNumber >= kSmbBlockNtlmMinimumBuild;
}

bool Orc::IsNetUseOptionUnsupported(DWORD status, DWORD parameterError)
{
    if (status == ERROR_INVALID_LEVEL || status == ERROR_NOT_SUPPORTED)
    {
        return true;
    }

    return status == ERROR_INVALID_PARAMETER && parameterError == kUseOptionsParmNum;
}

std::pair<std::wstring, std::wstring> Orc::SplitSmbUserName(const std::wstring& user)
{
    const size_t separator = user.find(L'\\');
    if (separator == std::wstring::npos)
    {
        return {std::wstring(), user};
    }

    return {user.substr(0, separator), user.substr(separator + 1)};
}

bool Orc::AreSmbCredentialsValid(const std::wstring& user, const std::wstring& password)
{
    if (::IsAnonymous(user, password))
    {
        return true;
    }

    return !password.empty() && !SplitSmbUserName(user).second.empty();
}

std::vector<uint8_t> Orc::MakeSmbBlockNtlmOption()
{
    UseOptionHeader header = {};
    header.tag = kUseOptionBlockNtlmTag;
    // As the SDK states it for the other options: the header and the payload
    header.length = static_cast<USHORT>(sizeof(UseOptionHeader) + sizeof(BlockNtlmInfo));

    BlockNtlmInfo info = {};
    info.blockNtlm = TRUE;

    const uint8_t* headerBytes = reinterpret_cast<const uint8_t*>(&header);
    const uint8_t* infoBytes = reinterpret_cast<const uint8_t*>(&info);

    std::vector<uint8_t> option;
    option.insert(std::end(option), headerBytes, headerBytes + sizeof(header));
    option.insert(std::end(option), infoBytes, infoBytes + sizeof(info));
    return option;
}

SmbConnection::SmbConnection(std::wstring remote, Api api)
    : m_remote(std::move(remote))
    , m_api(api)
{
}

SmbConnection::SmbConnection(SmbConnection&& other) noexcept
    : m_remote(std::move(other.m_remote))
    , m_api(other.m_api)
{
    other.m_api = Api::None;
}

SmbConnection& SmbConnection::operator=(SmbConnection&& other) noexcept
{
    if (this != &other)
    {
        Close();
        m_remote = std::move(other.m_remote);
        m_api = other.m_api;
        other.m_api = Api::None;
    }

    return *this;
}

SmbConnection::~SmbConnection()
{
    Close();
}

Result<void> SmbConnection::Open(
    const std::wstring& remote,
    const std::wstring& user,
    const std::wstring& password,
    SmbNtlmPolicy policy,
    SmbConnection& connection)
{
    connection.Close();

    // Fail closed: half of the credentials, or 'DOMAIN\' with no name, is a configuration error, not a request for a
    // null session
    if (!AreSmbCredentialsValid(user, password))
    {
        const auto ec = std::make_error_code(std::errc::invalid_argument);
        Log::Debug(L"Incomplete user name or password for the connection to '{}' [{}]", remote, ec);
        return ec;
    }

    if (::IsAnonymous(user, password))
    {
        Log::Debug(L"No user name and password: the connection to '{}' is anonymous (null session)", remote);
    }

    if (policy == SmbNtlmPolicy::Block)
    {
        if (!::IsNtlmBlockAvailable())
        {
            Log::Warn(
                L"NTLM cannot be blocked on the SMB connection to '{}' before Windows 11 24H2 / Windows Server 2025: "
                L"NTLM stays allowed",
                remote);
        }
        else
        {
            const NetUseStatus added = ::AddWithNetUse(remote, user, password);
            if (added.status == NERR_Success)
            {
                Log::Debug(L"Added a connection to '{}' with NTLM blocked", remote);
                connection = SmbConnection(remote, Api::NetUseAdd);
                return Success<void>();
            }

            // A refused connection must not be tried again with NTLM: only an unknown level or option falls back
            if (!IsNetUseOptionUnsupported(added.status, added.parameterError))
            {
                auto ec = Win32Error(added.status);
                Log::Debug(
                    L"Failed NetUseAdd with NTLM blocked on '{}' (parameter: {}) [{}]",
                    remote,
                    added.parameterError,
                    ec);
                return ec;
            }

            Log::Warn(
                L"This Windows refused to block NTLM on the SMB connection to '{}', NTLM stays allowed [{}]",
                remote,
                Win32Error(added.status));
        }
    }

    const DWORD status = ::AddWithWNetAddConnection2(remote, user, password);
    if (status != NO_ERROR)
    {
        auto ec = Win32Error(status);
        Log::Debug(L"Failed WNetAddConnection2 on '{}' [{}]", remote, ec);
        return ec;
    }

    Log::Debug(L"Added a connection to '{}'", remote);
    connection = SmbConnection(remote, Api::WNetAddConnection2);
    return Success<void>();
}

void SmbConnection::Close()
{
    switch (m_api)
    {
        case Api::NetUseAdd: {
            const NET_API_STATUS status = NetUseDel(nullptr, &m_remote[0], USE_LOTS_OF_FORCE);
            if (status != NERR_Success)
            {
                Log::Debug(L"Failed NetUseDel on '{}' [{}]", m_remote, Win32Error(status));
            }
            break;
        }
        case Api::WNetAddConnection2: {
            const DWORD status = WNetCancelConnection2W(m_remote.c_str(), 0, TRUE);
            if (status != NO_ERROR)
            {
                Log::Debug(L"Failed WNetCancelConnection2 on '{}' [{}]", m_remote, Win32Error(status));
            }
            break;
        }
        case Api::None:
            break;
    }

    m_api = Api::None;
    m_remote.clear();
}
