// SPDX-FileCopyrightText: 2026 fila73
// SPDX-FileContributor: Inspired by Red Salamander
// SPDX-License-Identifier: GPL-2.0-or-later

#include "precomp.h"
#include "sharepoint_auth.h"
#include "sharepoint_cache.h"
#include "sharepoint_http.h"
#include "sharepoint_json.h"
#include "sharepoint_log.h"
#include <algorithm>

namespace SharePointAuth
{

static const wchar_t* kRegSubKey = L"Software\\Altap\\Salamander\\Plugins\\sharepoint";
static const wchar_t* kRegAccountsSubKey = L"Software\\Altap\\Salamander\\Plugins\\sharepoint\\Accounts";
static const wchar_t* kRegValActiveAccount = L"ActiveAccount";
static const wchar_t* kRegValRefreshToken = L"EncryptedRefreshToken";
static const wchar_t* kRegValEncryptedClientSecret = L"EncryptedClientSecret";
static const wchar_t* kRegValClientId = L"OAuthClientId";
static const wchar_t* kRegValTenantId = L"OAuthTenantId";
static const wchar_t* kRegValClientSecret = L"OAuthClientSecret";
static const wchar_t* kRegValAccountEmail = L"AccountEmail";
static const wchar_t* kRegValAccountName = L"AccountName";

static bool DpapiEncrypt(const std::string& plainText, const wchar_t* desc, std::vector<BYTE>& outBytes)
{
    if (plainText.empty()) return false;
    DATA_BLOB inBlob{};
    inBlob.pbData = (BYTE*)plainText.data();
    inBlob.cbData = (DWORD)plainText.length();

    DATA_BLOB outBlob{};
    if (!CryptProtectData(&inBlob, desc, NULL, NULL, NULL, 0, &outBlob))
    {
        return false;
    }
    outBytes.assign(outBlob.pbData, outBlob.pbData + outBlob.cbData);
    LocalFree(outBlob.pbData);
    return true;
}

static bool DpapiDecrypt(const BYTE* pData, DWORD cbData, std::string& outPlainText)
{
    if (!pData || cbData == 0) return false;
    DATA_BLOB inBlob{};
    inBlob.pbData = const_cast<BYTE*>(pData);
    inBlob.cbData = cbData;

    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, NULL, NULL, NULL, NULL, 0, &outBlob))
    {
        return false;
    }
    outPlainText.assign((const char*)outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return true;
}

static std::wstring MakeSafeAccountKey(const std::string& email)
{
    std::string safe = email.empty() ? "default" : email;
    std::replace(safe.begin(), safe.end(), '@', '_');
    std::replace(safe.begin(), safe.end(), '.', '_');
    std::replace(safe.begin(), safe.end(), ':', '_');
    std::replace(safe.begin(), safe.end(), '/', '_');
    std::replace(safe.begin(), safe.end(), '\\', '_');
    return SharePointHttp::HttpClient::Utf8ToWide(safe);
}

AuthManager& AuthManager::GetInstance()
{
    static AuthManager instance;
    return instance;
}

AuthManager::AuthManager()
    : m_clientId(kDefaultClientId),
      m_tenantId(kDefaultTenantId),
      m_clientSecret(kDefaultClientSecret)
{
    LoadSavedTokens();
}

AuthManager::~AuthManager()
{
}

void AuthManager::Initialize(const std::string& customClientId,
                             const std::string& customTenantId,
                             const std::string& customClientSecret)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!customClientId.empty())
        m_clientId = customClientId;
    else
        m_clientId = kDefaultClientId;

    if (!customTenantId.empty())
        m_tenantId = customTenantId;
    else
        m_tenantId = kDefaultTenantId;

    if (!customClientSecret.empty())
        m_clientSecret = customClientSecret;
    else
        m_clientSecret = kDefaultClientSecret;
}

void AuthManager::SetClientId(const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (id.empty())
        m_clientId = kDefaultClientId;
    else
        m_clientId = id;
}

void AuthManager::SetTenantId(const std::string& tenant)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (tenant.empty())
        m_tenantId = kDefaultTenantId;
    else
        m_tenantId = tenant;
}

void AuthManager::SetClientSecret(const std::string& secret)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (secret.empty())
        m_clientSecret = kDefaultClientSecret;
    else
        m_clientSecret = secret;
}

bool AuthManager::IsAuthenticated()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_tokens.refreshToken.empty() || !m_tokens.accessToken.empty();
}

AuthTokens AuthManager::GetTokens() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_tokens;
}

std::string AuthManager::GetAccountDisplay() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_tokens.accountEmail.empty())
        return m_tokens.accountEmail;
    if (!m_tokens.accountName.empty())
        return m_tokens.accountName;
    if (!m_tokens.refreshToken.empty() || !m_tokens.accessToken.empty())
        return "Connected";
    return "Not connected";
}


// Why a token refresh failed and what can help.
enum ReauthKind
{
    kReauthNone = 0, // other error (network, server, ...): keep the refresh token
    kReauthExpired,  // grant expired / revoked / password changed: a new interactive sign-in helps
    kReauthMfa,      // AADSTS50076/50079: multi-factor authentication required, a new sign-in completes it
    kReauthConsent,  // AADSTS65001: admin/user consent missing, a new sign-in does not help
};

// true when body contains "AADSTS<code>" as a whole code (not a prefix of a longer code)
static bool HasAadstsCode(const std::string& body, const char* code)
{
    std::string needle = std::string("AADSTS") + code;
    size_t pos = 0;
    while ((pos = body.find(needle, pos)) != std::string::npos)
    {
        size_t end = pos + needle.length();
        if (end >= body.length() || body[end] < '0' || body[end] > '9')
            return true;
        pos = end;
    }
    return false;
}

static int ClassifyTokenError(const std::string& body)
{
    if (HasAadstsCode(body, "65001"))
        return kReauthConsent;
    if (HasAadstsCode(body, "50076") || HasAadstsCode(body, "50079"))
        return kReauthMfa;
    static const char* expiredCodes[] = {"70000", "70008", "700082", "70043", "50173", "700084"};
    for (const char* c : expiredCodes)
        if (HasAadstsCode(body, c))
            return kReauthExpired;
    std::string error = SharePointJson::Value::Parse(body).GetString("error");
    if (error == "invalid_grant" || error == "interaction_required")
        return kReauthExpired;
    return kReauthNone;
}

// localized (ANSI, from LoadStr) text -> HTML-escaped UTF-8 for the loopback result page
static std::string AnsiToHtml(const char* text)
{
    int wlen = MultiByteToWideChar(CP_ACP, 0, text, -1, NULL, 0);
    std::wstring wide(wlen > 0 ? wlen : 1, L'\0');
    if (wlen > 0)
        MultiByteToWideChar(CP_ACP, 0, text, -1, &wide[0], wlen);
    std::string utf8 = SharePointHttp::HttpClient::WideToUtf8(wide.c_str());
    std::string out;
    for (char c : utf8)
    {
        switch (c)
        {
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out += c;
        }
    }
    return out;
}

static DWORD s_mainThreadId = 0;
// set while the main thread shows the re-sign-in question or a browser sign-in runs (both pump messages):
// a nested call must not start a second prompt, listener or browser; workers read it too
static std::atomic<bool> s_signInActive{false};
static std::atomic<int> s_pendingReauth{kReauthNone}; // a worker hit a dead token; prompt on the main thread
static std::mutex s_declineMutex;
static std::vector<std::string> s_declinedAccounts; // lower-case e-mails whose re-sign-in prompt was declined
static std::string s_pendingAccount;                // lower-case e-mail s_pendingReauth belongs to (s_declineMutex)

void SetMainThreadId(DWORD threadId)
{
    s_mainThreadId = threadId;
}

static std::string LowerAccount(const std::string& email)
{
    std::string s = email;
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)tolower(c); });
    return s;
}

static bool IsDeclined(const std::string& email)
{
    std::lock_guard<std::mutex> lock(s_declineMutex);
    return std::find(s_declinedAccounts.begin(), s_declinedAccounts.end(), LowerAccount(email)) != s_declinedAccounts.end();
}

static void SetDeclined(const std::string& email)
{
    std::lock_guard<std::mutex> lock(s_declineMutex);
    std::string key = LowerAccount(email);
    if (std::find(s_declinedAccounts.begin(), s_declinedAccounts.end(), key) == s_declinedAccounts.end())
        s_declinedAccounts.push_back(key);
}

static void SetPendingReauth(int kind, const std::string& email)
{
    std::lock_guard<std::mutex> lock(s_declineMutex);
    s_pendingAccount = LowerAccount(email);
    s_pendingReauth = kind;
}

// the pending re-sign-in kind if it was left for 'email', else kReauthNone
static int PendingReauthFor(const std::string& email)
{
    std::lock_guard<std::mutex> lock(s_declineMutex);
    int kind = s_pendingReauth;
    if (kind != kReauthNone && s_pendingAccount != LowerAccount(email))
        return kReauthNone;
    return kind;
}

// any successful sign-in (or switching to an account) re-enables the prompt
static void ClearDeclined(const std::string* email)
{
    std::lock_guard<std::mutex> lock(s_declineMutex);
    if (email == NULL)
        s_declinedAccounts.clear();
    else
        s_declinedAccounts.erase(std::remove(s_declinedAccounts.begin(), s_declinedAccounts.end(), LowerAccount(*email)),
                                 s_declinedAccounts.end());
}

// Removes the stored (DPAPI) refresh token of 'email' from the plugin key and from Accounts\<email>.
static void DeleteStoredRefreshToken(const std::string& email)
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSubKey, 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS)
    {
        RegDeleteValueW(hKey, kRegValRefreshToken);
        RegCloseKey(hKey);
    }
    if (!email.empty())
    {
        std::wstring accSub = std::wstring(kRegAccountsSubKey) + L"\\" + MakeSafeAccountKey(email);
        if (RegOpenKeyExW(HKEY_CURRENT_USER, accSub.c_str(), 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS)
        {
            RegDeleteValueW(hKey, kRegValRefreshToken);
            RegCloseKey(hKey);
        }
    }
}

// Called when the refresh token is dead (kind != kReauthNone; or with an empty refresh token when a
// worker thread left a pending re-sign-in). Drops the token from memory and storage. Only on the main
// thread it asks whether to sign in again and does so; other threads fail fast with a message.
// Returns a fresh access token, or "" (errorOut set).
std::string AuthManager::ReauthAfterExpiry(int kind, const std::string& failedRefreshToken,
                                           const std::string& failedAccount, std::string* errorOut)
{
    auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string account;
    bool hadRefreshToken = false;
    bool stale = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // another call may have signed in meanwhile
        if (!m_tokens.accessToken.empty() && m_tokens.expiresAt > (now + 60))
            return m_tokens.accessToken;
        if (!failedRefreshToken.empty() &&
            (m_tokens.refreshToken != failedRefreshToken ||
             _stricmp(m_tokens.accountEmail.c_str(), failedAccount.c_str()) != 0))
        {
            // a sign-in, an account switch or another refresh replaced the rejected token meanwhile:
            // it is not ours to drop
            stale = true;
        }
        else
        {
            hadRefreshToken = !m_tokens.refreshToken.empty();
            m_tokens.accessToken.clear();
            m_tokens.refreshToken.clear();
            m_tokens.expiresAt = 0;
        }
        account = m_tokens.accountEmail;
    }
    if (stale)
    {
        SharePointLog::Log("Auth: ignoring a refresh failure of a token that was replaced meanwhile");
        return GetValidAccessToken(errorOut);
    }
    if (hadRefreshToken)
        DeleteStoredRefreshToken(account);

    if (kind == kReauthConsent)
    {
        // a new interactive sign-in would end with the same error: no prompt, no browser
        s_pendingReauth = kReauthNone;
        if (errorOut) *errorOut = LoadStr(IDS_AUTH_CONSENT_REQUIRED);
        return "";
    }

    int declinedMsg = kind == kReauthMfa ? IDS_AUTH_MFA_DECLINED : IDS_AUTH_EXPIRED_DECLINED;
    if (GetCurrentThreadId() != s_mainThreadId || s_signInActive)
    {
        // worker thread (e.g. Find) or a nested call while the question or the browser sign-in is up:
        // never prompt or wait
        if (!s_signInActive && !IsDeclined(account))
            SetPendingReauth(kind, account);
        if (errorOut) *errorOut = LoadStr(declinedMsg);
        return "";
    }
    s_pendingReauth = kReauthNone;
    if (IsDeclined(account))
    {
        if (errorOut) *errorOut = LoadStr(declinedMsg);
        return "";
    }

    if (s_signInActive.exchange(true))
    {
        if (errorOut) *errorOut = LoadStr(declinedMsg);
        return "";
    }
    // the message box pumps messages: s_signInActive keeps a nested refresh from showing a second one
    HWND parent = SalamanderGeneral->GetMsgBoxParent();
    if (SalamanderGeneral->ShowMessageBox(LoadStr(kind == kReauthMfa ? IDS_AUTH_MFA_PROMPT : IDS_AUTH_EXPIRED_PROMPT),
                                          LoadStr(IDS_PLUGINNAME), MSGBOX_QUESTION) != IDYES)
    {
        s_signInActive = false;
        SetDeclined(account);
        if (errorOut) *errorOut = LoadStr(declinedMsg);
        return "";
    }
    std::string err;
    bool ok = LaunchInteractiveAuthImpl(parent, &err);
    s_signInActive = false;
    if (!ok)
    {
        // a failed or timed-out sign-in is not a decline: the next operation asks again
        SetPendingReauth(kind, account);
        if (errorOut) *errorOut = err.empty() ? std::string(LoadStr(IDS_STATUS_AUTH_FAILED)) : err;
        return "";
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_tokens.accessToken;
}

std::string AuthManager::GetValidAccessToken(std::string* errorOut)
{
    std::string refreshToken;
    std::string account;
    std::string clientId;
    std::string tenantId;
    std::string clientSecret;

    auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (!m_tokens.accessToken.empty() && m_tokens.expiresAt > (now + 60))
        {
            return m_tokens.accessToken;
        }

        refreshToken = m_tokens.refreshToken;
        account = m_tokens.accountEmail;
        clientId = m_clientId;
        tenantId = m_tenantId.empty() ? kDefaultTenantId : m_tenantId;
        clientSecret = m_clientSecret;
    }

    if (!refreshToken.empty())
    {
        if (clientId.empty())
        {
            if (errorOut) *errorOut = "No Client ID configured";
            return "";
        }

        SharePointHttp::HttpClient http;
        std::string tokenUrl = "https://login.microsoftonline.com/" + tenantId + "/oauth2/v2.0/token";

        std::string body = "client_id=" + SharePointHttp::HttpClient::UrlEncode(clientId) +
                           "&scope=" + SharePointHttp::HttpClient::UrlEncode(kOAuthScope) +
                           "&refresh_token=" + SharePointHttp::HttpClient::UrlEncode(refreshToken) +
                           "&grant_type=refresh_token";

        if (!clientSecret.empty())
        {
            body += "&client_secret=" + SharePointHttp::HttpClient::UrlEncode(clientSecret);
        }

        auto resp = http.Post(tokenUrl, body, "application/x-www-form-urlencoded");
        if (resp.success)
        {
            auto json = SharePointJson::Value::Parse(resp.body);
            std::string newAccessToken = json.GetString("access_token");
            int64_t expiresIn = json.GetInt64("expires_in", 3600);
            std::string newRefreshToken = json.GetString("refresh_token");

            if (!newAccessToken.empty())
            {
                AuthTokens snapshot;
                std::string saveClientId, saveTenantId, saveClientSecret;
                bool discarded = false;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_tokens.refreshToken != refreshToken ||
                        _stricmp(m_tokens.accountEmail.c_str(), account.c_str()) != 0)
                    {
                        // signed in again or switched account while refreshing: these tokens belong to
                        // a session that is gone, never store them under the current account
                        discarded = true;
                    }
                    else
                    {
                        m_tokens.accessToken = newAccessToken;
                        m_tokens.expiresAt = now + expiresIn;
                        if (!newRefreshToken.empty())
                            m_tokens.refreshToken = newRefreshToken;
                        snapshot = m_tokens;
                        saveClientId = m_clientId;
                        saveTenantId = m_tenantId;
                        saveClientSecret = m_clientSecret;
                    }
                }
                if (discarded)
                {
                    SharePointLog::Log("Auth: discarding a token refresh of a session that was replaced meanwhile");
                    return GetValidAccessToken(errorOut);
                }
                WriteTokens(snapshot, saveClientId, saveTenantId, saveClientSecret);
                return snapshot.accessToken;
            }
            else
            {
                if (errorOut) *errorOut = "Failed to parse access_token from refresh response";
            }
        }
        else
        {
            int kind = ClassifyTokenError(resp.body);
            if (kind != kReauthNone)
                return ReauthAfterExpiry(kind, refreshToken, account, errorOut);
            if (errorOut) *errorOut = "Token refresh failed: " + resp.body;
        }
    }
    else
    {
        // a worker thread dropped a dead refresh token: offer the new sign-in here on the main thread
        int pending = PendingReauthFor(account);
        if (pending != kReauthNone && GetCurrentThreadId() == s_mainThreadId && !s_signInActive)
            return ReauthAfterExpiry(pending, std::string(), std::string(), errorOut);
    }

    if (errorOut && errorOut->empty())
    {
        *errorOut = LoadStr(IsDeclined(account) ? IDS_AUTH_EXPIRED_DECLINED : IDS_AUTH_NOT_SIGNED_IN);
    }
    return "";
}

bool AuthManager::RefreshAccessTokenInternal(std::string* errorOut)
{
    return !GetValidAccessToken(errorOut).empty();
}

std::string AuthManager::Base64UrlEncode(const unsigned char* data, size_t length)
{
    static const char base64_chars[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "0123456789-_";

    std::string ret;
    int i = 0;
    unsigned char char_array_3[3];
    unsigned char char_array_4[4];

    while (length--)
    {
        char_array_3[i++] = *(data++);
        if (i == 3)
        {
            char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
            char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
            char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
            char_array_4[3] = char_array_3[2] & 0x3f;

            for (i = 0; (i < 4); i++)
                ret += base64_chars[char_array_4[i]];
            i = 0;
        }
    }

    if (i)
    {
        for (int j = i; j < 3; j++)
            char_array_3[j] = '\0';

        char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
        char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
        char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
        char_array_4[3] = char_array_3[2] & 0x3f;

        for (int j = 0; (j < i + 1); j++)
            ret += base64_chars[char_array_4[j]];
    }

    return ret;
}

std::string AuthManager::UrlDecode(const std::string& in)
{
    std::string out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); ++i)
    {
        if (in[i] == '%' && i + 2 < in.length())
        {
            int h1 = in[i + 1];
            int h2 = in[i + 2];
            auto hexVal = [](int c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int v1 = hexVal(h1);
            int v2 = hexVal(h2);
            if (v1 >= 0 && v2 >= 0)
            {
                out += static_cast<char>((v1 << 4) | v2);
                i += 2;
                continue;
            }
        }
        else if (in[i] == '+')
        {
            out += ' ';
            continue;
        }
        out += in[i];
    }
    return out;
}

std::string AuthManager::GenerateRandomString(size_t length)
{
    std::vector<unsigned char> randomBytes(length);
    HCRYPTPROV hProv = 0;
    if (CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
    {
        CryptGenRandom(hProv, (DWORD)length, randomBytes.data());
        CryptReleaseContext(hProv, 0);
    }
    else
    {
        for (size_t i = 0; i < length; ++i)
            randomBytes[i] = (unsigned char)(rand() % 256);
    }
    return Base64UrlEncode(randomBytes.data(), randomBytes.size()).substr(0, length);
}

std::string AuthManager::ComputePkceChallenge(const std::string& verifier)
{
    unsigned char hash[32] = {0};
    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;

    if (CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
    {
        if (CryptCreateHash(hProv, CALG_SHA_256, 0, 0, &hHash))
        {
            CryptHashData(hHash, (const BYTE*)verifier.data(), (DWORD)verifier.length(), 0);
            DWORD hashLen = sizeof(hash);
            CryptGetHashParam(hHash, HP_HASHVAL, hash, &hashLen, 0);
            CryptDestroyHash(hHash);
        }
        CryptReleaseContext(hProv, 0);
    }

    return Base64UrlEncode(hash, sizeof(hash));
}

bool AuthManager::FetchUserInfo(const std::string& accessToken, std::string& emailOut, std::string& nameOut)
{
    SharePointHttp::HttpClient http;
    auto resp = http.Get("https://graph.microsoft.com/v1.0/me", accessToken);
    if (resp.success)
    {
        auto json = SharePointJson::Value::Parse(resp.body);
        if (json.IsObject())
        {
            std::string email = json.GetString("mail");
            if (email.empty()) email = json.GetString("userPrincipalName");
            emailOut = email;
            nameOut = json.GetString("displayName");
            return true;
        }
    }
    return false;
}

bool AuthManager::LaunchInteractiveAuth(HWND hParent, std::string* errorOut)
{
    // the wait for the browser pumps messages: a second Connect / panel open / re-sign-in must not start
    // another listener and browser
    if (s_signInActive.exchange(true))
    {
        if (errorOut) *errorOut = LoadStr(IDS_AUTH_IN_PROGRESS);
        return false;
    }
    bool ok = LaunchInteractiveAuthImpl(hParent, errorOut);
    s_signInActive = false;
    return ok;
}

// the caller owns s_signInActive
bool AuthManager::LaunchInteractiveAuthImpl(HWND hParent, std::string* errorOut)
{
    std::string clientId;
    std::string tenantId;
    std::string clientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clientId = m_clientId;
        tenantId = m_tenantId.empty() ? kDefaultTenantId : m_tenantId;
        clientSecret = m_clientSecret;
    }

    if (clientId.empty())
    {
        if (errorOut) *errorOut = "Please configure an Application (client) ID first in Settings.";
        return false;
    }

    // Initialize Winsock
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        if (errorOut) *errorOut = "Failed to initialize Winsock";
        return false;
    }

    // Create IPv4 loopback socket
    SOCKET listenSock4 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock4 == INVALID_SOCKET)
    {
        WSACleanup();
        if (errorOut) *errorOut = "Failed to create IPv4 listener socket";
        return false;
    }

    sockaddr_in serverAddr4{};
    serverAddr4.sin_family = AF_INET;
    serverAddr4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    serverAddr4.sin_port = 0; // auto assign port

    if (bind(listenSock4, (sockaddr*)&serverAddr4, sizeof(serverAddr4)) == SOCKET_ERROR)
    {
        closesocket(listenSock4);
        WSACleanup();
        if (errorOut) *errorOut = "Failed to bind IPv4 loopback port";
        return false;
    }

    sockaddr_in boundAddr4{};
    int boundAddrLen4 = sizeof(boundAddr4);
    getsockname(listenSock4, (sockaddr*)&boundAddr4, &boundAddrLen4);
    int port = ntohs(boundAddr4.sin_port);

    if (listen(listenSock4, 5) == SOCKET_ERROR)
    {
        closesocket(listenSock4);
        WSACleanup();
        if (errorOut) *errorOut = "Failed to listen on IPv4 loopback port";
        return false;
    }

    // Also bind IPv6 loopback socket on the SAME port (for browsers resolving localhost -> ::1)
    SOCKET listenSock6 = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock6 != INVALID_SOCKET)
    {
        DWORD v6only = 1;
        setsockopt(listenSock6, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&v6only, sizeof(v6only));
        sockaddr_in6 serverAddr6{};
        serverAddr6.sin6_family = AF_INET6;
        serverAddr6.sin6_addr = in6addr_loopback;
        serverAddr6.sin6_port = htons(port);
        if (bind(listenSock6, (sockaddr*)&serverAddr6, sizeof(serverAddr6)) == SOCKET_ERROR ||
            listen(listenSock6, 5) == SOCKET_ERROR)
        {
            closesocket(listenSock6);
            listenSock6 = INVALID_SOCKET;
        }
    }

    // Set sockets non-blocking for select() timeout handling
    u_long nonBlocking = 1;
    ioctlsocket(listenSock4, FIONBIO, &nonBlocking);
    if (listenSock6 != INVALID_SOCKET)
    {
        ioctlsocket(listenSock6, FIONBIO, &nonBlocking);
    }

    std::string codeVerifier = GenerateRandomString(64);
    std::string codeChallenge = ComputePkceChallenge(codeVerifier);
    std::string state = GenerateRandomString(32);
    std::string redirectUri = "http://localhost:" + std::to_string(port);

    std::string authUrl = "https://login.microsoftonline.com/" + tenantId + "/oauth2/v2.0/authorize"
                          "?client_id=" + SharePointHttp::HttpClient::UrlEncode(clientId) +
                          "&response_type=code" +
                          "&redirect_uri=" + SharePointHttp::HttpClient::UrlEncode(redirectUri) +
                          "&response_mode=query" +
                          "&scope=" + SharePointHttp::HttpClient::UrlEncode(kOAuthScope) +
                          "&state=" + SharePointHttp::HttpClient::UrlEncode(state) +
                          "&code_challenge=" + SharePointHttp::HttpClient::UrlEncode(codeChallenge) +
                          "&code_challenge_method=S256" +
                          "&prompt=select_account";

    SharePointLog::Log("OAuth: Launching browser on port %d", port);
    ShellExecuteA(NULL, "open", authUrl.c_str(), NULL, NULL, SW_SHOWNORMAL);

    std::string authCode;
    auto startTime = std::chrono::steady_clock::now();
    bool received = false;
    bool failed = false; // error redirect (error= / error_description=) from the identity provider

    while (!received && !failed)
    {
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsed > 180) // 3 minutes timeout
        {
            if (errorOut) *errorOut = LoadStr(IDS_AUTH_TIMEOUT);
            break;
        }

        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listenSock4, &readSet);
        if (listenSock6 != INVALID_SOCKET)
        {
            FD_SET(listenSock6, &readSet);
        }

        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000; // 200ms

        int sel = select(0, &readSet, NULL, NULL, &tv);
        if (sel > 0)
        {
            SOCKET readySock = INVALID_SOCKET;
            if (FD_ISSET(listenSock4, &readSet)) readySock = listenSock4;
            else if (listenSock6 != INVALID_SOCKET && FD_ISSET(listenSock6, &readSet)) readySock = listenSock6;

            if (readySock != INVALID_SOCKET)
            {
                SOCKET clientSock = accept(readySock, NULL, NULL);
                if (clientSock != INVALID_SOCKET)
                {
                    // Set client socket to blocking with a 5 second timeout
                    u_long clientNonBlocking = 0;
                    ioctlsocket(clientSock, FIONBIO, &clientNonBlocking);
                    DWORD rcvTimeout = 5000;
                    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout, sizeof(rcvTimeout));

                    std::string req;
                    char reqBuf[4096];
                    while (true)
                    {
                        int bytesRead = recv(clientSock, reqBuf, sizeof(reqBuf), 0);
                        if (bytesRead <= 0) break;
                        req.append(reqBuf, bytesRead);
                        if (req.find("\r\n\r\n") != std::string::npos || req.find("\n\n") != std::string::npos)
                            break;
                        if (req.length() > 65536)
                            break;
                    }

                    SharePointLog::Log("OAuth: Received HTTP request (%u bytes)", (unsigned int)req.length());

                    if (!req.empty())
                    {
                        size_t qmark = req.find('?');
                        size_t endPos = req.find(" HTTP/", qmark != std::string::npos ? qmark : 0);

                        if (qmark != std::string::npos && endPos != std::string::npos && endPos > qmark)
                        {
                            std::string query = req.substr(qmark + 1, endPos - (qmark + 1));
                            std::stringstream ss(query);
                            std::string param;
                            std::string recvState;
                            std::string recvCode;
                            std::string recvError;
                            std::string recvErrorDesc;

                            while (std::getline(ss, param, '&'))
                            {
                                size_t eq = param.find('=');
                                if (eq != std::string::npos)
                                {
                                    std::string key = param.substr(0, eq);
                                    std::string raw = param.substr(eq + 1);
                                    std::replace(raw.begin(), raw.end(), '+', ' ');
                                    std::string val = UrlDecode(raw);
                                    if (key == "code") recvCode = val;
                                    else if (key == "state") recvState = val;
                                    else if (key == "error") recvError = val;
                                    else if (key == "error_description") recvErrorDesc = val;
                                }
                            }

                            if (recvState == state && !recvError.empty())
                            {
                                // the identity provider rejected the sign-in: stop waiting now
                                failed = true;
                                std::string detail = recvErrorDesc.empty() ? recvError : recvError + ": " + recvErrorDesc;
                                SharePointLog::Log("OAuth: Error redirect: %s", detail.c_str());
                                std::string msg;
                                if (HasAadstsCode(recvErrorDesc, "65001") || recvError == "consent_required")
                                    msg = LoadStr(IDS_AUTH_CONSENT_REQUIRED);
                                else
                                {
                                    char buf[2048];
                                    _snprintf_s(buf, _TRUNCATE, LoadStr(IDS_AUTH_REDIRECT_ERROR_FMT), detail.c_str());
                                    msg = buf;
                                }
                                if (errorOut) *errorOut = msg;
                            }
                            else if (!recvCode.empty() && recvState == state)
                            {
                                authCode = recvCode;
                                received = true;
                                SharePointLog::Log("OAuth: Authorization code successfully captured!");
                            }
                        }

                        // Send response HTML back to browser (only a real result gets a page)
                        std::string htmlBody;
                        if (received || failed)
                        {
                            htmlBody =
                                "<!DOCTYPE html><html><head><meta charset='utf-8'><title>Open Salamander - SharePoint</title>"
                                "<style>body{font-family:Segoe UI,sans-serif;background:#1e1e1e;color:#fff;text-align:center;padding-top:60px;}"
                                "h1{color:#00a4ef;}h1.err{color:#f1707b;}.box{background:#2d2d2d;display:inline-block;padding:30px 50px;border-radius:8px;box-shadow:0 4px 12px rgba(0,0,0,0.5);}</style></head>"
                                "<body><div class='box'><h1" + std::string(failed ? " class='err'>" : ">") +
                                AnsiToHtml(LoadStr(failed ? IDS_AUTH_PAGE_ERR_TITLE : IDS_AUTH_PAGE_OK_TITLE)) + "</h1><p>" +
                                AnsiToHtml(LoadStr(failed ? IDS_AUTH_PAGE_ERR_TEXT : IDS_AUTH_PAGE_OK_TEXT)) +
                                "</p></div></body></html>";
                        }
                        std::string status = (received || failed) ? "200 OK" : "404 Not Found";

                        std::string resp = "HTTP/1.1 " + status + "\r\n"
                                           "Content-Type: text/html; charset=utf-8\r\n"
                                           "Content-Length: " + std::to_string(htmlBody.length()) + "\r\n"
                                           "Connection: close\r\n\r\n" + htmlBody;

                        send(clientSock, resp.c_str(), (int)resp.length(), 0);
                    }
                    shutdown(clientSock, SD_BOTH);
                    closesocket(clientSock);
                }
            }
        }

        // Process Windows messages to prevent IDE / Salamander freezing
        MSG msg;
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }

    closesocket(listenSock4);
    if (listenSock6 != INVALID_SOCKET)
    {
        closesocket(listenSock6);
    }
    WSACleanup();

    if (!received || authCode.empty())
    {
        if (errorOut && errorOut->empty()) *errorOut = "Authorization code was not received";
        return false;
    }

    // Exchange auth code for tokens
    SharePointHttp::HttpClient http;
    std::string tokenUrl = "https://login.microsoftonline.com/" + tenantId + "/oauth2/v2.0/token";

    std::string body = "client_id=" + SharePointHttp::HttpClient::UrlEncode(clientId) +
                       "&scope=" + SharePointHttp::HttpClient::UrlEncode(kOAuthScope) +
                       "&code=" + SharePointHttp::HttpClient::UrlEncode(authCode) +
                       "&redirect_uri=" + SharePointHttp::HttpClient::UrlEncode(redirectUri) +
                       "&grant_type=authorization_code" +
                       "&code_verifier=" + SharePointHttp::HttpClient::UrlEncode(codeVerifier);

    if (!clientSecret.empty())
    {
        body += "&client_secret=" + SharePointHttp::HttpClient::UrlEncode(clientSecret);
    }

    auto resp = http.Post(tokenUrl, body, "application/x-www-form-urlencoded");
    if (!resp.success)
    {
        if (errorOut) *errorOut = "Token exchange failed: " + resp.body;
        return false;
    }

    auto json = SharePointJson::Value::Parse(resp.body);
    std::string accessToken = json.GetString("access_token");
    std::string refreshToken = json.GetString("refresh_token");
    int64_t expiresIn = json.GetInt64("expires_in", 3600);

    if (accessToken.empty())
    {
        if (errorOut) *errorOut = "No access_token returned by identity provider";
        return false;
    }

    auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // who signed in: the tokens are stored under this account (never under the previous one)
    std::string email, name;
    if (!FetchUserInfo(accessToken, email, name))
        SharePointLog::Log("OAuth: could not read the signed-in account");

    AuthTokens snapshot;
    std::string saveClientId, saveTenantId, saveClientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tokens.accessToken = accessToken;
        m_tokens.refreshToken = refreshToken;
        m_tokens.expiresAt = now + expiresIn;
        m_tokens.tenantId = tenantId;
        m_tokens.accountEmail = email;
        m_tokens.accountName = name;
        snapshot = m_tokens;
        saveClientId = m_clientId;
        saveTenantId = m_tenantId;
        saveClientSecret = m_clientSecret;
    }
    WriteTokens(snapshot, saveClientId, saveTenantId, saveClientSecret);

    // a successful sign-in re-enables the re-sign-in prompt for every account
    ClearDeclined(NULL);
    s_pendingReauth = kReauthNone;
    return true;
}

void AuthManager::Logout()
{
    std::string email;
    std::string saveClientId, saveTenantId, saveClientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        email = m_tokens.accountEmail;
        m_tokens = AuthTokens();
        saveClientId = m_clientId;
        saveTenantId = m_tenantId;
        saveClientSecret = m_clientSecret;
    }
    WriteTokens(AuthTokens(), saveClientId, saveTenantId, saveClientSecret); // clears the plugin-key copy (email is blank now)
    DeleteStoredRefreshToken(email); // ... and the Accounts\<email> copy SaveTokens no longer sees
}

bool AuthManager::SaveTokens()
{
    AuthTokens snapshot;
    std::string saveClientId, saveTenantId, saveClientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot = m_tokens;
        saveClientId = m_clientId;
        saveTenantId = m_tenantId;
        saveClientSecret = m_clientSecret;
    }
    return WriteTokens(snapshot, saveClientId, saveTenantId, saveClientSecret);
}

bool AuthManager::WriteTokens(const AuthTokens& tokens, const std::string& clientId,
                              const std::string& tenantId, const std::string& clientSecret)
{
    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegSubKey, 0, NULL, 0, KEY_WRITE, NULL, &hKey, NULL) != ERROR_SUCCESS)
    {
        return false;
    }

    RegSetValueExW(hKey, kRegValClientId, 0, REG_SZ,
                   (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(clientId).c_str(),
                   (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(clientId).length() + 1) * sizeof(wchar_t));

    RegSetValueExW(hKey, kRegValTenantId, 0, REG_SZ,
                   (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tenantId).c_str(),
                   (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tenantId).length() + 1) * sizeof(wchar_t));

    RegSetValueExW(hKey, kRegValAccountEmail, 0, REG_SZ,
                   (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tokens.accountEmail).c_str(),
                   (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tokens.accountEmail).length() + 1) * sizeof(wchar_t));

    RegSetValueExW(hKey, kRegValAccountName, 0, REG_SZ,
                   (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tokens.accountName).c_str(),
                   (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tokens.accountName).length() + 1) * sizeof(wchar_t));

    RegSetValueExW(hKey, kRegValActiveAccount, 0, REG_SZ,
                   (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tokens.accountEmail).c_str(),
                   (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tokens.accountEmail).length() + 1) * sizeof(wchar_t));

    if (!tokens.refreshToken.empty())
    {
        std::vector<BYTE> encrypted;
        if (DpapiEncrypt(tokens.refreshToken, L"SharePointRefreshToken", encrypted))
        {
            RegSetValueExW(hKey, kRegValRefreshToken, 0, REG_BINARY, encrypted.data(), (DWORD)encrypted.size());
        }
    }
    else
    {
        RegDeleteValueW(hKey, kRegValRefreshToken);
    }

    if (!clientSecret.empty())
    {
        std::vector<BYTE> encryptedSecret;
        if (DpapiEncrypt(clientSecret, L"SharePointClientSecret", encryptedSecret))
        {
            RegSetValueExW(hKey, kRegValEncryptedClientSecret, 0, REG_BINARY, encryptedSecret.data(), (DWORD)encryptedSecret.size());
        }
    }
    else
    {
        RegDeleteValueW(hKey, kRegValEncryptedClientSecret);
    }

    RegCloseKey(hKey);

    // Save to multi-account storage
    if (!tokens.accountEmail.empty())
    {
        std::wstring accSub = std::wstring(kRegAccountsSubKey) + L"\\" + MakeSafeAccountKey(tokens.accountEmail);
        HKEY hAccKey = NULL;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, accSub.c_str(), 0, NULL, 0, KEY_WRITE, NULL, &hAccKey, NULL) == ERROR_SUCCESS)
        {
            RegSetValueExW(hAccKey, kRegValAccountEmail, 0, REG_SZ,
                           (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tokens.accountEmail).c_str(),
                           (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tokens.accountEmail).length() + 1) * sizeof(wchar_t));

            RegSetValueExW(hAccKey, kRegValAccountName, 0, REG_SZ,
                           (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tokens.accountName).c_str(),
                           (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tokens.accountName).length() + 1) * sizeof(wchar_t));

            RegSetValueExW(hAccKey, kRegValClientId, 0, REG_SZ,
                           (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(clientId).c_str(),
                           (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(clientId).length() + 1) * sizeof(wchar_t));

            RegSetValueExW(hAccKey, kRegValTenantId, 0, REG_SZ,
                           (const BYTE*)SharePointHttp::HttpClient::Utf8ToWide(tenantId).c_str(),
                           (DWORD)(SharePointHttp::HttpClient::Utf8ToWide(tenantId).length() + 1) * sizeof(wchar_t));

            if (!tokens.refreshToken.empty())
            {
                std::vector<BYTE> encrypted;
                if (DpapiEncrypt(tokens.refreshToken, L"SharePointRefreshToken", encrypted))
                {
                    RegSetValueExW(hAccKey, kRegValRefreshToken, 0, REG_BINARY, encrypted.data(), (DWORD)encrypted.size());
                }
            }
            else
            {
                RegDeleteValueW(hAccKey, kRegValRefreshToken);
            }
            if (!clientSecret.empty())
            {
                std::vector<BYTE> encryptedSecret;
                if (DpapiEncrypt(clientSecret, L"SharePointClientSecret", encryptedSecret))
                {
                    RegSetValueExW(hAccKey, kRegValEncryptedClientSecret, 0, REG_BINARY, encryptedSecret.data(), (DWORD)encryptedSecret.size());
                }
            }
            RegCloseKey(hAccKey);
        }
    }

    return true;
}

bool AuthManager::LoadSavedTokens()
{
    AuthTokens tokens;
    std::string clientId, tenantId, clientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tokens = m_tokens;
        clientId = m_clientId;
        tenantId = m_tenantId;
        clientSecret = m_clientSecret;
    }
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSubKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
    {
        return false;
    }

    wchar_t strBuf[512] = {0};
    DWORD bufSize = sizeof(strBuf);

    if (RegGetValueW(hKey, NULL, kRegValClientId, RRF_RT_REG_SZ, NULL, strBuf, &bufSize) == ERROR_SUCCESS)
    {
        clientId = SharePointHttp::HttpClient::WideToUtf8(strBuf);
    }

    bufSize = sizeof(strBuf);
    if (RegGetValueW(hKey, NULL, kRegValTenantId, RRF_RT_REG_SZ, NULL, strBuf, &bufSize) == ERROR_SUCCESS)
    {
        tenantId = SharePointHttp::HttpClient::WideToUtf8(strBuf);
    }
    if (tenantId.empty()) tenantId = kDefaultTenantId;

    bufSize = sizeof(strBuf);
    if (RegGetValueW(hKey, NULL, kRegValAccountEmail, RRF_RT_REG_SZ, NULL, strBuf, &bufSize) == ERROR_SUCCESS)
    {
        tokens.accountEmail = SharePointHttp::HttpClient::WideToUtf8(strBuf);
    }

    bufSize = sizeof(strBuf);
    if (RegGetValueW(hKey, NULL, kRegValAccountName, RRF_RT_REG_SZ, NULL, strBuf, &bufSize) == ERROR_SUCCESS)
    {
        tokens.accountName = SharePointHttp::HttpClient::WideToUtf8(strBuf);
    }

    DWORD binSize = 0;
    if (RegGetValueW(hKey, NULL, kRegValRefreshToken, RRF_RT_REG_BINARY, NULL, NULL, &binSize) == ERROR_SUCCESS && binSize > 0)
    {
        std::vector<BYTE> encBytes(binSize);
        if (RegGetValueW(hKey, NULL, kRegValRefreshToken, RRF_RT_REG_BINARY, NULL, encBytes.data(), &binSize) == ERROR_SUCCESS)
        {
            DpapiDecrypt(encBytes.data(), (DWORD)encBytes.size(), tokens.refreshToken);
        }
    }

    binSize = 0;
    if (RegGetValueW(hKey, NULL, kRegValEncryptedClientSecret, RRF_RT_REG_BINARY, NULL, NULL, &binSize) == ERROR_SUCCESS && binSize > 0)
    {
        std::vector<BYTE> encBytes(binSize);
        if (RegGetValueW(hKey, NULL, kRegValEncryptedClientSecret, RRF_RT_REG_BINARY, NULL, encBytes.data(), &binSize) == ERROR_SUCCESS)
        {
            DpapiDecrypt(encBytes.data(), (DWORD)encBytes.size(), clientSecret);
        }
    }

    RegCloseKey(hKey);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_tokens = tokens;
    m_clientId = clientId;
    m_tenantId = tenantId;
    m_clientSecret = clientSecret;
    return !m_tokens.refreshToken.empty();
}

std::vector<AccountProfile> AuthManager::GetAccounts()
{
    std::vector<AccountProfile> list;
    AuthTokens tokens;
    std::string clientId, tenantId, clientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tokens = m_tokens;
        clientId = m_clientId;
        tenantId = m_tenantId;
        clientSecret = m_clientSecret;
    }
    HKEY hAccountsKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegAccountsSubKey, 0, KEY_READ, &hAccountsKey) != ERROR_SUCCESS)
    {
        if (!tokens.accountEmail.empty())
        {
            AccountProfile p;
            p.email = tokens.accountEmail;
            p.displayName = tokens.accountName;
            p.clientId = clientId;
            p.tenantId = tenantId;
            p.clientSecret = clientSecret;
            p.isActive = true;
            list.push_back(p);
        }
        return list;
    }

    DWORD index = 0;
    wchar_t subKeyName[256];
    DWORD subKeyLen = sizeof(subKeyName) / sizeof(subKeyName[0]);

    while (RegEnumKeyExW(hAccountsKey, index++, subKeyName, &subKeyLen, NULL, NULL, NULL, NULL) == ERROR_SUCCESS)
    {
        subKeyLen = sizeof(subKeyName) / sizeof(subKeyName[0]);
        HKEY hAcc = NULL;
        if (RegOpenKeyExW(hAccountsKey, subKeyName, 0, KEY_READ, &hAcc) == ERROR_SUCCESS)
        {
            AccountProfile profile;
            wchar_t valBuf[512] = {0};
            DWORD valSize = sizeof(valBuf);

            if (RegGetValueW(hAcc, NULL, kRegValAccountEmail, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
                profile.email = SharePointHttp::HttpClient::WideToUtf8(valBuf);

            valSize = sizeof(valBuf);
            if (RegGetValueW(hAcc, NULL, kRegValAccountName, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
                profile.displayName = SharePointHttp::HttpClient::WideToUtf8(valBuf);

            valSize = sizeof(valBuf);
            if (RegGetValueW(hAcc, NULL, kRegValClientId, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
                profile.clientId = SharePointHttp::HttpClient::WideToUtf8(valBuf);

            valSize = sizeof(valBuf);
            if (RegGetValueW(hAcc, NULL, kRegValTenantId, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
                profile.tenantId = SharePointHttp::HttpClient::WideToUtf8(valBuf);

            DWORD binSize = 0;
            if (RegGetValueW(hAcc, NULL, kRegValEncryptedClientSecret, RRF_RT_REG_BINARY, NULL, NULL, &binSize) == ERROR_SUCCESS && binSize > 0)
            {
                std::vector<BYTE> encBytes(binSize);
                if (RegGetValueW(hAcc, NULL, kRegValEncryptedClientSecret, RRF_RT_REG_BINARY, NULL, encBytes.data(), &binSize) == ERROR_SUCCESS)
                {
                    DpapiDecrypt(encBytes.data(), (DWORD)encBytes.size(), profile.clientSecret);
                }
            }

            profile.isActive = (_stricmp(profile.email.c_str(), tokens.accountEmail.c_str()) == 0);
            if (!profile.email.empty())
            {
                list.push_back(profile);
            }
            RegCloseKey(hAcc);
        }
    }
    RegCloseKey(hAccountsKey);

    return list;
}

bool AuthManager::SwitchAccount(const std::string& email)
{
    if (email.empty()) return false;

    std::wstring accSub = std::wstring(kRegAccountsSubKey) + L"\\" + MakeSafeAccountKey(email);
    HKEY hAcc = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, accSub.c_str(), 0, KEY_READ, &hAcc) != ERROR_SUCCESS)
    {
        return false;
    }

    // read the account outside the lock; the client settings stay unless the account stores its own
    AuthTokens tokens;
    std::string clientId, tenantId, clientSecret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clientId = m_clientId;
        tenantId = m_tenantId;
        clientSecret = m_clientSecret;
    }

    wchar_t valBuf[512] = {0};
    DWORD valSize = sizeof(valBuf);

    if (RegGetValueW(hAcc, NULL, kRegValAccountEmail, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
        tokens.accountEmail = SharePointHttp::HttpClient::WideToUtf8(valBuf);

    valSize = sizeof(valBuf);
    if (RegGetValueW(hAcc, NULL, kRegValAccountName, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
        tokens.accountName = SharePointHttp::HttpClient::WideToUtf8(valBuf);

    valSize = sizeof(valBuf);
    if (RegGetValueW(hAcc, NULL, kRegValClientId, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
        clientId = SharePointHttp::HttpClient::WideToUtf8(valBuf);

    valSize = sizeof(valBuf);
    if (RegGetValueW(hAcc, NULL, kRegValTenantId, RRF_RT_REG_SZ, NULL, valBuf, &valSize) == ERROR_SUCCESS)
        tenantId = SharePointHttp::HttpClient::WideToUtf8(valBuf);

    DWORD binSize = 0;
    if (RegGetValueW(hAcc, NULL, kRegValRefreshToken, RRF_RT_REG_BINARY, NULL, NULL, &binSize) == ERROR_SUCCESS && binSize > 0)
    {
        std::vector<BYTE> encBytes(binSize);
        if (RegGetValueW(hAcc, NULL, kRegValRefreshToken, RRF_RT_REG_BINARY, NULL, encBytes.data(), &binSize) == ERROR_SUCCESS)
        {
            DpapiDecrypt(encBytes.data(), (DWORD)encBytes.size(), tokens.refreshToken);
        }
    }

    binSize = 0;
    if (RegGetValueW(hAcc, NULL, kRegValEncryptedClientSecret, RRF_RT_REG_BINARY, NULL, NULL, &binSize) == ERROR_SUCCESS && binSize > 0)
    {
        std::vector<BYTE> encBytes(binSize);
        if (RegGetValueW(hAcc, NULL, kRegValEncryptedClientSecret, RRF_RT_REG_BINARY, NULL, encBytes.data(), &binSize) == ERROR_SUCCESS)
        {
            DpapiDecrypt(encBytes.data(), (DWORD)encBytes.size(), clientSecret);
        }
    }

    RegCloseKey(hAcc);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tokens = tokens;
        m_clientId = clientId;
        m_tenantId = tenantId;
        m_clientSecret = clientSecret;
    }
    WriteTokens(tokens, clientId, tenantId, clientSecret);
    // switching to an account re-enables its re-sign-in prompt
    ClearDeclined(&tokens.accountEmail);
    s_pendingReauth = kReauthNone;
    return true;
}

bool AuthManager::RemoveAccount(const std::string& email)
{
    if (email.empty()) return false;

    std::wstring accSub = std::wstring(kRegAccountsSubKey) + L"\\" + MakeSafeAccountKey(email);
    RegDeleteKeyW(HKEY_CURRENT_USER, accSub.c_str());

    if (_stricmp(GetTokens().accountEmail.c_str(), email.c_str()) == 0)
    {
        Logout();
    }
    return true;
}

bool AuthManager::AddAccount(HWND hParent, std::string* errorOut)
{
    return LaunchInteractiveAuth(hParent, errorOut);
}

bool AuthManager::SaveAccountKeys(const std::string& email,
                                  const std::string& clientId,
                                  const std::string& tenantId,
                                  const std::string& clientSecret)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_clientId = clientId;
        m_tenantId = tenantId.empty() ? kDefaultTenantId : tenantId;
        m_clientSecret = clientSecret;
    }
    return SaveTokens();
}

} // namespace SharePointAuth
