//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include <optional>
#include <string>

#include "Utils/RemotePath.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace {

std::wstring SystemDirectory()
{
    wchar_t buffer[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(buffer, MAX_PATH);
    Assert::IsTrue(length > 0 && length < MAX_PATH, L"GetSystemDirectoryW");
    return std::wstring(buffer, length);
}

// A drive letter no volume uses on this host, nullopt when all from D to Z are taken
std::optional<wchar_t> UnusedDriveLetter()
{
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'Z'; letter >= L'D'; --letter)
    {
        if ((drives & (1u << (letter - L'A'))) == 0)
        {
            return letter;
        }
    }

    return std::nullopt;
}

// The first drive letter of a removable drive (a USB stick), nullopt when this host has none
std::optional<wchar_t> RemovableDriveLetter()
{
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter)
    {
        const wchar_t root[] = {letter, L':', L'\\', L'\0'};
        if ((drives & (1u << (letter - L'A'))) != 0 && GetDriveTypeW(root) == DRIVE_REMOVABLE)
        {
            return letter;
        }
    }

    return std::nullopt;
}

void AssertAllRemote(std::initializer_list<const wchar_t*> paths)
{
    for (const wchar_t* path : paths)
    {
        Assert::IsTrue(IsRemotePathSyntax(path), path);
    }
}

}  // namespace

namespace Orc::Test {

// GetSamples opens every running module and autostart image path as SYSTEM: a remote one would authenticate to the
// host it names with the computer account (#110). Each form below reaches another machine through CreateFileW.
TEST_CLASS(RemotePathTest)
{
public:
    TEST_METHOD(IsRemotePathSyntaxRefusesUncPaths)
    {
        AssertAllRemote(
            {L"\\\\192.168.1.9\\s\\x.exe",
             L"\\\\server\\share\\x.dll",
             L"\\\\server",
             L"\\\\server\\",
             L"//server/share/x.dll",
             L"\\/server\\share\\x.dll",
             L"/\\server\\share\\x.dll",
             L"\\\\\\server\\share\\x.dll"});
    }

    TEST_METHOD(IsRemotePathSyntaxRefusesWebDavPaths)
    {
        AssertAllRemote(
            {L"\\\\host@80\\x\\y.dll",
             L"\\\\host@SSL\\x\\y.dll",
             L"\\\\host@SSL@443\\DavWWWRoot\\y.dll",
             L"\\\\host@8080\\DavWWWRoot\\y.dll",
             L"\\\\?\\UNC\\host@SSL\\x\\y.dll"});
    }

    TEST_METHOD(IsRemotePathSyntaxRefusesPrefixedUncPaths)
    {
        AssertAllRemote(
            {L"\\\\?\\UNC\\server\\share\\x.exe",
             L"\\\\?\\unc\\server\\share\\x.exe",
             L"\\\\.\\UNC\\server\\share\\x.exe",
             L"//?/UNC/server/share/x.exe",
             L"//./UNC/server/share/x.exe",
             L"\\??\\UNC\\server\\share\\x.exe",
             L"\\GLOBAL??\\UNC\\server\\share\\x.exe",
             L"\\\\?\\GLOBALROOT\\Device\\Mup\\server\\share\\x.exe",
             L"\\\\.\\pipe\\x",
             L"\\\\?\\",
             L"\\\\.\\"});
    }

    TEST_METHOD(IsRemotePathSyntaxRefusesRedirectorDevices)
    {
        AssertAllRemote(
            {L"\\Device\\Mup\\server\\share\\x.exe",
             L"\\device\\mup\\server\\share\\x.exe",
             L"\\Device\\LanmanRedirector\\server\\share\\x.exe",
             L"\\Device\\WebDavRedirector\\server\\x.exe",
             L"\\Device\\HarddiskVolume\\x.exe",
             L"\\Device\\HarddiskVolumeX\\x.exe",
             L"\\Device\\HarddiskVolume3\\..\\Mup\\server\\x.exe"});
    }

    // '\\.\C:\..\UNC\server' normalizes to '\\.\UNC\server': a prefixed path must not climb out of its drive
    TEST_METHOD(IsRemotePathSyntaxRefusesAPrefixedPathClimbingOutOfItsDrive)
    {
        AssertAllRemote(
            {L"\\\\.\\C:\\..\\UNC\\server\\share\\x.exe",
             L"\\\\?\\C:\\..\\UNC\\server\\share\\x.exe",
             L"\\\\.\\C:\\...\\UNC\\server\\x.exe",
             L"\\\\.\\C:\\.. \\UNC\\server\\x.exe",
             L"\\??\\C:\\..\\UNC\\server\\x.exe",
             L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\..\\UNC\\server\\x.exe"});
    }

    TEST_METHOD(IsRemotePathSyntaxRefusesAnEmptyPath)
    {
        Assert::IsTrue(IsRemotePathSyntax(L""));
    }

    TEST_METHOD(IsRemotePathSyntaxAcceptsLocalPaths)
    {
        for (const wchar_t* path :
             {L"C:\\Windows\\System32\\kernel32.dll",
              L"c:/windows/sample.exe",
              L"C:",
              L"C:x.exe",
              L"\\\\?\\C:\\Windows\\System32\\kernel32.dll",
              L"\\\\.\\C:\\Windows\\System32\\kernel32.dll",
              L"\\??\\C:\\Windows\\System32\\drivers\\x.sys",
              L"\\GLOBAL??\\C:\\Windows\\x.exe",
              L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\x.exe",
              L"\\Device\\HarddiskVolume3\\Windows\\x.exe",
              L"\\Device\\HarddiskVolume12",
              L"\\SystemRoot\\System32\\drivers\\x.sys",
              L"\\Windows\\x.exe",
              L"system32\\x.dll",
              L"x.exe",
              L"C:\\Windows\\..\\x.exe"})
        {
            Assert::IsFalse(IsRemotePathSyntax(path), path);
        }
    }

    TEST_METHOD(CheckLocalDrivePathAcceptsAFileOfTheSystemDirectory)
    {
        const std::wstring kernel32 = SystemDirectory() + L"\\kernel32.dll";
        for (const std::wstring& path : {kernel32, L"\\\\?\\" + kernel32})
        {
            const Result<void> result = CheckLocalDrivePath(path);
            Assert::IsTrue(result.has_value(), path.c_str());
        }
    }

    TEST_METHOD(CheckLocalDrivePathRefusesARemoteSyntax)
    {
        // TEST-NET-1 (RFC 5737): nothing answers there, should the refusal regress into an open
        for (const wchar_t* path :
             {L"\\\\192.0.2.1\\s\\x.exe", L"\\\\?\\UNC\\192.0.2.1\\s\\x.exe", L"\\\\192.0.2.1@80\\x\\y.dll"})
        {
            const Result<void> result = CheckLocalDrivePath(path);
            Assert::IsTrue(result.has_error(), path);
            Assert::IsTrue(result.error() == std::make_error_code(std::errc::operation_not_permitted), path);
        }
    }

    TEST_METHOD(CheckLocalDrivePathRefusesADriveLetterWithNoVolume)
    {
        const std::optional<wchar_t> letter = UnusedDriveLetter();
        if (!letter)
        {
            Microsoft::VisualStudio::CppUnitTestFramework::Logger::WriteMessage(
                L"Skipped: every drive letter from D to Z is used on this host");
            return;
        }

        const std::wstring path = std::wstring {*letter} + L":\\x.exe";
        const Result<void> result = CheckLocalDrivePath(path);
        Assert::IsTrue(result.has_error(), path.c_str());
    }

    // A sample running from a USB stick is local, with no network identity: GetSamples must collect it
    TEST_METHOD(CheckLocalDrivePathAcceptsARemovableDrive)
    {
        const std::optional<wchar_t> letter = RemovableDriveLetter();
        if (!letter)
        {
            Microsoft::VisualStudio::CppUnitTestFramework::Logger::WriteMessage(
                L"Skipped: no removable drive on this host");
            return;
        }

        const std::wstring path = std::wstring {*letter} + L":\\x.exe";
        const Result<void> result = CheckLocalDrivePath(path);
        Assert::IsTrue(result.has_value(), path.c_str());
    }
};

}  // namespace Orc::Test
