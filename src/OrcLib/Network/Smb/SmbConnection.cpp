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
#include "Utils/Guard/NetApi.h"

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

struct AddStatus
{
    DWORD status;
    bool withNetUseAdd;
};

// Asks for the connection: NetUseAdd with NTLM blocked when asked and available, else WNetAddConnection2
AddStatus
AddConnection(const std::wstring& remote, const std::wstring& user, const std::wstring& password, SmbNtlmPolicy policy)
{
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
                return {NERR_Success, true};
            }

            // A refused connection must not be tried again with NTLM: only an unknown level or option falls back
            if (!IsNetUseOptionUnsupported(added.status, added.parameterError))
            {
                Log::Debug(
                    L"Failed NetUseAdd with NTLM blocked on '{}' (parameter: {}) [{}]",
                    remote,
                    added.parameterError,
                    Win32Error(added.status));
                return {added.status, true};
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
        Log::Debug(L"Failed WNetAddConnection2 on '{}' [{}]", remote, Win32Error(status));
        return {status, false};
    }

    Log::Debug(L"Added a connection to '{}'", remote);
    return {NO_ERROR, false};
}

// Whether this logon session already has a connection to exactly 'remote' (what 'net use' lists, an explicit
// connection: an implicit one, a file opened by path, is not reported). Fail closed when Windows cannot tell: such a
// connection is then taken as someone else's and is never deleted.
bool HasSmbConnection(const std::wstring& remote)
{
    std::wstring remoteName = remote;
    Guard::NetApiBuffer buffer;
    const NET_API_STATUS status = NetUseGetInfo(nullptr, &remoteName[0], 0, buffer.data());

    if (status == NERR_Success)
    {
        Log::Debug(L"A connection to '{}' already exists in this logon session", remote);
        return true;
    }

    if (status == NERR_UseNotFound)
    {
        return false;
    }

    Log::Debug(L"Failed NetUseGetInfo on '{}', taken as an existing connection [{}]", remote, Win32Error(status));
    return true;
}

// The directory handle that keeps a borrowed connection in use. Access goes through the existing connection: no
// credential is sent. FILE_FLAG_BACKUP_SEMANTICS opens a directory; full sharing blocks nobody.
Result<Guard::FileHandle> OpenRemoteDirectory(const std::wstring& remote)
{
    std::wstring directory = remote;
    if (directory.empty() || directory.back() != L'\\')
    {
        directory.push_back(L'\\');
    }

    Guard::FileHandle handle(CreateFileW(
        directory.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr));
    if (!handle.IsValid())
    {
        auto ec = LastWin32Error();
        Log::Debug(L"Failed to open '{}' through the existing connection [{}]", directory, ec);
        return ec;
    }

    return handle;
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

SmbConnectionState Orc::DecideSmbConnectionState(DWORD addStatus, bool existedBefore)
{
    if (addStatus == NO_ERROR)
    {
        return existedBefore ? SmbConnectionState::Shared : SmbConnectionState::Owned;
    }

    if (addStatus == ERROR_SESSION_CREDENTIAL_CONFLICT)
    {
        return SmbConnectionState::Borrowed;
    }

    return SmbConnectionState::None;
}

bool Orc::ShouldDeleteSmbConnectionOnClose(SmbConnectionState state)
{
    return state == SmbConnectionState::Owned;
}

bool Orc::IsSmbConnectionLostError(DWORD error)
{
    switch (error)
    {
        case ERROR_BAD_NETPATH:  // 53
        case ERROR_DEV_NOT_EXIST:  // 55, the network resource is no longer available
        case ERROR_UNEXP_NET_ERR:  // 59
        case ERROR_NETNAME_DELETED:  // 64
        case ERROR_BAD_NET_NAME:  // 67, the share is gone
        case ERROR_SEM_TIMEOUT:  // 121, the server stopped answering
        case ERROR_VC_DISCONNECTED:  // 240
        case ERROR_NETWORK_UNREACHABLE:  // 1231
        case ERROR_CONNECTION_ABORTED:  // 1236
            return true;
        default:
            return false;
    }
}

bool Orc::IsSmbAccessDeniedError(DWORD error)
{
    return error == ERROR_ACCESS_DENIED || error == ERROR_NETWORK_ACCESS_DENIED;
}

std::wstring Orc::FormatSmbAccount(const std::wstring& domain, const std::wstring& user)
{
    if (user.empty())
    {
        return {};
    }

    if (domain.empty())
    {
        return user;
    }

    return domain + L'\\' + user;
}

std::wstring Orc::GetSmbServerName(const std::wstring& remote)
{
    if (remote.size() < 3 || remote[0] != L'\\' || remote[1] != L'\\')
    {
        return {};
    }

    const size_t end = remote.find(L'\\', 2);
    return remote.substr(2, end == std::wstring::npos ? std::wstring::npos : end - 2);
}

// Readable rather than fast: the use table of a logon session holds a few entries
std::wstring Orc::ReadSmbConnectionAccount(const std::wstring& remote)
{
    const std::wstring server = GetSmbServerName(remote);
    if (server.empty())
    {
        Log::Debug(L"No server name in '{}'", remote);
        return {};
    }

    Guard::NetApiBuffer buffer;
    DWORD read = 0;
    DWORD total = 0;
    const NET_API_STATUS status = NetUseEnum(nullptr, 2, buffer.data(), MAX_PREFERRED_LENGTH, &read, &total, nullptr);
    if (status != NERR_Success)
    {
        Log::Debug(L"Failed NetUseEnum [{}]", Win32Error(status));
        return {};
    }

    std::wstring account;
    const USE_INFO_2* uses = reinterpret_cast<const USE_INFO_2*>(buffer.get());
    for (DWORD i = 0; i < read && account.empty(); ++i)
    {
        const std::wstring useRemote = uses[i].ui2_remote ? uses[i].ui2_remote : L"";
        const std::wstring useServer = GetSmbServerName(useRemote);
        if (CompareStringW(
                LOCALE_INVARIANT,
                NORM_IGNORECASE,
                useServer.c_str(),
                static_cast<int>(useServer.size()),
                server.c_str(),
                static_cast<int>(server.size()))
            != CSTR_EQUAL)
        {
            continue;
        }

        account = FormatSmbAccount(
            uses[i].ui2_domainname ? uses[i].ui2_domainname : L"", uses[i].ui2_username ? uses[i].ui2_username : L"");
    }

    return account;
}

SmbConnection::SmbConnection(std::wstring remote, Api api, SmbConnectionState state, Guard::FileHandle borrowed)
    : m_remote(std::move(remote))
    , m_api(api)
    , m_state(state)
    , m_borrowed(std::move(borrowed))
{
}

SmbConnection::SmbConnection(SmbConnection&& other) noexcept
    : m_remote(std::move(other.m_remote))
    , m_api(other.m_api)
    , m_state(other.m_state)
    , m_borrowed(std::move(other.m_borrowed))
{
    other.m_api = Api::None;
    other.m_state = SmbConnectionState::None;
}

SmbConnection& SmbConnection::operator=(SmbConnection&& other) noexcept
{
    if (this != &other)
    {
        Close();
        m_remote = std::move(other.m_remote);
        m_api = other.m_api;
        m_state = other.m_state;
        m_borrowed = std::move(other.m_borrowed);
        other.m_api = Api::None;
        other.m_state = SmbConnectionState::None;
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

    // Before the add: once it succeeded on top of an existing connection, the two can no longer be told apart
    const bool existedBefore = ::HasSmbConnection(remote);

    const AddStatus added = ::AddConnection(remote, user, password, policy);
    const DWORD status = added.status;
    const Api api = added.withNetUseAdd ? Api::NetUseAdd : Api::WNetAddConnection2;
    const SmbConnectionState state = DecideSmbConnectionState(status, existedBefore);
    switch (state)
    {
        case SmbConnectionState::Owned:
            connection = SmbConnection(remote, api, state, Guard::FileHandle());
            return Success<void>();
        case SmbConnectionState::Shared:
            Log::Debug(L"The connection to '{}' existed before DFIR-ORC: it is left in place", remote);
            connection = SmbConnection(remote, api, state, Guard::FileHandle());
            return Success<void>();
        case SmbConnectionState::Borrowed: {
            Log::Debug(
                L"Windows refused a second connection to the server of '{}' under another account, borrowing the "
                L"existing one [{}]",
                remote,
                Win32Error(status));

            Result<Guard::FileHandle> handle = ::OpenRemoteDirectory(remote);
            if (handle.has_error())
            {
                connection = SmbConnection(remote, Api::None, SmbConnectionState::Conflict, Guard::FileHandle());
                return handle.error();
            }

            connection = SmbConnection(remote, Api::None, state, std::move(handle.value()));
            return Success<void>();
        }
        default:
            return Win32Error(status);
    }
}

void SmbConnection::Close()
{
    m_borrowed = Guard::FileHandle();
    if (!ShouldDeleteSmbConnectionOnClose(m_state))
    {
        m_state = SmbConnectionState::None;
        m_api = Api::None;
        m_remote.clear();
        return;
    }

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

    m_state = SmbConnectionState::None;
    m_api = Api::None;
    m_remote.clear();
}
