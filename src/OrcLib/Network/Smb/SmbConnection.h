//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "Utils/Result.h"

#pragma managed(push, off)

namespace Orc {

// Whether NTLM may answer the server on an SMB connection. Windows authenticates SMB with Negotiate, which falls
// back to NTLM when no Kerberos ticket can be obtained for the server: a rogue server, or one named by its IP
// address or by an alias unknown to the domain, then receives an NTLM response for the account.
enum class SmbNtlmPolicy
{
    Allow,
    Block,
};

// An SMB connection ('net use') to \\server\share with explicit credentials, or anonymous (a null session) without
// them, deleted on Close or destruction. It never signs in with the logon session's credentials.
//
// SmbNtlmPolicy::Block asks Windows to refuse NTLM on the connection (NetUseAdd level 5 with the BLOCK_NTLM use
// option), so a server for which no Kerberos ticket can be obtained is refused instead of receiving an NTLM
// response. Windows offers that from Windows 11 24H2 / Windows Server 2025 only: on an older Windows, or one
// refusing the option, the connection is made with NTLM allowed, as WNetAddConnection2 always did, and a warning
// says so. A connection refused with NTLM blocked is reported, never retried with NTLM.
//
// Not covered, Windows behaviours:
// - An SMB connection the logon session already holds to the same server is reused as is, NTLM block or not. No
//   credential is sent for it.
// - Close deletes the connection, not the signed-in SMB session behind it: Windows keeps that session dormant for
//   the Workstation 'KeepConn' delay (600 s by default), and any credential-less access to the server from the same
//   logon session (every SYSTEM process) reuses it meanwhile. No API ends it; a separate logon session
//   (LogonUser LOGON32_LOGON_NEW_CREDENTIALS) would confine it.
class SmbConnection
{
public:
    SmbConnection() = default;
    SmbConnection(const SmbConnection&) = delete;
    SmbConnection& operator=(const SmbConnection&) = delete;
    SmbConnection(SmbConnection&& other) noexcept;
    SmbConnection& operator=(SmbConnection&& other) noexcept;
    ~SmbConnection();

    // 'remote' is '\\server\share'; 'user' is 'user', 'DOMAIN\user' or 'user@REALM'. Without a domain joined
    // host, Kerberos needs the 'user@REALM' form: with 'DOMAIN\user' Windows does not locate the realm.
    // An empty user and password open a null session; partial credentials (see AreSmbCredentialsValid) are refused.
    static Result<void> Open(
        const std::wstring& remote,
        const std::wstring& user,
        const std::wstring& password,
        SmbNtlmPolicy policy,
        SmbConnection& connection);

    // Deletes the connection now, not its SMB session (see above); does nothing when none is held
    void Close();

private:
    enum class Api
    {
        None,
        WNetAddConnection2,
        NetUseAdd,
    };

    SmbConnection(std::wstring remote, Api api);

    std::wstring m_remote;
    Api m_api = Api::None;
};

// First build of Windows 11 24H2 and Windows Server 2025, the first to block NTLM on an SMB connection
constexpr DWORD kSmbBlockNtlmMinimumBuild = 26100;

// Pure helpers of SmbConnection, exposed for the unit tests

bool IsSmbNtlmBlockSupported(DWORD majorVersion, DWORD buildNumber);

// The NetUseAdd level 5 failures which mean this Windows does not know the level or the BLOCK_NTLM option, as
// opposed to a refused connection
bool IsNetUseOptionUnsupported(DWORD status, DWORD parameterError);

// 'DOMAIN\user' gives {DOMAIN, user}; a UPN ('user@REALM') or a bare name is kept whole, with no domain
std::pair<std::wstring, std::wstring> SplitSmbUserName(const std::wstring& user);

// Both empty (a null session), or a password and a user name ('DOMAIN\' alone has none): partial credentials are a
// configuration error
bool AreSmbCredentialsValid(const std::wstring& user, const std::wstring& password);

// The NetUseAdd use options asking for NTLM to be blocked: one BLOCK_NTLM option, header then payload
std::vector<uint8_t> MakeSmbBlockNtlmOption();

}  // namespace Orc

#pragma managed(pop)
