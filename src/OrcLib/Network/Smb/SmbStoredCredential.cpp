//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Network/Smb/SmbStoredCredential.h"

#include <memory>
#include <vector>

#include <wincred.h>

#include "Log/Log.h"
#include "Text/Fmt/std_error_code.h"
#include "Utils/Guard.h"

// CredReadW, CredWriteW, CredEnumerateW, CredDeleteW and CredFree come from advapi32.dll since Windows XP
#pragma comment(lib, "advapi32.lib")

using namespace Orc;

namespace {

struct CredFreeDeleter
{
    void operator()(void* buffer) const noexcept { CredFree(buffer); }
};

using CredentialPtr = std::unique_ptr<CREDENTIALW, CredFreeDeleter>;
using CredentialArrayPtr = std::unique_ptr<PCREDENTIALW, CredFreeDeleter>;

// A copy of the password wiped when it goes out of scope: CREDENTIALW takes a non-const blob
class SecretBlob
{
public:
    explicit SecretBlob(const std::wstring& secret)
        : m_value(secret.begin(), secret.end())
    {
    }

    SecretBlob(const SecretBlob&) = delete;
    SecretBlob& operator=(const SecretBlob&) = delete;

    ~SecretBlob()
    {
        if (!m_value.empty())
        {
            SecureZeroMemory(m_value.data(), m_value.size() * sizeof(wchar_t));
        }
    }

    LPBYTE Data() { return m_value.empty() ? nullptr : reinterpret_cast<LPBYTE>(m_value.data()); }
    DWORD Size() const { return static_cast<DWORD>(m_value.size() * sizeof(wchar_t)); }

private:
    std::vector<wchar_t> m_value;
};

// Whether an entry exists for the target, and if so whether it is ORC's (nullopt: none)
Result<std::optional<bool>> ReadExistingEntry(const std::wstring& target)
{
    PCREDENTIALW raw = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_DOMAIN_PASSWORD, 0, &raw))
    {
        auto ec = LastWin32Error();
        if (ec == Win32Error(ERROR_NOT_FOUND))
        {
            return std::optional<bool>();
        }

        Log::Debug(L"Failed CredReadW for '{}' [{}]", target, ec);
        return ec;
    }

    CredentialPtr existing(raw);
    return std::optional<bool>(IsOrcStoredCredential(existing->Type, existing->Comment));
}

}  // namespace

std::wstring Orc::SmbCredentialTargetName(const std::wstring& serverName)
{
    const size_t separator = serverName.find_first_of(L"/\\");
    if (separator == std::wstring::npos)
    {
        return serverName;
    }

    return serverName.substr(0, separator);
}

std::wstring Orc::QualifySmbCredentialUser(const std::wstring& user, const std::wstring& target)
{
    if (user.find_first_of(L"\\@") != std::wstring::npos)
    {
        return user;
    }

    return target + L"\\" + user;
}

bool Orc::IsOrcStoredCredential(DWORD type, const wchar_t* comment)
{
    if (type != CRED_TYPE_DOMAIN_PASSWORD || comment == nullptr)
    {
        return false;
    }

    return kOrcStoredCredentialComment == comment;
}

bool Orc::MayReplaceStoredCredential(const std::optional<bool>& existingIsOrc)
{
    return !existingIsOrc.has_value() || *existingIsOrc;
}

bool Orc::IsDisableDomainCredsEnabled(DWORD type, DWORD size, DWORD value)
{
    return type == REG_DWORD && size == sizeof(DWORD) && value != 0;
}

bool Orc::IsNetworkCredentialStorageDisabled()
{
    Guard::RegistryHandle key;
    LSTATUS status =
        RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Lsa", 0, KEY_QUERY_VALUE, &key.value());
    if (status != ERROR_SUCCESS)
    {
        Log::Debug(L"Cannot open the Lsa key to read DisableDomainCreds [{}]", Win32Error(status));
        return false;
    }

    // RegQueryValueExW, not RegGetValueW: the latter is missing from 32-bit XP
    DWORD type = 0;
    DWORD value = 0;
    DWORD size = sizeof(value);
    status =
        RegQueryValueExW(key.value(), L"DisableDomainCreds", nullptr, &type, reinterpret_cast<LPBYTE>(&value), &size);
    if (status != ERROR_SUCCESS)
    {
        if (status != ERROR_FILE_NOT_FOUND)
        {
            Log::Debug(L"Cannot read Lsa\\DisableDomainCreds [{}]", Win32Error(status));
        }

        return false;
    }

    return IsDisableDomainCredsEnabled(type, size, value);
}

Result<void> Orc::StoreSmbCredential(const std::wstring& target, const std::wstring& user, const std::wstring& password)
{
    if (target.empty() || user.empty() || password.empty())
    {
        const auto ec = std::make_error_code(std::errc::invalid_argument);
        Log::Debug(L"Incomplete target, user name or password for the stored credential of '{}' [{}]", target, ec);
        return ec;
    }

    const auto existing = ReadExistingEntry(target);
    if (existing.has_error())
    {
        Log::Debug(L"Failed to read the stored credential for '{}' [{}]", target, existing.error());
        return existing.error();
    }

    // Fail closed: an entry ORC did not create belongs to someone else, whom overwriting it would break
    if (!MayReplaceStoredCredential(existing.value()))
    {
        const auto ec = Win32Error(ERROR_ALREADY_EXISTS);
        Log::Debug(L"A stored credential not created by DFIR-ORC exists for '{}' [{}]", target, ec);
        return ec;
    }

    std::wstring targetName = target;
    std::wstring userName = user;
    std::wstring comment(kOrcStoredCredentialComment);
    SecretBlob secret(password);

    CREDENTIALW credential = {};
    credential.Type = CRED_TYPE_DOMAIN_PASSWORD;
    credential.TargetName = &targetName[0];
    credential.Comment = &comment[0];
    credential.CredentialBlobSize = secret.Size();
    credential.CredentialBlob = secret.Data();
    // Kept across a reboot, as the BITS job it serves: a session-only entry would let the job resume as the
    // computer account
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.UserName = &userName[0];

    if (!CredWriteW(&credential, 0))
    {
        auto ec = LastWin32Error();
        Log::Debug(L"Failed CredWriteW for '{}' as '{}' [{}]", target, user, ec);
        return ec;
    }

    Log::Debug(L"Stored the credential of '{}' for '{}'", user, target);
    return Success<void>();
}

Result<bool> Orc::HasForeignSmbCredential(const std::wstring& target)
{
    if (target.empty())
    {
        const auto ec = std::make_error_code(std::errc::invalid_argument);
        Log::Debug(L"No target to look up a stored credential for [{}]", ec);
        return ec;
    }

    const auto existing = ReadExistingEntry(target);
    if (existing.has_error())
    {
        Log::Debug(L"Failed to read the stored credential for '{}' [{}]", target, existing.error());
        return existing.error();
    }

    return existing.value().has_value() && !*existing.value();
}

Result<void> Orc::DeleteOrcSmbCredential(const std::wstring& target)
{
    const auto existing = ReadExistingEntry(target);
    if (existing.has_error())
    {
        Log::Debug(L"Failed to read the stored credential for '{}' [{}]", target, existing.error());
        return existing.error();
    }

    if (!existing.value().has_value())
    {
        return Success<void>();
    }

    if (!*existing.value())
    {
        Log::Debug(L"The stored credential for '{}' was not created by DFIR-ORC, it is left in place", target);
        return Success<void>();
    }

    if (!CredDeleteW(target.c_str(), CRED_TYPE_DOMAIN_PASSWORD, 0))
    {
        auto ec = LastWin32Error();
        if (ec == Win32Error(ERROR_NOT_FOUND))
        {
            return Success<void>();
        }

        Log::Debug(L"Failed CredDeleteW for '{}' [{}]", target, ec);
        return ec;
    }

    Log::Debug(L"Deleted the stored credential for '{}'", target);
    return Success<void>();
}

Result<void> Orc::DeleteOrcSmbCredentials()
{
    DWORD count = 0;
    PCREDENTIALW* raw = nullptr;
    if (!CredEnumerateW(nullptr, 0, &count, &raw))
    {
        auto ec = LastWin32Error();
        if (ec == Win32Error(ERROR_NOT_FOUND))
        {
            return Success<void>();
        }

        Log::Debug(L"Failed CredEnumerateW [{}]", ec);
        return ec;
    }

    CredentialArrayPtr credentials(raw);

    // Every entry is tried, the first failure is returned: one undeletable entry must not keep the others
    std::error_code firstError;
    for (DWORD i = 0; i < count; ++i)
    {
        const CREDENTIALW* credential = credentials.get()[i];
        if (credential == nullptr || !IsOrcStoredCredential(credential->Type, credential->Comment))
        {
            continue;
        }

        if (!CredDeleteW(credential->TargetName, credential->Type, 0))
        {
            auto ec = LastWin32Error();
            if (ec == Win32Error(ERROR_NOT_FOUND))
            {
                continue;
            }

            Log::Debug(L"Failed CredDeleteW for '{}' [{}]", credential->TargetName, ec);
            if (!firstError)
            {
                firstError = ec;
            }

            continue;
        }

        Log::Debug(L"Deleted the stored credential of a former upload for '{}'", credential->TargetName);
    }

    if (firstError)
    {
        return firstError;
    }

    return Success<void>();
}
