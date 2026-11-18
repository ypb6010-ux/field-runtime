// SPDX-FileCopyrightText: 2026 ypb6010-ux
// SPDX-License-Identifier: MPL-2.0
#include "core/codec/LuaCodec.h"

#include "core/dp/PortRef.h"

#include <string>

#ifdef CORE_HAS_LUA

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>

// sol2 pulls in the Lua C headers; keep it strictly out of the public header.
#define SOL_ALL_SAFETIES_ON 1
#include <sol/sol.hpp>

namespace core::codec {

namespace {

constexpr std::size_t kMaxScriptBytes = 256 * 1024;
constexpr std::size_t kMaxLuaBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxWords = 4096;
constexpr int kHookInterval = 1000;

struct LuaBudget {
    std::size_t allocated = 0;
    bool limited = false;
    int checkpoints = 0;
    std::chrono::steady_clock::time_point deadline;

    static void* allocate(void* data, void* ptr, std::size_t oldSize,
                          std::size_t newSize) noexcept {
        auto& budget = *static_cast<LuaBudget*>(data);
        if (!ptr) oldSize = 0; // Lua passes a type tag for new objects.
        if (!newSize) {
            std::free(ptr);
            budget.allocated -= oldSize;
            return nullptr;
        }
        if (budget.limited && newSize > oldSize
            && (budget.allocated >= kMaxLuaBytes
                || newSize - oldSize > kMaxLuaBytes - budget.allocated)) {
            return nullptr;
        }
        auto* resized = std::realloc(ptr, newSize);
        if (resized) budget.allocated = budget.allocated - oldSize + newSize;
        return resized;
    }

    static void check(lua_State* state, lua_Debug*) {
        void* data = nullptr;
        lua_getallocf(state, &data);
        auto& budget = *static_cast<LuaBudget*>(data);
        if (--budget.checkpoints <= 0
            || std::chrono::steady_clock::now() >= budget.deadline) {
            luaL_error(state, "Lua codec execution budget exceeded");
        }
    }
};

class LuaExecution {
public:
    LuaExecution(lua_State* state, LuaBudget& budget)
        : m_state(state), m_budget(budget) {
        m_budget.checkpoints = 200;
        m_budget.deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(25);
        m_budget.limited = true;
        lua_sethook(m_state, LuaBudget::check, LUA_MASKCOUNT, kHookInterval);
    }
    ~LuaExecution() {
        lua_sethook(m_state, nullptr, 0, 0);
        m_budget.limited = false;
    }
private:
    lua_State* m_state;
    LuaBudget& m_budget;
};

// dp::Value -> Lua object, preserving the natural Lua type so scripts get an
// integer / number / boolean / string rather than always a string.
sol::object toLua(sol::state& lua, dp::Value const& v) {
    return std::visit([&lua](auto const& x) -> sol::object {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::monostate>)
            return sol::make_object(lua, sol::nil);
        else if constexpr (std::is_same_v<T, std::string>)
            return sol::make_object(lua, x);
        else if constexpr (std::is_same_v<T, std::uint64_t>)
            return sol::make_object(lua, static_cast<int64_t>(x));
        else
            return sol::make_object(lua, x);   // bool / int64_t / double
    }, v);
}

// Lua return value -> dp::Value. Integers stay integral (Lua 5.4 distinguishes
// them) so a decoded register count / enum doesn't become 3.0.
dp::Value fromLua(sol::object const& o) {
    switch (o.get_type()) {
        case sol::type::boolean:
            return o.as<bool>();
        case sol::type::number:
            if (o.is<int64_t>())
                return std::int64_t(o.as<int64_t>());
            return o.as<double>();
        case sol::type::string:
            return o.as<std::string>();
        default:
            return {};
    }
}

} // namespace

class LuaCodec::Impl {
public:
    std::string              id;
    std::string              arg;   // opaque selector → ctx.arg
    LuaBudget                budget;
    sol::state               lua{sol::default_at_panic, LuaBudget::allocate, &budget};
    sol::protected_function  decodeFn;
    sol::protected_function  encodeFn;
    std::mutex               mtx;   // serializes sol::state across datapoints

    sol::table makeCtx(int regCount, dp::PortRef const& ref) {
        sol::table ctx = lua.create_table();
        ctx["address"] = ref.address;
        ctx["count"]   = regCount;
        ctx["scale"]   = ref.scale;
        ctx["offset"]  = ref.offset;
        ctx["arg"]     = arg;
        return ctx;
    }
};

LuaCodec::LuaCodec(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
LuaCodec::~LuaCodec() = default;

std::string LuaCodec::id() const { return m_impl->id; }

std::shared_ptr<LuaCodec> LuaCodec::fromFile(std::string const& id,
                                            std::string const& scriptPath,
                                            std::string const& arg,
                                            std::string*       error) {
    auto fail = [&](std::string msg) -> std::shared_ptr<LuaCodec> {
        if (error) *error = msg;
        return nullptr;
    };
    std::ifstream script;
    try {
        std::filesystem::path const nativePath(std::u8string(scriptPath.begin(), scriptPath.end()));
        std::error_code ec;
        if (!std::filesystem::exists(nativePath, ec))
            return fail("lua script not found or inaccessible: " + scriptPath);
        script.open(nativePath, std::ios::binary);
    } catch (std::filesystem::filesystem_error const&) {
        return fail("invalid UTF-8 lua script path: " + scriptPath);
    }
    if (!script)
        return fail("lua script cannot be opened: " + scriptPath);
    std::string source;
    std::array<char, 4096> chunk;
    while (script.read(chunk.data(), chunk.size()) || script.gcount()) {
        source.append(chunk.data(), static_cast<std::size_t>(script.gcount()));
        if (source.size() > kMaxScriptBytes)
            return fail("lua script exceeds size limit: " + scriptPath);
    }
    if (script.bad())
        return fail("lua script cannot be read: " + scriptPath);

    // Match luaL_loadfile's BOM/shebang handling while opening the file through
    // a native Unicode path instead of Lua's narrow fopen() on Windows.
    if (source.starts_with("\xEF\xBB\xBF")) source.erase(0, 3);
    if (!source.empty() && source.front() == '#') {
        auto const newline = source.find('\n');
        source.erase(0, newline == std::string::npos ? source.size() : newline + 1);
        if (source.empty() || source.front() != LUA_SIGNATURE[0]) source.insert(0, 1, '\n');
    }

    auto impl = std::make_unique<Impl>();
    impl->id  = id;
    impl->arg = arg;
    impl->lua.open_libraries(sol::lib::base, sol::lib::math,
                             sol::lib::string, sol::lib::table);
    // sol::lib::base 自带 dofile/loadfile/load/loadstring —— 即便不开 io/os/package,
    // 这些也能读取并执行任意 Lua 文件 / 动态加载代码,会突破"无文件/外部访问"的沙箱承诺。
    // codec 只做纯数据变换,显式移除它们,让沙箱与文档一致。
    // Script-level protected calls could swallow hook errors. Metatable
    // mutation can register finalizers that run outside a protected call.
    for (char const* g : {"dofile", "loadfile", "load", "loadstring",
                           "pcall", "xpcall", "getmetatable", "setmetatable"})
        impl->lua[g] = sol::nil;

    auto res = [&] {
        LuaExecution execution(impl->lua.lua_state(), impl->budget);
        return impl->lua.safe_script(source, sol::script_pass_on_error, "@" + scriptPath);
    }();
    if (!res.valid()) {
        sol::error e = res;
        return fail("lua load error in " + scriptPath + ": " + e.what());
    }

    // Prefer the `return { decode=, encode= }` form; fall back to globals.
    sol::object ret = res;
    sol::protected_function dec, enc;
    if (ret.get_type() == sol::type::table) {
        sol::table t = ret;
        dec = t.raw_get<sol::protected_function>("decode");
        enc = t.raw_get<sol::protected_function>("encode");
    }
    if (!dec.valid()) dec = impl->lua["decode"];
    if (!enc.valid()) enc = impl->lua["encode"];
    if (!dec.valid() || !enc.valid())
        return fail("lua script " + scriptPath + " must provide decode/encode");

    impl->decodeFn = std::move(dec);
    impl->encodeFn = std::move(enc);
    return std::shared_ptr<LuaCodec>(new LuaCodec(std::move(impl)));
}

dp::Value LuaCodec::decode(core::RegisterWords const& raw, dp::PortRef const& ref) {
    if (raw.size() > kMaxWords) return {};
    std::lock_guard lk(m_impl->mtx);
    sol::table luaRaw = m_impl->lua.create_table(int(raw.size()), 0);
    for (int i = 0; i < raw.size(); ++i)
        luaRaw[i + 1] = static_cast<int64_t>(raw.at(i));

    auto ctx = m_impl->makeCtx(int(raw.size()), ref);
    auto r = [&] {
        LuaExecution execution(m_impl->lua.lua_state(), m_impl->budget);
        return m_impl->decodeFn(luaRaw, ctx);
    }();
    if (!r.valid()) return {};
    sol::object o = r;
    return fromLua(o);
}

core::RegisterWords LuaCodec::encode(dp::Value const& value, dp::PortRef const& ref) {
    if (auto const* s = std::get_if<std::string>(&value); s && s->size() > kMaxScriptBytes)
        return {};
    std::lock_guard lk(m_impl->mtx);
    sol::object luaVal = toLua(m_impl->lua, value);
    auto ctx = m_impl->makeCtx(0, ref);
    auto r = [&] {
        LuaExecution execution(m_impl->lua.lua_state(), m_impl->budget);
        return m_impl->encodeFn(luaVal, ctx);
    }();
    if (!r.valid()) return {};
    sol::object o = r;
    if (o.get_type() != sol::type::table) return {};

    sol::table t = o;
    core::RegisterWords out;
    for (std::size_t i = 1;; ++i) {
        sol::object e = t.raw_get<sol::object>(i);
        // Stop at the first hole / non-numeric entry; go through double so a
        // float value can't throw the way as<integer>() would under safeties.
        if (e.get_type() != sol::type::number) break;
        auto const word = e.as<double>();
        if (i > kMaxWords || !std::isfinite(word)) return {};
        auto const reduced = std::fmod(std::trunc(word), 65536.0);
        out.push_back(static_cast<std::uint16_t>(reduced < 0 ? reduced + 65536 : reduced));
    }
    return out;
}

} // namespace core::codec

#else  // !CORE_HAS_LUA

namespace core::codec {

class LuaCodec::Impl { public: std::string id; };

LuaCodec::LuaCodec(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
LuaCodec::~LuaCodec() = default;

std::string LuaCodec::id() const { return m_impl ? m_impl->id : std::string(); }

std::shared_ptr<LuaCodec> LuaCodec::fromFile(std::string const&, std::string const&,
                                            std::string const&, std::string* error) {
    if (error)
        *error = "Lua codec disabled at build time (CORE_BUILD_LUA=OFF)";
    return nullptr;
}

dp::Value       LuaCodec::decode(core::RegisterWords const&, dp::PortRef const&) { return {}; }
core::RegisterWords LuaCodec::encode(dp::Value const&, dp::PortRef const&)       { return {}; }

} // namespace core::codec

#endif // CORE_HAS_LUA
