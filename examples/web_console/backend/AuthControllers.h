// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <string>
#include <functional>
#include <mutex>

namespace wc {
// Registers first-run administrator bootstrap, login throttling, opaque bearer
// sessions, role/permission enforcement, audit capture, and API security
// headers.
void registerAuth();

// Shared by the user-management controller. Passwords use a salted adaptive
// hash; legacy bare MD5 rows are salted and wrapped at startup, then upgraded
// using the actual password on the next successful login.
std::string makePasswordHash(std::string const& password);
void invalidateSessionsForUser(std::string const& username);
bool isSessionTokenValid(std::string const& token);
bool sessionHasPermission(std::string const& token, std::string const& permission);
bool postAuthWork(std::function<void()> work);
bool admitPasswordStepUp(std::string const& actor, std::string const& source);
bool verifyAccountPassword(std::string const& username, std::string const& password);
std::mutex& credentialWriteMutex();
}
