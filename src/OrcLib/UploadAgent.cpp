//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#include "stdafx.h"

#include "UploadAgent.h"

#include "Robustness.h"

using namespace Orc;

namespace {

// 'authscheme="Kerberos"' means Kerberos only; the other schemes keep Negotiate and its fallback to NTLM
SmbNtlmPolicy ToSmbNtlmPolicy(OutputSpec::UploadAuthScheme scheme)
{
    return scheme == OutputSpec::UploadAuthScheme::Kerberos ? SmbNtlmPolicy::Block : SmbNtlmPolicy::Allow;
}

}  // namespace

void UploadAgent::run()
{
    HRESULT hr = E_FAIL;
    bool bIsReadyToBeDone = false;

    UploadMessage::Message request = GetRequest();

    while (request)
    {
        switch (request->GetRequest())
        {
            case UploadMessage::UploadFile: {
                if (bIsReadyToBeDone)
                    break;  // no new upload is accepted

                UploadNotification::Notification notification;

                hr = UploadFile(request->LocalName(), request->RemoteName(), request->GetDeleteWhenDone(), request);
                if (FAILED(hr))
                {
                    notification = UploadNotification::MakeFailureNotification(
                        request,
                        UploadNotification::FileAddition,
                        request->LocalName(),
                        request->RemoteName(),
                        hr,
                        L"Failed to upload file to destination server");
                }
                else
                {
                    notification = UploadNotification::MakeSuccessNotification(
                        request, UploadNotification::FileAddition, request->LocalName(), request->RemoteName());

                    if (notification)
                    {
                        notification->SetFileSize(request->LocalName());
                    }
                }

                if (notification)
                {
                    SendResult(notification);
                }
            }
            break;
            case UploadMessage::UploadDirectory: {
                if (bIsReadyToBeDone)
                    break;  // no new upload is accepted

                WIN32_FIND_DATA ffd;

                std::wstring strSearchString(request->LocalName().c_str());

                if (request->Pattern().empty())
                    strSearchString.append(L"\\*");
                else
                {
                    strSearchString.append(L"\\");
                    strSearchString.append(request->Pattern());
                }

                HANDLE hFind = FindFirstFile(strSearchString.c_str(), &ffd);

                std::vector<std::wstring> addedFiles;

                if (INVALID_HANDLE_VALUE == hFind)
                {
                    auto notification = UploadNotification::MakeFailureNotification(
                        request,
                        UploadNotification::DirectoryAddition,
                        request->LocalName(),
                        request->RemoteName(),
                        HRESULT_FROM_WIN32(GetLastError()),
                        L"FindFile failed");
                    if (notification)
                    {
                        SendResult(notification);
                    }
                }
                else
                {
                    // List all the files in the directory with some info about them.

                    do
                    {
                        if (!(ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                        {
                            std::wstring strFileName = request->LocalName();
                            strFileName.append(L"\\");
                            strFileName.append(ffd.cFileName);

                            std::wstring strRemoteName;
                            strRemoteName.assign(request->RemoteName());
                            strRemoteName.append(L"\\");
                            strRemoteName.append(ffd.cFileName);
                            UploadNotification::Notification notification;

                            hr = UploadFile(strFileName, strRemoteName, request->GetDeleteWhenDone(), request);
                            if (FAILED(hr))
                            {
                                notification = UploadNotification::MakeFailureNotification(
                                    request,
                                    UploadNotification::FileAddition,
                                    strFileName,
                                    strRemoteName,
                                    hr,
                                    L"Failed to upload file to destination server");
                            }
                            else
                            {
                                notification = UploadNotification::MakeSuccessNotification(
                                    request, UploadNotification::FileAddition, strFileName, strRemoteName);

                                if (notification)
                                {
                                    notification->SetFileSize(strFileName);
                                }
                            }

                            if (notification)
                            {
                                SendResult(notification);
                            }
                        }
                        else
                        {
                            // Directory?
                        }
                    } while (FindNextFile(hFind, &ffd) != 0);

                    if (!FindClose(hFind))
                    {
                        hr = HRESULT_FROM_WIN32(GetLastError());
                        Log::Warn("Failed to close FindFile while adding directory to copy [{}]", SystemError(hr));
                    }
                }
            }
            break;
            case UploadMessage::UploadStream: {
                if (bIsReadyToBeDone)
                {
                    break;  // no new upload is accepted
                }

                UploadNotification::Notification notification;

                if (notification)
                {
                    SendResult(notification);
                }
            }
            break;
            case UploadMessage::RefreshJobStatus: {
                bool hasFailure = false;
                if (IsComplete(bIsReadyToBeDone, hasFailure) == S_OK)
                {
                    UploadNotification::Notification notification;
                    hr = UnInitialize();
                    if (FAILED(hr))
                    {
                        notification = UploadNotification::MakeFailureNotification(
                            request,
                            UploadNotification::JobComplete,
                            request->LocalName(),
                            request->RemoteName(),
                            hr,
                            L"Failed to uninitialize upload agent");
                    }
                    else
                    {
                        if (hasFailure)
                        {
                            Log::Critical("Failed to upload some file(s)");

                            notification = UploadNotification::MakeFailureNotification(
                                request,
                                UploadNotification::JobComplete,
                                request->LocalName(),
                                request->RemoteName(),
                                E_FAIL,
                                L"Failed some uploading");
                        }
                        else
                        {
                            notification = UploadNotification::MakeSuccessNotification(
                                request, UploadNotification::JobComplete, request->LocalName(), request->RemoteName());
                        }
                    }

                    if (notification)
                    {
                        SendResult(notification);
                    }

                    // Stop the repeating status timer before leaving run(): otherwise a later tick would post
                    // into m_requestTarget after the agent and its message queue are torn down (use-after-free).
                    // stop() blocks until any in-flight tick completes.
                    if (m_RefreshTimer)
                    {
                        m_RefreshTimer->stop();
                    }

                    done();
                    return;
                }
            }
            break;
            case UploadMessage::Cancel: {
                UploadNotification::Notification notification;
                hr = Cancel();
                if (FAILED(hr))
                {
                    notification = UploadNotification::MakeFailureNotification(
                        request,
                        UploadNotification::Cancelled,
                        request->LocalName(),
                        request->RemoteName(),
                        hr,
                        L"Failed to cancel current BITS jobs");
                }
                else
                {
                    notification = UploadNotification::MakeSuccessNotification(
                        request, UploadNotification::Cancelled, request->LocalName(), request->RemoteName());
                }
            }
            break;
            case UploadMessage::Complete: {
                if (bIsReadyToBeDone)
                {
                    break;  // ready already
                }

                bIsReadyToBeDone = true;

                auto refreshRequest = UploadMessage::MakeRefreshJobStatusRequest();
                m_RefreshTimer = std::make_unique<Concurrency::timer<UploadMessage::Message>>(
                    1000, refreshRequest, &m_requestTarget, true);
                m_RefreshTimer->start();
            }
            break;
        }
        request = GetRequest();
    }
    return;
}

#include "CopyFileAgent.h"
#include "BITSAgent.h"
#include "RESTAgent.h"

std::shared_ptr<UploadAgent> UploadAgent::CreateUploadAgent(
    const OutputSpec::Upload& uploadSpec,
    UploadMessage::ISource& msgSource,
    UploadMessage::ITarget& msgTarget,
    UploadNotification::ITarget& target)
{
    HRESULT hr = E_FAIL;
    std::shared_ptr<UploadAgent> retval;

    // Config validation gate (same check ToolEmbed runs). REST refuses an unworkable or unauthorized
    // insecure config; other methods (BITS) only warn, so their behavior is unchanged.
    const auto validation = uploadSpec.Validate();
    if (validation.verdict == OutputSpec::Upload::Verdict::Refuse)
    {
        Log::Error(L"Upload refused: {}", validation.message);
        return nullptr;
    }
    if (validation.verdict == OutputSpec::Upload::Verdict::Warn)
    {
        Log::Warn(L"Upload warning: {}", validation.message);
    }

    switch (uploadSpec.Method)
    {
        case OutputSpec::UploadMethod::FileCopy: {
            retval = std::make_shared<CopyFileAgent>(msgSource, msgTarget, target);
            if (!retval)
                return nullptr;
            if (FAILED(hr = retval->SetConfiguration(uploadSpec)))
            {
                Log::Error(L"Failed to configure CopyFileAgent [{}]", SystemError(hr));
                return nullptr;
            }
        }
        break;
        case OutputSpec::UploadMethod::BITS: {
            retval = std::make_shared<BITSAgent>(msgSource, msgTarget, target);
            if (!retval)
                return nullptr;

            if (SUCCEEDED(BITSAgent::CheckCompatibleVersion()))
            {
                if (FAILED(hr = retval->SetConfiguration(uploadSpec)))
                {
                    Log::Error("Failed to configure CopyFileAgent [{}]", SystemError(hr));
                    return nullptr;
                }
            }
            else if (uploadSpec.bitsMode == OutputSpec::BITSMode::SMB)
            {
                OutputSpec::Upload newConfig = uploadSpec;
                newConfig.Method = OutputSpec::UploadMethod::FileCopy;
                if (FAILED(hr = retval->SetConfiguration(newConfig)))
                {
                    Log::Error(L"Failed to configure CopyFileAgent [{}]", SystemError(hr));
                    return nullptr;
                }
            }
            else
            {
                Log::Error(L"Failed to configure BITS Agent: incompatible BITS version installed");
                return nullptr;
            }
        }
        break;
        case OutputSpec::UploadMethod::REST: {
            retval = std::make_shared<RESTAgent>(msgSource, msgTarget, target);
            if (!retval)
                return nullptr;
            if (FAILED(hr = retval->SetConfiguration(uploadSpec)))
            {
                Log::Error(L"Failed to configure RESTAgent [{}]", SystemError(hr));
                return nullptr;
            }
        }
        break;
        default:
            return nullptr;
    }

    if (FAILED(hr = retval->Initialize()))
    {
        Log::Error(L"Failed to initialize the {} upload agent [{}]", uploadSpec.Method, SystemError(hr));
        return nullptr;
    }
    return retval;
}

namespace {

std::wstring UploadRemote(const OutputSpec::Upload& config)
{
    return L"\\\\" + config.ServerName + config.RootPath;
}

std::wstring ConfiguredSmbAccount(const OutputSpec::Upload& config)
{
    return config.UserName.empty() ? std::wstring(L"anonymous (null session)") : config.UserName;
}

// The identity that writes the files changes: one warning, naming the account when Windows says it
void WarnBorrowedSmbConnection(
    const OutputSpec::Upload& config,
    std::wstring_view agentName,
    const std::wstring& remote)
{
    const std::wstring account = ReadSmbConnectionAccount(remote);
    const std::wstring accountText = account.empty() ? std::wstring(L"an unknown account") : account;
    const std::wstring configured = config.UserName.empty()
        ? std::wstring(L"not through an anonymous session (null session)")
        : fmt::format(L"without signing in as '{}'", config.UserName);

    // An asynchronous job outlives DFIR-ORC: once that connection and its session are gone, Windows signs it in with
    // the credential BITSAgent stored for the server, never with the identity running DFIR-ORC
    const bool storedCredentialAfterwards =
        UsesStoredSmbCredential(config) && config.Mode == OutputSpec::UploadMode::Asynchronous;
    if (storedCredentialAfterwards)
    {
        Log::Warn(
            L"{}: this session already has a connection to the server of '{}' under another account and Windows "
            L"allows only one: the job goes through that connection while it lasts, {}, as {}, and with the stored "
            L"credential of '{}' afterwards. Files are written as the account in use at that time",
            agentName,
            remote,
            configured,
            accountText,
            config.UserName);
        return;
    }

    Log::Warn(
        L"{}: this session already has a connection to the server of '{}' under another account and Windows allows "
        L"only one: the upload goes through that connection, {}, as {}. Files are written as that account",
        agentName,
        remote,
        configured,
        accountText);
}

}  // namespace

void Orc::LogSmbConnectionConflict(
    const OutputSpec::Upload& config,
    std::wstring_view agentName,
    std::wstring_view reason,
    const std::error_code& ec)
{
    Log::Error(
        L"{} cannot upload to '{}' as '{}': a connection to that server is already open in this session under another "
        L"account and Windows allows only one; {}. Run DFIR-ORC from a local copy, name the server differently for the "
        L"upload (DNS name instead of IP address, or the reverse), or remove the other connection [{}]",
        agentName,
        UploadRemote(config),
        ConfiguredSmbAccount(config),
        reason,
        ec);
}

HRESULT
Orc::OpenUploadSmbConnection(const OutputSpec::Upload& config, std::wstring_view agentName, SmbConnection& connection)
{
    const std::wstring remote = ::UploadRemote(config);
    const SmbNtlmPolicy policy = ::ToSmbNtlmPolicy(config.AuthScheme);

    const Result<void> opened = SmbConnection::Open(remote, config.UserName, config.Password, policy, connection);
    if (!opened.has_error())
    {
        if (connection.IsBorrowed())
        {
            ::WarnBorrowedSmbConnection(config, agentName, remote);
        }

        return S_OK;
    }

    if (connection.State() == SmbConnectionState::Conflict)
    {
        LogSmbConnectionConflict(config, agentName, L"DFIR-ORC could not use that connection", opened.error());
        connection.Close();
        return ToHRESULT(opened.error());
    }

    // Fail closed: without this connection, the uploads would reach the share as this process (see the header)
    Log::Error(
        L"{} failed to add a connection to '{}' as '{}', nothing is uploaded [{}]",
        agentName,
        remote,
        config.UserName.empty() ? std::wstring(L"anonymous (null session)") : config.UserName,
        opened.error());
    return ToHRESULT(opened.error());
}
