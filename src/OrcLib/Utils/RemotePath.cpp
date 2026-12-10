//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//

#include "Utils/RemotePath.h"

#include <windows.h>

#include <algorithm>
#include <optional>

#include "Log/Log.h"

using namespace Orc;

namespace {

// Prefixes written with '\': IsSeparator makes '/' match them too
constexpr std::wstring_view kExtendedPrefix = L"\\\\?\\";
constexpr std::wstring_view kDevicePrefix = L"\\\\.\\";
constexpr std::wstring_view kNtObjectPrefix = L"\\??\\";
constexpr std::wstring_view kGlobalObjectPrefix = L"\\GLOBAL??\\";
constexpr std::wstring_view kNtDevicePrefix = L"\\Device\\";
constexpr std::wstring_view kHarddiskVolume = L"HarddiskVolume";
constexpr std::wstring_view kVolumeGuid = L"Volume{";

bool IsSeparator(wchar_t c)
{
    return c == L'\\' || c == L'/';
}

// ASCII only: a non ASCII letter is never part of a prefix nor a drive letter
wchar_t ToUpperAscii(wchar_t c)
{
    return (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c;
}

bool IsAsciiLetter(wchar_t c)
{
    const wchar_t upper = ToUpperAscii(c);
    return upper >= L'A' && upper <= L'Z';
}

bool IsAsciiDigit(wchar_t c)
{
    return c >= L'0' && c <= L'9';
}

bool CharEquals(wchar_t a, wchar_t b)
{
    if (IsSeparator(a) && IsSeparator(b))
    {
        return true;
    }

    return ToUpperAscii(a) == ToUpperAscii(b);
}

bool StartsWith(std::wstring_view text, std::wstring_view prefix)
{
    return text.size() >= prefix.size() && std::equal(prefix.cbegin(), prefix.cend(), text.cbegin(), CharEquals);
}

// 'X:' alone or followed by a separator
bool IsDriveRoot(std::wstring_view path)
{
    return path.size() >= 2 && IsAsciiLetter(path[0]) && path[1] == L':' && (path.size() == 2 || IsSeparator(path[2]));
}

// A component of dots (and the spaces Win32 trims) with at least two dots climbs up once normalized
bool IsClimbingComponent(std::wstring_view component)
{
    const size_t dots = std::count(component.cbegin(), component.cend(), L'.');
    const size_t spaces = std::count(component.cbegin(), component.cend(), L' ');
    return dots >= 2 && dots + spaces == component.size();
}

bool HasClimbingComponent(std::wstring_view path)
{
    size_t start = 0;
    while (start <= path.size())
    {
        size_t end = start;
        while (end < path.size() && !IsSeparator(path[end]))
        {
            ++end;
        }

        if (IsClimbingComponent(path.substr(start, end - start)))
        {
            return true;
        }

        start = end + 1;
    }

    return false;
}

// What follows a '\\?\', '\\.\', '\??\' or '\GLOBAL??\' prefix: only a drive or a volume are local. A '..' is refused
// as '\\.\C:\..\UNC\server' normalizes to '\\.\UNC\server'.
bool IsLocalAfterObjectPrefix(std::wstring_view rest)
{
    if (HasClimbingComponent(rest))
    {
        return false;
    }

    return IsDriveRoot(rest) || StartsWith(rest, kVolumeGuid);
}

// '\Device\HarddiskVolumeN' alone or followed by a separator. Win32 reads '\Device\...' on the current drive, but it is
// the NT form ReParsePath did not map: any other device (Mup, LanmanRedirector, WebDavRedirector, ...) is refused.
bool IsLocalNtDevice(std::wstring_view rest)
{
    if (HasClimbingComponent(rest) || !StartsWith(rest, kHarddiskVolume))
    {
        return false;
    }

    rest.remove_prefix(kHarddiskVolume.size());
    size_t digits = 0;
    while (digits < rest.size() && IsAsciiDigit(rest[digits]))
    {
        ++digits;
    }

    return digits > 0 && (digits == rest.size() || IsSeparator(rest[digits]));
}

// The drive letter of 'X:...', or of 'X:\...' behind a '\\?\', '\\.\', '\??\' or '\GLOBAL??\' prefix
std::optional<wchar_t> DriveLetterOf(std::wstring_view path)
{
    for (const std::wstring_view prefix : {kExtendedPrefix, kDevicePrefix, kNtObjectPrefix, kGlobalObjectPrefix})
    {
        if (StartsWith(path, prefix))
        {
            path.remove_prefix(prefix.size());
            break;
        }
    }

    if (path.size() < 2 || !IsAsciiLetter(path[0]) || path[1] != L':')
    {
        return std::nullopt;
    }

    return ToUpperAscii(path[0]);
}

std::error_code RefusedPathError()
{
    return std::make_error_code(std::errc::operation_not_permitted);
}

// A device of this host, with no network identity: fixed, removable (a USB stick), CD-ROM or RAM disk. Anything else
// is refused: DRIVE_REMOTE, and DRIVE_UNKNOWN or DRIVE_NO_ROOT_DIR, which cannot be shown local (fail closed).
bool IsLocalDriveType(UINT driveType)
{
    switch (driveType)
    {
        case DRIVE_FIXED:
        case DRIVE_REMOVABLE:
        case DRIVE_CDROM:
        case DRIVE_RAMDISK:
            return true;
        default:
            return false;
    }
}

Result<void> CheckLocalDriveType(const std::wstring& root, const std::wstring& path)
{
    const UINT driveType = GetDriveTypeW(root.c_str());
    if (!IsLocalDriveType(driveType))
    {
        const auto ec = RefusedPathError();
        Log::Debug(L"Refused path '{}', '{}' is not a local drive (drive type: {}) [{}]", path, root, driveType, ec);
        return ec;
    }

    return Orc::Success<void>();
}

// The drive root first: GetVolumePathNameW walks the path, which on a mapped drive would already reach the server.
// Then the volume holding the path, for a volume mounted in a folder of a local drive.
Result<void> CheckLocalDriveVolume(const std::wstring& path)
{
    const std::optional<wchar_t> drive = DriveLetterOf(path);
    if (drive)
    {
        const std::wstring root {*drive, L':', L'\\'};
        if (auto local = CheckLocalDriveType(root, path); !local)
        {
            return local.error();
        }
    }

    std::wstring volume(
        std::max<size_t>(path.size() + 1, MAX_PATH), L'\0');  // GetVolumePathNameW needs >= input length
    if (!GetVolumePathNameW(path.c_str(), volume.data(), static_cast<DWORD>(volume.size())))
    {
        auto ec = LastWin32Error();
        Log::Debug(L"Failed GetVolumePathNameW (path: {}) [{}]", path, ec);
        return ec;
    }

    volume.resize(wcslen(volume.c_str()));
    return CheckLocalDriveType(volume, path);
}

}  // namespace

namespace Orc {

bool IsRemotePathSyntax(std::wstring_view path)
{
    if (path.empty())
    {
        return true;
    }

    if (StartsWith(path, kExtendedPrefix))
    {
        return !IsLocalAfterObjectPrefix(path.substr(kExtendedPrefix.size()));
    }

    if (StartsWith(path, kDevicePrefix))
    {
        return !IsLocalAfterObjectPrefix(path.substr(kDevicePrefix.size()));
    }

    // '\\server\share', '\\host@SSL@443\dav' and whatever else starts with two separators
    if (path.size() >= 2 && IsSeparator(path[0]) && IsSeparator(path[1]))
    {
        return true;
    }

    if (StartsWith(path, kNtObjectPrefix))
    {
        return !IsLocalAfterObjectPrefix(path.substr(kNtObjectPrefix.size()));
    }

    if (StartsWith(path, kGlobalObjectPrefix))
    {
        return !IsLocalAfterObjectPrefix(path.substr(kGlobalObjectPrefix.size()));
    }

    if (StartsWith(path, kNtDevicePrefix))
    {
        return !IsLocalNtDevice(path.substr(kNtDevicePrefix.size()));
    }

    // A drive letter, a path rooted on the current drive or a relative one: CheckLocalDrivePath checks the volume
    return false;
}

Result<void> CheckLocalDrivePath(const std::wstring& path)
{
    if (IsRemotePathSyntax(path))
    {
        const auto ec = RefusedPathError();
        Log::Debug(L"Refused path '{}', its syntax is not a local one [{}]", path, ec);
        return ec;
    }

    return CheckLocalDriveVolume(path);
}

}  // namespace Orc
