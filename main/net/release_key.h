#pragma once

// The public half of the release signing key (scripts/sign_release.py). A
// self-update installs only a file whose <file>.sig verifies against it.
static const char RELEASE_PUBKEY_PEM[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEjfHpjQv0Zq+xcMIDYN9naIRsKASw\n"
    "I4dayjouRtVZCvcuSRLmlLkQiGt7gYEX8gRgBPoR9BSojlS6eojMLnAJ9Q==\n"
    "-----END PUBLIC KEY-----\n";
