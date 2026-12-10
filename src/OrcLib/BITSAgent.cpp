//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#include "stdafx.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <regex>
#include <string_view>

#include <Bits.h>
#include <Winhttp.h>
#include <boost/scope_exit.hpp>

#include "BITSAgent.h"
#include "Network/Http/HttpClient.h"  // SplitHostPort
#include "Network/Smb/SmbStoredCredential.h"
#include "OutputSpec.h"
#include "ParameterCheck.h"
#include "Text/Fmt/GUID.h"
#include "Utils/String.h"

using namespace Orc;

#pragma comment(lib, "BITS.lib")

class CNotifyInterface : public IBackgroundCopyCallback2
{
public:
    // Constructor, Destructor
    CNotifyInterface(
        std::wstring strJobName,
        UploadMessage::Ptr request,
        UploadNotification::ITarget& pNotificationTarget,
        bool bDeleteWhenUploaded,
        const std::wstring& source,
        const std::wstring& destination,
        std::shared_ptr<BitsJobFailure> failure)
        : m_request(request)
        , m_failure(std::move(failure))
        , m_strJobName(strJobName)
        , m_bDeleteWhenUploaded(bDeleteWhenUploaded)
        , m_source(source)
        , m_destination(destination)
        , m_pNotificationTarget(pNotificationTarget) {};

    ~CNotifyInterface() {};

    // IUnknown
    STDMETHOD(QueryInterface)(REFIID riid, LPVOID* ppvObj);
    STDMETHOD_(ULONG, AddRef)();
    STDMETHOD_(ULONG, Release)();

    // IBackgroundCopyCallback methods
    STDMETHOD(JobTransferred)(IBackgroundCopyJob* pJob);
    STDMETHOD(JobError)(IBackgroundCopyJob* pJob, IBackgroundCopyError* pError);
    STDMETHOD(JobModification)(IBackgroundCopyJob* pJob, DWORD dwReserved);
    STDMETHOD(FileTransferred)(IBackgroundCopyJob* pJob, IBackgroundCopyFile* pFile);

private:
    LONG m_lRefCount = 0L;
    LONG m_PendingJobModificationCount = 0L;

    UploadMessage::Ptr m_request;
    std::shared_ptr<BitsJobFailure> m_failure;
    std::wstring m_strJobName;
    std::wstring m_source;
    std::wstring m_destination;
    bool m_bDeleteWhenUploaded = false;

    UploadNotification::ITarget& m_pNotificationTarget;
};

namespace {

// A job that failed to be set up must not linger in the BITS queue, where it would stay suspended until it expires.
void CancelJob(IBackgroundCopyJob& job)
{
    if (HRESULT hr = job.Cancel(); FAILED(hr))
    {
        Log::Debug(L"Failed to cancel the BITS job [{}]", SystemError(hr));
    }
}

// The credential BITS answers a server challenge with. It is copied into NUL-terminated buffers because
// BG_BASIC_CREDENTIALS takes non-const strings; the copies are wiped once BITS holds the credential.
// Kerberos goes as Negotiate: BG_AUTH_SCHEME has no Kerberos value, so Windows picks the protocol itself and a
// server offering Negotiate without a service principal name known to the domain still receives an NTLM response.
HRESULT SetJobCredentials(
    IBackgroundCopyJob2& job,
    OutputSpec::UploadAuthScheme scheme,
    const std::wstring& user,
    const std::wstring& password)
{
    if (user.empty())
    {
        Log::Debug(L"No 'user' to set on the BITS job");
        return E_INVALIDARG;
    }

    BG_AUTH_CREDENTIALS creds {};
    creds.Target = BG_AUTH_TARGET_SERVER;

    switch (scheme)
    {
        case OutputSpec::UploadAuthScheme::Basic:
            creds.Scheme = BG_AUTH_SCHEME_BASIC;
            break;
        case OutputSpec::UploadAuthScheme::NTLM:
            creds.Scheme = BG_AUTH_SCHEME_NTLM;
            break;
        case OutputSpec::UploadAuthScheme::Kerberos:
        case OutputSpec::UploadAuthScheme::Negotiate:
            creds.Scheme = BG_AUTH_SCHEME_NEGOTIATE;
            break;
        default:
            Log::Debug(L"Authentication scheme {} cannot be set on a BITS job", static_cast<int>(scheme));
            return E_INVALIDARG;
    }

    std::vector<wchar_t> userCopy(user.begin(), user.end());
    userCopy.push_back(L'\0');
    std::vector<wchar_t> passwordCopy(password.begin(), password.end());
    passwordCopy.push_back(L'\0');

    creds.Credentials.Basic.UserName = userCopy.data();
    creds.Credentials.Basic.Password = passwordCopy.data();

    const HRESULT hr = job.SetCredentials(&creds);

    SecureZeroMemory(userCopy.data(), userCopy.size() * sizeof(wchar_t));
    SecureZeroMemory(passwordCopy.data(), passwordCopy.size() * sizeof(wchar_t));

    if (FAILED(hr))
    {
        Log::Debug(L"Failed IBackgroundCopyJob2::SetCredentials [{}]", SystemError(hr));
        return hr;
    }

    return S_OK;
}

struct CoTaskMemDeleter
{
    void operator()(void* p) const noexcept { CoTaskMemFree(p); }
};

using CoTaskString = std::unique_ptr<wchar_t, CoTaskMemDeleter>;

// Whether the former runs were already cleared, or deliberately kept, by an earlier BITS agent of this process
std::mutex g_formerJobsLock;
bool g_formerJobsDecided = false;

Result<bool> IsOrcJob(IBackgroundCopyJob& job)
{
    BG_JOB_TYPE type = BG_JOB_TYPE_DOWNLOAD;
    if (HRESULT hr = job.GetType(&type); FAILED(hr))
    {
        Log::Debug(L"Failed to read the type of a BITS job [{}]", SystemError(hr));
        return SystemError(hr);
    }

    wchar_t* rawDescription = nullptr;
    if (HRESULT hr = job.GetDescription(&rawDescription); FAILED(hr))
    {
        Log::Debug(L"Failed to read the description of a BITS job [{}]", SystemError(hr));
        return SystemError(hr);
    }

    CoTaskString description(rawDescription);
    return IsOrcBitsUploadJob(type, description.get());
}

// The upload jobs ORC created in former runs, owned by the current account (EnumJobs without
// BG_JOB_ENUM_ALL_USERS). Fail closed: a job that cannot be read may be one of ORC's, whose stored credential would
// then be deleted under it.
Result<std::vector<GUID>> ListFormerOrcJobs(IBackgroundCopyManager& manager)
{
    Guard::ComPtr<IEnumBackgroundCopyJobs> jobs;
    if (HRESULT hr = manager.EnumJobs(0, &jobs); FAILED(hr))
    {
        Log::Debug(L"Failed IBackgroundCopyManager::EnumJobs [{}]", SystemError(hr));
        return SystemError(hr);
    }

    std::vector<GUID> ids;
    for (;;)
    {
        Guard::ComPtr<IBackgroundCopyJob> job;
        ULONG fetched = 0;
        const HRESULT hr = jobs->Next(1, &job, &fetched);
        if (FAILED(hr))
        {
            Log::Debug(L"Failed IEnumBackgroundCopyJobs::Next [{}]", SystemError(hr));
            return SystemError(hr);
        }

        if (hr == S_FALSE || fetched == 0 || !job)
        {
            break;
        }

        const auto isOrc = IsOrcJob(*job);
        if (isOrc.has_error())
        {
            Log::Debug(L"Failed to tell whether a BITS job is one of DFIR-ORC [{}]", isOrc.error());
            return isOrc.error();
        }

        if (!isOrc.value())
        {
            continue;
        }

        GUID id = {};
        if (HRESULT hrId = job->GetId(&id); FAILED(hrId))
        {
            Log::Debug(L"Failed to read the identifier of a BITS job [{}]", SystemError(hrId));
            return SystemError(hrId);
        }

        ids.push_back(id);
    }

    return ids;
}

// Cancels the job as its state asks (see DecideBitsJobAction). Returns whether BITS may still know it afterwards.
Result<bool> CancelBitsJob(IBackgroundCopyManager& manager, const GUID& id)
{
    Guard::ComPtr<IBackgroundCopyJob> job;
    HRESULT hr = manager.GetJob(id, &job);
    if (IsBitsJobGone(hr))
    {
        return false;
    }

    if (FAILED(hr))
    {
        Log::Debug(L"Failed to get BITS job {} [{}]", id, SystemError(hr));
        return SystemError(hr);
    }

    BG_JOB_STATE state = BG_JOB_STATE_QUEUED;
    if (hr = job->GetState(&state); FAILED(hr))
    {
        Log::Debug(L"Failed to read the state of BITS job {} [{}]", id, SystemError(hr));
        return SystemError(hr);
    }

    if (DecideBitsJobAction(state) != BitsJobAction::CancelAndWaitGone)
    {
        return DecideBitsJobAction(state) == BitsJobAction::WaitGone;
    }

    // A cancelled upload keeps retrying its server-side cleanup for up to 24 h, or the no-progress timeout if
    // shorter: with a timeout of 0, BITS makes one attempt (about 30 s measured) and forgets the job, so a job whose
    // server cannot be reached leaves the queue within kBitsJobsGoneTimeout instead of blocking the next uploads.
    // Consequence: its temporary file ('<name>-{guid}BITS.tmp') may stay on the server. Only effective before the
    // cancel; a failure here does not stop the cancel, the wait still decides.
    if (HRESULT hrTimeout = job->SetNoProgressTimeout(0); FAILED(hrTimeout))
    {
        Log::Debug(L"Failed to set the no-progress timeout of BITS job {} [{}]", id, SystemError(hrTimeout));
    }

    hr = job->Cancel();
    if (SUCCEEDED(hr))
    {
        return true;
    }

    // The job turned CANCELLED or ACKNOWLEDGED meanwhile: decide again from the state it reached
    if (hr == BG_E_INVALID_STATE && SUCCEEDED(job->GetState(&state))
        && DecideBitsJobAction(state) != BitsJobAction::CancelAndWaitGone)
    {
        return DecideBitsJobAction(state) == BitsJobAction::WaitGone;
    }

    Log::Debug(L"Failed to cancel BITS job {} [{}]", id, SystemError(hr));
    return SystemError(hr);
}

// Cancels the jobs, then waits, at most 'timeout', until BITS no longer knows any of them (see IsBitsJobGone).
// 'pendingJob' names one job that failed its cancel or was still known when the wait ended.
BitsJobsClearing ClearBitsJobs(
    IBackgroundCopyManager& manager,
    const std::vector<GUID>& ids,
    std::chrono::milliseconds timeout,
    GUID& pendingJob)
{
    BitsJobsClearing clearing;
    std::vector<GUID> waiting;

    for (const GUID& id : ids)
    {
        const auto mayBeKnown = CancelBitsJob(manager, id);
        if (mayBeKnown.has_error())
        {
            Log::Debug(L"Failed to clear BITS job {} [{}]", id, mayBeKnown.error());
            clearing.everyCancelSucceeded = false;
            pendingJob = id;
            continue;
        }

        if (mayBeKnown.value())
        {
            waiting.push_back(id);
        }
    }

    // Polled: BITS has no notification for a job leaving the queue
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!waiting.empty())
    {
        std::vector<GUID> stillKnown;
        for (const GUID& id : waiting)
        {
            Guard::ComPtr<IBackgroundCopyJob> job;
            const HRESULT hr = manager.GetJob(id, &job);
            if (IsBitsJobGone(hr))
            {
                continue;
            }

            if (FAILED(hr))
            {
                Log::Debug(
                    L"Failed to get BITS job {} while waiting for it to leave the queue [{}]", id, SystemError(hr));
            }

            stillKnown.push_back(id);
        }

        waiting.swap(stillKnown);
        if (waiting.empty() || std::chrono::steady_clock::now() >= deadline)
        {
            break;
        }

        Sleep(static_cast<DWORD>(kBitsJobsGonePollInterval.count()));
    }

    clearing.jobsStillKnown = waiting.size();
    if (!waiting.empty())
    {
        pendingJob = waiting.front();
        Log::Debug(
            L"{} BITS job(s) still known after {} s, among them {}",
            waiting.size(),
            std::chrono::duration_cast<std::chrono::seconds>(timeout).count(),
            pendingJob);
    }

    return clearing;
}

// Clears the upload jobs of former runs, then the credentials ORC stored for them, strictly in that order (see
// MayRemoveStoredCredentials). On any failure the upload is refused and every stored entry stays: the next run
// tries again.
HRESULT ClearFormerRuns(IBackgroundCopyManager& manager)
{
    const auto ids = ListFormerOrcJobs(manager);
    if (ids.has_error())
    {
        Log::Error(L"BITSAgent failed to list the upload jobs of former runs, nothing is uploaded [{}]", ids.error());
        return ToHRESULT(ids.error());
    }

    if (!ids.value().empty())
    {
        Log::Info(L"BITSAgent: clearing {} upload job(s) left by former runs", ids.value().size());
    }

    GUID pendingJob = {};
    const BitsJobsClearing clearing = ClearBitsJobs(manager, ids.value(), kBitsJobsGoneTimeout, pendingJob);
    if (!MayRemoveStoredCredentials(clearing))
    {
        Log::Error(
            L"BITSAgent could not clear the upload job {} of a former run (cancel failed, or still known to BITS after "
            L"{} s): nothing is uploaded and the stored credentials are kept",
            pendingJob,
            kBitsJobsGoneTimeout.count());
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }

    const auto deleted = DeleteOrcSmbCredentials();
    if (deleted.has_error())
    {
        Log::Error(
            L"BITSAgent failed to delete the credentials stored for former uploads, nothing is uploaded [{}]",
            deleted.error());
        return ToHRESULT(deleted.error());
    }

    return S_OK;
}

// Removes the credential stored for 'target' once no upload job of ORC is known to BITS: the share password does not
// stay on the host for nothing. Kept while a job is pending, or when the jobs cannot be listed. A failure is logged
// and does not fail the upload: the next run removes the entry.
void RemoveOwnStoredCredentialIfUnused(IBackgroundCopyManager& manager, const std::wstring& target)
{
    const auto jobs = ListFormerOrcJobs(manager);
    if (jobs.has_error())
    {
        Log::Debug(L"Failed to list the upload jobs, the credential for '{}' is kept [{}]", target, jobs.error());
    }

    const size_t stillKnown = jobs.has_error() ? 0 : jobs.value().size();
    if (!MayRemoveOwnStoredCredential(!jobs.has_error(), stillKnown))
    {
        Log::Debug(L"The stored credential for '{}' is kept for {} pending upload job(s)", target, stillKnown);
        return;
    }

    const auto deleted = DeleteOrcSmbCredential(target);
    if (deleted.has_error())
    {
        Log::Warn(
            L"BITSAgent failed to delete the stored credential for '{}', the next run removes it [{}]",
            target,
            deleted.error());
    }
}

// Fail closed: a job without ORC's description cannot be recognised, hence cleared, by a later run
HRESULT SetJobMarker(IBackgroundCopyJob& job)
{
    const std::wstring description(kOrcBitsJobDescription);
    if (HRESULT hr = job.SetDescription(description.c_str()); FAILED(hr))
    {
        Log::Debug(L"Failed IBackgroundCopyJob::SetDescription [{}]", SystemError(hr));
        return hr;
    }

    return S_OK;
}

// A failed job is cancelled while ORC runs: left in ERROR it would stay in the queue and, once ORC's session is gone,
// could be resumed as the job owner. The no-progress timeout is left as is, unlike CancelBitsJob: the server was just
// reachable, so the normal cleanup should remove the temporary file.
void CancelFailedJob(IBackgroundCopyJob& job, const std::wstring& jobName)
{
    if (HRESULT hr = job.Cancel(); FAILED(hr))
    {
        Log::Debug(L"Failed to cancel the failed BITS job '{}' [{}]", jobName, SystemError(hr));
    }
}

// The error of a failed job: the one the callback recorded, else the one BITS still holds for a job left in ERROR
void LogJobFailure(const BITSJob& job)
{
    if (job.m_failure && job.m_failure->Failed())
    {
        Log::Error(L"Failed BITS job: {} (guid: {})", job.m_failure->Description(), job.m_id);
        return;
    }

    BG_JOB_STATE progress = BG_JOB_STATE_QUEUED;
    if (!job.m_job || FAILED(job.m_job->GetState(&progress)) || progress != BG_JOB_STATE_ERROR)
    {
        return;
    }

    Guard::ComPtr<IBackgroundCopyError> error;
    HRESULT hr = job.m_job->GetError(&error);
    if (FAILED(hr))
    {
        Log::Error(L"Failed to retrieve BITS job error (guid: {}) [{}]", job.m_id, SystemError(hr));
        return;
    }

    wchar_t* rawDescription = nullptr;
    hr = error->GetErrorDescription(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), &rawDescription);
    if (FAILED(hr))
    {
        Log::Error(L"Failed to retrieve BITS job error string (guid: {}) [{}]", job.m_id, SystemError(hr));
        return;
    }

    CoTaskString description(rawDescription);
    Log::Error(L"Failed BITS job: {} (guid: {})", description.get(), job.m_id);
}

HRESULT CreateBitsManager(Guard::ComPtr<IBackgroundCopyManager>& manager)
{
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr))
    {
        Log::Error(L"BITSAgent failed CoInitializeEx [{}]", SystemError(hr));
        return hr;
    }

    hr = CoCreateInstance(
        CLSID_BackgroundCopyManager2_5, NULL, CLSCTX_LOCAL_SERVER, __uuidof(IBackgroundCopyManager), (void**)&manager);
    if (SUCCEEDED(hr))
    {
        return S_OK;
    }

    if (hr != REGDB_E_CLASSNOTREG)
    {
        Log::Error(L"BITSAgent failed to create instance of background copy manager 2.5 [{}]", SystemError(hr));
        return hr;
    }

    // if BITS 2.5 is not registered, we fall back to BITS 2.0 which should mostly be OK
    hr = CoCreateInstance(
        CLSID_BackgroundCopyManager2_0, NULL, CLSCTX_LOCAL_SERVER, __uuidof(IBackgroundCopyManager), (void**)&manager);
    if (FAILED(hr))
    {
        Log::Error(L"BITSAgent failed to create instance of background copy manager 2.0 [{}]", SystemError(hr));
        return hr;
    }

    return S_OK;
}

// Before anything touches the network: the jobs of former runs and their stored credentials, once per process
HRESULT ClearFormerRunsOnce(IBackgroundCopyManager& manager, bool keepFormerJobs)
{
    std::lock_guard<std::mutex> lock(g_formerJobsLock);
    if (ShouldClearFormerBitsJobs(keepFormerJobs, g_formerJobsDecided))
    {
        if (HRESULT hr = ClearFormerRuns(manager); FAILED(hr))
        {
            return hr;
        }
    }
    else if (keepFormerJobs && !g_formerJobsDecided)
    {
        Log::Warn(L"BITSAgent: 'keep_former_jobs' leaves the upload jobs and stored credentials of former runs");
    }

    g_formerJobsDecided = true;
    return S_OK;
}

}  // namespace

void BitsJobFailure::Record(HRESULT error, const std::wstring& description)
{
    std::lock_guard<std::mutex> lock(m_lock);
    m_failed = true;
    m_error = error;
    m_description = description;
}

bool BitsJobFailure::Failed() const
{
    std::lock_guard<std::mutex> lock(m_lock);
    return m_failed;
}

std::wstring BitsJobFailure::Description() const
{
    std::lock_guard<std::mutex> lock(m_lock);
    return fmt::format(L"{} [{}]", m_description, SystemError(m_error));
}

BitsJobAction Orc::DecideBitsJobAction(BG_JOB_STATE state)
{
    switch (state)
    {
        case BG_JOB_STATE_ACKNOWLEDGED:
            return BitsJobAction::None;
        case BG_JOB_STATE_CANCELLED:
            return BitsJobAction::WaitGone;
        default:
            return BitsJobAction::CancelAndWaitGone;
    }
}

bool Orc::IsOrcBitsUploadJob(BG_JOB_TYPE type, const wchar_t* description)
{
    if (type != BG_JOB_TYPE_UPLOAD || description == nullptr)
    {
        return false;
    }

    return kOrcBitsJobDescription == description;
}

bool Orc::IsBitsJobGone(HRESULT getJobResult)
{
    return getJobResult == BG_E_NOT_FOUND;
}

bool Orc::MayRemoveStoredCredentials(const BitsJobsClearing& clearing)
{
    return clearing.everyCancelSucceeded && clearing.jobsStillKnown == 0;
}

bool Orc::MayRemoveOwnStoredCredential(bool listingSucceeded, size_t orcJobsStillKnown)
{
    return listingSucceeded && orcJobsStillKnown == 0;
}

bool Orc::ShouldClearFormerBitsJobs(bool keepFormerJobs, bool alreadyDecided)
{
    return !keepFormerJobs && !alreadyDecided;
}

bool Orc::ShouldSetBitsJobCredentials(OutputSpec::UploadAuthScheme scheme, OutputSpec::BITSMode mode, bool hasUser)
{
    if (scheme == OutputSpec::UploadAuthScheme::Anonymous)
    {
        return false;
    }

    return mode != OutputSpec::BITSMode::SMB || hasUser;
}

bool Orc::UsesStoredSmbCredential(const OutputSpec::Upload& upload)
{
    return upload.Method == OutputSpec::UploadMethod::BITS && upload.bitsMode == OutputSpec::BITSMode::SMB
        && !upload.UserName.empty();
}

OutputSpec::Upload Orc::MakeSmbCopyFallback(const OutputSpec::Upload& upload)
{
    OutputSpec::Upload copy = upload;
    copy.Method = OutputSpec::UploadMethod::FileCopy;
    copy.Mode = OutputSpec::UploadMode::Synchronous;
    return copy;
}

SmbCopyFallbackReason Orc::DecideSmbCopyFallback(bool credentialStorageDisabled, bool hasForeignStoredCredential)
{
    if (credentialStorageDisabled)
    {
        return SmbCopyFallbackReason::CredentialStorageDisabled;
    }

    if (hasForeignStoredCredential)
    {
        return SmbCopyFallbackReason::ForeignStoredCredential;
    }

    return SmbCopyFallbackReason::None;
}

HRESULT Orc::ClearFormerBitsJobs(bool keepFormerJobs)
{
    Guard::ComPtr<IBackgroundCopyManager> manager;
    if (HRESULT hr = CreateBitsManager(manager); FAILED(hr))
    {
        return hr;
    }

    return ClearFormerRunsOnce(*manager, keepFormerJobs);
}

HRESULT BITSAgent::Initialize()
{
    HRESULT hr = E_FAIL;

    if (m_config.Method != OutputSpec::UploadMethod::BITS)
    {
        Log::Error("BITSAgent failed to initialize because of invalid method");
        return E_UNEXPECTED;
    }

    if (hr = CreateBitsManager(m_pbcm); FAILED(hr))
    {
        return hr;
    }

    if (hr = ClearFormerRunsOnce(*m_pbcm, m_config.bitsKeepFormerJobs); FAILED(hr))
    {
        return hr;
    }

    if (m_config.bitsMode != OutputSpec::BITSMode::SMB)
    {
        return S_OK;
    }

    // The SMB job uses the stored credential once ORC's session is gone (after an exit or a reboot), never the
    // computer account. Left in place on exit, removed by the next run (ClearFormerRuns).
    if (!m_config.UserName.empty())
    {
        const std::wstring target = SmbCredentialTargetName(m_config.ServerName);
        const std::wstring user = QualifySmbCredentialUser(m_config.UserName, target);
        const auto stored = StoreSmbCredential(target, user, m_config.Password);
        if (stored.has_error())
        {
            Log::Error(
                L"BITSAgent failed to store the credential of '{}' for '{}', nothing is uploaded [{}]",
                user,
                target,
                stored.error());
            return ToHRESULT(stored.error());
        }

        m_storedCredentialTarget = target;
    }

    // Over SMB, the connection ('net use') also lets the existence check reach the share with the credentials.
    // Always opened: without 'user' and 'password' it is anonymous, never ORC's own identity
    hr = OpenUploadSmbConnection(m_config, L"BITSAgent", m_connection);
    if (FAILED(hr) && m_storedCredentialTarget)
    {
        // No job will be created by this agent: its entry goes unless a job of ORC still needs it
        RemoveOwnStoredCredentialIfUnused(*m_pbcm, *m_storedCredentialTarget);
        m_storedCredentialTarget.reset();
    }

    return hr;
}

HRESULT
BITSAgent::UploadFile(
    const std::wstring& strLocalName,
    const std::wstring& strRemoteName,
    bool bDeleteWhenCopied,
    const UploadMessage::Ptr& request)
{
    HRESULT hr = E_FAIL;

    if (m_pbcm == nullptr)
        return E_POINTER;

    Guard::ComPtr<IBackgroundCopyJob> job;
    GUID JobId;

    // Upload job only support one file transferred at a time
    // we need to create one per file uploaded
    hr = m_pbcm->CreateJob(m_config.JobName.c_str(), BG_JOB_TYPE_UPLOAD, &JobId, &job);
    if (FAILED(hr))
    {
        Log::Error(L"Failed to create job '{}' for background copy [{}]", m_config.JobName, SystemError(hr));
        return hr;
    }

    if (hr = SetJobMarker(*job); FAILED(hr))
    {
        Log::Error(L"Failed to set the description of BITS job '{}' [{}]", m_config.JobName, SystemError(hr));
        CancelJob(*job);
        return hr;
    }

    Guard::ComPtr<IBackgroundCopyJob2> job2;
    hr = job->QueryInterface(IID_IBackgroundCopyJob2, reinterpret_cast<void**>(&job2));
    if (FAILED(hr) || !job2)
    {
        if (SUCCEEDED(hr))
        {
            hr = E_NOINTERFACE;
        }

        Log::Error(L"Failed to retrieve IID_IBackgroundCopyJob2 interface [{}]", SystemError(hr));
        CancelJob(*job);
        return hr;
    }

    // Fail closed: a job without its credentials would answer a server challenge with the identity of its owner
    if (ShouldSetBitsJobCredentials(m_config.AuthScheme, m_config.bitsMode, !m_config.UserName.empty()))
    {
        hr = SetJobCredentials(*job2, m_config.AuthScheme, m_config.UserName, m_config.Password);
        if (FAILED(hr))
        {
            Log::Error(L"Failed to set credentials on BITS job '{}' [{}]", m_config.JobName, SystemError(hr));
            CancelJob(*job);
            return hr;
        }

        Log::Debug("Successfully set the username and password on the BITS job");
    }

    std::wstring strRemotePath = GetRemoteFullPath(strRemoteName);

    if (FAILED(hr = job->AddFile(strRemotePath.c_str(), strLocalName.c_str())))
    {
        Log::Error(L"Failed to add file '{}' to BITS job '{}' [{}]", strLocalName, m_config.JobName, SystemError(hr));
        CancelJob(*job);
        return hr;
    }

    // Fail closed: the callback runs Complete(), without it the job would stay TRANSFERRED and IsComplete would wait
    // on it for nothing
    auto failure = std::make_shared<BitsJobFailure>();
    Guard::ComPtr<IBackgroundCopyCallback2> pNotify = new CNotifyInterface(
        m_config.JobName, request, m_notificationTarget, bDeleteWhenCopied, strLocalName, strRemotePath, failure);
    if (FAILED(hr = job->SetNotifyInterface(pNotify)))
    {
        Log::Error(
            L"Failed to set the notification interface on BITS job '{}' [{}]", m_config.JobName, SystemError(hr));
        CancelJob(*job);
        return hr;
    }

    ULONG ulNotifyFlags = BG_NOTIFY_JOB_TRANSFERRED | BG_NOTIFY_JOB_ERROR;
    if (FAILED(hr = job->SetNotifyFlags(ulNotifyFlags)))
    {
        Log::Error(L"Failed to set the notification flags on BITS job '{}' [{}]", m_config.JobName, SystemError(hr));
        CancelJob(*job);
        return hr;
    }

    if (job2 == nullptr)
    {
        Log::Error("BITS version does not allow for command notification, uploaded file won't be deleted");
    }
    else
    {
        std::wstring strCmdSpec;
        if (FAILED(hr = ExpandFilePath(L"%ComSpec%", strCmdSpec)))
        {
            Log::Error(L"Failed to determine command spec %ComSpec% [{}]", SystemError(hr));
        }
        else
        {
            WCHAR szJobGUID[ORC_MAX_PATH];
            std::wstringstream cmdLine;

            if (!StringFromGUID2(JobId, szJobGUID, ORC_MAX_PATH))
            {
                Log::Error(L"Failed to copy GUID to a string");
                cmdLine << L"\"" << strCmdSpec << L"\" /E:OFF /D /C del \"" << strLocalName << "\"";
            }
            else
            {
                if (bDeleteWhenCopied)
                {
                    cmdLine << L"\"" << strCmdSpec << L"\" /E:OFF /D /C bitsadmin /COMPLETE " << szJobGUID
                            << L" && del \"" << strLocalName << "\"";
                }
                else
                {
                    cmdLine << L"\"" << strCmdSpec << L"\" /E:OFF /D /C bitsadmin /COMPLETE " << szJobGUID;
                }
            }

            if (m_config.bitsMode == OutputSpec::BITSMode::SMB && m_config.bitsDeleteSmbShare.has_value()
                && *m_config.bitsDeleteSmbShare == true)
            {
                Log::Debug(L"Configure NotifyCmd to delete share: {}{}", m_config.ServerName, m_config.RootPath);

                constexpr std::wstring_view forbidden(L";&|()<>*?\"%^");
                if (m_config.ServerName.find_first_of(forbidden) != std::wstring::npos
                    || m_config.RootPath.find_first_of(forbidden) != std::wstring::npos)
                {
                    Log::Warn("Invalid characters in server name or network path");
                }
                else
                {
                    if (!cmdLine.str().empty())
                    {
                        cmdLine << L" & ";
                    }

                    cmdLine << L"net use /del \"\\\\" << m_config.ServerName << m_config.RootPath << L"\"";
                }
            }

            if (FAILED(hr = job2->SetNotifyCmdLine(strCmdSpec.c_str(), cmdLine.str().c_str())))
            {
                Log::Error(L"Failed to SetNotifyCmdLine to delete uploaded files [{}]", SystemError(hr));
            }
            else
            {
                ulNotifyFlags |= BG_NOTIFY_JOB_TRANSFERRED | BG_NOTIFY_JOB_ERROR;
                if (FAILED(hr = job2->SetNotifyFlags(ulNotifyFlags)))
                {
                    Log::Error(L"Failed to SetNotifyFlags to delete uploaded files [{}]", SystemError(hr));
                }
                // We're done, files will be deleted on upload completion
            }
        }
    }

    pNotify.Release();
    m_jobs.push_back(BITSJob {JobId, job, failure});

    if (FAILED(hr = job->Resume()))
    {
        Log::Error(L"Failed to start upload transfer [{}]", SystemError(hr));
    }

    return S_OK;
}

HRESULT BITSAgent::IsComplete(bool bReadyToExit, bool& hasFailure)
{
    hasFailure = false;

    if (m_config.Mode == OutputSpec::UploadMode::Asynchronous && bReadyToExit)
        return S_OK;  // If the agent is ready to exit, let it be!!

    for (const auto& job : m_jobs)
    {
        if (job.m_job)
        {
            BG_JOB_STATE progress = BG_JOB_STATE_QUEUED;

            HRESULT hr = job.m_job->GetState(&progress);
            if (SUCCEEDED(hr))
            {
                switch (progress)
                {
                    case BG_JOB_STATE_QUEUED:
                    case BG_JOB_STATE_CONNECTING:
                    case BG_JOB_STATE_TRANSFERRING:
                    case BG_JOB_STATE_SUSPENDED:
                    case BG_JOB_STATE_TRANSIENT_ERROR:
                    // TRANSFERRED only means the bytes are on the server: the rename and the delete-when-copied
                    // run in the JobTransferred callback (Complete() makes it ACKNOWLEDGED), and over SMB they
                    // need the connection UnInitialize closes
                    case BG_JOB_STATE_TRANSFERRED:
                        // Those status indicate a job "in progress"
                        return S_FALSE;
                    case BG_JOB_STATE_ERROR:
                        // The callback cancels a failed job: ERROR remains when that cancel failed
                        hasFailure = true;
                        break;
                    case BG_JOB_STATE_CANCELLED:
                        // A failed job ends CANCELLED (see JobError): the failure is the one the callback recorded
                        if (job.m_failure && job.m_failure->Failed())
                        {
                            hasFailure = true;
                        }
                        break;
                    case BG_JOB_STATE_ACKNOWLEDGED:
                    default:
                        break;
                }
            }
            else
            {
                Log::Debug("Failed to retrieve BITS job state [{}]", SystemError(hr));
            }
        }
    }

    // Only getting there if all jobs are done
    if (hasFailure)
    {
        for (const auto& job : m_jobs)
        {
            LogJobFailure(job);
        }
    }

    return S_OK;
}

HRESULT BITSAgent::Cancel()
{
    for (auto job : m_jobs)
    {
        if (job.m_job)
        {
            BG_JOB_STATE progress = BG_JOB_STATE_QUEUED;

            if (SUCCEEDED(job.m_job->GetState(&progress)))
            {
                switch (progress)
                {
                    case BG_JOB_STATE_QUEUED:
                    case BG_JOB_STATE_CONNECTING:
                    case BG_JOB_STATE_TRANSFERRING:
                    case BG_JOB_STATE_SUSPENDED:
                    case BG_JOB_STATE_TRANSIENT_ERROR:
                        // Those status indicate a job "in progress"
                        job.m_job->Cancel();
                        break;
                    case BG_JOB_STATE_ERROR:
                    case BG_JOB_STATE_TRANSFERRED:
                    case BG_JOB_STATE_ACKNOWLEDGED:
                    case BG_JOB_STATE_CANCELLED:
                        // Thos status indicate a job "complete": either on error or transfered --> nothing to
                        // cancel here...
                    default:
                        break;
                }
            }
        }
    }
    return S_OK;
}

HRESULT BITSAgent::UnInitialize()
{
    HRESULT hr = S_OK;

    // An anonymous SMB upload has no stored credential: once the session is closed, a job still known to BITS would
    // reconnect as the job owner (the computer account for SYSTEM). Its jobs end while the session is up.
    const bool anonymousSmb = m_config.bitsMode == OutputSpec::BITSMode::SMB && m_config.UserName.empty();
    if (anonymousSmb && m_pbcm && !m_jobs.empty())
    {
        std::vector<GUID> ids;
        for (const auto& job : m_jobs)
        {
            ids.push_back(job.m_id);
        }

        GUID pendingJob = {};
        const BitsJobsClearing clearing = ClearBitsJobs(*m_pbcm, ids, kBitsJobsGoneTimeout, pendingJob);
        if (!clearing.everyCancelSucceeded || clearing.jobsStillKnown != 0)
        {
            Log::Error(
                L"BITSAgent could not end the anonymous SMB upload job {} before closing its session (cancel failed, "
                L"or still known to BITS after {} s): it may reconnect as the account running DFIR-ORC",
                pendingJob,
                kBitsJobsGoneTimeout.count());
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
    }

    // Kept only while an upload job of ORC is pending (this agent's or another's), to resume it after a reboot
    if (m_storedCredentialTarget && m_pbcm)
    {
        RemoveOwnStoredCredentialIfUnused(*m_pbcm, *m_storedCredentialTarget);
        m_storedCredentialTarget.reset();
    }

    m_connection.Close();
    return hr;
}

#pragma comment(lib, "winhttp.lib")

Result<DWORD>
Orc::SelectHttpAuthScheme(OutputSpec::UploadAuthScheme configured, bool hasCredentials, DWORD offeredSchemes)
{
    if (configured == OutputSpec::UploadAuthScheme::Anonymous || !hasCredentials)
    {
        Log::Debug("Server requires authentication but none is configured (offered schemes: {:#x})", offeredSchemes);
        return std::errc::permission_denied;
    }

    // Kerberos is answered as Negotiate, as for the BITS job (see UploadFile): a Windows limitation, see the
    // declaration. 'Kerberos' does not keep a server offering Negotiate from receiving an NTLM response.
    DWORD scheme = 0;
    switch (configured)
    {
        case OutputSpec::UploadAuthScheme::Basic:
            scheme = WINHTTP_AUTH_SCHEME_BASIC;
            break;
        case OutputSpec::UploadAuthScheme::NTLM:
            scheme = WINHTTP_AUTH_SCHEME_NTLM;
            break;
        case OutputSpec::UploadAuthScheme::Kerberos:
        case OutputSpec::UploadAuthScheme::Negotiate:
            scheme = WINHTTP_AUTH_SCHEME_NEGOTIATE;
            break;
        default:
            Log::Debug(
                "Configured authentication scheme {} cannot answer a WinHTTP challenge", static_cast<int>(configured));
            return std::errc::not_supported;
    }

    if ((offeredSchemes & scheme) == 0)
    {
        Log::Debug(
            "Server does not offer the configured authentication scheme (configured: {:#x}, offered: {:#x})",
            scheme,
            offeredSchemes);
        return std::errc::permission_denied;
    }

    return scheme;
}

// 200: S_OK with the remote size. 404: S_FALSE, no remote copy. Anything else, or no answer: a failed HRESULT, which
// the caller (GetRemoteOutputFileInformations) logs before collecting the set anyway.
HRESULT BITSAgent::CheckFileUploadOverHttp(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize)
{
    HRESULT hr = E_FAIL;

    std::wstring strRemotePath = GetRemotePath(strRemoteName);

    // WinHttpConnect takes the port apart from the host name: "host:8080" as a server name is E_INVALIDARG. Without
    // a port, INTERNET_DEFAULT_PORT lets WinHTTP pick 80 or 443 from the request's WINHTTP_FLAG_SECURE.
    const auto hostPort = SplitHostPort(m_config.ServerName, INTERNET_DEFAULT_PORT);
    if (hostPort.has_error())
    {
        Log::Debug(L"Failed to split host and port of '{}' [{}]", m_config.ServerName, hostPort.error());
        return ToHRESULT(hostPort.error());
    }

    // Use WinHttpOpen to obtain a session handle.
    HINTERNET hSession = WinHttpOpen(
        L"WinHTTP Program/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (hSession == NULL)
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(L"Failed WinHttpOpen on '{}' [{}]", m_config.ServerName, SystemError(hr));
        return hr;
    }
    BOOST_SCOPE_EXIT((&hSession)) { WinHttpCloseHandle(hSession); }
    BOOST_SCOPE_EXIT_END;

    // Specify an HTTP server.
    HINTERNET hConnect = WinHttpConnect(hSession, hostPort.value().host.c_str(), hostPort.value().port, 0);
    if (hConnect == NULL)
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(L"Failed WinHttpConnect on '{}' [{}]", m_config.ServerName, SystemError(hr));
        return hr;
    }
    BOOST_SCOPE_EXIT((&hConnect)) { WinHttpCloseHandle(hConnect); }
    BOOST_SCOPE_EXIT_END;

    // Create an HTTP Request handle.
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect,
        L"HEAD",
        strRemotePath.c_str(),
        NULL,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        m_config.bitsMode == OutputSpec::BITSMode::HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (hRequest == NULL)
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(L"Failed to open request to {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
        return hr;
    }
    BOOST_SCOPE_EXIT((&hRequest)) { WinHttpCloseHandle(hRequest); }
    BOOST_SCOPE_EXIT_END;

    // Never the identity ORC runs under: without this policy WinHTTP answers a Negotiate/NTLM challenge from a host it
    // takes for intranet with the default credentials (the computer account for SYSTEM), before the configured ones
    // are even considered. Fail closed when it cannot be set.
    DWORD autoLogonPolicy = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    if (!WinHttpSetOption(hRequest, WINHTTP_OPTION_AUTOLOGON_POLICY, &autoLogonPolicy, sizeof(autoLogonPolicy)))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(
            L"Failed to set the auto-logon policy for {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
        return hr;
    }

    // Send a Request.
    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(
            L"Failed to send status request for {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
        return hr;
    }

    // Place additional code here.
    if (!WinHttpReceiveResponse(hRequest, NULL))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(L"Failed to receive response to {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
        return hr;
    }

    DWORD dwStatusCode = 0L;
    DWORD dwHeaderSize = sizeof(dwStatusCode);
    if (!WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &dwStatusCode,
            &dwHeaderSize,
            WINHTTP_NO_HEADER_INDEX))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        Log::Debug(L"Failed to query status code {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
        return hr;
    }

    if (dwStatusCode == 401)
    {
        DWORD dwSupportedSchemes = 0L;
        DWORD dwFirstScheme = 0L;
        DWORD dwTarget = 0L;

        if (!WinHttpQueryAuthSchemes(hRequest, &dwSupportedSchemes, &dwFirstScheme, &dwTarget))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(
                L"Failed to query authentication schemes of {}/{} [{}]",
                m_config.ServerName,
                strRemotePath,
                SystemError(hr));
            return hr;
        }

        auto selectedScheme = SelectHttpAuthScheme(m_config.AuthScheme, !m_config.UserName.empty(), dwSupportedSchemes);
        if (selectedScheme.has_error())
        {
            Log::Debug(
                L"No authentication scheme to answer {}/{} with [{}]",
                m_config.ServerName,
                strRemotePath,
                selectedScheme.error());
            return ToHRESULT(selectedScheme.error());
        }

        if (!WinHttpSetCredentials(
                hRequest, dwTarget, selectedScheme.value(), m_config.UserName.c_str(), m_config.Password.c_str(), NULL))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(
                L"Failed WinHttpSetCredentials with {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
            return hr;
        }

        // Send a Request.
        if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(L"Failed WinHttpSendRequest on {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
            return hr;
        }

        // Place additional code here.
        if (!WinHttpReceiveResponse(hRequest, NULL))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(
                L"Failed to receive response to {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
            return hr;
        }

        if (!WinHttpQueryHeaders(
                hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &dwStatusCode,
                &dwHeaderSize,
                WINHTTP_NO_HEADER_INDEX))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(L"Failed to query status code {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
            return hr;
        }
    }

    if (dwStatusCode == 200)
    {
        // Read as text: WINHTTP_QUERY_FLAG_NUMBER yields a 32-bit value, which cannot state the size of an
        // archive of 4 GiB or more, and WINHTTP_QUERY_FLAG_NUMBER64 is not available on every supported OS.
        std::array<wchar_t, 32> storage {};
        dwHeaderSize = static_cast<DWORD>(storage.size() * sizeof(wchar_t));
        if (!WinHttpQueryHeaders(
                hRequest,
                WINHTTP_QUERY_CONTENT_LENGTH,
                WINHTTP_HEADER_NAME_BY_INDEX,
                storage.data(),
                &dwHeaderSize,
                WINHTTP_NO_HEADER_INDEX))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            Log::Debug(
                L"Failed to query content length {}/{} [{}]", m_config.ServerName, strRemotePath, SystemError(hr));
            return hr;
        }

        // Digits only and no overflow: anything else (empty, a sign, a space, a digit run past 64 bits) is
        // refused rather than turned into a number, so an unreadable size cannot pass for a small one and
        // make repeat="Once" re-upload a complete archive.
        // WinHttpQueryHeaders reports the byte count it wrote, so the view spans what the API filled rather
        // than trusting a terminator; clamping it to the array keeps a length the API did not write from
        // being read even if the call ever reports more than it was given.
        const std::wstring_view contentLength(
            storage.data(), (std::min)(static_cast<size_t>(dwHeaderSize) / sizeof(wchar_t), storage.size()));
        const std::optional<uint64_t> value = ParseDecimalDigits(contentLength);
        if (!value.has_value())
        {
            Log::Debug(L"Invalid content length '{}' for {}/{}", contentLength, m_config.ServerName, strRemotePath);
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        fileSize = *value;
    }
    else if (dwStatusCode == 404)
    {
        return S_FALSE;
    }
    else
    {
        // TODO: add support for generic code (5xx, 4xx, 2xx...)
        Log::Debug("Failed to check remote file using BITS http client (code: {})", dwStatusCode);
        return E_FAIL;
    }

    return S_OK;
}

HRESULT BITSAgent::CheckFileUploadOverSMB(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize)
{
    std::wstring strFullPath = GetRemoteFullPath(strRemoteName);

    WIN32_FILE_ATTRIBUTE_DATA fileData;
    if (!GetFileAttributesEx(strFullPath.c_str(), GetFileExInfoStandard, &fileData))
    {
        if (GetLastError() == ERROR_FILE_NOT_FOUND)
            return S_FALSE;

        return HRESULT_FROM_WIN32(GetLastError());
    }
    else
    {
        fileSize = (static_cast<uint64_t>(fileData.nFileSizeHigh) << 32) | fileData.nFileSizeLow;
    }

    return S_OK;
}

HRESULT BITSAgent::CheckCompatibleVersion()
{

    Guard::ComPtr<IBackgroundCopyManager> pbcm;

    if (SUCCEEDED(pbcm.CoCreateInstance(CLSID_BackgroundCopyManager3_0, NULL, CLSCTX_LOCAL_SERVER)))
        return S_OK;
    if (SUCCEEDED(pbcm.CoCreateInstance(CLSID_BackgroundCopyManager2_5, NULL, CLSCTX_LOCAL_SERVER)))
        return S_OK;
    if (SUCCEEDED(pbcm.CoCreateInstance(CLSID_BackgroundCopyManager2_0, NULL, CLSCTX_LOCAL_SERVER)))
        return S_OK;

    return E_FAIL;
}

std::wstring BITSAgent::GetRemoteFullPath(const std::wstring& strRemoteName)
{
    std::wstringstream stream;
    switch (m_config.bitsMode)
    {
        case OutputSpec::BITSMode::HTTP:
            stream << L"http://" << m_config.ServerName << m_config.RootPath << L"/" << strRemoteName;
            break;
        case OutputSpec::BITSMode::HTTPS:
            stream << L"https://" << m_config.ServerName << m_config.RootPath << L"/" << strRemoteName;
            break;
        case OutputSpec::BITSMode::SMB:
            stream << L"\\\\" << m_config.ServerName << m_config.RootPath << L"\\" << strRemoteName;
            break;
    }
    return stream.str();
}

std::wstring BITSAgent::GetRemotePath(const std::wstring& strRemoteName)
{
    std::wstringstream stream;
    switch (m_config.bitsMode)
    {
        case OutputSpec::BITSMode::HTTP:
            stream << m_config.RootPath << L"/" << strRemoteName;
            break;
        case OutputSpec::BITSMode::HTTPS:
            stream << m_config.RootPath << L"/" << strRemoteName;
            break;
        case OutputSpec::BITSMode::SMB:
            stream << m_config.RootPath << L"\\" << strRemoteName;
            break;
    }
    return stream.str();
}

HRESULT BITSAgent::CheckFileUpload(const std::wstring& strRemoteName, std::optional<uint64_t>& fileSize)
{
    HRESULT hr = E_FAIL;

    switch (m_config.bitsMode)
    {
        case OutputSpec::BITSMode::HTTP:
        case OutputSpec::BITSMode::HTTPS:
            hr = CheckFileUploadOverHttp(strRemoteName, fileSize);
            if (FAILED(hr))
            {
                Log::Debug("Failed to check file status over http [{}]", SystemError(hr));
                return hr;
            }
            break;
        case OutputSpec::BITSMode::SMB:
            hr = CheckFileUploadOverSMB(strRemoteName, fileSize);
            if (FAILED(hr))
            {
                Log::Debug("Failed to check file status over smb [{}]", SystemError(hr));
                return hr;
            }
            break;
        default:
            Log::Critical(L"Invalid BITS Mode {}", static_cast<size_t>(m_config.bitsMode));
            break;
    }

    return hr;
}

BITSAgent::~BITSAgent()
{
    m_pbcm = nullptr;
}

//
// Notification interface
//
constexpr auto TWO_GB = 2LU * 1024 * 1024 * 1024;  // 2GB

HRESULT CNotifyInterface::QueryInterface(REFIID riid, LPVOID* ppvObj)
{
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IBackgroundCopyCallback)
        || riid == __uuidof(IBackgroundCopyCallback2))
    {
        *ppvObj = this;
    }
    else
    {
        *ppvObj = NULL;
        return E_NOINTERFACE;
    }

    AddRef();
    return NOERROR;
}

ULONG CNotifyInterface::AddRef()
{
    return InterlockedIncrement(&m_lRefCount);
}

ULONG CNotifyInterface::Release()
{
    ULONG ulCount = InterlockedDecrement(&m_lRefCount);

    if (0 == ulCount)
    {
        delete this;
    }

    return ulCount;
}

HRESULT CNotifyInterface::JobTransferred(IBackgroundCopyJob* pJob)
{
    HRESULT hr;

    // Add logic that will not block the callback thread. If you need to perform
    // extensive logic at this time, consider creating a separate thread to perform
    // the work.
    // Fail closed: a job whose Complete() failed (BITS could not rename the temporary file, see the Remarks of
    // IBackgroundCopyJob::Complete) stays TRANSFERRED, which IsComplete now waits on; cancelling it ends that wait
    // and the failure notification carries the error
    hr = pJob->Complete();
    if (FAILED(hr))
    {
        Log::Error(L"Failed to complete BITS job '{}' for '{}' [{}]", m_strJobName, m_source, SystemError(hr));
        m_failure->Record(hr, L"Failed to complete the BITS job (rename of the uploaded file)");

        if (HRESULT hrCancel = pJob->Cancel(); FAILED(hrCancel))
        {
            Log::Debug(L"Failed to cancel BITS job '{}' [{}]", m_strJobName, SystemError(hrCancel));
        }

        auto notify = UploadNotification::MakeFailureNotification(
            m_request,
            UploadNotification::Type::UploadComplete,
            m_source,
            m_destination,
            hr,
            L"Failed to complete the BITS job (rename of the uploaded file)");
        Concurrency::send(m_pNotificationTarget, notify);
        return S_OK;
    }

    if (m_bDeleteWhenUploaded && !m_source.empty())
    {
        if (!DeleteFile(m_source.c_str()))
        {
            if (GetLastError() != ERROR_FILE_NOT_FOUND)
            {
                auto notify = UploadNotification::MakeFailureNotification(
                    m_request,
                    UploadNotification::Type::UploadComplete,
                    m_source,
                    m_destination,
                    HRESULT_FROM_WIN32(GetLastError()),
                    L"Failed to delete uploaded file on completion");
                Concurrency::send(m_pNotificationTarget, notify);
            }
        }
    }
    auto notify = UploadNotification::MakeSuccessNotification(
        m_request, UploadNotification::Type::UploadComplete, m_source, m_destination);
    Concurrency::send(m_pNotificationTarget, notify);

    // If you do not return S_OK, BITS continues to call this callback.
    return S_OK;
}

HRESULT CNotifyInterface::JobError(IBackgroundCopyJob* pJob, IBackgroundCopyError* pError)
{
    HRESULT hr;
    BG_FILE_PROGRESS Progress;
    BG_ERROR_CONTEXT Context;
    HRESULT ErrorCode = S_OK;
    WCHAR* pszJobName = NULL;
    WCHAR* pszErrorDescription = NULL;
    BOOL IsError = TRUE;

    // Use pJob and pError to retrieve information of interest. For example,
    // if the job is an upload reply, call the IBackgroundCopyError::GetError method
    // to determine the context in which the job failed. If the context is
    // BG_JOB_CONTEXT_REMOTE_APPLICATION, the server application that received the
    // upload file failed.

    hr = pError->GetError(&Context, &ErrorCode);
    if (FAILED(hr))
    {
        Log::Debug("Failed to retrieve BITS job error [{}]", SystemError(hr));
        m_failure->Record(E_FAIL, L"Unknown job error");

        // BEWARE: this was a missing code and return statement. Before it continued to last 'return S_OK' without
        // any notification.
        auto notify = UploadNotification::MakeFailureNotification(
            m_request, UploadNotification::Type::UploadComplete, m_source, m_destination, E_FAIL, L"Unknown job error");
        Concurrency::send(m_pNotificationTarget, notify);
        CancelFailedJob(*pJob, m_strJobName);
        return S_OK;
    }

    // If the proxy or server does not support the Content-Range header or if
    // antivirus software removes the range requests, BITS returns BG_E_INSUFFICIENT_RANGE_SUPPORT.
    // This implementation tries to switch the job to foreground priority, so
    // the content has a better chance of being successfully downloaded.
    if (BG_E_INSUFFICIENT_RANGE_SUPPORT == ErrorCode)
    {
        Guard::ComPtr<IBackgroundCopyFile> pFile;

        hr = pError->GetFile(&pFile);
        hr = pFile->GetProgress(&Progress);
        if (BG_SIZE_UNKNOWN == Progress.BytesTotal)
        {
            // The content is dynamic, do not change priority. Handle as an error.
            auto notify = UploadNotification::MakeFailureNotification(
                m_request,
                UploadNotification::Type::UploadComplete,
                m_source,
                m_destination,
                HRESULT_FROM_WIN32(GetLastError()),
                L"Failed to set ranges for uploaded file");
            Concurrency::send(m_pNotificationTarget, notify);
        }
        else if (Progress.BytesTotal > TWO_GB)
        {
            // BITS does not use range requests if the content is less than 2 GB.
            // However, if the content is greater than 2 GB, BITS
            // uses 2 GB ranges to download the file, so switching to foreground
            // priority will not help.
            auto notify = UploadNotification::MakeFailureNotification(
                m_request,
                UploadNotification::Type::UploadComplete,
                m_source,
                m_destination,
                HRESULT_FROM_WIN32(GetLastError()),
                L"File is more than 2GB, resume fails");
            Concurrency::send(m_pNotificationTarget, notify);
        }
        else
        {
            Log::Debug(L"Background upload failed, switching to foreground priority");
            hr = pJob->SetPriority(BG_JOB_PRIORITY_FOREGROUND);
            hr = pJob->Resume();
            IsError = FALSE;
        }
    }

    if (TRUE == IsError)
    {
        hr = pError->GetErrorDescription(LANGIDFROMLCID(GetThreadLocale()), &pszErrorDescription);
        if (FAILED(hr))
        {
            Log::Debug("Failed to retrieve error description [{}]", hr);
        }

        const std::wstring description = pszErrorDescription ? pszErrorDescription : L"Unknown error";
        if (pszErrorDescription)
        {
            CoTaskMemFree(pszErrorDescription);
        }

        // Recorded before the cancel: the job then ends CANCELLED, which IsComplete reports as this failure
        m_failure->Record(ErrorCode, description);

        auto notify = UploadNotification::MakeFailureNotification(
            m_request, UploadNotification::Type::UploadComplete, m_source, m_destination, ErrorCode, description);
        Concurrency::send(m_pNotificationTarget, notify);

        CancelFailedJob(*pJob, m_strJobName);
    }

    // If you do not return S_OK, BITS continues to call this callback.
    return S_OK;
}

HRESULT CNotifyInterface::JobModification(IBackgroundCopyJob* pJob, DWORD dwReserved)
{
    DBG_UNREFERENCED_PARAMETER(dwReserved);
    HRESULT hr = E_FAIL;
    WCHAR* pszJobName = NULL;
    BG_JOB_PROGRESS Progress;
    BG_JOB_STATE State;

    ZeroMemory(&Progress, sizeof(BG_JOB_PROGRESS));

    // If you are already processing a callback, ignore this notification.
    if (InterlockedCompareExchange(&m_PendingJobModificationCount, 1, 0) == 1)
    {
        return S_OK;
    }

    hr = pJob->GetDisplayName(&pszJobName);
    if (SUCCEEDED(hr))
    {
        hr = pJob->GetProgress(&Progress);
        if (SUCCEEDED(hr))
        {
            hr = pJob->GetState(&State);
            if (SUCCEEDED(hr))
            {
                // Do something with the progress and state information.
                // BITS generates a high volume of modification
                // callbacks. Use this callback with discretion. Consider creating a timer and
                // polling for state and progress information.
            }
        }
        CoTaskMemFree(pszJobName);
    }

    InterlockedExchange(&m_PendingJobModificationCount, 0);
    return S_OK;
}

HRESULT CNotifyInterface::FileTransferred(IBackgroundCopyJob* pJob, IBackgroundCopyFile* pFile)
{
    DBG_UNREFERENCED_PARAMETER(pJob);
    HRESULT hr = S_OK;
    Guard::ComPtr<IBackgroundCopyFile3> pFile3;

    hr = pFile->QueryInterface(__uuidof(IBackgroundCopyFile3), (void**)&pFile3);
    if (SUCCEEDED(hr))
    {
        // Add code to validate downloaded content and set IsValid.

        hr = pFile3->SetValidationState(TRUE);
        if (FAILED(hr))
        {
            // Handle error
        }
    }
    else
    {
        Log::Debug("Failed handling FileTransferred notification [{}]", SystemError(hr));
    }

    return S_OK;
}
