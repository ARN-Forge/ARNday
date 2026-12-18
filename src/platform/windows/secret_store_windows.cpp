// SPDX-License-Identifier: MIT
//
// secret_store_windows.cpp — Windows Credential Manager implementation of
// arnday::ISecretStore.
//
// Design summary:
//   * Each ARNday secret is stored as a CRED_TYPE_GENERIC credential under
//     target name = the ARNday secret identifier (e.g.
//     "arnday/provider/gemini/api-key"). The target name therefore acts as
//     the OS-side primary key.
//   * Persistence = CRED_PERSIST_LOCAL_MACHINE deliberately NOT used: that
//     would make the credential visible to every user on the machine. We use
//     CRED_PERSIST_ENTERPRISE which is keyed to the user's profile and is the
//     recommended choice for per-user generic secrets.
//   * The credential blob is the UTF-8 plaintext of the API key. Credential
//     Manager encrypts the blob with DPAPI under the user's profile before
//     writing to disk. We do not invent a key — DPAPI uses the user's logon
//     credentials.
//   * All identifiers are passed verbatim; the backend never inspects their
//     format. Identifiers are restricted to <= 256 characters per the
//     Credential Manager API.
//   * We never log or print the plaintext value.
//   * Errors from the Win32 API surface as SecretStoreStatus::Error and are
//     also captured in last_error() for diagnostics.
//
// References (Microsoft Docs):
//   * CredWriteW          https://learn.microsoft.com/en-us/windows/win32/api/wincred/nf-wincred-credwritew
//   * CredReadW           https://learn.microsoft.com/en-us/windows/win32/api/wincred/nf-wincred-credreadw
//   * CredDeleteW         https://learn.microsoft.com/en-us/windows/win32/api/wincred/nf-wincred-creddeletew
//   * CredFree            https://learn.microsoft.com/en-us/windows/win32/api/wincred/nf-wincred-credfree
//   * CRED_TYPE_GENERIC   https://learn.microsoft.com/en-us/windows/win32/api/wincred/ns-wincred-credentialw
//   * CRED_PERSIST_*      https://learn.microsoft.com/en-us/windows/win32/api/wincred/nf-wincred-credwritew

#include "arnday/secret_store.hpp"

#include <algorithm>
#include <vector>

#if defined(_WIN32)

#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <wincred.h>

#  pragma comment(lib, "advapi32.lib")

namespace arnday {

namespace {

constexpr std::string_view kBackendName = "Windows Credential Manager";

// Credential Manager enforces a 256-character limit on the target name.
// We validate early so callers get a fast, actionable error instead of a
// backend-failure later.
constexpr std::size_t kMaxTargetNameLen = 256;

bool utf8_to_wide(std::string_view s, std::wstring& out) {
    if (s.empty()) {
        out.clear();
        return true;
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                     static_cast<int>(s.size()),
                                     nullptr, 0);
    if (needed <= 0) return false;
    out.resize(static_cast<std::size_t>(needed));
    int written = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                      static_cast<int>(s.size()),
                                      out.data(), needed);
    return written > 0;
}

void wide_to_utf8(const wchar_t* w, std::string& out) {
    out.clear();
    if (!w) return;
    int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return;
    out.resize(static_cast<std::size_t>(needed) - 1);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), needed, nullptr, nullptr);
}

class WindowsCredentialManagerStore final : public ISecretStore {
public:
    WindowsCredentialManagerStore() = default;

    std::string_view backend_name() const noexcept override { return kBackendName; }

    SecretStoreStatus store_secret(std::string_view id, std::string_view value) noexcept override {
        last_error_.clear();

        if (id.empty()) {
            last_error_ = "secret id is empty.";
            return SecretStoreStatus::Error;
        }
        if (id.size() > kMaxTargetNameLen) {
            last_error_ = "secret id exceeds 256 characters.";
            return SecretStoreStatus::Error;
        }

        std::wstring target;
        if (!utf8_to_wide(id, target)) {
            last_error_ = "UTF-8 to UTF-16 conversion of id failed.";
            return SecretStoreStatus::Error;
        }

        CREDENTIALW cred{};
        cred.Type = CRED_TYPE_GENERIC;
        cred.TargetName = target.data();
        cred.Persist = CRED_PERSIST_ENTERPRISE;
        // A friendly user-facing comment (visible in the Credential Manager UI
        // when the user inspects their stored credentials).
        static const std::wstring kComment = L"ARNday provider API key (managed by ARNday; do not edit).";
        cred.Comment = const_cast<LPWSTR>(kComment.c_str());

        std::vector<BYTE> blob;
        if (!value.empty()) {
            blob.resize(value.size());
            std::copy(value.begin(), value.end(), blob.begin());
            cred.CredentialBlobSize = static_cast<DWORD>(blob.size());
            cred.CredentialBlob     = blob.data();
        }

        const BOOL written = ::CredWriteW(&cred, 0);
        const DWORD write_err = written ? 0 : ::GetLastError();
        // M3: the plaintext copy is wiped as soon as Credential Manager has it.
        if (!blob.empty()) ::SecureZeroMemory(blob.data(), blob.size());
        if (!written) {
            last_error_ = "CredWriteW failed (GetLastError="
                        + std::to_string(static_cast<long>(write_err)) + ").";
            return SecretStoreStatus::Error;
        }
        return SecretStoreStatus::Ok;
    }

    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        last_error_.clear();
        std::optional<std::string> result;

        if (id.empty()) {
            last_error_ = "secret id is empty.";
            return result;
        }

        std::wstring target;
        if (!utf8_to_wide(id, target)) {
            last_error_ = "UTF-8 to UTF-16 conversion of id failed.";
            return result;
        }

        PCREDENTIALW pcred = nullptr;
        if (!::CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &pcred)) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_NOT_FOUND) {
                return result; // NotFound, status defaults to Ok.
            }
            last_error_ = "CredReadW failed (GetLastError="
                        + std::to_string(static_cast<long>(err)) + ").";
            return result;
        }

        std::string utf8;
        if (pcred->CredentialBlobSize > 0 && pcred->CredentialBlob != nullptr) {
            utf8.assign(reinterpret_cast<const char*>(pcred->CredentialBlob),
                        pcred->CredentialBlobSize);
            ::SecureZeroMemory(pcred->CredentialBlob, pcred->CredentialBlobSize);
        }
        ::CredFree(pcred);

        if (utf8.empty()) {
            // Stored entry exists with an empty blob: treat as not-found for
            // callers; do not surface as empty string (which has no useful meaning).
            return result;
        }
        result = std::move(utf8);
        return result;
    }

    SecretStoreStatus delete_secret(std::string_view id) noexcept override {
        last_error_.clear();

        if (id.empty()) {
            last_error_ = "secret id is empty.";
            return SecretStoreStatus::Error;
        }

        std::wstring target;
        if (!utf8_to_wide(id, target)) {
            last_error_ = "UTF-8 to UTF-16 conversion of id failed.";
            return SecretStoreStatus::Error;
        }

        if (!::CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0)) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_NOT_FOUND) {
                return SecretStoreStatus::Ok; // idempotent
            }
            last_error_ = "CredDeleteW failed (GetLastError="
                        + std::to_string(static_cast<long>(err)) + ").";
            return SecretStoreStatus::Error;
        }
        return SecretStoreStatus::Ok;
    }

    bool has_secret(std::string_view id) noexcept override {
        last_error_.clear();
        if (id.empty()) return false;
        std::wstring target;
        if (!utf8_to_wide(id, target)) return false;
        PCREDENTIALW pcred = nullptr;
        if (!::CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &pcred)) return false;
        ::CredFree(pcred);
        return true;
    }

    std::string last_error() const noexcept override { return last_error_; }

private:
    mutable std::string last_error_;
};

} // namespace

std::unique_ptr<ISecretStore> make_platform_secret_store() {
    return std::unique_ptr<ISecretStore>(new WindowsCredentialManagerStore());
}

} // namespace arnday

#else  // _WIN32

// Stub: this file should never be compiled on non-Windows because of the
// platform branch in CMakeLists.txt. If it is, fail loudly.
#error "secret_store_windows.cpp must only be built on Windows."

#endif
