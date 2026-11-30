#include "checks.h"

#include <windows.h>
// clang-format off
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <bcrypt.h>
// clang-format on

#include <cstdio>
#include <vector>

namespace radical::host {

namespace {

std::string narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::string hex(unsigned long v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08lx", v);
    return buf;
}

}  // namespace

bool valve_signed(const std::wstring& path, std::string& why) {
    WINTRUST_FILE_INFO file = {};
    file.cbStruct = sizeof file;
    file.pcwszFilePath = path.c_str();
    WINTRUST_DATA data = {};
    data.cbStruct = sizeof data;
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    bool ok = false;
    if (status != ERROR_SUCCESS) {
        why = "Authenticode signature not valid (WinVerifyTrust " + hex(static_cast<unsigned long>(status)) + ")";
    } else {
        CRYPT_PROVIDER_DATA* prov = WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR* signer = prov ? WTHelperGetProvSignerFromChain(prov, 0, FALSE, 0) : nullptr;
        PCCERT_CONTEXT cert = signer && signer->csCertChain ? signer->pasCertChain[0].pCert : nullptr;
        if (!cert) {
            why = "signature valid but no signer certificate";
        } else {
            wchar_t org[256] = {0};
            CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>(szOID_ORGANIZATION_NAME), org, 256);
            if (std::wstring(org) == L"Valve Corp.") {
                ok = true;
                why = "valid, signed by O=Valve Corp.";
            } else {
                why = "valid signature, but the signer's organization is '" + narrow(org) + "', not Valve Corp.";
            }
        }
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    return ok;
}

bool valve_steam_api(const std::wstring& path, std::string& why) {
    size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (CompareStringOrdinal(name.c_str(), -1, L"steam_api64.dll", -1, TRUE) != CSTR_EQUAL) {
        why = "not a steam_api64.dll (the file is named '" + narrow(name) + "')";
        return false;
    }
    return valve_signed(path, why);
}

std::string sha256_file(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return std::string();
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        std::vector<unsigned char> buf(1 << 20);
        DWORD n = 0;
        bool ok = true;
        while (ReadFile(f, buf.data(), DWORD(buf.size()), &n, nullptr) && n > 0)
            if (BCryptHashData(h, buf.data(), n, 0) != 0) ok = false;
        unsigned char digest[32];
        if (ok && BCryptFinishHash(h, digest, sizeof digest, 0) == 0) {
            char hx[3];
            for (unsigned char c : digest) {
                std::snprintf(hx, sizeof hx, "%02x", c);
                out += hx;
            }
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return out;
}

}  // namespace radical::host
