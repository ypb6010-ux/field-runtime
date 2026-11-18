// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <memory>

#include "core/core_global.h"

namespace core::bus {

namespace detail { struct SubscriptionEntry; }

// RAII handle for an EventBus subscription. Cancellation stops future
// delivery; publishers that already acquired an active callback may finish.
class CORE_EXPORT Subscription {
public:
    Subscription() noexcept = default;
    ~Subscription();

    Subscription(Subscription&&) noexcept;
    Subscription& operator=(Subscription&&) noexcept;

    Subscription(Subscription const&)            = delete;
    Subscription& operator=(Subscription const&) = delete;

    void cancel() noexcept;
    bool active() const noexcept;

private:
    friend class EventBus;
    explicit Subscription(std::shared_ptr<detail::SubscriptionEntry> handle) noexcept;
    std::shared_ptr<detail::SubscriptionEntry> m_handle;
};

} // namespace core::bus
