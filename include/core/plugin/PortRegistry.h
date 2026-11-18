// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <functional>
#include <string>

#include "core/core_global.h"
#include "core/dp/Value.h"
#include "core/plugin/InPort.h"
#include "core/plugin/OutPort.h"

namespace core::dp { class DatapointRegistry; }
namespace core::bus { class EventBus; }

namespace core::plugin {

// PortRegistry — wires a plugin's typed In/OutPorts to named datapoints.
//   bindIn : datapoint value changes (DpChanged) → InPort<T>::deliver
//   bindOut: OutPort<T>::send(v) → Datapoint::write
// The templates live in the header (plugins instantiate them for their own T)
// and forward to the exported, type-erased helpers so the Impl stays in the .cpp.
class CORE_EXPORT PortRegistry {
public:
    PortRegistry(dp::DatapointRegistry& dps, bus::EventBus& bus);
    ~PortRegistry();
    // Release DLL-owned callback objects before unloading the plugins.
    void clearInputs();

    CORE_DISABLE_COPY_MOVE(PortRegistry)

    template <class T>
    void bindIn(InPort<T>& port, std::string const& dpId) {
        bindInErased(dpId, [&port](dp::Value const& v) {
            port.deliver(dp::valueCast<T>(v));
        });
    }

    template <class T>
    void bindOut(OutPort<T>& port, std::string const& dpId) {
        port.bindEmitter([this, dpId](T const& v) {
            writeErased(dpId, dp::makeValue(v));
        });
    }

private:
    void bindInErased(std::string const& dpId,
                      std::function<void(dp::Value const&)> deliver);
    void writeErased(std::string const& dpId, dp::Value const& value);

    class Impl;
    Impl* m_impl;
};

} // namespace core::plugin
