// SPDX-FileCopyrightText: 2026 fila73
// SPDX-FileContributor: Inspired by Red Salamander
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <cstdint>
#include <windows.h>

namespace SharePointAuth
{

constexpr const char* kDefaultClientId = "";
constexpr const char* kDefaultTenantId = "common";
constexpr const char* kDefaultClientSecret = "";
constexpr const char* kOAuthScope = "offline_access Files.ReadWrite.All Sites.ReadWrite.All User.Read";

// Thread that may show sign-in prompts and run the interactive (browser) sign-in: Salamander's
// main thread, recorded at plugin load. Other threads never prompt; they fail fast instead.
void SetMainThreadId(DWORD threadId);

struct AuthTokens
{
    std::string accessToken;
    std::string refreshToken;
    int64_t expiresAt = 0; // Unix timestamp in seconds
    std::string accountEmail;
    std::string accountName;
    std::string tenantId;
};

struct AccountProfile
{
    std::string email;
    std::string displayName;
    std::string clientId;
    std::string tenantId;
    std::string clientSecret;
    bool isActive = false;
};

class AuthManager
{
public:
    static AuthManager& GetInstance();

    void Initialize(const std::string& customClientId = "",
                    const std::string& customTenantId = "common",
                    const std::string& customClientSecret = "");
    bool IsAuthenticated();
    std::string GetValidAccessToken(std::string* errorOut = nullptr);

    bool LaunchInteractiveAuth(HWND hParent, std::string* errorOut = nullptr);
    void Logout();

    // Multi-account management
    std::vector<AccountProfile> GetAccounts();
    bool SwitchAccount(const std::string& email);
    bool RemoveAccount(const std::string& email);
    bool AddAccount(HWND hParent, std::string* errorOut = nullptr);
    bool SaveAccountKeys(const std::string& email,
                         const std::string& clientId,
                         const std::string& tenantId,
                         const std::string& clientSecret);

    bool LoadSavedTokens();
    bool SaveTokens();

    const std::string& GetClientId() const { return m_clientId; }
    void SetClientId(const std::string& id);
    const std::string& GetTenantId() const { return m_tenantId; }
    void SetTenantId(const std::string& tenant);
    const std::string& GetClientSecret() const { return m_clientSecret; }
    void SetClientSecret(const std::string& secret);

    // a copy taken under the lock: workers refresh tokens while the main thread reads them
    AuthTokens GetTokens() const;
    std::string GetAccountDisplay() const;

private:
    AuthManager();
    ~AuthManager();

    std::string m_clientId;
    std::string m_tenantId = "common";
    std::string m_clientSecret;
    AuthTokens m_tokens;
    mutable std::mutex m_mutex; // guards m_tokens, m_clientId, m_tenantId, m_clientSecret

    // kind: see ReauthKind in sharepoint_auth.cpp; failedRefreshToken / failedAccount: the token that
    // was rejected and its account (empty when a worker left a pending re-sign-in)
    std::string ReauthAfterExpiry(int kind, const std::string& failedRefreshToken,
                                  const std::string& failedAccount, std::string* errorOut);
    bool RefreshAccessTokenInternal(std::string* errorOut = nullptr);
    bool LaunchInteractiveAuthImpl(HWND hParent, std::string* errorOut);
    static bool FetchUserInfo(const std::string& accessToken, std::string& email, std::string& name);
    // writes a snapshot taken under m_mutex; call without holding the lock
    static bool WriteTokens(const AuthTokens& tokens, const std::string& clientId,
                            const std::string& tenantId, const std::string& clientSecret);

    static std::string GenerateRandomString(size_t length);
    static std::string ComputePkceChallenge(const std::string& verifier);
    static std::string Base64UrlEncode(const unsigned char* data, size_t length);
    static std::string UrlDecode(const std::string& in);
};

} // namespace SharePointAuth
