// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "core/bus/EventBus.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace core::bus {

// One per active subscription. The handler closure lives here; the bus's
// channel table holds a weak_ptr to it. An in-flight publication may still
// own a reference after cancellation, so the active flag is independent.
struct detail::SubscriptionEntry {
    explicit SubscriptionEntry(std::function<void(void const*)> h)
        : handler(std::move(h)) {}
    std::function<void(void const*)> handler;
    std::atomic_bool active{true};
};

namespace {

using Channel = std::vector<std::weak_ptr<detail::SubscriptionEntry>>;
using Channels = std::unordered_map<std::type_index, std::shared_ptr<Channel const>>;

bool isActive(std::weak_ptr<detail::SubscriptionEntry> const& weak) {
    auto entry = weak.lock();
    return entry && entry->active.load(std::memory_order_acquire);
}

} // namespace

class EventBus::Impl {
public:
    std::mutex subscriptionMutex;
    std::atomic<std::shared_ptr<Channels const>> channels{std::make_shared<Channels>()};
    std::atomic<std::uint64_t>                                               totalPublished{0};
    std::atomic<std::uint64_t>                                               totalDelivered{0};
};

EventBus::EventBus()
    : m_impl(std::make_unique<Impl>()) {}

EventBus::~EventBus() = default;

Subscription EventBus::subscribeErased(
    std::type_index                  ti,
    std::function<void(void const*)> handler) {
    auto entry = std::make_shared<detail::SubscriptionEntry>(std::move(handler));
    {
        std::lock_guard lk(m_impl->subscriptionMutex);
        auto previous = m_impl->channels.load(std::memory_order_acquire);
        auto next = std::make_shared<Channels>();
        next->reserve(previous->size() + 1);
        for (auto const& [type, channel] : *previous) {
            if (std::all_of(channel->begin(), channel->end(),
                            [](auto const& w) { return w.expired(); })) continue;
            next->emplace(type, channel);
        }
        auto list = std::make_shared<Channel>();
        if (auto const it = next->find(ti); it != next->end()) {
            list->reserve(it->second->size() + 1);
            for (auto const& w : *it->second) {
                if (!w.expired()) list->push_back(w);
            }
        }
        list->emplace_back(entry);
        next->insert_or_assign(ti, std::move(list));
        m_impl->channels.store(std::move(next), std::memory_order_release);
    }
    return Subscription(std::move(entry));
}

void EventBus::publishErased(std::type_index ti, void const* event) {
    m_impl->totalPublished.fetch_add(1, std::memory_order_relaxed);

    auto const snapshot = m_impl->channels.load(std::memory_order_acquire);
    auto const it = snapshot->find(ti);
    if (it == snapshot->end()) return;
    // Snapshot the channel, acquiring an individual callback just before use.
    // A callback may subscribe, publish or cancel while dispatch is in flight.
    for (auto const& weak : *it->second) {
        if (auto entry = weak.lock();
            entry && entry->active.load(std::memory_order_acquire)) {
            entry->handler(event);
            m_impl->totalDelivered.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

BusStats EventBus::stats() const {
    BusStats s;
    s.totalPublished = m_impl->totalPublished.load(std::memory_order_relaxed);
    s.totalDelivered = m_impl->totalDelivered.load(std::memory_order_relaxed);
    auto const snapshot = m_impl->channels.load(std::memory_order_acquire);
    for (auto const& [_, list] : *snapshot) {
        for (auto const& w : *list) {
            if (isActive(w)) ++s.activeSubscribers;
        }
    }
    return s;
}

// ---------------------------------------------------------------------------
// Subscription
// ---------------------------------------------------------------------------

Subscription::Subscription(std::shared_ptr<detail::SubscriptionEntry> handle) noexcept
    : m_handle(std::move(handle)) {}

Subscription::~Subscription() { cancel(); }
Subscription::Subscription(Subscription&&) noexcept                 = default;
Subscription& Subscription::operator=(Subscription&& other) noexcept {
    if (this != &other) {
        cancel();
        m_handle = std::move(other.m_handle);
    }
    return *this;
}

void Subscription::cancel() noexcept {
    if (!m_handle) return;
    m_handle->active.store(false, std::memory_order_release);
    m_handle.reset();
}
bool Subscription::active() const  noexcept { return static_cast<bool>(m_handle); }

} // namespace core::bus
