// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "Platform.h"

#include <drogon/orm/DbClient.h>
#include <functional>
#include <future>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace wc {

// A Drogon Transaction reserves one physical connection until commit/rollback.
// Work must use the supplied client exclusively, and must not retain it or
// do device I/O. Run from a handler/worker, never the database executor.
template<class Work>
auto withDbTransaction(drogon::orm::DbClientPtr const& client, Work&& work) {
    auto completion = std::make_shared<std::promise<bool>>();
    auto committed = completion->get_future();
    auto tx = client->newTransaction([completion](bool ok) { completion->set_value(ok); });
    auto finish = [&] {
        tx.reset(); // Drogon submits COMMIT when the last transaction owner leaves.
        if (!committed.get()) throw std::runtime_error("database commit failed");
    };
    try {
        using Result = std::invoke_result_t<Work, drogon::orm::DbClientPtr const&>;
        if constexpr (std::is_void_v<Result>) {
            std::invoke(std::forward<Work>(work), static_cast<drogon::orm::DbClientPtr>(tx));
            finish();
        } else {
            auto result = std::invoke(std::forward<Work>(work),
                                      static_cast<drogon::orm::DbClientPtr>(tx));
            finish();
            return result;
        }
    } catch (...) {
        if (tx) tx->rollback();
        throw;
    }
}

} // namespace wc
