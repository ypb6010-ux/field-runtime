// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <memory>

namespace wc {
class RuntimeHost;
void registerControlControllers(RuntimeHost& runtime);
// Keeps a route activation (including compensation), draft replacement, and
// publication from racing with each other in this process.
std::shared_ptr<void> acquireControlConfigMutation();
}
