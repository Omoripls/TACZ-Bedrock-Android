#include "ScriptBridge.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <pl/memory/Hook.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

namespace tacz::android::scriptBridge {
namespace {

using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
using namespace std::chrono_literals;

constexpr std::string_view kEntryMarker = "const nativeBridge = globalThis.__taczAndroidBridge_81d2b953;";
constexpr char kBridgeGlobal[] = "__taczAndroidBridge_81d2b953";
constexpr size_t kMaxActions = 32;
constexpr auto kMaxActionAge = 500ms;
constexpr auto kPollTimeout = 2s;

struct JsContext;

struct JsValue {
    uintptr_t payload = 0;
    int64_t tag = 3;
};
constexpr int64_t kJsString = -7;
constexpr int64_t kJsException = 6;
constexpr int kJsPropConfigurable = 1;
constexpr JsValue jsBool(bool value) { return {value ? 1u : 0u, 1}; }

using JsFunction = JsValue (*)(JsContext*, JsValue, int, const JsValue*);
using Eval = JsValue (*)(JsContext*, const char*, size_t, const char*, int);

struct QuickJs {
    JsValue (*global)(JsContext*);
    JsValue (*function)(JsContext*, JsFunction, const char*, int, int, int);
    int (*define)(JsContext*, JsValue, const char*, JsValue, int);
    JsValue (*string)(JsContext*, const char*, size_t);
    const char* (*toString)(JsContext*, size_t*, JsValue, int);
    void (*freeString)(JsContext*, const char*);
    JsValue (*exception)(JsContext*);
    void (*freeValue)(JsContext*, JsValue);
};

struct PendingAction {
    Clock::time_point queued;
    Json data;
};

QuickJs gJs{};
Eval gOriginalEval = nullptr;
void* gEvalTarget = nullptr;
std::mutex gMutex;
JsContext* gContext = nullptr;
std::atomic<bool> gHasWorldScript{false};
SignalHandler gSignal = nullptr;
const void* gPlayer = nullptr;
std::optional<int64_t> gPlayerId;
Clock::time_point gLastPoll{};
std::deque<PendingAction> gPending;
std::optional<GunState> gGunState;
std::atomic<bool> gGunStateReady{false};

void resetGunState() {
    gGunState.reset();
    gGunStateReady.store(false, std::memory_order_release);
}

bool receiveGunState(std::string_view text) {
    const auto data = Json::parse(text, nullptr, false);
    if (!data.is_array() || data.size() != 5 || !data[0].is_number_unsigned() ||
        !data[1].is_string() || !data[2].is_array() || data[2].size() > 6 ||
        !data[3].is_string() || !data[4].is_boolean()) return false;
    GunState state;
    state.session = data[0].get<uint64_t>();
    state.instance = data[1].get<std::string>();
    state.offhand = data[3].get<std::string>();
    state.rejected = data[4].get<bool>() ||
        (gGunState && gGunState->session == state.session && gGunState->rejected);
    for (size_t i = 0; i < data[2].size(); ++i) {
        if (!data[2][i].is_string()) return false;
        state.installed[i] = data[2][i].get<std::string>();
    }
    gGunState = std::move(state);
    gGunStateReady.store(true, std::memory_order_release);
    return true;
}

void release(JsContext* ctx, JsValue value) {
    if (value.tag < -9 || value.tag >= 0) return;
    auto* count = reinterpret_cast<int32_t*>(value.payload) - 1;
    if (--*count <= 0) gJs.freeValue(ctx, value);
}

JsValue poll(JsContext* ctx) {
    std::deque<PendingAction> pending;
    int64_t playerId;
    const auto now = Clock::now();
    {
        std::lock_guard lock(gMutex);
        if (ctx != gContext) return {};
        gLastPoll = now;
        if (gPending.empty() || !gPlayerId) return {};
        playerId = *gPlayerId;
        pending.swap(gPending);
    }
    auto actions = Json::array();
    for (auto& entry : pending) {
        if (now - entry.queued <= kMaxActionAge) actions.push_back(std::move(entry.data));
    }
    if (actions.empty()) return {};
    const std::string batch = Json::array({std::to_string(playerId), std::move(actions)}).dump();
    return gJs.string(ctx, batch.data(), batch.size());
}

JsValue deliverSignal(JsContext* ctx, const JsValue* args) {
    if (args[0].tag != kJsString || args[1].tag != kJsString) return jsBool(false);
    size_t idLength = 0;
    const char* id = gJs.toString(ctx, &idLength, args[0], 0);
    if (!id) return {0, kJsException};
    size_t tokenLength = 0;
    const char* token = gJs.toString(ctx, &tokenLength, args[1], 0);
    if (!token) {
        gJs.freeString(ctx, id);
        return {0, kJsException};
    }
    int64_t signalPlayer = 0;
    const auto parsed = std::from_chars(id, id + idLength, signalPlayer);
    bool delivered = false;
    {
        std::lock_guard lock(gMutex);
        if (ctx == gContext && gSignal && gPlayerId && tokenLength <= 1024 &&
            parsed.ec == std::errc{} && parsed.ptr == id + idLength && signalPlayer == *gPlayerId) {
            constexpr std::string_view prefix = "gun_state_";
            const std::string_view value(token, tokenLength);
            delivered = value.starts_with(prefix) ? receiveGunState(value.substr(prefix.size())) : gSignal(value);
        }
    }
    gJs.freeString(ctx, token);
    gJs.freeString(ctx, id);
    return jsBool(delivered);
}

JsValue exchange(JsContext* ctx, JsValue, int count, const JsValue* args) noexcept {
    try {
        if (count == 0) return poll(ctx);
        if (count == 2) return deliverSignal(ctx, args);
    } catch (...) {}
    return {};
}

JsValue eval(JsContext* ctx, const char* source, size_t len, const char* filename, int flags) {
    if (source && std::string_view(source, len).starts_with(kEntryMarker)) {
        auto global = gJs.global(ctx);
        auto bridge = gJs.function(ctx, exchange, kBridgeGlobal, 0, 0, 0);
        if (bridge.tag != kJsException && gJs.define(ctx, global, kBridgeGlobal, bridge, kJsPropConfigurable) > 0) {
            std::lock_guard lock(gMutex);
            gContext = ctx;
            gHasWorldScript.store(true, std::memory_order_release);
            gPending.clear();
            resetGunState();
            gLastPoll = {};
        } else {
            release(ctx, gJs.exception(ctx));
            __android_log_print(ANDROID_LOG_WARN, "TACZ", "Behavior bridge initialization failed");
        }
        release(ctx, global);
    }
    return gOriginalEval(ctx, source, len, filename, flags);
}

}

bool install(uintptr_t engineBase, void* evalTarget, SignalHandler handler) {
    if (gEvalTarget) return true;
    if (!evalTarget || !handler) return false;
    static void* const callbackLibrary = []() -> void* {
        Dl_info self{};
        if (!dladdr(reinterpret_cast<void*>(&exchange), &self)) return nullptr;
        return dlopen(self.dli_fname, RTLD_NOW | RTLD_NOLOAD);
    }();
    if (!callbackLibrary) return false;

    using Api = QuickJs;
#if defined(TACZ_TARGET_MC_26_71)
    constexpr uintptr_t kJsGlobal = 0x7af23d8, kJsFunction = 0x7af049c, kJsDefine = 0x7afa31c,
        kJsString = 0x7aedaa4, kJsToString = 0x7aef970, kJsFreeString = 0x7aefd64,
        kJsException = 0x7af248c, kJsFreeValue = 0x7af0e00;
#else  // 1.26.70.03: named JS_* exports, JS_FreeValue wrapper is the stub before JS_MarkValue
    constexpr uintptr_t kJsGlobal = 0x7aec834, kJsFunction = 0x7aea8f4, kJsDefine = 0x7af4538,
        kJsString = 0x7ae7ff8, kJsToString = 0x7ae9e68, kJsFreeString = 0x7aea264,
        kJsException = 0x7aec8ec, kJsFreeValue = 0x7aeb240;
#endif
    gJs = {
        reinterpret_cast<decltype(Api::global)>(engineBase + kJsGlobal),
        reinterpret_cast<decltype(Api::function)>(engineBase + kJsFunction),
        reinterpret_cast<decltype(Api::define)>(engineBase + kJsDefine),
        reinterpret_cast<decltype(Api::string)>(engineBase + kJsString),
        reinterpret_cast<decltype(Api::toString)>(engineBase + kJsToString),
        reinterpret_cast<decltype(Api::freeString)>(engineBase + kJsFreeString),
        reinterpret_cast<decltype(Api::exception)>(engineBase + kJsException),
        reinterpret_cast<decltype(Api::freeValue)>(engineBase + kJsFreeValue),
    };
    {
        std::lock_guard lock(gMutex);
        gSignal = handler;
    }
    if (pl::memory::hook(evalTarget, reinterpret_cast<void*>(&eval),
                         reinterpret_cast<void**>(&gOriginalEval), pl::memory::HookPriority::Normal) != 0 ||
        !gOriginalEval) {
        std::lock_guard lock(gMutex);
        gSignal = nullptr;
        return false;
    }
    gEvalTarget = evalTarget;
    return true;
}

void remove() {
    if (gEvalTarget) {
        pl::memory::unhook(gEvalTarget, reinterpret_cast<void*>(&eval));
        gEvalTarget = nullptr;
    }
    std::lock_guard lock(gMutex);
    gContext = nullptr;
    gHasWorldScript.store(false, std::memory_order_release);
    gSignal = nullptr;
    gPlayer = nullptr;
    gPlayerId.reset();
    gLastPoll = {};
    gPending.clear();
    resetGunState();
}

bool hasWorldScript() {
    return gHasWorldScript.load(std::memory_order_acquire);
}

void setLocalPlayer(const void* player, std::optional<int64_t> uniqueId) {
    std::lock_guard lock(gMutex);
    if (gPlayer != player || gPlayerId != uniqueId) {
        gPlayer = player;
        gPlayerId = uniqueId;
        gPending.clear();
        resetGunState();
    }
}

std::optional<GunState> takeGunState() {
    if (!gGunStateReady.load(std::memory_order_acquire)) return std::nullopt;
    std::lock_guard lock(gMutex);
    auto state = std::move(gGunState);
    resetGunState();
    return state;
}

bool queueAction(Json action) {
    const auto now = Clock::now();
    std::lock_guard lock(gMutex);
    if (!gPlayerId || !gContext || now - gLastPoll > kPollTimeout || gPending.size() >= kMaxActions) return false;
    gPending.push_back({now, std::move(action)});
    return true;
}

}
