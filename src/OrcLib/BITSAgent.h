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

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#pragma managed(push, off)

namespace Orc {

// The failure of a job as the notification callback saw it. A failed job is cancelled (see JobError), so its state
// ends CANCELLED and BITS no longer gives its error: IsComplete reads it here instead.
class BitsJobFailure
{
public:
    void Record(HRESULT error, const std::wstring& description);
    bool Failed() const;
    std::wstring Description() const;

private:
    mutable std::mutex m_lock;
    bool m_failed = false;
    HRESULT m_error = S_OK;
    std::wstring m_description;
};

struct BITSJob
{
    GUID m_id;
    Guard::ComPtr<IBackgroundCopyJob> m_job;
    std::shared_ptr<BitsJobFailure> m_failure;
};

class BITSAgent : public UploadAgent
{

private:
    Guard::ComPtr<IBackgroundCopyManager> m_pbcm;
    SmbConnection m_connection;  // Over SMB: the connection (net use) the existence check needs

    std::vector<BITSJob> m_jobs;

    // Over SMB with 'user': the Credential Manager target this agent stored, removed once no ORC job needs it
    std::optional<std::wstring> m_storedCredentialTarget;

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

// Description of every upload job ORC creates: how a later run recognises the jobs it may clear. The display name
// cannot serve, it is the optional 'job' attribute and empty without it.
constexpr std::wstring_view kOrcBitsJobDescription = L"DFIR-ORC upload";

// How long cancelled jobs are given to leave the BITS queue. A cancelled upload is not over when Cancel returns:
// BITS still deletes its temporary file on the server, over SMB with the stored credential or the session, and only
// then forgets the job. Long enough for that cleanup on a reachable server, and for the single attempt BITS makes
// on an unreachable one (the job is cancelled with a no-progress timeout of 0, about 30 s measured), short enough not
// to stall a collection. A job still known when it expires fails the upload (fail closed): one already CANCELLED
// before this run, whose timeout can no longer be changed, or a cleanup slower than the wait.
constexpr std::chrono::seconds kBitsJobsGoneTimeout {60};
constexpr std::chrono::milliseconds kBitsJobsGonePollInterval {250};

enum class BitsJobAction
{
    None,  // nothing left to do on the server
    WaitGone,  // already cancelled, BITS may still be cleaning up
    CancelAndWaitGone,
};

// Pure helpers of BITSAgent, exposed for the unit tests

// ACKNOWLEDGED is over (renamed on the server); CANCELLED still has its cleanup to run; every other state is cancelled
BitsJobAction DecideBitsJobAction(BG_JOB_STATE state);

// Whether a job is one ORC created: an upload carrying kOrcBitsJobDescription. Any other job is never touched.
bool IsOrcBitsUploadJob(BG_JOB_TYPE type, const wchar_t* description);

// Only "BITS no longer knows the job" ends the wait: GetJob failing with BG_E_NOT_FOUND. A job found, whatever its
// state (CANCELLED included), is still known; any other failure says nothing and is not taken for "gone".
bool IsBitsJobGone(HRESULT getJobResult);

// What clearing a set of jobs came to
struct BitsJobsClearing
{
    bool everyCancelSucceeded = true;
    size_t jobsStillKnown = 0;  // when the wait ended: found by GetJob, or GetJob failed otherwise
};

// The stored credentials of former runs may be removed only once every former job was cancelled AND BITS no longer
// knows any of them: a cancelled SMB job still deletes its temporary file on the share after Cancel returns, with
// that entry; without it, the cleanup reconnects as the computer account. Otherwise every entry stays in place.
bool MayRemoveStoredCredentials(const BitsJobsClearing& clearing);

// Whether the credential this agent stored may be removed when it is done: only when the listing of ORC's upload
// jobs succeeded and none is still known to BITS. Otherwise it stays: a pending job (one still cleaning up after a
// cancel included) would reconnect as the computer account without it.
bool MayRemoveOwnStoredCredential(bool listingSucceeded, size_t orcJobsStillKnown);

// Whether this run clears the jobs of former runs: once per process, by its first BITS agent, unless
// 'keep_former_jobs'. Later agents of the same run must not cancel the jobs the earlier ones handed to BITS.
bool ShouldClearFormerBitsJobs(bool keepFormerJobs, bool alreadyDecided);

// Whether a BITS job gets the configured credentials (SetCredentials, refused without a 'user'). Over HTTP(S) always,
// unless the scheme is Anonymous (also the default without 'user' and 'password'): without them BITS answers a
// challenge as the job owner. Over SMB BITS ignores them,
// the identity is the session opened in Initialize, so an upload without 'user' (null session) sets none.
bool ShouldSetBitsJobCredentials(OutputSpec::UploadAuthScheme scheme, OutputSpec::BITSMode mode, bool hasUser);

// Whether an upload relies on a stored share credential: BITS over SMB with a 'user'. Its job resumes after DFIR-ORC
// is gone only through that entry, never as the computer account.
bool UsesStoredSmbCredential(const OutputSpec::Upload& upload);

// What replaces such an upload on a host that forbids storing the credential: the same entry as a synchronous copy by
// DFIR-ORC itself (method "filecopy") under the same account, so nothing of it outlives the run.
OutputSpec::Upload MakeSmbCopyFallback(const OutputSpec::Upload& upload);

// Why a BITS upload over SMB with an account becomes a synchronous copy (MakeSmbCopyFallback) instead of a BITS job
enum class SmbCopyFallbackReason
{
    None,
    CredentialStorageDisabled,  // the policy Lsa\DisableDomainCreds forbids storing the credential
    ForeignStoredCredential,  // an entry DFIR-ORC did not create exists for the server, it is never overwritten
};

// For an upload that uses a stored credential (see UsesStoredSmbCredential): the policy wins over the foreign entry,
// it is read once per run, before any entry.
SmbCopyFallbackReason DecideSmbCopyFallback(bool credentialStorageDisabled, bool hasForeignStoredCredential);

// Clears the upload jobs of former runs and their stored credentials as the first BITS agent of a run does (once per
// process, unless 'keep_former_jobs'), for a run whose uploads create no BITS agent.
HRESULT ClearFormerBitsJobs(bool keepFormerJobs);

}  // namespace Orc

#pragma managed(pop)
