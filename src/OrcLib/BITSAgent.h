//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#pragma once
#include "UploadAgent.h"

#include "Utils/Guard/Com.h"
#include "Utils/Result.h"

#include <bits.h>

#pragma managed(push, off)

namespace Orc {

class BITSJob
{
    friend class BITSAgent;

private:
    const GUID& m_id;
    Guard::ComPtr<IBackgroundCopyJob> m_job;

public:
    BITSJob(const GUID& id, const Guard::ComPtr<IBackgroundCopyJob>& job)
        : m_id(id)
        , m_job(job) {};
};

class BITSAgent : public UploadAgent
{

private:
    Guard::ComPtr<IBackgroundCopyManager> m_pbcm;
    bool m_bAddedConnection = false;  // When using BITS over SMB, we have to add the connection (net use) to allow test
                                      // of existence to succeed

    std::vector<BITSJob> m_jobs;

    HRESULT CheckFileUploadOverHttp(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize);
    HRESULT CheckFileUploadOverSMB(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize);

public:
    static HRESULT CheckCompatibleVersion();

    BITSAgent(UploadMessage::ISource& msgSource, UploadMessage::ITarget& msgTarget, UploadNotification::ITarget& target)
        : UploadAgent(msgSource, msgTarget, target) {};

    HRESULT Initialize() override;

    HRESULT
    UploadFile(
        const std::wstring& strLocalName,
        const std::wstring& strRemoteName,
        bool bDeleteWhenCopied,
        const std::shared_ptr<const UploadMessage>& request) override;

    HRESULT IsComplete(bool bReadyToExit, bool& hasFailure) override;

    HRESULT Cancel() override;

    HRESULT UnInitialize() override;

    HRESULT CheckFileUpload(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize) override;
    std::wstring GetRemoteFullPath(const std::wstring& strRemoteName) override;
    std::wstring GetRemotePath(const std::wstring& strRemoteName) override;

    ~BITSAgent();
};

// The WINHTTP_AUTH_SCHEME_* to answer a 401 with: only the configured scheme, only when credentials are
// configured and the server offers it. Picking from the server's offer let a rogue server choose the
// exchange, NTLM included, whatever was configured.
//
// Not a Kerberos-only guarantee, a Windows limitation: the schemes of WinHTTP (WINHTTP_AUTH_SCHEME_*) and of
// BITS (BG_AUTH_SCHEME) are Basic, Digest, NTLM, Negotiate and Passport, so Kerberos is only reachable through
// Negotiate. There Windows picks the protocol itself, Kerberos when it obtains a ticket for the server and
// NTLM otherwise, and neither API lets the caller forbid NTLM. A server offering Negotiate without a service
// principal name known to the domain, as a rogue one, therefore still receives an NTLM response.
Result<DWORD> SelectHttpAuthScheme(OutputSpec::UploadAuthScheme configured, bool hasCredentials, DWORD offeredSchemes);

}  // namespace Orc

#pragma managed(pop)
