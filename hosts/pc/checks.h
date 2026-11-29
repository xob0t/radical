// Checks the PC host makes before it loads any of the game's code (hosts/pc/main.cpp).
#pragma once

#include <string>

namespace radical::host {

// Whether `path` carries a valid Authenticode signature (WinVerifyTrust, no revocation check, no network)
// whose signer certificate's organization (O=) is exactly "Valve Corp.". `why` says what failed, or names the
// signer when it passed.
bool valve_signed(const std::wstring& path, std::string& why);

// SHA-256 of a file as lowercase hex; empty if it can't be read.
std::string sha256_file(const std::wstring& path);

}  // namespace radical::host
