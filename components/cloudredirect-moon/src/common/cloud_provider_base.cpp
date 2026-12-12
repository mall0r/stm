// Shared OAuth2 provider logic.

#include "cloud_provider_base.h"
#include "json.h"
#include "log.h"

#include <charconv>
#include <ctime>
#include <thread>
#include <chrono>
#include <atomic>
#include <random>
#include <cstdlib>
#include <algorithm>

using HttpUtil::HttpResp;

namespace {
uint64_t SteadyNowMs() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count();
}

int ParseRetryAfterSeconds(const HttpResp& r) {
    auto it = r.headers.find("retry-after");
    if (it == r.headers.end()) return 0;
    char* end = nullptr;
    long v = std::strtol(it->second.c_str(), &end, 10);
    if (end == it->second.c_str() || v <= 0) return 0;
    return (int)std::min<long>(v, 300); // cap 5 min
}
} // namespace

// HTTP 429/403 hit counter for batch throughput telemetry.
std::atomic<uint64_t> g_rateLimitHits{0};

// In-flight upload byte cap (see header). Default 24 MB; overridden from
// config.json "upload_inflight_mb" at DLL init.
std::atomic<uint64_t> g_uploadInFlightCapBytes{24ull << 20};

// ── ParsePath ──────────────────────────────────────────────────────────────

bool CloudProviderBase::ParsePath(const std::string& path,
                                   uint32_t& accountId, uint32_t& appId,
                                   std::string& relFilename) {
    size_t s1 = path.find('/');
    size_t accountEnd = (s1 != std::string::npos) ? s1 : path.size();
    auto r1 = std::from_chars(path.data(), path.data() + accountEnd, accountId);
    if (r1.ec != std::errc{}) return false;
    if (r1.ptr != path.data() + accountEnd) return false;

    if (s1 == std::string::npos || s1 + 1 >= path.size()) {
        appId = kNoAppId;
        relFilename.clear();
        return true;
    }

    size_t s2 = path.find('/', s1 + 1);
    size_t appEnd = (s2 != std::string::npos) ? s2 : path.size();
    auto r2 = std::from_chars(path.data() + s1 + 1, path.data() + appEnd, appId);
    if (r2.ec != std::errc{}) return false;
    if (r2.ptr != path.data() + appEnd) return false;
    if (appId == kNoAppId) return false;  // reserved sentinel must not collide

    relFilename = (s2 != std::string::npos && s2 + 1 < path.size())
                  ? path.substr(s2 + 1) : std::string();
    return true;
}

// ── Provider request pacing ────────────────────────────────────────────────

void ProviderDeadline::SleepFor(Millis wait) {
    if (!HasWaitPump()) {
        std::this_thread::sleep_for(wait);
        return;
    }
    const auto until = Clock::now() + wait;
    for (auto now = Clock::now(); now < until; now = Clock::now()) {
        PulseWait();
        std::this_thread::sleep_until((std::min)(until, now + kWaitPulse));
    }
}

uint64_t CloudProviderBase::QuotaWaitMs() const noexcept {
    const auto blockedUntil = m_quotaBlockedUntilMs.load(std::memory_order_relaxed);
    const auto now = SteadyNowMs();
    return blockedUntil > now ? blockedUntil - now : 0;
}

bool CloudProviderBase::StartApiCall() {
    using std::chrono::milliseconds;
    for (;;) {
        if (QuotaWaitMs() || ProviderDeadline::Limit(milliseconds(1)).count() == 0) return false;
        auto last = m_lastApiCallTick.load(std::memory_order_relaxed);
        const auto now = SteadyNowMs();
        const auto next = last + ApiSpacingMs();
        if (last && now < next) {
            const auto wait = milliseconds(next - now);
            if (ProviderDeadline::Limit(wait) < wait) return false;
            ProviderDeadline::SleepFor(wait);
            continue;
        }
        // Claim the slot at dispatch, not before sleeping. Workers waking
        // late must not all send requests whose reserved slots have expired.
        if (m_lastApiCallTick.compare_exchange_weak(last, now, std::memory_order_relaxed))
            return QuotaWaitMs() == 0;
    }
}

bool CloudProviderBase::NoteRateLimit(const char* method, int attempt, const HttpResp& response) {
    if (!IsRateLimited(response.status, response.body)) return false;
    g_rateLimitHits.fetch_add(1, std::memory_order_relaxed);
    const int retryAfter = ParseRetryAfterSeconds(response);
    const uint64_t cooldownMs = retryAfter > 0 ? (uint64_t)retryAfter * 1000ull : 60000ull;
    const auto deadline = SteadyNowMs() + cooldownMs;
    auto previous = m_quotaBlockedUntilMs.load(std::memory_order_relaxed);
    while (previous < deadline && !m_quotaBlockedUntilMs.compare_exchange_weak(
               previous, deadline, std::memory_order_relaxed)) {}
    const char* reason = response.body.find("userRateLimitExceeded") != std::string::npos ?
        "userRateLimitExceeded" : response.body.find("rateLimitExceeded") != std::string::npos ?
        "rateLimitExceeded" : "throttled";
    LOG("%s Rate limited (%s attempt %d, HTTP %d, %s) -- quota circuit open %llums",
        LogTag(), method, attempt, response.status, reason, (unsigned long long)cooldownMs);
    return true;
}

// ── Token lifecycle ────────────────────────────────────────────────────────

bool CloudProviderBase::LoadTokens() {
    m_tok = {};
    if (!m_tokenStore) {
        LOG("%s LoadTokens: no token store configured", LogTag());
        return false;
    }
    auto content = m_tokenStore->Read(m_tokenPath);
    if (content.empty()) {
        // Token store already logged the specific error
        return false;
    }
    const auto j = Json::Parse(content);
    const auto clientId = OAuthClientId();
    if (!clientId.empty() && j.has("oauth_client_id") && j["oauth_client_id"].str() != clientId) {
        LOG("%s Token does not match the configured OAuth client -- authorize again in Lumen", LogTag());
        return false;
    }
    m_tok.refresh = j["refresh_token"].str();
    if (m_tok.refresh.empty()) {
        LOG("%s LoadTokens: token file exists but refresh_token is empty/missing", LogTag());
        return false;
    }
    if (VerifyUnboundToken() && !j.has("oauth_client_id")) {
        // An old access token might still work but bill the shared project.
        // Only a refresh accepted for the configured client proves the binding.
        LOG("%s Verifying legacy token with the configured OAuth client before use", LogTag());
    } else {
        m_tok.access = j["access_token"].str();
        m_tok.expiresAt = j["expires_at"].integer();
    }
    return true;
}

bool CloudProviderBase::SaveTokens() {
    if (!m_tokenStore) return false;
    auto obj = Json::Object();
    obj.objVal["access_token"] = Json::String(m_tok.access);
    obj.objVal["refresh_token"] = Json::String(m_tok.refresh);
    obj.objVal["expires_at"] = Json::Number((double)m_tok.expiresAt);
    if (const auto clientId = OAuthClientId(); !clientId.empty())
        obj.objVal["oauth_client_id"] = Json::String(std::string(clientId));

    std::string json = Json::Stringify(obj);
    if (!m_tokenStore->Write(m_tokenPath, json)) {
        LOG("%s WARNING: SaveTokens failed (write error)", LogTag());
        return false;
    }
    return true;
}

bool CloudProviderBase::TokenValid() const {
    return !m_tok.access.empty() && (int64_t)time(nullptr) < m_tok.expiresAt - 60;
}

bool CloudProviderBase::RefreshAccessToken() {
    std::string refreshTok;
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        refreshTok = m_tok.refresh;
    }

    std::string body = BuildRefreshBody(refreshTok);
    auto r = Request("POST", TokenEndpointHost(), TokenEndpointPath(), body,
                     {"Content-Type: application/x-www-form-urlencoded"});
    if (r.status != 200) {
        const auto error = Json::Parse(r.body)["error"].str();
        if (error == "invalid_client" || error == "invalid_grant" || error == "unauthorized_client")
            LOG("%s Token refresh failed: HTTP %d (%s)", LogTag(), r.status, error.c_str());
        else
            LOG("%s Token refresh failed: HTTP %d", LogTag(), r.status);
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_lastRefreshFailTime = (int64_t)time(nullptr);
        }
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return false;
    }
    auto j = Json::Parse(r.body);
    std::string newAccess = j["access_token"].str();
    if (newAccess.empty()) {
        LOG("%s Token refresh response missing access_token", LogTag());
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_lastRefreshFailTime = (int64_t)time(nullptr);
        }
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return false;
    }
    int64_t expiresIn = j["expires_in"].integer();
    auto newRefresh = j["refresh_token"].str();

    std::lock_guard<std::mutex> lock(m_mtx);
    m_tok.access = std::move(newAccess);
    m_tok.expiresAt = (int64_t)time(nullptr) + expiresIn;
    if (!newRefresh.empty()) m_tok.refresh = std::move(newRefresh);
    if (!SaveTokens()) {
        LOG("%s WARNING: rotated refresh token may be lost if process crashes!", LogTag());
    }
    m_lastRefreshFailTime = 0;
    LOG("%s Token refreshed, valid for %lld s", LogTag(), (long long)expiresIn);
    return true;
}

std::string CloudProviderBase::GetAccessToken() {
    std::unique_lock<std::mutex> lock(m_mtx);

    if (TokenValid()) return m_tok.access;
    if (m_tok.refresh.empty()) {
        LOG("%s GetAccessToken: no refresh token", LogTag());
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return {};
    }

    if (m_refreshing) {
        const auto wait = ProviderDeadline::Limit(std::chrono::seconds(30));
        const auto refreshed = [this] { return !m_refreshing; };
        if (ProviderDeadline::HasWaitPump()) {
            using std::chrono::steady_clock;
            const auto until = steady_clock::now() + wait;
            while (!refreshed()) {
                const auto now = steady_clock::now();
                if (now >= until) break;
                lock.unlock();
                ProviderDeadline::PulseWait();
                lock.lock();
                m_refreshCv.wait_until(lock, (std::min)(until, now + ProviderDeadline::kWaitPulse), refreshed);
            }
        } else {
            m_refreshCv.wait_for(lock, wait, refreshed);
        }
        if (!refreshed()) {
            LOG("%s GetAccessToken: timed out waiting for in-flight refresh", LogTag());
            return {};
        }
        if (TokenValid()) return m_tok.access;
        LOG("%s GetAccessToken: other thread refresh failed", LogTag());
        return {};
    }

    if (m_lastRefreshFailTime > 0 &&
        (int64_t)time(nullptr) - m_lastRefreshFailTime < REFRESH_BACKOFF_SECS) {
        LOG("%s GetAccessToken: in backoff period", LogTag());
        return {};
    }

    m_refreshing = true;
    lock.unlock();

    bool ok = RefreshAccessToken();

    lock.lock();
    m_refreshing = false;
    m_refreshCv.notify_all();

    if (!ok) return {};
    return m_tok.access;
}

// ── Transport delegation ───────────────────────────────────────────────────

HttpResp CloudProviderBase::Request(const char* method, const char* host,
                                     const std::string& path,
                                     const std::string& body,
                                     const std::vector<std::string>& hdrs) {
    if (!m_transport || !m_transport->IsReady()) return {};
    return m_transport->Request(method, host, path, body, hdrs);
}

HttpResp CloudProviderBase::RequestUrl(const char* method, const std::string& fullUrl,
                                        const std::string& body,
                                        const std::vector<std::string>& hdrs) {
    if (!m_transport || !m_transport->IsReady()) return {};
    return m_transport->RequestUrl(method, fullUrl, body, hdrs);
}

HttpResp CloudProviderBase::AuthenticatedGetWithRedirect(const std::string& path) {
    auto token = GetAccessToken();
    if (token.empty()) return {};
    if (!m_transport || !m_transport->IsReady()) return {};

    if (!StartApiCall()) return {};
    std::string authHeader = "Authorization: Bearer " + token;
    return m_transport->AuthenticatedGetWithRedirect(ApiHost(), path, authHeader);
}

// ── API request with retry ─────────────────────────────────────────────────

HttpResp CloudProviderBase::ApiGet(const std::string& path) {
    return ApiRequest("GET", path, {}, {});
}

HttpResp CloudProviderBase::ApiRequest(const char* method, const std::string& path,
                                        const std::string& body,
                                        const std::string& contentType) {
    // Timeouts: 5 attempts with exponential backoff.
    // Rate limits (429 / 403+rateLimitExceeded): fail fast and open a provider-wide
    // circuit. Retrying a quota error only burns more quota and keeps the window closed.
    static constexpr int kMaxAttempts = 5;
    static thread_local std::mt19937 rng{std::random_device{}()};

    const auto quotaBlocked = [&] {
        const auto wait = QuotaWaitMs();
        if (!wait) return false;
        LOG("%s Quota circuit open (%llums left), skipping %s %s",
            LogTag(), (unsigned long long)wait, method, path.c_str());
        return true;
    };
    HttpResp lastResp;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (quotaBlocked()) return HttpResp{429};
        if (attempt > 0) {
            int baseMs = 1000 * (1 << (attempt - 1)); // 1s, 2s, 4s, 8s
            int jitter = std::uniform_int_distribution<int>(0, baseMs / 2)(rng);
            int delayMs = baseMs + jitter;
            if (ProviderDeadline::Limit(std::chrono::milliseconds(delayMs)).count() < delayMs) return lastResp;
            LOG("%s Backoff %s %s: attempt %d, waiting %dms",
                LogTag(), method, path.c_str(), attempt + 1, delayMs);
            ProviderDeadline::SleepFor(std::chrono::milliseconds(delayMs));
        }
        auto token = GetAccessToken();
        if (token.empty()) {
            LOG("%s ApiRequest: no access token for %s %s", LogTag(), method, path.c_str());
            return {};
        }
        std::vector<std::string> hdrs = {"Authorization: Bearer " + token};
        if (!contentType.empty())
            hdrs.push_back("Content-Type: " + contentType);
        if (!StartApiCall()) return quotaBlocked() ? HttpResp{429} : lastResp;
        lastResp = Request(method, ApiHost(), path, body, hdrs);
        if (NoteRateLimit(method, attempt + 1, lastResp) || lastResp.status != 0) return lastResp;
        LOG("%s Timeout (%s attempt %d), retrying", LogTag(), method, attempt + 1);
    }
    LOG("%s Retries exhausted for %s %s (HTTP %d)", LogTag(), method, path.c_str(), lastResp.status);
    return lastResp;
}

// ── Init / Shutdown / IsAuthenticated ──────────────────────────────────────

bool CloudProviderBase::InitSession(const std::string& tokenPath) {
    m_tokenPath = tokenPath;

    m_tokenStore = CreateTokenStore();
    m_transport = CreateHttpTransport(LogTag());

    if (!m_transport->Init()) {
        LOG("%s Transport init failed", LogTag());
        return false;
    }

    if (LoadTokens()) {
        LOG("%s Tokens loaded from %s", LogTag(), tokenPath.c_str());
    } else {
        LOG("%s No tokens at %s -- authenticate via the CloudRedirect UI",
            LogTag(), tokenPath.c_str());
    }
    return true;
}

bool CloudProviderBase::Init(const std::string& configPath) {
    if (m_initialized) return true;
    m_initialized = InitSession(configPath);
    if (m_initialized)
        LOG("%s Initialized (tokens: %s)", ProviderTag(), configPath.c_str());
    else
        LOG("%s Init failed", ProviderTag());
    return m_initialized;
}

void CloudProviderBase::Shutdown() {
    m_initialized = false;
    // Transport stays alive until unique_ptr destructor (after inflight drain).
    LOG("%s Shutdown", ProviderTag());
}

bool CloudProviderBase::IsAuthenticated() const {
    std::lock_guard<std::mutex> lock(m_mtx);
    return m_initialized && !m_tok.refresh.empty();
}
