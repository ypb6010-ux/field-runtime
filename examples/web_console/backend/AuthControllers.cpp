// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "Platform.h"

#include "AuthControllers.h"
#include "Envelope.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <thread>
#include <optional>
#include <span>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <drogon/drogon.h>
#include <drogon/orm/Exception.h>
#include <drogon/utils/Utilities.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

using namespace drogon;
using namespace drogon::orm;

namespace wc {

namespace {

struct Session {
    std::string username;
    std::string role;
    std::set<std::string> perms;
    std::chrono::steady_clock::time_point expiresAt;
};

struct LoginAttempt {
    int failures = 0;
    std::chrono::steady_clock::time_point windowStart{};
    std::chrono::steady_clock::time_point blockedUntil{};
};

std::mutex g_mtx;
std::unordered_map<std::string, Session> g_tokens;   // bearer token -> session
std::unordered_map<std::string, LoginAttempt> g_loginAttempts;
std::mutex g_credentialMtx;
struct WsTicket {
    std::string session;
    std::chrono::steady_clock::time_point expiresAt;
};
std::unordered_map<std::string, WsTicket> g_wsTickets;
constexpr auto kSessionLifetime = std::chrono::hours(8);
constexpr std::size_t kMaxSessions = 4096;
constexpr std::size_t kMaxSessionsPerUser = 20;
constexpr std::size_t kMaxLoginAttemptEntries = 4096;
constexpr auto kLoginWindow = std::chrono::minutes(15);
constexpr auto kLoginBlock = std::chrono::minutes(15);
constexpr int kMaxLoginFailures = 5;
constexpr int kMaxSourceLoginFailures = 20;
constexpr int kPbkdf2Iterations = 210000;
constexpr std::size_t kSaltBytes = 16;
constexpr std::size_t kHashBytes = 32;

class AuthWorkers {
public:
    AuthWorkers() {
        for (int n = 0; n < 2; ++n) workers.emplace_back([this](std::stop_token stop) {
            for (;;) {
                std::function<void()> task;
                {
                    std::unique_lock guard(mutex);
                    if (!ready.wait(guard, stop, [this] { return !queue.empty(); })) return;
                    task = std::move(queue.front());
                    queue.pop_front();
                }
                try { task(); }
                catch (std::exception const& e) { LOG_ERROR << "auth worker: " << e.what(); }
            }
        });
    }
    bool submit(std::function<void()> task) {
        std::lock_guard guard(mutex);
        if (queue.size() >= 8) return false;
        queue.push_back(std::move(task));
        ready.notify_one();
        return true;
    }
private:
    std::mutex mutex;
    std::condition_variable_any ready;
    std::deque<std::function<void()>> queue;
    std::vector<std::jthread> workers;
};

std::string hex(std::span<unsigned char const> bytes) {
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (auto const byte : bytes) out << std::setw(2) << int(byte);
    return out.str();
}

std::string randomSecret(std::size_t bytes) {
    std::vector<unsigned char> value(bytes);
    if (value.empty()
        || RAND_bytes(value.data(), static_cast<int>(value.size())) != 1) {
        throw std::runtime_error("secure random generation failed");
    }
    return hex(value);
}

std::optional<std::vector<unsigned char>> unhex(std::string const& text) {
    if (text.size() % 2 != 0) return std::nullopt;
    std::vector<unsigned char> result(text.size() / 2);
    for (std::size_t index = 0; index < result.size(); ++index) {
        auto const digit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        auto const high = digit(text[index * 2]);
        auto const low = digit(text[index * 2 + 1]);
        if (high < 0 || low < 0) return std::nullopt;
        result[index] = static_cast<unsigned char>((high << 4) | low);
    }
    return result;
}

bool verifyPassword(std::string const& password,
                    std::string const& stored,
                    bool& legacy) {
    legacy = stored.starts_with("pbkdf2_md5$");
    if (!legacy && !stored.starts_with("pbkdf2_sha256$")) return false;
    auto input = legacy ? utils::getMd5(password) : password;
    if (legacy) std::transform(input.begin(), input.end(), input.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    auto const first = stored.find('$');
    auto const second = stored.find('$', first + 1);
    auto const third = stored.find('$', second + 1);
    if (first == std::string::npos || second == std::string::npos
        || third == std::string::npos) {
        return false;
    }
    int iterations = 0;
    try {
        std::size_t used = 0;
        iterations = std::stoi(
            stored.substr(first + 1, second - first - 1), &used, 10);
        if (used != second - first - 1 || iterations < 10000
            || iterations > 10000000) {
            return false;
        }
    } catch (...) {
        return false;
    }
    auto const salt = unhex(stored.substr(second + 1, third - second - 1));
    auto const expected = unhex(stored.substr(third + 1));
    if (!salt || !expected || salt->empty() || expected->size() != kHashBytes) {
        return false;
    }
    std::array<unsigned char, kHashBytes> actual{};
    if (PKCS5_PBKDF2_HMAC(
            input.data(),
            static_cast<int>(input.size()),
            salt->data(),
            static_cast<int>(salt->size()),
            iterations,
            EVP_sha256(),
            static_cast<int>(actual.size()),
            actual.data()) != 1) {
        return false;
    }
    return CRYPTO_memcmp(
               actual.data(), expected->data(), expected->size()) == 0;
}

std::set<std::string> permsForRole(std::string const& role) {
    std::set<std::string> p;
    try {
        auto r = app().getDbClient()->execSqlSync(
            "SELECT permission FROM role_permissions WHERE role_id=$1", role);
        for (auto const& row : r) p.insert(row["permission"].as<std::string>());
    } catch (...) {}
    return p;
}

std::string bearer(HttpRequestPtr const& req) {
    auto h = req->getHeader("authorization");
    if (h.rfind("Bearer ", 0) == 0) return h.substr(7);
    return {};
}

void purgeExpiredSessionsLocked() {
    auto const now = std::chrono::steady_clock::now();
    std::erase_if(g_tokens, [now](auto const& entry) {
        return entry.second.expiresAt <= now;
    });
}

void purgeLoginAttemptsLocked(
    std::chrono::steady_clock::time_point now) {
    std::erase_if(g_loginAttempts, [now](auto const& entry) {
        auto const& attempt = entry.second;
        return attempt.blockedUntil <= now
            && (attempt.windowStart.time_since_epoch().count() == 0
                || now - attempt.windowStart > kLoginWindow);
    });
}

bool admitLogin(std::string const& user, std::string const& source) {
    std::lock_guard lock(g_mtx);
    auto const now = std::chrono::steady_clock::now();
    static auto nextSweep = now;
    static auto globalWindow = now;
    static int globalCount = 0;
    if (now >= nextSweep) {
        purgeLoginAttemptsLocked(now);
        nextSweep = now + std::chrono::seconds(10);
    }
    if (now - globalWindow >= std::chrono::seconds(1)) {
        globalWindow = now;
        globalCount = 0;
    }
    if (globalCount >= 16) return false;
    auto const missing = std::size_t(!g_loginAttempts.contains(user))
                       + std::size_t(!g_loginAttempts.contains(source));
    if (g_loginAttempts.size() + missing > kMaxLoginAttemptEntries) return false;
    for (auto const* key : {&source, &user}) {
        auto found = g_loginAttempts.find(*key);
        if (found != g_loginAttempts.end() && found->second.blockedUntil > now) return false;
    }
    for (auto const* key : {&source, &user}) {
        auto& attempt = g_loginAttempts[*key];
        if (attempt.windowStart.time_since_epoch().count() == 0
            || now - attempt.windowStart >= kLoginWindow) {
            attempt = {0, now, {}};
        }
        if (++attempt.failures >= (key == &user ? kMaxLoginFailures : kMaxSourceLoginFailures))
            attempt.blockedUntil = now + kLoginBlock;
    }
    ++globalCount; // Reserve capacity before submitting any hash or DB work.
    return true;
}

void finishSuccessfulLogin(std::string const& username, std::string const& source) {
    std::lock_guard lock(g_mtx);
    g_loginAttempts.erase(username);
    auto const found = g_loginAttempts.find(source);
    if (found != g_loginAttempts.end() && found->second.failures > 0) {
        // Return only this successful attempt's reservation, not failures
        // accumulated by other accounts behind the same address.
        if (--found->second.failures < kMaxSourceLoginFailures) found->second.blockedUntil = {};
    }
}

std::string requiredWritePermission(std::string const& path) {
    if (path.rfind("/api/v1/auth/", 0) == 0) {
        return {};
    }
    if (path.rfind("/api/v1/users", 0) == 0
        || path.rfind("/api/v1/roles", 0) == 0) {
        return "user:manage";
    }
    if (path.rfind("/api/v1/system/settings", 0) == 0
        || path.rfind("/api/v1/system/maintenance", 0) == 0) {
        return "system:settings";
    }
    if (path.rfind("/api/v1/config/apply", 0) == 0
        || path.find("/rollback") != std::string::npos) {
        return "config:apply";
    }
    if (path.rfind("/api/v1/conversion", 0) == 0) {
        return "conversion:manage";
    }
    if (path.rfind("/api/v1/data", 0) == 0) {
        return "data:write";
    }
    if (path == "/api/v1/control/write"
        || path == "/api/v1/control/transports/reconnect"
        || path == "/api/v1/control/routes/activate") {
        return "data:write";
    }
    return "config:write";
}

std::string requiredReadPermission(std::string const& path) {
    if (path.rfind("/api/v1/auth/", 0) == 0) {
        return {};
    }
    if (path == "/api/v1/system/info") {
        return "data:read";
    }
    if (path.rfind("/api/v1/users", 0) == 0
        || path.rfind("/api/v1/roles", 0) == 0
        || path.rfind("/api/v1/audit", 0) == 0) {
        return "user:manage";
    }
    if (path.rfind("/api/v1/system/settings", 0) == 0
        || path.rfind("/api/v1/system/events", 0) == 0) {
        return "system:settings";
    }
    if (path.rfind("/api/v1/transports", 0) == 0
        || path.rfind("/api/v1/datapoints", 0) == 0
        || path.rfind("/api/v1/poll_ranges", 0) == 0
        || path.rfind("/api/v1/codecs", 0) == 0
        || path.rfind("/api/v1/config", 0) == 0) {
        return "config:read";
    }
    if (path == "/api/v1/control/config") return "config:read";
    if (path == "/api/v1/control/runtime") return "data:read";
    if (path.rfind("/api/v1/conversions", 0) == 0) {
        return "conversion:manage";
    }
    if (path.rfind("/api/v1/data", 0) == 0
        || path.rfind("/api/v1/runtime", 0) == 0) {
        return "data:read";
    }
    return {};
}

bool whitelisted(std::string const& path, HttpMethod m) {
    if (m == Options) return true;
    if (path == "/api/v1/auth/login") return true;
    if (path == "/api/v1/system/health") return true;
    if (path.rfind("/api/docs", 0) == 0) return true;  // Swagger UI / openapi
    if (path.rfind("/ws/", 0) == 0) return false;       // WebSocket needs a token (?token=)
    if (path.rfind("/api/", 0) != 0) return true;       // static assets
    return false;
}

} // namespace

std::string makePasswordHash(std::string const& password) {
    std::array<unsigned char, kSaltBytes> salt{};
    std::array<unsigned char, kHashBytes> digest{};
    if (RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1
        || PKCS5_PBKDF2_HMAC(
               password.data(),
               static_cast<int>(password.size()),
               salt.data(),
               static_cast<int>(salt.size()),
               kPbkdf2Iterations,
               EVP_sha256(),
               static_cast<int>(digest.size()),
               digest.data()) != 1) {
        throw std::runtime_error("password hashing failed");
    }
    return "pbkdf2_sha256$" + std::to_string(kPbkdf2Iterations) + "$"
         + hex(salt) + "$" + hex(digest);
}

void invalidateSessionsForUser(std::string const& username) {
    std::lock_guard lock(g_mtx);
    std::erase_if(g_tokens, [&username](auto const& entry) {
        return entry.second.username == username;
    });
}

bool isSessionTokenValid(std::string const& token) {
    return sessionHasPermission(token, "data:read");
}

bool sessionHasPermission(std::string const& token, std::string const& permission) {
    if (token.empty()) return false;
    std::lock_guard lock(g_mtx);
    auto const it = g_tokens.find(token);
    return it != g_tokens.end() && it->second.expiresAt > std::chrono::steady_clock::now()
        && it->second.perms.contains(permission);
}

bool postAuthWork(std::function<void()> work) {
    static AuthWorkers workers;
    return workers.submit(std::move(work));
}

std::mutex& credentialWriteMutex() { return g_credentialMtx; }

bool admitPasswordStepUp(std::string const& actor, std::string const& source) {
    return !actor.empty() && admitLogin("step-up:" + actor, "step-up-ip:" + source);
}

bool verifyAccountPassword(std::string const& username, std::string const& password) {
    auto const row = app().getDbClient()->execSqlSync(
        "SELECT password_hash FROM users WHERE username=$1 AND enabled=1", username);
    bool legacy = false;
    return !row.empty() && verifyPassword(password, row[0]["password_hash"].as<std::string>(), legacy);
}

void registerAuth() {
    app().getLoop()->runEvery(30, [] {
        std::lock_guard lk(g_mtx);
        purgeExpiredSessionsLocked();
        auto const now = std::chrono::steady_clock::now();
        std::erase_if(g_wsTickets, [now](auto const& item) { return item.second.expiresAt <= now; });
    });
    // Bootstrap a single administrator on first run. Prefer an explicit
    // environment secret; otherwise print a one-time random password.
    app().registerBeginningAdvice([] {
        try {
            auto db = app().getDbClient();
            auto n = db->execSqlSync("SELECT COUNT(*) AS c FROM users")[0]["c"].as<int>();
            if (n == 0) {
                auto const configured =
                    std::getenv("FIELD_CONSOLE_ADMIN_PASSWORD");
                std::string password =
                    configured && *configured
                        ? configured
                        : randomSecret(12);
                db->execSqlSync("INSERT INTO users(username,password_hash,role_id) VALUES($1,$2,'admin')",
                                "admin", makePasswordHash(password));
                if (!configured || !*configured) {
                    std::cerr
                        << "FieldRuntime Console initial login: admin / "
                        << password
                        << "\nChange the password after first login.\n";
                }
            } else {
                // Remove bare MD5 at rest without changing any passwords.
                // On the next successful login upgrade again, from the real password.
                auto const entries = db->execSqlSync("SELECT id,password_hash FROM users");
                for (auto const& row : entries) {
                    auto const old = row["password_hash"].as<std::string>();
                    if (old.size() != 32 || old.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
                        continue;
                    auto normalized = old;
                    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) {
                        return static_cast<char>(std::tolower(c));
                    });
                    auto wrapped = makePasswordHash(normalized);
                    wrapped.replace(0, std::string("pbkdf2_sha256").size(), "pbkdf2_md5");
                    db->execSqlSync("UPDATE users SET password_hash=$1 WHERE id=$2 AND password_hash=$3",
                                    wrapped, row["id"].as<std::int64_t>(), old);
                }
            }
        } catch (std::exception const& error) {
            std::cerr << "failed to bootstrap administrator: "
                      << error.what() << "\n";
            throw;
        }
    });

    std::string const corsOrigin = [] {
        auto const configured = std::getenv("FIELD_CONSOLE_CORS_ORIGIN");
        return configured ? std::string(configured) : std::string{};
    }();

    // Security headers and optional, explicitly scoped CORS.
    app().registerPostHandlingAdvice(
        [corsOrigin](
            HttpRequestPtr const& request,
            HttpResponsePtr const& resp) {
            if (!corsOrigin.empty()) {
                resp->addHeader("Access-Control-Allow-Origin", corsOrigin);
                resp->addHeader("Vary", "Origin");
                resp->addHeader(
                    "Access-Control-Allow-Headers",
                    "Content-Type, Authorization");
                resp->addHeader(
                    "Access-Control-Allow-Methods",
                    "GET, POST, PUT, DELETE, OPTIONS");
            }
            resp->addHeader("X-Content-Type-Options", "nosniff");
            resp->addHeader("Referrer-Policy", "no-referrer");
            if (request->path().rfind("/api/docs", 0) == 0) {
                resp->addHeader("X-Frame-Options", "SAMEORIGIN");
                resp->addHeader(
                    "Content-Security-Policy",
                    "default-src 'self'; "
                    "script-src 'self' 'unsafe-inline' https://unpkg.com; "
                    "style-src 'self' 'unsafe-inline' https://unpkg.com; "
                    "img-src 'self' data:; connect-src 'self'; "
                    "frame-ancestors 'self'; base-uri 'self'");
            } else {
                resp->addHeader("X-Frame-Options", "DENY");
                resp->addHeader(
                    "Content-Security-Policy",
                    "default-src 'self'; script-src 'self'; "
                    "style-src 'self' 'unsafe-inline'; "
                    "img-src 'self' data:; "
                    "connect-src 'self' ws: wss:; "
                    "frame-src 'self'; frame-ancestors 'none'; "
                    "base-uri 'self'; form-action 'self'");
            }
            if (request->path().rfind("/api/", 0) == 0) {
                resp->addHeader("Cache-Control", "no-store");
            }

            auto const method = request->method();
            if (resp->statusCode() >= k400BadRequest
                || (method != Post && method != Put && method != Delete)) {
                return;
            }
            auto const username =
                request->attributes()->get<std::string>("auth_username");
            if (username.empty()) return;
            app().getDbClient()->execSqlAsync(
                "INSERT INTO audit_log(ts,user_id,action,target) "
                "VALUES(strftime('%s','now')*1000,"
                "(SELECT id FROM users WHERE username=$1),$2,$3)",
                [](Result const&) {},
                [](DrogonDbException const& error) {
                    LOG_WARN << "audit insert failed: "
                             << error.base().what();
                },
                username,
                std::string(request->methodString()),
                request->path());
        });

    // Global auth gate.
    app().registerPreRoutingAdvice(
        [](HttpRequestPtr const& req, AdviceCallback&& stop, AdviceChainCallback&& pass) {
            if (whitelisted(req->path(), req->method())) { pass(); return; }
            if (req->path() == "/ws/stream") {
                std::string token;
                {
                    std::lock_guard lk(g_mtx);
                    if (auto it = g_wsTickets.find(req->getParameter("ticket")); it != g_wsTickets.end()) {
                        if (it->second.expiresAt > std::chrono::steady_clock::now())
                            token = std::move(it->second.session);
                        g_wsTickets.erase(it);
                    }
                }
                if (!isSessionTokenValid(token)) {
                    stop(fail(2001, "invalid stream ticket", k401Unauthorized));
                    return;
                }
                req->attributes()->insert("auth_ws_session", std::move(token));
                pass();
                return;
            }
            Session sess;
            {
                std::lock_guard lk(g_mtx);
                auto it = g_tokens.find(bearer(req));
                if (it == g_tokens.end() || it->second.expiresAt <= std::chrono::steady_clock::now()) {
                    stop(fail(2001, "unauthorized", k401Unauthorized));
                    return;
                }
                sess = it->second;
            }
            req->attributes()->insert("auth_username", sess.username);
            auto const m = req->method();
            bool const isWrite = (m == Post || m == Put || m == Delete);
            auto const required = isWrite
                ? requiredWritePermission(req->path())
                : requiredReadPermission(req->path());
            if (!required.empty() && !sess.perms.count(required)) {
                stop(fail(
                    2003,
                    "forbidden: missing permission " + required,
                    k403Forbidden));
                return;
            }
            pass();
        });

    auto const dummyPasswordHash =
        makePasswordHash(randomSecret(16));

    // POST /api/v1/auth/login
    app().registerHandler("/api/v1/auth/login",
        [dummyPasswordHash](
            HttpRequestPtr const& req,
            std::function<void(HttpResponsePtr const&)>&& cb) {
            auto j = req->getJsonObject();
            if (!j || !(*j)["username"].isString()
                || !(*j)["password"].isString()) {
                cb(fail(1001, "username and password are required"));
                return;
            }
            std::string const u = (*j)["username"].asString();
            std::string const pw = (*j)["password"].asString();
            if (u.empty() || u.size() > 64 || pw.empty()
                || pw.size() > 256) {
                cb(fail(2002, "bad credentials", k401Unauthorized));
                return;
            }
            auto const usernameAttemptKey = "user:" + u;
            auto const sourceAttemptKey =
                "source:" + req->peerAddr().toIp();
            if (!admitLogin(usernameAttemptKey, sourceAttemptKey)) {
                cb(fail(
                    2005,
                    "too many failed login attempts; try again later",
                    k429TooManyRequests));
                return;
            }
            auto reply = std::make_shared<std::function<void(HttpResponsePtr const&)>>(std::move(cb));
            bool const queued = postAuthWork([reply, u, pw, usernameAttemptKey,
                                              sourceAttemptKey, dummyPasswordHash]() {
            auto const& cb = *reply;
            try {
                auto r = app().getDbClient()->execSqlSync(
                    "SELECT password_hash,role_id FROM users WHERE username=$1 AND enabled=1", u);
                auto const hash = r.empty() ? std::string{} : r[0]["password_hash"].as<std::string>();
                bool legacy = false;
                bool const valid = verifyPassword(
                    pw,
                    hash.starts_with("pbkdf2_") ? hash : dummyPasswordHash,
                    legacy);
                if (r.empty() || !hash.starts_with("pbkdf2_") || !valid) {
                    cb(fail(2002, "bad credentials", k401Unauthorized));
                    return;
                }
                auto const upgradedHash = legacy ? makePasswordHash(pw) : std::string{};
                std::lock_guard credentialLock(g_credentialMtx);
                r = app().getDbClient()->execSqlSync(
                    "SELECT password_hash,role_id FROM users WHERE username=$1 AND enabled=1", u);
                if (r.empty() || hash != r[0]["password_hash"].as<std::string>()) {
                    cb(fail(2002, "bad credentials", k401Unauthorized));
                    return;
                }
                finishSuccessfulLogin(usernameAttemptKey, sourceAttemptKey);
                if (legacy) {
                    app().getDbClient()->execSqlSync(
                        "UPDATE users SET password_hash=$1 WHERE username=$2 AND password_hash=$3",
                        upgradedHash, u, hash);
                }
                std::string const role = r[0]["role_id"].as<std::string>();
                auto perms = permsForRole(role);
                std::string const token = randomSecret(32);
                {
                    std::lock_guard lk(g_mtx);
                    purgeExpiredSessionsLocked();
                    if (g_tokens.size() >= kMaxSessions) {
                        cb(fail(
                            2004,
                            "too many active sessions",
                            k503ServiceUnavailable));
                        return;
                    }
                    auto const userSessions = std::count_if(
                        g_tokens.begin(),
                        g_tokens.end(),
                        [&u](auto const& entry) {
                            return entry.second.username == u;
                        });
                    if (userSessions >= kMaxSessionsPerUser) {
                        cb(fail(
                            2004,
                            "too many active sessions for this user",
                            k429TooManyRequests));
                        return;
                    }
                    g_tokens[token] = {
                        u,
                        role,
                        perms,
                        std::chrono::steady_clock::now() + kSessionLifetime};
                }
                app().getDbClient()->execSqlAsync(
                    "UPDATE users SET last_login_at=strftime('%s','now') "
                    "WHERE username=$1",
                    [](Result const&) {},
                    [](DrogonDbException const&) {},
                    u);
                app().getDbClient()->execSqlAsync(
                    "INSERT INTO audit_log(ts,user_id,action,target) "
                    "VALUES(strftime('%s','now')*1000,"
                    "(SELECT id FROM users WHERE username=$1),'login','session')",
                    [](Result const&) {},
                    [](DrogonDbException const&) {},
                    u);

                Json::Value user; user["username"] = u; user["role"] = role;
                Json::Value pa(Json::arrayValue);
                for (auto const& p : perms) pa.append(p);
                user["permissions"] = pa;
                Json::Value data; data["accessToken"] = token; data["user"] = user;
                cb(ok(data));
            } catch (DrogonDbException const& e) { cb(internalError(e.base().what())); }
              catch (std::exception const& e) { cb(internalError(e.what())); }
            });
            if (!queued) (*reply)(fail(2005, "authentication is busy", k503ServiceUnavailable));
        }, {Post});

    app().registerHandler("/api/v1/auth/ws-ticket",
        [](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            auto const token = bearer(req);
            if (!isSessionTokenValid(token)) {
                cb(fail(2003, "stream permission required", k403Forbidden));
                return;
            }
            try {
                auto const ticket = randomSecret(32);
                {
                    std::lock_guard lk(g_mtx);
                    if (g_wsTickets.size() >= 1024) {
                        cb(fail(2004, "stream ticket capacity reached", k503ServiceUnavailable));
                        return;
                    }
                    g_wsTickets.emplace(ticket, WsTicket{
                        token, std::chrono::steady_clock::now() + std::chrono::seconds(20)});
                }
                Json::Value body;
                body["ticket"] = ticket;
                auto response = ok(std::move(body));
                response->addHeader("Cache-Control", "no-store");
                cb(response);
            } catch (std::exception const& e) { cb(internalError(e.what())); }
        }, {Post});
    // GET /api/v1/auth/me
    app().registerHandler("/api/v1/auth/me",
        [](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            std::lock_guard lk(g_mtx);
            auto it = g_tokens.find(bearer(req));
            if (it == g_tokens.end() || it->second.expiresAt <= std::chrono::steady_clock::now()) {
                cb(fail(2001, "unauthorized", k401Unauthorized)); return;
            }
            Json::Value user; user["username"] = it->second.username; user["role"] = it->second.role;
            Json::Value pa(Json::arrayValue);
            for (auto const& p : it->second.perms) pa.append(p);
            user["permissions"] = pa;
            cb(ok(user));
        }, {Get});

    // POST /api/v1/auth/logout
    app().registerHandler("/api/v1/auth/logout",
        [](HttpRequestPtr const& req, std::function<void(HttpResponsePtr const&)>&& cb) {
            std::lock_guard lk(g_mtx);
            g_tokens.erase(bearer(req));
            cb(ok());
        }, {Post});
}

} // namespace wc
