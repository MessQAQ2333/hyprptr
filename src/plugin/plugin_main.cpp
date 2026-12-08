#include "cursor_magnifier.hpp"
#include "ipc_server.hpp"
#include "state.hpp"

#include <hyprland/src/config/lua/ConfigManager.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/keybinds/Manager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/pointer/PointerController.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>

#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <lua.hpp>
#include <memory>
#include <limits>
#include <set>
#include <stdexcept>
#include <sys/inotify.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace hyprptr::plugin {
namespace {

using nlohmann::json;
using namespace std::chrono_literals;
using Hyprutils::OS::CFileDescriptor;

constexpr std::array dispatchers{"toggle", "detect", "bisect", "exit", "reload"};

struct PointerInjection {
    explicit PointerInjection(bool& flag) : flag(flag), saved(std::exchange(flag, true)) {}
    ~PointerInjection() { flag = saved; }
    bool& flag;
    bool saved;
};

Point point(const Vector2D& vector) { return {vector.x, vector.y}; }

uint32_t event_time() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

PHLMONITOR active_monitor() {
    if (const auto monitor = Desktop::focusState()->monitor())
        return monitor;
    const auto& monitors = ::State::monitorState()->monitors();
    return monitors.empty() ? nullptr : monitors.front();
}

MonitorInfo monitor_info(const PHLMONITOR& monitor) {
    return {monitor->m_name, monitor->m_position.x, monitor->m_position.y, monitor->m_size.x,
            monitor->m_size.y, monitor->m_scale, monitor->m_transform};
}

PHLMONITOR cursor_monitor(Point position) {
    for (const auto& monitor : ::State::monitorState()->monitors()) {
        if (Rect{monitor->m_position.x, monitor->m_position.y, monitor->m_size.x, monitor->m_size.y}.contains(position))
            return monitor;
    }
    return active_monitor();
}

std::optional<Input::eKeyboardModifiers> standard_modifier(xkb_keysym_t sym) {
    switch (sym) {
        case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: return Input::HL_MODIFIER_SHIFT;
        case XKB_KEY_Control_L: case XKB_KEY_Control_R: return Input::HL_MODIFIER_CTRL;
        case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: return Input::HL_MODIFIER_ALT;
        case XKB_KEY_Super_L: case XKB_KEY_Super_R: return Input::HL_MODIFIER_META;
        default: return std::nullopt;
    }
}

ModMask binding_mods(Input::ModifierMask mask) {
    ModMask mods = ModMask::None;
    if (mask & Input::HL_MODIFIER_SHIFT) mods = mods | ModMask::Shift;
    if (mask & Input::HL_MODIFIER_CTRL) mods = mods | ModMask::Ctrl;
    if (mask & Input::HL_MODIFIER_ALT) mods = mods | ModMask::Alt;
    if (mask & Input::HL_MODIFIER_META) mods = mods | ModMask::Super;
    return mods;
}

xkb_keysym_t base_keysym(const SP<IKeyboard>& keyboard, xkb_keycode_t keycode) {
    if (keyboard->m_xkbSymState) {
        if (const auto sym = xkb_state_key_get_one_sym(keyboard->m_xkbSymState, keycode))
            return sym;
    }
    const xkb_keysym_t* syms = nullptr;
    if (keyboard->m_xkbKeymap &&
        xkb_keymap_key_get_syms_by_level(keyboard->m_xkbKeymap, keycode, keyboard->m_activeLayout, 0, &syms) > 0)
        return syms[0];
    return XKB_KEY_NoSymbol;
}

std::pair<std::string_view, std::string_view> split_command(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == text.npos)
        return {};
    text.remove_prefix(first);
    text.remove_suffix(text.size() - text.find_last_not_of(" \t\r\n") - 1);
    const auto space = text.find_first_of(" \t");
    if (space == text.npos)
        return {text, {}};
    return {text.substr(0, space), text.substr(text.find_first_not_of(" \t", space))};
}

SDispatchResult failure(std::string message) { return {.success = false, .error = std::move(message)}; }

json command_reply(const SDispatchResult& result, std::string_view message = "ok") {
    if (!result.success)
        return {{"ok", false}, {"error", result.error}};
    return {{"ok", true}, {"message", message}};
}

// Encode arbitrary workspace selectors as Lua string literals.
std::string lua_string(std::string_view text) {
    std::string result = "\"";
    for (const unsigned char ch : text)
        result += std::format("\\{:03}", ch);
    return result + '"';
}

class Plugin {
public:
    explicit Plugin(HANDLE handle);
    ~Plugin();

    void start();
    CFunctionHook* hook() const { return hook_; }
    void keyboard_mods(CInputManager* input, const SP<IKeyboard>& keyboard);
    void stop();
    KeyRoute keyboard(const IKeyboard::SKeyEvent& event, const SP<IKeyboard>& keyboard);
    SDispatchResult dispatch(std::string_view name, std::string_view arg);
    json status() const;

private:
    void tick();
    void apply(Effects effects);
    void exit_mode();
    SDispatchResult enter(Mode mode, Scope scope);
    SDispatchResult reload();
    SDispatchResult forward_dispatch(std::string_view command);
    json command(std::string_view name, std::string_view arg);
    void broadcast();
    void wake_cursor();
    void trace(std::string message);
    bool tracing() const;
    void inject_buttons(const std::vector<ButtonEvent>& buttons);
    void inject_pinch(const std::vector<PinchEvent>& events);
    void inject_motion(const MovementDelta& delta);
    void physical_move(Vector2D position);
    void physical_action();
    void sync_modifiers(const SP<IKeyboard>& keyboard) const;
    Input::ModifierMask exclusive_mask(const SP<IKeyboard>& keyboard) const;
    Input::ModifierMask modifiers(const SP<IKeyboard>& keyboard) const;
    bool native_bind(const SP<IKeyboard>& keyboard, xkb_keycode_t keycode, xkb_keysym_t sym,
                     Input::ModifierMask mods);
    bool lua_bind(std::string_view handler) const;
    void watch_config();
    void config_readable();
    void send_submode(bool restart_detect = false);
    void send_auxiliary(bool force = false);
    void helper_ready();
    void helper_message(const json& message);

    HANDLE handle_;
    State state_{default_config()};
    CursorMagnifier magnifier_;
    IpcServer ipc_;
    CFunctionHook* hook_ = nullptr;
    CFunctionHook* modifier_hook_ = nullptr;
    std::vector<SP<IPC::Socket1::SCommand>> ctl_commands_;
    std::vector<std::string> lua_functions_;
    std::vector<std::string> legacy_dispatchers_;
    std::vector<CHyprSignalListener> listeners_;
    std::map<const IKeyboard*, uint32_t> keyboards_;
    uint32_t keyboard_sequence_ = 0;
    std::map<KeySource, Input::eKeyboardModifiers> exclusive_modifiers_;
    WP<IKeyboard> sync_keyboard_;
    UP<SEventLoopDoLaterLock> modifier_sync_;
    SP<CEventLoopTimer> timer_;
    CFileDescriptor inotify_;
    WP<SReadableWaiter> config_waiter_;
    std::filesystem::path config_path_ = default_config_path();
    Clock::time_point last_tick_ = Clock::now();
    Clock::time_point next_watch_{};
    Clock::time_point next_hud_{};
    Point last_pointer_;
    json last_state_;
    std::string last_event_;
    MonitorInfo submode_monitor_;
    Rect submode_scope_;
    uint64_t request_ = 0;
    bool detect_pending_ = false;
    bool cheatsheet_sent_ = false;
    bool hud_sent_ = false;
    bool injecting_pointer_ = false;
    bool stopped_ = false;
};

std::unique_ptr<Plugin> plugin;

void on_keyboard(CInputManager* self, const IKeyboard::SKeyEvent& event, const SP<IKeyboard> keyboard) {
    using Original = void (*)(CInputManager*, const IKeyboard::SKeyEvent&, SP<IKeyboard>);
    auto original = reinterpret_cast<Original>(plugin->hook()->m_original);
    // Never move from a hooked by-value SP parameter: Hyprland's caller in
    // InputManager.cpp is IPA-optimized assuming onKeyboardKey does not null
    // the parameter slot and unconditionally decrements the cached impl_base*.
    if (plugin->keyboard(event, keyboard) == KeyRoute::Forward)
        original(self, event, keyboard);
}

void on_keyboard_mods(CInputManager* self, const SP<IKeyboard> keyboard) {
    plugin->keyboard_mods(self, keyboard);
}

template <size_t Index>
int lua_dispatch(lua_State* lua) {
    size_t length = 0;
    const auto* arg = luaL_optlstring(lua, 1, "", &length);
    const auto result = plugin->dispatch(dispatchers[Index], std::string_view(arg, length));
    lua_pushboolean(lua, result.success);
    if (result.success)
        return 1;
    lua_pushlstring(lua, result.error.data(), result.error.size());
    return 2;
}

int lua_status(lua_State* lua) {
    const auto status = plugin->status();
    lua_newtable(lua);
    for (const auto& [key, value] : status.items()) {
        if (value.is_boolean()) {
            lua_pushboolean(lua, value.get<bool>());
        } else if (value.is_number()) {
            lua_pushnumber(lua, value.get<double>());
        } else if (value.is_array()) {
            lua_createtable(lua, static_cast<int>(value.size()), 0);
            for (size_t i = 0; i < value.size(); ++i) {
                const auto& text = value[i].get_ref<const std::string&>();
                lua_pushlstring(lua, text.data(), text.size());
                lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
            }
        } else {
            const auto& text = value.get_ref<const std::string&>();
            lua_pushlstring(lua, text.data(), text.size());
        }
        lua_setfield(lua, -2, key.c_str());
    }
    return 1;
}

Plugin::Plugin(HANDLE handle)
    : handle_(handle),
      ipc_([this] { return status(); },
           [this](const json& message) { return command(message.value("cmd", ""), message.value("arg", "")); },
           [this](const json& message) { helper_message(message); },
           [this] { helper_ready(); }) {}

Plugin::~Plugin() { stop(); }

void Plugin::start() {
    Logger::instance().configure(LogLevel::Info, {}, true);
    reload();
    if (!ipc_.start())
        throw std::runtime_error("hyprptr could not open its IPC socket");

    const auto install_hook = [this](CFunctionHook*& hook, const char* name, void* callback) {
        const auto functions = HyprlandAPI::findFunctionsByName(handle_, name);
        const auto prefix = std::format("_ZN13CInputManager{}{}E", std::strlen(name), name);
        const auto candidate = std::ranges::find_if(functions, [&](const auto& fn) {
            return fn.signature.starts_with(prefix);
        });
        if (candidate == functions.end())
            throw std::runtime_error(std::format("hyprptr could not find CInputManager::{}", name));
        hook = HyprlandAPI::createFunctionHook(handle_, candidate->address, callback);
        if (!hook || !hook->hook())
            throw std::runtime_error(std::format("hyprptr could not hook CInputManager::{}", name));
    };
    install_hook(hook_, "onKeyboardKey", reinterpret_cast<void*>(&on_keyboard));
    install_hook(modifier_hook_, "onKeyboardMod", reinterpret_cast<void*>(&on_keyboard_mods));

    for (const auto* command_name : dispatchers) {
        const auto name = std::string("hyprptr:") + command_name;
        if (HyprlandAPI::addDispatcherV2(handle_, name,
                [this, command_name](std::string arg) { return dispatch(command_name, arg); }))
            legacy_dispatchers_.push_back(name);
        // The 0.57.2 legacy dispatcher API is a stub. Exact Socket1 commands
        // take precedence over its built-in Lua dispatch prefix.
        for (const std::string_view scope : {"", "screen", "window"}) {
            if (!scope.empty() && name != "hyprptr:detect" && name != "hyprptr:bisect")
                continue;
            auto command = "dispatch " + name;
            if (!scope.empty())
                command += " " + std::string(scope);
            auto registration = HyprlandAPI::registerHyprCtlCommand(handle_, {
                .name = std::move(command), .match = IPC::Socket1::COMMAND_MATCH_EXACT,
                .handler = [this, command_name, scope](const IPC::Socket1::SRequest& request) -> IPC::Socket1::SResponse {
                    const auto result = dispatch(command_name, scope);
                    if (request.format == IPC::Socket1::FORMAT_JSON)
                        return command_reply(result).dump();
                    return result.success ? "ok" : result.error;
                }
            });
            if (!registration)
                throw std::runtime_error("hyprptr could not register a dispatch command");
            ctl_commands_.push_back(std::move(registration));
        }
    }
    auto ctl = HyprlandAPI::registerHyprCtlCommand(handle_, {
        .name = "hyprptr", .match = IPC::Socket1::COMMAND_MATCH_PREFIX,
        .handler = [this](const IPC::Socket1::SRequest& request) -> IPC::Socket1::SResponse {
            const auto [prefix, rest] = split_command(request.command);
            auto [name, arg] = split_command(rest);
            if (prefix.starts_with("hyprptr:")) {
                name = prefix.substr(std::string_view("hyprptr:").size());
                arg = rest;
            } else if (prefix != "hyprptr") {
                return "unknown request";
            }
            if (name.empty())
                name = "status";
            const auto reply = command(name, arg);
            if (request.format == IPC::Socket1::FORMAT_JSON)
                return reply.dump();
            if (name == "status")
                return reply.value("tooltip", "");
            if (name == "bindings" || name == "keys")
                return reply.dump(2);
            return reply.value("ok", false) ? reply.value("message", "ok") : reply.value("error", "error");
        }
    });
    if (!ctl)
        throw std::runtime_error("hyprptr could not register its hyprctl command");
    ctl_commands_.push_back(std::move(ctl));

    constexpr std::array<PLUGIN_LUA_FN, 5> callbacks{
        lua_dispatch<0>, lua_dispatch<1>, lua_dispatch<2>, lua_dispatch<3>, lua_dispatch<4>
    };
    for (size_t i = 0; i < callbacks.size(); ++i) {
        if (HyprlandAPI::addLuaFunction(handle_, "hyprptr", dispatchers[i], callbacks[i]))
            lua_functions_.emplace_back(dispatchers[i]);
    }
    if (HyprlandAPI::addLuaFunction(handle_, "hyprptr", "status", lua_status))
        lua_functions_.emplace_back("status");

    auto& events = Event::bus()->m_events;
    listeners_.push_back(events.exit.listen([this] { stop(); }));
    listeners_.push_back(events.input.mouse.move.listen(
        [this](Vector2D position, Event::SCallbackInfo&) { physical_move(position); }));
    listeners_.push_back(events.input.mouse.button.listen(
        [this](IPointer::SButtonEvent event, Event::SCallbackInfo&) {
            if (event.state == WL_POINTER_BUTTON_STATE_PRESSED)
                physical_action();
        }));
    listeners_.push_back(events.input.mouse.axis.listen(
        [this](IPointer::SAxisEvent event, Event::SCallbackInfo&) {
            if (event.delta != 0 || event.deltaDiscrete != 0)
                physical_action();
        }));
    listeners_.push_back(events.gesture.pinch.begin.listen(
        [this](IPointer::SPinchBeginEvent, Event::SCallbackInfo&) { physical_action(); }));
    listeners_.push_back(g_pSessionLockManager->m_events.lock.listen([this] { exit_mode(); }));

    timer_ = makeShared<CEventLoopTimer>(1ms, [this](SP<CEventLoopTimer>, void*) { tick(); }, nullptr);
    g_pEventLoopManager->addTimer(timer_);
    broadcast();
}

void Plugin::stop() {
    if (std::exchange(stopped_, true))
        return;
    exit_mode();
    modifier_sync_.reset();
    if (timer_)
        g_pEventLoopManager->removeTimer(timer_);
    g_pEventLoopManager->removeReadableWaiter(config_waiter_);
    config_waiter_.reset();
    inotify_ = {};
    listeners_.clear();
    if (hook_) {
        HyprlandAPI::removeFunctionHook(handle_, hook_);
        hook_ = nullptr;
    }
    if (modifier_hook_) {
        HyprlandAPI::removeFunctionHook(handle_, modifier_hook_);
        modifier_hook_ = nullptr;
    }
    exclusive_modifiers_.clear();
    if (const auto keyboard = sync_keyboard_.lock())
        sync_modifiers(keyboard);
    for (const auto& ctl : ctl_commands_)
        HyprlandAPI::unregisterHyprCtlCommand(handle_, ctl);
    ctl_commands_.clear();
    for (const auto& name : lua_functions_)
        HyprlandAPI::removeLuaFunction(handle_, "hyprptr", name);
    for (const auto& name : legacy_dispatchers_)
        HyprlandAPI::removeDispatcher(handle_, name);
}

Input::ModifierMask Plugin::exclusive_mask(const SP<IKeyboard>& keyboard) const {
    auto mask = Input::ModifierMask(Input::HL_MODIFIER_NONE);
    const auto it = keyboards_.find(keyboard.get());
    if (it == keyboards_.end())
        return mask;
    const auto id = it->second;
    for (auto key = exclusive_modifiers_.lower_bound(static_cast<KeySource>(id) << 32);
         key != exclusive_modifiers_.end() && key->first >> 32 == id; ++key)
        mask |= key->second;
    return mask;
}

Input::ModifierMask Plugin::modifiers(const SP<IKeyboard>& keyboard) const {
    auto all = keyboard->getModifiers() & ~exclusive_mask(keyboard);
    for (const auto& other : g_pInputManager->m_keyboards) {
        if (other != keyboard && other->m_enabled && other->m_allowed && other->shareStates() &&
            !(other->isVirtual() && g_pInputManager->shouldIgnoreVirtualKeyboard(other)))
            all |= other->getModifiers() & ~exclusive_mask(other);
    }
    return all;
}

void Plugin::keyboard_mods(CInputManager* input, const SP<IKeyboard>& keyboard) {
    using Original = void (*)(CInputManager*, SP<IKeyboard>);
    const auto original = reinterpret_cast<Original>(modifier_hook_->m_original);
    if (exclusive_modifiers_.empty()) {
        original(input, keyboard);
        return;
    }

    // Preserve the device's physical XKB state while exposing only the
    // modifiers that are available to Hyprland keybinds and the focused client.
    struct Restore {
        SP<IKeyboard> keyboard;
        uint32_t depressed;
    };
    std::vector<Restore> restore;
    for (const auto& device : input->m_keyboards) {
        const auto mask = exclusive_mask(device);
        if (mask == Input::HL_MODIFIER_NONE || !device->m_xkbKeymap)
            continue;
        auto& depressed = device->m_modifiersState.depressed;
        restore.push_back({device, depressed});
        depressed &= ~input->hyprlandModsToXkb(device, mask);
    }
    original(input, keyboard);
    for (const auto& [device, depressed] : restore)
        device->m_modifiersState.depressed = depressed;
}

void Plugin::sync_modifiers(const SP<IKeyboard>& keyboard) const {
    if (!keyboard || !keyboard->m_xkbKeymap || g_pSessionLockManager->isSessionLocked())
        return;
    const auto& mods = keyboard->m_modifiersState;
    const auto shared = modifiers(keyboard);
    const auto effective = g_pInputManager->hyprlandModsToXkb(keyboard, shared);
    const auto standard = Input::HL_MODIFIER_SHIFT | Input::HL_MODIFIER_CTRL |
        Input::HL_MODIFIER_ALT | Input::HL_MODIFIER_META;
    const auto standard_xkb = g_pInputManager->hyprlandModsToXkb(keyboard, standard);
    g_pSeatManager->setKeyboard(keyboard);
    g_pSeatManager->sendKeyboardMods((mods.depressed & ~standard_xkb) | (effective & standard_xkb),
                                     mods.latched, mods.locked, mods.group);
}

bool Plugin::lua_bind(std::string_view handler) const {
    if (!handler.starts_with("function: "))
        return false;
    // Config::Lua::mgr() is a WP over a CUniquePointer (Config::mgr()), which
    // is non-lockable in Hyprutils; calling .lock() aborts via HYPRUTILS_ASSERT.
    const auto mgr = ::Config::Lua::mgr();
    if (!mgr)
        return false;
    const auto lifetime = mgr->luaStateLifetime();
    auto* lua = lifetime ? lifetime->state : nullptr;
    if (!lua || !lua_checkstack(lua, 8))
        return false;
    const auto top = lua_gettop(lua);
    lua_getglobal(lua, "hl");
    if (lua_istable(lua, -1)) lua_getfield(lua, -1, "plugin");
    if (lua_istable(lua, -1)) lua_getfield(lua, -1, "hyprptr");
    bool matched = false;
    if (lua_istable(lua, -1)) {
        for (const auto* name : dispatchers) {
            lua_getfield(lua, -1, name);
            if (lua_isfunction(lua, -1)) {
                size_t length = 0;
                const auto* text = luaL_tolstring(lua, -1, &length);
                matched = text && handler == std::string_view(text, length);
                lua_pop(lua, 1);
            }
            lua_pop(lua, 1);
            if (matched)
                break;
        }
    }
    lua_settop(lua, top);
    return matched;
}

bool Plugin::native_bind(const SP<IKeyboard>& keyboard, xkb_keycode_t keycode,
                         xkb_keysym_t sym, Input::ModifierMask mods) {
    if (!keyboard->m_allowBinds || !Keybinds::mgr())
        return false;
    const auto& manager = Keybinds::mgr();
    const Keybinds::SBindEventContext ctx{
        .heldKeys = manager->inputState().heldKeys(),
        .trigger = Keybinds::SResolvedKey{.sym = sym, .code = keycode, .modifier = standard_modifier(sym)},
        .modifiersNow = mods,
        .modifiersAtPress = mods,
        .device = keyboard,
        .submap = std::string(manager->currentSubmap())
    };
    return std::ranges::any_of(manager->registry().binds(), [&](const auto& bind) {
        if (bind->matches(ctx) == Keybinds::BIND_MATCH_NONE)
            return false;
        const auto& metadata = bind->metadata();
        return metadata.handler.starts_with("hyprptr:") ||
            (metadata.description && metadata.description->starts_with("hyprptr:")) ||
            lua_bind(metadata.handler);
    });
}

KeyRoute Plugin::keyboard(const IKeyboard::SKeyEvent& event, const SP<IKeyboard>& keyboard) {
    if (stopped_ || !keyboard || !keyboard->m_enabled || !keyboard->m_allowed ||
        (keyboard->isVirtual() && g_pInputManager->shouldIgnoreVirtualKeyboard(keyboard)))
        return KeyRoute::Forward;

    const auto now = Clock::now();
    auto it = keyboards_.find(keyboard.get());
    if (it == keyboards_.end())
        it = keyboards_.emplace(keyboard.get(), ++keyboard_sequence_).first;
    const auto source = (static_cast<KeySource>(it->second) << 32) | event.keycode;
    const auto keycode = event.keycode + 8;
    const auto sym = base_keysym(keyboard, keycode);
    const auto mask = modifiers(keyboard);
    const auto mods = binding_mods(mask);
    const bool pressed = event.state == WL_KEYBOARD_KEY_STATE_PRESSED;
    const auto modifier = standard_modifier(sym);
    const auto internal = keyboard->m_xkbState
        ? xkb_state_key_get_one_sym(keyboard->m_xkbState, keycode) : sym;
    const bool vt = internal >= XKB_KEY_XF86Switch_VT_1 && internal <= XKB_KEY_XF86Switch_VT_12;
    if (vt)
        return KeyRoute::Forward;
    const bool locked = g_pSessionLockManager->isSessionLocked();
    auto result = state_.key(source, {mods, sym, {}}, pressed, modifier.has_value(),
        locked || (state_.active() && pressed && native_bind(keyboard, keycode, sym, mask)), now);
    if (modifier && (result.route == KeyRoute::Modifier || result.route == KeyRoute::Consume)) {
        if (result.route == KeyRoute::Consume && pressed)
            exclusive_modifiers_.emplace(source, *modifier);
        if (!pressed)
            exclusive_modifiers_.erase(source);
        // CKeyboard and the virtual keyboard own XKB updates after the key callback.
        // Re-send their resulting modifiers directly to the focused seat even with an IME grab.
        sync_keyboard_ = keyboard;
        if (!modifier_sync_ && !locked) {
            modifier_sync_ = g_pEventLoopManager->doLaterLock([this] {
                // The manager has already taken this callback out of its pending queue.
                modifier_sync_.reset();
                sync_modifiers(sync_keyboard_.lock());
            });
        }
    }
    if ((state_.active() || result.route != KeyRoute::Forward) && tracing()) {
        std::array<char, 96> sym_name{};
        xkb_keysym_get_name(normalize_keysym(sym), sym_name.data(), sym_name.size());
        const auto route = result.route == KeyRoute::Forward ? "forwarded" :
            result.route == KeyRoute::Modifier ? "modifier synced" : "swallowed";
        trace(std::format("{} keycode={} keyboard={} layout={} keysym={} modifiers={:#x} {}",
            pressed ? "press" : "release", event.keycode, keyboard->m_hlName,
            keyboard->getActiveLayout(), sym_name.data(), static_cast<uint32_t>(mods),
            result.action.empty() ? route : result.action));
    }
    apply(std::move(result.effects));
    return result.route;
}

bool Plugin::tracing() const {
    const auto& debug = state_.config().debug;
    return debug.trace_input || debug.log_level == LogLevel::Trace || state_.debug_hud();
}

void Plugin::trace(std::string message) {
    last_event_ = std::move(message);
    if (state_.config().debug.trace_input || state_.config().debug.log_level == LogLevel::Trace)
        log_trace("input", last_event_);
}

void Plugin::inject_buttons(const std::vector<ButtonEvent>& buttons) {
    if (buttons.empty())
        return;
    if (const auto keyboard = sync_keyboard_.lock())
        sync_modifiers(keyboard);
    PointerInjection guard(injecting_pointer_);
    for (const auto& button : buttons) {
        if (tracing())
            trace(std::format("pointer button {} {}", button.code, button.pressed ? "down" : "up"));
        g_pInputManager->onMouseButton({event_time(), button.code,
            button.pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED, false}, nullptr);
    }
    g_pInputManager->onPointerFrame();
}

void Plugin::inject_pinch(const std::vector<PinchEvent>& events) {
    if (events.empty())
        return;
    if (const auto keyboard = sync_keyboard_.lock())
        sync_modifiers(keyboard);
    PointerInjection guard(injecting_pointer_);
    const auto time = event_time();
    for (const auto& event : events) {
        switch (event.kind) {
            case PinchEventKind::Begin:
                if (tracing())
                    trace(std::format("pointer pinch begin fingers={}", event.fingers));
                g_pInputManager->onPinchBegin({time, event.fingers});
                break;
            case PinchEventKind::Update:
                if (tracing())
                    trace(std::format("pointer pinch update fingers={} scale={:.4f}", event.fingers, event.scale));
                g_pInputManager->onPinchUpdate({time, event.fingers, {0.0, 0.0}, event.scale, 0.0});
                break;
            case PinchEventKind::End:
                if (tracing())
                    trace(std::format("pointer pinch end cancelled={}", event.cancelled));
                g_pInputManager->onPinchEnd({time, event.cancelled});
                break;
        }
    }
}

void Plugin::inject_motion(const MovementDelta& delta) {
    const auto& scroll = state_.config().scroll;
    PointerInjection guard(injecting_pointer_);
    const auto time = event_time();
    if (delta.dx != 0 || delta.dy != 0) {
        const Vector2D movement{delta.dx, delta.dy};
        if (tracing())
            trace(std::format("pointer move {}, {}", movement.x, movement.y));
        g_pInputManager->onMouseMoved({time, movement, movement, false, nullptr});
        last_pointer_ = point(Pointer::mgr()->position().floor());
    }
    bool scrolled = false;
    const auto axis = [&](wl_pointer_axis direction, double pixels, int64_t steps) {
        constexpr auto cap = std::numeric_limits<int32_t>::max() / 120;
        const auto value120 = scroll.high_res ? std::llround(pixels * 120 / scroll.pixels_per_step)
                                               : std::clamp<int64_t>(steps, -cap, cap) * 120;
        const auto distance = scroll.high_res ? pixels : steps * scroll.pixels_per_step;
        if (distance == 0)
            return;
        scrolled = true;
        if (tracing())
            trace(std::format("pointer scroll axis={} delta={} v120={}", static_cast<int>(direction), distance, value120));
        g_pInputManager->onMouseWheel({time, WL_POINTER_AXIS_SOURCE_WHEEL, direction,
            scroll.natural_scroll ? WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED : WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
            distance, static_cast<int32_t>(value120), false}, nullptr);
    };
    axis(WL_POINTER_AXIS_HORIZONTAL_SCROLL, delta.scroll_x, delta.steps_x);
    axis(WL_POINTER_AXIS_VERTICAL_SCROLL, delta.scroll_y, delta.steps_y);
    if (scrolled)
        g_pInputManager->onPointerFrame();
    if (!delta.pinch.empty())
        inject_pinch(delta.pinch);
}

void Plugin::physical_move(Vector2D position) {
    if (injecting_pointer_)
        return;
    const auto previous = std::exchange(last_pointer_, point(position));
    if (state_.physical_move(std::hypot(position.x - previous.x, position.y - previous.y)))
        exit_mode();
}

void Plugin::physical_action() {
    if (!injecting_pointer_ && state_.active() && state_.config().general.exit_on_physical_mouse)
        exit_mode();
}

void Plugin::wake_cursor() {
    last_pointer_ = point(Pointer::mgr()->position().floor());
    g_pInputManager->m_lastCursorMovement.reset();
    if (g_pHyprRenderer)
        g_pHyprRenderer->setCursorHidden(false);
    if (const auto monitor = cursor_monitor(last_pointer_))
        Pointer::mgr()->damageCursor(monitor);
}

void Plugin::apply(Effects effects) {
    if (effects.notify && state_.active())
        wake_cursor();
    if (!effects.buttons.empty())
        inject_buttons(effects.buttons);
    if (!effects.pinch.empty())
        inject_pinch(effects.pinch);
    if (effects.warp) {
        PointerInjection guard(injecting_pointer_);
        const auto [x, y] = *effects.warp;
        Pointer::pointerController()->warpTo({x, y}, true);
        g_pInputManager->simulateMouseMovement();
        last_pointer_ = point(Pointer::mgr()->position().floor());
        if (tracing())
            trace(std::format("pointer warp {}, {}", x, y));
    }
    if (effects.submode) {
        const auto result = enter(*effects.submode, effects.scope.value_or(state_.config().submodes.default_scope));
        if (!result.success)
            log_warn("mode", result.error);
    }
    if (!effects.dispatch.empty()) {
        const auto result = forward_dispatch(effects.dispatch);
        if (!result.success)
            log_warn("dispatch", result.error);
    }
    if (!state_.active())
        magnifier_.restore();
    if (effects.overlay_changed)
        send_submode();
    if (effects.notify && state_.config().general.notify_on_toggle) {
        HyprlandAPI::addNotificationV2(handle_, {{"text", std::string(state_.active() ? "hyprptr active" : "hyprptr inactive")},
            {"time", uint64_t{1000}}, {"color", CHyprColor(0.54, 0.71, 0.98, 1.0)}});
    }
    send_auxiliary();
    broadcast();
}

void Plugin::exit_mode() { apply(state_.deactivate()); }

SDispatchResult Plugin::enter(Mode mode, Scope scope) {
    if (state_.dragging())
        return failure("release held mouse buttons before switching modes");
    const auto monitor = active_monitor();
    if (!monitor)
        return failure("no active monitor");
    const auto info = monitor_info(monitor);
    Rect bounds{info.x, info.y, info.w, info.h};
    if (scope == Scope::Window) {
        if (const auto window = Desktop::focusState()->window()) {
            const auto box = window->getWindowMainSurfaceBox();
            const auto clipped = Rect{box.x, box.y, box.w, box.h}.clamped_to(bounds);
            if (!clipped.empty())
                bounds = clipped;
        }
    }
    const bool was_active = state_.active();
    Effects effects;
    if (!state_.enter(mode, bounds, Clock::now(), &effects))
        return failure("invalid submode scope");
    submode_monitor_ = info;
    submode_scope_ = bounds;
    send_submode(true);
    effects.notify = !was_active;
    apply(std::move(effects));
    return {};
}

SDispatchResult Plugin::reload() {
    auto loaded = load_config();
    std::string diagnostics;
    for (const auto& diagnostic : loaded.diagnostics) {
        if (diagnostic.severity == ConfigDiagnostic::Severity::Error) {
            log_error("config", diagnostic.message);
            if (!diagnostics.empty())
                diagnostics += "\n";
            diagnostics += diagnostic.message;
        } else {
            log_warn("config", diagnostic.message);
        }
    }
    if (!loaded.valid())
        return failure(diagnostics);
    try {
        const auto& debug = loaded.config.debug;
        Logger::instance().configure(debug.trace_input ? LogLevel::Trace : debug.log_level, debug.log_file, true);
    } catch (const std::exception& error) {
        log_error("config", error.what());
        return failure(error.what());
    }
    magnifier_.restore();
    apply(state_.reconfigure(std::move(loaded.config), Clock::now()));
    send_auxiliary(true);
    log_info("config", "configuration reloaded");
    return {};
}

SDispatchResult Plugin::dispatch(std::string_view name, std::string_view arg) {
    if (name == "exit") {
        exit_mode();
        return {};
    }
    if (name == "reload")
        return reload();
    if (g_pSessionLockManager->isSessionLocked())
        return failure("session is locked");
    if (name == "toggle") {
        apply(state_.toggle(Clock::now()));
        return {};
    }
    if (name == "detect" || name == "bisect") {
        auto scope = arg.empty() ? std::optional(state_.config().submodes.default_scope) : scope_from_string(arg);
        if (!scope)
            return failure("expected screen or window scope");
        return enter(name == "detect" ? Mode::Detect : Mode::Bisect, *scope);
    }
    return failure("unknown hyprptr command");
}

SDispatchResult Plugin::forward_dispatch(std::string_view text) {
    const auto [name, arg] = split_command(text);
    if (name.empty())
        return failure("dispatch requires a dispatcher");
    if (name.starts_with("hyprptr:"))
        return dispatch(name.substr(8), arg);
    // 0.57.2 expects a Lua dispatcher expression. Preserve the shared config's
    // legacy workspace example while accepting native expressions as supplied.
    const auto command = name == "workspace" && !arg.empty()
        ? "hl.dsp.focus({workspace = " + lua_string(arg) + "})"
        : std::string(text);
    const auto result = HyprlandAPI::invokeHyprctlCommand("dispatch", command);
    return result == "ok" || result == "ok\n" ? SDispatchResult{} : failure(result);
}

json Plugin::command(std::string_view name, std::string_view arg) {
    if (name == "status")
        return status();
    if (name == "bindings")
        return {{"ok", true}, {"groups", build_cheatsheet_groups(state_.config())}};
    if (name == "keys") {
        json keyboards = json::array();
        for (const auto& kb : g_pInputManager->m_keyboards) {
            if (!kb || !kb->m_enabled || !kb->m_allowed || !kb->m_xkbKeymap)
                continue;
            const auto min_kc = xkb_keymap_min_keycode(kb->m_xkbKeymap);
            const auto max_kc = xkb_keymap_max_keycode(kb->m_xkbKeymap);
            std::map<std::string, uint32_t> mapped;
            for (xkb_keycode_t kc = min_kc; kc <= max_kc; ++kc) {
                const auto sym = normalize_keysym(base_keysym(kb, kc));
                if (sym == XKB_KEY_NoSymbol)
                    continue;
                std::array<char, 96> buf{};
                if (xkb_keysym_get_name(sym, buf.data(), buf.size()) <= 0)
                    continue;
                mapped.try_emplace(std::string(buf.data()), kc >= 8 ? kc - 8 : 0);
            }
            json keys = json::array();
            for (const auto& [key_name, evdev] : mapped)
                keys.push_back({{"name", key_name}, {"keycode", evdev}});
            keyboards.push_back({{"name", kb->m_hlName}, {"layout", kb->getActiveLayout()}, {"keys", std::move(keys)}});
        }
        return {{"ok", true}, {"keyboards", std::move(keyboards)}};
    }
    if (name == "dispatch")
        return command_reply(forward_dispatch(arg));
    if (name == "debug_hud" || name == "debug-hud") {
        if (g_pSessionLockManager->isSessionLocked())
            return command_reply(failure("session is locked"));
        if (arg != "on" && arg != "off" && arg != "toggle" && !arg.empty())
            return command_reply(failure("debug_hud expects on, off, or toggle"));
        const bool show = arg == "on" || (arg != "off" && !state_.debug_hud());
        state_.set_debug_hud(show);
        send_auxiliary();
        broadcast();
        return command_reply({}, show ? "debug HUD enabled" : "debug HUD disabled");
    }
    return command_reply(dispatch(name, arg), name == "exit" ? "exited" :
                         name == "reload" ? "configuration reloaded" : "ok");
}

json Plugin::status() const {
    return state_.status(point(Pointer::mgr()->position()), magnifier_.active());
}

void Plugin::broadcast() {
    auto snapshot = status();
    auto state = snapshot;
    state.erase("cursor_x");
    state.erase("cursor_y");
    if (state == last_state_)
        return;
    last_state_ = std::move(state);
    ipc_.publish(snapshot);
    IpcServer::signal_waybar(state_.config().general.waybar_signal);
}

void Plugin::send_submode(bool restart_detect) {
    const auto& config = state_.config();
    switch (state_.mode()) {
        case Mode::Detect:
            if (restart_detect) {
                ++request_;
                detect_pending_ = true;
                ipc_.send_helper({{"type", "overlay_hide"}});
                ipc_.send_helper({{"type", "detect_request"}, {"request_id", request_},
                    {"monitor", submode_monitor_}, {"scope_rect", submode_scope_},
                    {"hint_chars", config.submodes.hint_chars}, {"detect_cfg", config.submodes.detect},
                    {"visual", config.overlay}, {"dump_images", config.debug.dump_detect_images},
                    {"dump_dir", config.debug.dump_dir}});
            } else {
                ipc_.send_helper({{"type", "detect_update"}, {"request_id", request_}, {"typed", state_.typed()}});
            }
            break;
        case Mode::Bisect: {
            detect_pending_ = false;
            const auto& bisect = state_.bisect();
            ipc_.send_helper({{"type", "overlay_bisect"}, {"monitor", submode_monitor_},
                {"scope_rect", bisect.scope_rect()}, {"active_rect", bisect.active_rect()},
                {"stage", bisect.stage() == BisectStage::Tile ? "tile" : "bisect"},
                {"cells", bisect.cells()}, {"typed", bisect.typed()}, {"visual", config.overlay}});
            break;
        }
        default:
            detect_pending_ = false;
            ipc_.send_helper({{"type", "overlay_hide"}});
            return;
    }
    ipc_.ensure_helper(config.general);
}

void Plugin::helper_ready() {
    if (state_.mode() == Mode::Detect)
        state_.enter(Mode::Detect, submode_scope_, Clock::now());
    send_submode(true);
    send_auxiliary(true);
}

void Plugin::helper_message(const json& message) {
    if (state_.mode() != Mode::Detect || !detect_pending_ ||
        message.value("request_id", uint64_t{}) != request_)
        return;
    detect_pending_ = false;
    std::vector<HintTarget> targets;
    if (message.value("ok", false)) {
        const auto entries = message.find("targets");
        if (entries != message.end() && entries->is_array()) {
            const auto& config = state_.config().submodes;
            std::set<std::string> labels;
            for (const auto& entry : *entries) {
                if (!entry.is_object() || !entry.contains("cx") || !entry.contains("cy"))
                    continue;
                const auto target = entry.get<HintTarget>();
                if (!target.label.empty() && target.label.size() <= 64 &&
                    target.label.find_first_not_of(config.hint_chars) == std::string::npos &&
                    submode_scope_.contains({target.cx, target.cy}) && labels.insert(target.label).second)
                    targets.push_back(target);
                if (targets.size() >= static_cast<size_t>(config.detect.max_targets))
                    break;
            }
        }
    }
    if (!state_.detect_targets(std::move(targets))) {
        log_warn("detect", message.value("error", "").empty() ? "no detect targets" : message.value("error", ""));
    }
    send_submode();
    broadcast();
}

void Plugin::send_auxiliary(bool force) {
    const auto now = Clock::now();
    const auto position = point(Pointer::mgr()->position());
    const bool send_cheatsheet = force || state_.cheatsheet() != cheatsheet_sent_;
    const bool send_hud = force || state_.debug_hud() != hud_sent_ || (state_.debug_hud() && now >= next_hud_);
    const auto& config = state_.config();
    if (state_.cheatsheet() || state_.debug_hud())
        ipc_.ensure_helper(config.general);
    if (!ipc_.helper_connected() || (!send_cheatsheet && !send_hud))
        return;
    const auto monitor = cursor_monitor(position);
    if (!monitor && (state_.cheatsheet() || state_.debug_hud()))
        return;
    const auto info = monitor ? monitor_info(monitor) : MonitorInfo{};

    if (send_cheatsheet) {
        json message{{"type", "cheatsheet_set"}, {"visible", state_.cheatsheet()}};
        if (state_.cheatsheet()) {
            message["monitor"] = info;
            message["visual"] = config.overlay;
            message["groups"] = build_cheatsheet_groups(config);
        }
        if (ipc_.send_helper(message))
            cheatsheet_sent_ = state_.cheatsheet();
    }
    if (send_hud) {
        json message{{"type", "debug_hud_set"}, {"visible", state_.debug_hud()}};
        if (state_.debug_hud()) {
            const auto snapshot = state_.status(position, magnifier_.active());
            const DebugHudState hud{position.x, position.y, (position.x - info.x) * info.scale,
                (position.y - info.y) * info.scale, info.name, info.scale, snapshot.mode,
                snapshot.speed_profile, snapshot.held_buttons, snapshot.dragging, snapshot.magnified, last_event_};
            message["monitor"] = info;
            message["visual"] = config.overlay;
            message["hud"] = hud;
        }
        if (ipc_.send_helper(message))
            hud_sent_ = state_.debug_hud();
        next_hud_ = now + 50ms;
    }
}

void Plugin::watch_config() {
    if (config_path_.empty())
        return;
    if (!inotify_.isValid()) {
        if (Clock::now() < next_watch_)
            return;
        next_watch_ = Clock::now() + 1s;
        CFileDescriptor fd(inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
        if (!fd.isValid())
            return;
        const auto parent = config_path_.parent_path();
        if (inotify_add_watch(fd.get(), parent.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO |
                IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF) < 0)
            return;
        inotify_ = std::move(fd);
        reload();
    }
    if (!config_waiter_) {
        CFileDescriptor fd(fcntl(inotify_.get(), F_DUPFD_CLOEXEC, 0));
        if (fd.isValid())
            config_waiter_ = g_pEventLoopManager->doOnReadable(std::move(fd), [this] { config_readable(); });
    }
}

void Plugin::config_readable() {
    alignas(inotify_event) char buffer[8192];
    const auto filename = config_path_.filename();
    bool changed = false;
    bool invalidated = false;
    for (int i = 0; i < 8; ++i) {
        const auto size = read(inotify_.get(), buffer, sizeof(buffer));
        if (size <= 0)
            break;
        for (size_t offset = 0; offset < static_cast<size_t>(size);) {
            const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
            offset += sizeof(inotify_event) + event->len;
            changed |= (event->len && filename == event->name) || (event->mask & IN_Q_OVERFLOW);
            invalidated |= (event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) != 0;
        }
    }
    if (invalidated) {
        inotify_ = {};
        changed = true;
    }
    if (changed)
        reload();
}

void Plugin::tick() {
    const auto now = Clock::now();
    const auto elapsed = std::chrono::duration<double>(now - last_tick_).count();
    last_tick_ = now;
    ipc_.service();
    watch_config();
    for (auto it = keyboards_.begin(); it != keyboards_.end();) {
        const auto [keyboard, id] = *it++;
        if (std::ranges::none_of(g_pInputManager->m_keyboards,
                [keyboard](const auto& candidate) { return candidate.get() == keyboard; })) {
            keyboards_.erase(keyboard);
            std::erase_if(exclusive_modifiers_, [id](const auto& entry) { return (entry.first >> 32) == id; });
            apply(state_.remove_keyboard(id, now));
        }
    }
    if (state_.idle(now))
        exit_mode();
    if (state_.mode() == Mode::Detect || state_.mode() == Mode::Bisect)
        ipc_.ensure_helper(state_.config().general);
    if (state_.active()) {
        if (state_.mode() == Mode::Normal)
            inject_motion(state_.move(elapsed));
        const auto factor = state_.magnification(now);
        magnifier_.update(factor, factor > 1 ? cursor_monitor(point(Pointer::mgr()->position())) : nullptr);
    }
    send_auxiliary();
    broadcast();
    timer_->updateTimeout(std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / state_.config().movement.tick_hz)));
}

} // namespace
} // namespace hyprptr::plugin

using hyprptr::plugin::Plugin;
using hyprptr::plugin::plugin;

APICALL EXPORT std::string PLUGIN_API_VERSION() { return HYPRLAND_API_VERSION; }

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string_view(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("hyprptr: Hyprland headers do not match the running compositor");
    plugin = std::make_unique<Plugin>(handle);
    try {
        plugin->start();
    } catch (...) {
        plugin->stop();
        plugin.reset();
        throw;
    }
    return {"hyprptr", "Keyboard-driven pointer and overlay modes", "hyprptr contributors", "0.1.0"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (plugin)
        plugin->stop();
    plugin.reset();
}
