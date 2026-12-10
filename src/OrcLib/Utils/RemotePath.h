//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//

#pragma once

#include <string>
#include <string_view>

#include "Utils/Result.h"

namespace Orc {

// Whether 'path' may reach another machine, from its text alone: no I/O.
//
// Opening such a path as SYSTEM authenticates to the host it names with the computer account, which a rogue server can
// relay. Fails closed: true unless the syntax is known local, i.e. a drive letter ('C:\x', 'C:x'), a path rooted on the
// current drive ('\Windows\x'), a relative path, the same drive or volume ('Volume{...}') behind a '\\?\', '\\.\',
// '\??\' or '\GLOBAL??\' prefix, or '\Device\HarddiskVolumeN\'. So '\\server\share', '\\host@SSL@443\dav' (WebDAV),
// '\\?\UNC\', '\\.\UNC\', '\??\UNC\', '\Device\Mup\', any other device and a '..' climbing out of a prefixed root are
// remote. '/' counts as '\'. An empty path is remote.
bool IsRemotePathSyntax(std::wstring_view path);

// Ok when 'path' has a local syntax (IsRemotePathSyntax) and its volume is a device of this host (GetDriveTypeW: fixed,
// removable, CD-ROM or RAM disk). Refuses a mapped network drive, a WebDAV or RDP redirected drive, and a drive whose
// type is unknown or which has no root (fail closed).
// A remote syntax is refused before any I/O; a drive letter is checked from its root before its path is walked.
Result<void> CheckLocalDrivePath(const std::wstring& path);

}  // namespace Orc
