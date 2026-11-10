//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "BITSAgent.h"

#include <winhttp.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace Orc::Test {
TEST_CLASS(BitsAuthSchemeTest)
{
    using Scheme = OutputSpec::UploadAuthScheme;

public:
    // Kerberos configured, a rogue server offering NTLM only: the explicit NTLM offer is not answered
    TEST_METHOD(KerberosDoesNotAnswerAnNtlmOffer)
    {
        auto selected = SelectHttpAuthScheme(Scheme::Kerberos, true, WINHTTP_AUTH_SCHEME_NTLM);
        Assert::IsTrue(selected.has_error());
    }

    TEST_METHOD(NtlmIsNotUpgradedToNegotiate)
    {
        auto selected =
            SelectHttpAuthScheme(Scheme::NTLM, true, WINHTTP_AUTH_SCHEME_NEGOTIATE | WINHTTP_AUTH_SCHEME_BASIC);
        Assert::IsTrue(selected.has_error());
    }

    // Kerberos is answered as Negotiate, the closest scheme WinHTTP has: its fallback to NTLM stays possible
    TEST_METHOD(ConfiguredSchemeIsSelectedWhenOffered)
    {
        const DWORD offered = WINHTTP_AUTH_SCHEME_NEGOTIATE | WINHTTP_AUTH_SCHEME_NTLM | WINHTTP_AUTH_SCHEME_BASIC;

        Assert::AreEqual(
            DWORD(WINHTTP_AUTH_SCHEME_NEGOTIATE), SelectHttpAuthScheme(Scheme::Kerberos, true, offered).value());
        Assert::AreEqual(
            DWORD(WINHTTP_AUTH_SCHEME_NEGOTIATE), SelectHttpAuthScheme(Scheme::Negotiate, true, offered).value());
        Assert::AreEqual(DWORD(WINHTTP_AUTH_SCHEME_NTLM), SelectHttpAuthScheme(Scheme::NTLM, true, offered).value());
        Assert::AreEqual(DWORD(WINHTTP_AUTH_SCHEME_BASIC), SelectHttpAuthScheme(Scheme::Basic, true, offered).value());
    }

    // Without configured credentials nothing is sent, whatever the server asks for
    TEST_METHOD(NoCredentialsAreSentWhenNoneConfigured)
    {
        const DWORD offered = WINHTTP_AUTH_SCHEME_NEGOTIATE | WINHTTP_AUTH_SCHEME_NTLM;

        Assert::IsTrue(SelectHttpAuthScheme(Scheme::Anonymous, true, offered).has_error());
        Assert::IsTrue(SelectHttpAuthScheme(Scheme::Negotiate, false, offered).has_error());
    }

    TEST_METHOD(AwsV4CannotAnswerChallenge)
    {
        Assert::IsTrue(SelectHttpAuthScheme(Scheme::AWSv4, true, WINHTTP_AUTH_SCHEME_BASIC).has_error());
    }
};
}  // namespace Orc::Test
