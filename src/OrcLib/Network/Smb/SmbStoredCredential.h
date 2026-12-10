//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#pragma once

#include <windows.h>

#include <optional>
#include <string>
#include <string_view>

#include "Utils/Result.h"

#pragma managed(push, off)

namespace Orc {

// The share credential of a BITS upload over SMB, stored in the Credential Manager of the account running ORC.
//
// A BITS job over SMB does not use IBackgroundCopyJob2::SetCredentials: once ORC's 'net use' session is gone, a
// pending job reconnects with the job owner's identity, the computer account for SYSTEM on a domain-joined host.
// A CRED_TYPE_DOMAIN_PASSWORD entry whose target is the server name of the job is preferred by Windows over that
// identity, and a rejected entry fails closed. The entry is left in place when ORC exits, so the job resumes after a
// reboot with the configured account; the next ORC run removes every entry carrying kOrcStoredCredentialComment
// once the former jobs are gone (see BITSAgent::Initialize).
//
// Accepted cost: while the entry exists, any code running as the same account reaches the server as that user.

// Marker written in the 'Comment' of the entries ORC creates: only those are ever replaced or deleted
constexpr std::wstring_view kOrcStoredCredentialComment = L"DFIR-ORC upload";

// Writes the entry for 'target' (see SmbCredentialTargetName) with 'user' (see QualifySmbCredentialUser). An entry
// for that target which ORC did not create is never overwritten: the call fails with ERROR_ALREADY_EXISTS.
Result<void> StoreSmbCredential(const std::wstring& target, const std::wstring& user, const std::wstring& password);

// Deletes every CRED_TYPE_DOMAIN_PASSWORD entry of the current account carrying kOrcStoredCredentialComment
Result<void> DeleteOrcSmbCredentials();

// Deletes the entry for 'target' if and only if it carries kOrcStoredCredentialComment: a missing entry or one ORC
// did not create is left as is, and is not an error
Result<void> DeleteOrcSmbCredential(const std::wstring& target);

// Whether an entry ORC did not create exists for 'target' (see IsOrcStoredCredential): StoreSmbCredential would then
// refuse to overwrite it. No entry is false; an entry that cannot be read is an error.
Result<bool> HasForeignSmbCredential(const std::wstring& target);

// Pure helpers, exposed for the unit tests

// The host of the UNC path BITSAgent builds ('\\' + ServerName + RootPath): ServerName up to its first separator.
// Empty when there is no host.
std::wstring SmbCredentialTargetName(const std::wstring& serverName);

// A stored entry needs a qualified user name: a bare 'user' fails with 0x80070520 (ERROR_NO_SUCH_LOGON_SESSION)
// before anything is sent. 'DOMAIN\user' and 'user@domain' are kept, a bare name becomes 'target\user'.
std::wstring QualifySmbCredentialUser(const std::wstring& user, const std::wstring& target);

// Whether an entry is one ORC created: a domain password carrying the marker
bool IsOrcStoredCredential(DWORD type, const wchar_t* comment);

// Whether the entry for the target may be written: none exists (nullopt), or the existing one is ORC's
bool MayReplaceStoredCredential(const std::optional<bool>& existingIsOrc);

// Whether "Network access: Do not allow storage of passwords and credentials for network authentication" is enabled
// (Lsa\DisableDomainCreds, read only): StoreSmbCredential then always fails with ERROR_NO_SUCH_LOGON_SESSION. A value
// that cannot be read counts as not enabled: the store is then tried, and its failure refuses the upload as before.
bool IsNetworkCredentialStorageDisabled();

// The reading of Lsa\DisableDomainCreds: a REG_DWORD other than 0. Pure, for the unit tests.
bool IsDisableDomainCredsEnabled(DWORD type, DWORD size, DWORD value);

}  // namespace Orc

#pragma managed(pop)
