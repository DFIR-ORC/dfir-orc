//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "BITSAgent.h"
#include "OutputSpec.h"
#include "Network/Smb/SmbStoredCredential.h"
#include "Configuration/ConfigFile.h"
#include "Configuration/ConfigFile_Common.h"
#include "Configuration/ConfigFileReader.h"
#include "MemoryStream.h"

#include <wincred.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace Orc::Test {

// Pure decisions of the clearing of former BITS jobs (#133): no BITS job is created here
TEST_CLASS(BitsFormerJobsTest)
{
public:
    // Only a finished job is left alone; a cancelled one still deletes its temporary file on the server
    TEST_METHOD(EveryStateButAcknowledgedAndCancelledIsCancelled)
    {
        Assert::IsTrue(DecideBitsJobAction(BG_JOB_STATE_ACKNOWLEDGED) == BitsJobAction::None);
        Assert::IsTrue(DecideBitsJobAction(BG_JOB_STATE_CANCELLED) == BitsJobAction::WaitGone);

        const BG_JOB_STATE cancelled[] = {
            BG_JOB_STATE_QUEUED,
            BG_JOB_STATE_CONNECTING,
            BG_JOB_STATE_TRANSFERRING,
            BG_JOB_STATE_SUSPENDED,
            BG_JOB_STATE_ERROR,
            BG_JOB_STATE_TRANSIENT_ERROR,
            BG_JOB_STATE_TRANSFERRED};
        for (const BG_JOB_STATE state : cancelled)
        {
            Assert::IsTrue(DecideBitsJobAction(state) == BitsJobAction::CancelAndWaitGone);
        }
    }

    TEST_METHOD(OnlyAnUploadWithTheMarkerIsOrcs)
    {
        Assert::IsTrue(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD, L"DFIR-ORC upload"));

        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_DOWNLOAD, L"DFIR-ORC upload"));
        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD_REPLY, L"DFIR-ORC upload"));
        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD, L""));
        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD, nullptr));
        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD, L"dfir-orc upload"));
        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD, L"DFIR-ORC upload "));
        Assert::IsFalse(IsOrcBitsUploadJob(BG_JOB_TYPE_UPLOAD, L"DFIR-ORC"));
    }

    // CANCELLED is not gone: only BG_E_NOT_FOUND ends the wait
    TEST_METHOD(OnlyNotFoundMeansGone)
    {
        Assert::IsTrue(IsBitsJobGone(BG_E_NOT_FOUND));

        Assert::IsFalse(IsBitsJobGone(S_OK));
        Assert::IsFalse(IsBitsJobGone(E_ACCESSDENIED));
        Assert::IsFalse(IsBitsJobGone(E_FAIL));
        Assert::IsFalse(IsBitsJobGone(HRESULT_FROM_WIN32(ERROR_NOT_FOUND)));
    }

    // The stored entries go only after every former job was cancelled AND is gone
    TEST_METHOD(StoredCredentialsAreRemovedOnlyOnceEveryJobIsGone)
    {
        BitsJobsClearing clearing;
        Assert::IsTrue(MayRemoveStoredCredentials(clearing));

        clearing.jobsStillKnown = 1;
        Assert::IsFalse(MayRemoveStoredCredentials(clearing), L"a job still known (wait expired) keeps the entries");

        clearing.jobsStillKnown = 0;
        clearing.everyCancelSucceeded = false;
        Assert::IsFalse(MayRemoveStoredCredentials(clearing), L"a failed cancel keeps the entries");

        clearing.jobsStillKnown = 3;
        Assert::IsFalse(MayRemoveStoredCredentials(clearing));
    }

    // At exit the agent's own entry goes only when the listing worked and no job of ORC is left
    TEST_METHOD(OwnStoredCredentialIsRemovedOnlyWithoutPendingJob)
    {
        Assert::IsTrue(MayRemoveOwnStoredCredential(true, 0));

        Assert::IsFalse(MayRemoveOwnStoredCredential(true, 1), L"a pending job keeps the entry");
        Assert::IsFalse(MayRemoveOwnStoredCredential(true, 5));
        Assert::IsFalse(MayRemoveOwnStoredCredential(false, 0), L"a failed listing keeps the entry");
        Assert::IsFalse(MayRemoveOwnStoredCredential(false, 2));
    }

    TEST_METHOD(FormerJobsAreClearedOncePerProcessUnlessKept)
    {
        Assert::IsTrue(ShouldClearFormerBitsJobs(false, false));

        Assert::IsFalse(ShouldClearFormerBitsJobs(true, false), L"keep_former_jobs skips the clearing");
        Assert::IsFalse(ShouldClearFormerBitsJobs(false, true), L"a later agent keeps the jobs of this run");
        Assert::IsFalse(ShouldClearFormerBitsJobs(true, true));
    }

    // An anonymous upload over SMB was refused at SetCredentials (no 'user') while its null session was open
    TEST_METHOD(JobCredentialsAreSetUnlessAnonymous)
    {
        using Scheme = OutputSpec::UploadAuthScheme;
        using Mode = OutputSpec::BITSMode;

        Assert::IsTrue(ShouldSetBitsJobCredentials(Scheme::Negotiate, Mode::HTTP, false), L"HTTP fails closed");
        Assert::IsTrue(ShouldSetBitsJobCredentials(Scheme::NTLM, Mode::HTTPS, true));
        Assert::IsTrue(ShouldSetBitsJobCredentials(Scheme::Negotiate, Mode::SMB, true));

        Assert::IsFalse(ShouldSetBitsJobCredentials(Scheme::Negotiate, Mode::SMB, false), L"SMB null session");
        Assert::IsFalse(ShouldSetBitsJobCredentials(Scheme::Kerberos, Mode::SMB, false));
        Assert::IsFalse(ShouldSetBitsJobCredentials(Scheme::Anonymous, Mode::HTTP, false));
        Assert::IsFalse(ShouldSetBitsJobCredentials(Scheme::Anonymous, Mode::SMB, true));
    }

    TEST_METHOD(BoundsAreSane)
    {
        Assert::IsTrue(kBitsJobsGoneTimeout == std::chrono::seconds(60));
        Assert::IsTrue(kBitsJobsGonePollInterval < kBitsJobsGoneTimeout);
        Assert::IsTrue(kBitsJobsGonePollInterval.count() > 0);
    }
};

// Pure helpers of the stored SMB credential: nothing is written to the Credential Manager here
TEST_CLASS(SmbStoredCredentialTest)
{
public:
    // The target is the host of '\\' + ServerName + RootPath, as BITSAgent::GetRemoteFullPath builds it
    TEST_METHOD(TargetIsTheHostOfTheUncPath)
    {
        Assert::AreEqual(std::wstring(L"fs.corp.example"), SmbCredentialTargetName(L"fs.corp.example"));
        Assert::AreEqual(std::wstring(L"192.168.1.10"), SmbCredentialTargetName(L"192.168.1.10"));
        Assert::AreEqual(std::wstring(L"server"), SmbCredentialTargetName(L"server/share/dir"));
        Assert::AreEqual(std::wstring(L"server"), SmbCredentialTargetName(L"server\\share"));
        Assert::AreEqual(std::wstring(), SmbCredentialTargetName(L""));
        Assert::AreEqual(std::wstring(), SmbCredentialTargetName(L"/share"));
    }

    // A bare user name fails with 0x80070520 once stored: it is qualified with the server
    TEST_METHOD(BareUserIsQualifiedWithTheServer)
    {
        Assert::AreEqual(std::wstring(L"server\\orcupload"), QualifySmbCredentialUser(L"orcupload", L"server"));
        Assert::AreEqual(
            std::wstring(L"192.168.1.10\\orcupload"), QualifySmbCredentialUser(L"orcupload", L"192.168.1.10"));
    }

    TEST_METHOD(QualifiedUserIsKept)
    {
        Assert::AreEqual(std::wstring(L"ORCTEST\\orcupload"), QualifySmbCredentialUser(L"ORCTEST\\orcupload", L"srv"));
        Assert::AreEqual(
            std::wstring(L"orcupload@orctest.local"), QualifySmbCredentialUser(L"orcupload@orctest.local", L"srv"));
    }

    TEST_METHOD(OnlyADomainPasswordWithTheMarkerIsOrcs)
    {
        Assert::IsTrue(IsOrcStoredCredential(CRED_TYPE_DOMAIN_PASSWORD, L"DFIR-ORC upload"));

        Assert::IsFalse(IsOrcStoredCredential(CRED_TYPE_GENERIC, L"DFIR-ORC upload"));
        Assert::IsFalse(IsOrcStoredCredential(CRED_TYPE_DOMAIN_PASSWORD, nullptr));
        Assert::IsFalse(IsOrcStoredCredential(CRED_TYPE_DOMAIN_PASSWORD, L""));
        Assert::IsFalse(IsOrcStoredCredential(CRED_TYPE_DOMAIN_PASSWORD, L"Saved by cmdkey"));
    }

    // An entry ORC did not create is never overwritten
    TEST_METHOD(OnlyAMissingOrAnOrcEntryIsReplaced)
    {
        Assert::IsTrue(MayReplaceStoredCredential(std::nullopt));
        Assert::IsTrue(MayReplaceStoredCredential(true));
        Assert::IsFalse(MayReplaceStoredCredential(false));
    }
};

// keep_former_jobs on <upload>, read through the real schema
TEST_CLASS(UploadKeepFormerJobsTest)
{
private:
    static HRESULT ReadInlineUpload(const std::string& xmlUtf8, OutputSpec::Upload& upload)
    {
        ConfigItem root;
        root.strName = L"dfir-orc";
        root.Flags = ConfigItem::MANDATORY;
        root.dwIndex = 0L;
        root.Status = ConfigItem::MISSING;

        HRESULT hr = Orc::Config::Common::upload(root, 0);
        if (FAILED(hr))
        {
            return hr;
        }

        auto stream = std::make_shared<MemoryStream>();
        hr = stream->OpenForReadOnly(const_cast<char*>(xmlUtf8.data()), xmlUtf8.size());
        if (FAILED(hr))
        {
            return hr;
        }

        ConfigFileReader reader;
        hr = reader.ReadConfig(stream, root);
        if (FAILED(hr))
        {
            return hr;
        }

        return upload.Configure(root.SubItems[0]);
    }

    static std::string MakeUploadXml(const std::string& method, const std::string& server, const std::string& extra)
    {
        return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
               "<dfir-orc>\n"
               "  <upload method=\"" + method + "\" server=\"" + server + "\" path=\"/share\" " + extra + "/>\n"
               "</dfir-orc>\n";
    }

public:
    TEST_METHOD(SchemaRegistersKeepFormerJobsLast)
    {
        ConfigItem root;
        Assert::IsTrue(SUCCEEDED(Orc::Config::Common::upload(root, 0)));

        const ConfigItem& up = root.SubItems[0];
        Assert::AreEqual(size_t(CONFIG_UPLOAD_KEEP_FORMER_JOBS) + 1, up.SubItems.size());
        Assert::AreEqual(
            std::wstring(L"keep_former_jobs"), std::wstring(up.SubItems[CONFIG_UPLOAD_KEEP_FORMER_JOBS].strName));
        Assert::AreEqual(std::wstring(L"retry_delay"), std::wstring(up.SubItems[CONFIG_UPLOAD_RETRY_DELAY].strName));
    }

    TEST_METHOD(DefaultsOff)
    {
        OutputSpec::Upload upload;
        Assert::IsTrue(SUCCEEDED(ReadInlineUpload(MakeUploadXml("bits", "file://server", ""), upload)));
        Assert::IsFalse(upload.bitsKeepFormerJobs);
    }

    TEST_METHOD(TrueAndYesTurnItOn)
    {
        for (const char* value : {"true", "yes", "TRUE", "Yes"})
        {
            OutputSpec::Upload upload;
            const std::string extra = std::string("keep_former_jobs=\"") + value + "\"";
            Assert::IsTrue(SUCCEEDED(ReadInlineUpload(MakeUploadXml("bits", "file://server", extra), upload)));
            Assert::IsTrue(upload.bitsKeepFormerJobs);
        }
    }

    TEST_METHOD(OtherValuesLeaveItOff)
    {
        for (const char* value : {"false", "no", "", "1"})
        {
            OutputSpec::Upload upload;
            const std::string extra = std::string("keep_former_jobs=\"") + value + "\"";
            Assert::IsTrue(SUCCEEDED(ReadInlineUpload(MakeUploadXml("bits", "https://server", extra), upload)));
            Assert::IsFalse(upload.bitsKeepFormerJobs);
        }
    }

    // Only meaningful for BITS: ignored, with a warning, on another method
    TEST_METHOD(IgnoredOnAnotherMethod)
    {
        OutputSpec::Upload upload;
        Assert::IsTrue(
            SUCCEEDED(ReadInlineUpload(MakeUploadXml("filecopy", "file://server", "keep_former_jobs=\"yes\""), upload)));
        Assert::IsFalse(upload.bitsKeepFormerJobs);
    }

    // The option changes nothing Validate checks: an anonymous SMB upload stays accepted in sync, refused in async
    TEST_METHOD(ValidateIsUnchanged)
    {
        OutputSpec::Upload upload;
        Assert::IsTrue(SUCCEEDED(ReadInlineUpload(
            MakeUploadXml("bits", "file://server", "mode=\"sync\" keep_former_jobs=\"yes\""), upload)));
        Assert::IsTrue(upload.Validate().verdict != OutputSpec::Upload::Verdict::Refuse);

        upload.Mode = OutputSpec::UploadMode::Asynchronous;
        Assert::IsTrue(upload.Validate().verdict == OutputSpec::Upload::Verdict::Refuse);
    }
};

// #133: on a host that forbids storing network credentials, a BITS upload over SMB with an account becomes a
// synchronous copy by DFIR-ORC (nothing outlives the run); no other upload is touched
TEST_CLASS(SmbCopyFallbackTest)
{
public:
    static OutputSpec::Upload BitsSmbWithAccount()
    {
        OutputSpec::Upload upload;
        upload.Method = OutputSpec::UploadMethod::BITS;
        upload.bitsMode = OutputSpec::BITSMode::SMB;
        upload.Mode = OutputSpec::UploadMode::Asynchronous;
        upload.ServerName = L"192.168.100.109";
        upload.RootPath = L"\\orcauth";
        upload.UserName = L"ORCTEST\\orcupload";
        upload.Password = L"secret";
        return upload;
    }

    TEST_METHOD(OnlyBitsOverSmbWithAnAccountUsesTheStoredCredential)
    {
        Assert::IsTrue(UsesStoredSmbCredential(BitsSmbWithAccount()));

        OutputSpec::Upload anonymous = BitsSmbWithAccount();
        anonymous.UserName.clear();
        anonymous.Password.clear();
        Assert::IsFalse(UsesStoredSmbCredential(anonymous));

        OutputSpec::Upload https = BitsSmbWithAccount();
        https.bitsMode = OutputSpec::BITSMode::HTTPS;
        Assert::IsFalse(UsesStoredSmbCredential(https));

        OutputSpec::Upload copy = BitsSmbWithAccount();
        copy.Method = OutputSpec::UploadMethod::FileCopy;
        Assert::IsFalse(UsesStoredSmbCredential(copy));
    }

    // Same server, path and account, but a synchronous copy: the async request cannot be kept without a BITS job
    TEST_METHOD(TheFallbackIsASynchronousCopyOfTheSameEntry)
    {
        const OutputSpec::Upload configured = BitsSmbWithAccount();
        const OutputSpec::Upload fallback = MakeSmbCopyFallback(configured);

        Assert::IsTrue(fallback.Method == OutputSpec::UploadMethod::FileCopy);
        Assert::IsTrue(fallback.Mode == OutputSpec::UploadMode::Synchronous);
        Assert::AreEqual(configured.ServerName, fallback.ServerName);
        Assert::AreEqual(configured.RootPath, fallback.RootPath);
        Assert::AreEqual(configured.UserName, fallback.UserName);
        Assert::AreEqual(configured.Password, fallback.Password);
        Assert::IsFalse(UsesStoredSmbCredential(fallback));
        Assert::IsTrue(fallback.Validate().verdict != OutputSpec::Upload::Verdict::Refuse);
    }

    // #188: an entry not created by DFIR-ORC for the server makes the copy too; the policy wins, nothing else does
    TEST_METHOD(PolicyOrForeignEntryMakesTheCopy)
    {
        Assert::IsTrue(DecideSmbCopyFallback(false, false) == SmbCopyFallbackReason::None);
        Assert::IsTrue(DecideSmbCopyFallback(true, false) == SmbCopyFallbackReason::CredentialStorageDisabled);
        Assert::IsTrue(DecideSmbCopyFallback(false, true) == SmbCopyFallbackReason::ForeignStoredCredential);
        Assert::IsTrue(DecideSmbCopyFallback(true, true) == SmbCopyFallbackReason::CredentialStorageDisabled);
    }

    // Only a REG_DWORD other than 0 turns the policy on; anything malformed is read as "not set"
    TEST_METHOD(DisableDomainCredsIsANonZeroDword)
    {
        Assert::IsTrue(IsDisableDomainCredsEnabled(REG_DWORD, sizeof(DWORD), 1));
        Assert::IsFalse(IsDisableDomainCredsEnabled(REG_DWORD, sizeof(DWORD), 0));
        Assert::IsFalse(IsDisableDomainCredsEnabled(REG_SZ, sizeof(DWORD), 1));
        Assert::IsFalse(IsDisableDomainCredsEnabled(REG_DWORD, 2, 1));
    }
};

}  // namespace Orc::Test
