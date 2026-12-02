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

#include "Utils/Guard.h"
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

// What an SmbConnection holds, and so what Close does with it
enum class SmbConnectionState
{
    None,  // nothing held
    Owned,  // added by Open on a remote with no connection before: deleted on Close
    Shared,  // added by Open on top of a connection to the same remote that already existed: left in place
    Borrowed,  // the add failed with 1219: a handle on the remote directory keeps the existing connection in use,
               // Close releases the handle only
    Conflict,  // left by a failed Open: the add failed with 1219 and the existing connection could not be used
};

// An SMB connection ('net use') to \\server\share with explicit credentials, or anonymous (a null session) without
// them. Open never signs in with the logon session's credentials. Close (or destruction) deletes only a connection
// Open created (SmbConnectionState::Owned): one that already existed in this logon session stays.
//
// When the logon session already has a connection to that server under another identity, Windows refuses a second
// one (ERROR_SESSION_CREDENTIAL_CONFLICT, 1219): Open then borrows the existing one, with or without credentials
// configured. It holds a handle on the remote directory for its own life, so that connection stays in use, and the
// files are written as the account of that connection, not as the configured one. A borrowed connection is never
// cancelled nor deleted. The caller warns about it (IsBorrowed). Opening again (step 1, its own connection) is the
// fallback when it went away; nothing must touch the remote path in between.
//
// SmbNtlmPolicy::Block asks Windows to refuse NTLM on the connection (NetUseAdd level 5 with the BLOCK_NTLM use
// option), so a server for which no Kerberos ticket can be obtained is refused instead of receiving an NTLM
// response. Windows offers that from Windows 11 24H2 / Windows Server 2025 only: on an older Windows, or one
// refusing the option, the connection is made with NTLM allowed, as WNetAddConnection2 always did, and a warning
// says so. A connection refused with NTLM blocked is reported, never retried with NTLM.
//
// Not covered, Windows behaviours:
// - A connection borrowed or shared was signed in by someone else, NTLM block or not. No credential is sent for it.
// - Deleting a connection ('net use /delete', even NetUseDel USE_LOTS_OF_FORCE from another process) does not end
//   the borrowed one while the handle is open, and a server dropping the session is reconnected by Windows with the
//   same account (measured on Windows 11, 2026-12-02): the fallback is for a server no longer reachable.
// - Close deletes the connection, not the signed-in SMB session behind it: Windows keeps that session dormant for
//   the Workstation 'KeepConn' delay (600 s by default), and any credential-less access to the server from the same
//   logon session (every SYSTEM process) reuses it meanwhile. A dormant session is not a connection: it causes no
//   1219 and is not borrowed. No API ends it; a separate logon session (LogonUser LOGON32_LOGON_NEW_CREDENTIALS)
//   would confine it.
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
    // On a failure caused by 1219, 'connection' is left in SmbConnectionState::Conflict (it holds nothing).
    static Result<void> Open(
        const std::wstring& remote,
        const std::wstring& user,
        const std::wstring& password,
        SmbNtlmPolicy policy,
        SmbConnection& connection);

    // Deletes an owned connection now, not its SMB session (see above); releases the handle of a borrowed one
    void Close();

    SmbConnectionState State() const { return m_state; }
    bool IsBorrowed() const { return m_state == SmbConnectionState::Borrowed; }

private:
    enum class Api
    {
        None,
        WNetAddConnection2,
        NetUseAdd,
    };

    SmbConnection(std::wstring remote, Api api, SmbConnectionState state, Guard::FileHandle borrowed);

    std::wstring m_remote;
    Api m_api = Api::None;
    SmbConnectionState m_state = SmbConnectionState::None;
    Guard::FileHandle m_borrowed;  // Borrowed only: keeps the existing connection in use
};

// The account of the connection this logon session holds to the server of 'remote' ('DOMAIN\user'), empty when none
// is found or Windows does not say
std::wstring ReadSmbConnectionAccount(const std::wstring& remote);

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

// The state after Open's own connection request ended with 'addStatus': NO_ERROR is Owned, or Shared when a
// connection to that remote already existed; 1219 is Borrowed, whether credentials are configured or not; any other
// status is None (refused, as before)
SmbConnectionState DecideSmbConnectionState(DWORD addStatus, bool existedBefore);

// Only a connection Open created is deleted: never one that existed before, never a borrowed one
bool ShouldDeleteSmbConnectionOnClose(SmbConnectionState state);

// The failures of an access through a borrowed connection which mean the connection (or the server) went away, so
// the upload opens its own connection again before a second try: 53, 55, 59, 64, 67, 121, 240, 1231, 1236
bool IsSmbConnectionLostError(DWORD error);

// The failures which mean the share refused the account of the connection: 5, 65
bool IsSmbAccessDeniedError(DWORD error);

// 'DOMAIN\user', 'user' without a domain, empty without a user (unknown)
std::wstring FormatSmbAccount(const std::wstring& domain, const std::wstring& user);

// The server of '\\server\share[\path]', empty when 'remote' does not start with two backslashes
std::wstring GetSmbServerName(const std::wstring& remote);

}  // namespace Orc

#pragma managed(pop)
