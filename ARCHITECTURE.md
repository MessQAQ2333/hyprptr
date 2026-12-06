# hyprptr Architecture & Specification

`hyprptr` is a hybrid keyboard-driven mouse simulation suite for **Hyprland 0.57.2** combining:
1. **`libhyprptr.so`** (Hyprland C++23 plugin): compositor-level dispatchers, multi-keyboard input interception (IME-bypassing, swallows unbound keys), smooth continuous 8-way cursor movement & 4-way scrolling, press/release click+drag semantics for all mouse buttons, macOS-style cursor magnification, lockscreen/crash/physical-mouse fail-safes, config hot-reload, and NDJSON Unix IPC server.
2. **`hyprptr-helper`** (detached Wayland C++23 process): click-through `wlr-layer-shell-v1` overlays (`keyboard_interactivity = NONE`, empty input region) rendered with Cairo/PangoCairo + `wp_viewporter` + `wp_fractional_scale_v1`, screen capture via `wlr-screencopy-unstable-v1`, **OpenCV 5** clickable-region detector (`floating+detect`), `tile+bisect` grid overlay, hold-to-show keybinding cheatsheet, and live Debug HUD.
3. **`hyprptr-ctl`** (CLI binary): Waybar JSON output (one-shot and `--follow` event stream), fail-safe `exit`, `reload`, `check` (config/binding validator), `bindings` dump, `debug-hud`, and `dispatch`.
4. **`hyprptr_common`** (shared static C++23 library): config parser (`toml++`), NDJSON protocol (`nlohmann/json`), prefix-free `a-z` hint label engine, tile+bisect state machine, smooth movement/scroll/SOCD physics engine, and leveled trace logger.

## Verified Target Environment
- OS: Arch Linux
- Compiler: `g++ 16.2.1` (C++23)
- Hyprland: `0.57.2` (`pkg-config hyprland`, `/usr/include/hyprland/src/...`)
- OpenCV: `5.1.0` (`find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs)` via `/usr/lib/cmake/opencv5`, or `pkg-config opencv5`)
- Libraries: `tomlplusplus`, `nlohmann_json`, `wayland-client`, `wayland-scanner`, `cairo`, `pangocairo`, `xkbcommon`, `pixman-1`, `hyprutils`, `hyprgraphics`, `hyprcursor`, `aquamarine`

## Key Functional Requirements
1. **Hyprland Dispatch & Status**:
   - Dispatchers: `hyprptr:toggle`, `hyprptr:detect`, `hyprptr:bisect`, `hyprptr:exit`, `hyprptr:reload`.
   - Also expose `hyprctl hyprptr <cmd>` and Lua bindings `hl.plugin.hyprptr.*`.
   - Debounce repeated toggle calls within `general.toggle_debounce_ms` (default 250ms) to avoid immediate enter-then-exit; after debounce, repeated toggle exits cleanly.
   - Calling `hyprptr:detect` / `hyprptr:bisect` (optional arg `window` for active-window scope) enters mouse mode directly into that submode, or switches into it from normal mode (blocked while dragging).
   - Push live state JSON over Unix socket (`$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/hyprptr.sock` or fallback `$XDG_RUNTIME_DIR/hyprptr.sock`) for `hyprptr-ctl status --waybar --follow`, and optionally signal Waybar (`SIGRTMIN+N`). Waybar state distinguishes `inactive`, `normal`, `dragging`, `detect`, `bisect`.
2. **Input Grab, Safety & Fail-safes**:
   - Intercept ALL connected keyboards (seamlessly supports multiple keyboards simultaneously) at compositor level (`CInputManager::onKeyboardKey` hook) BEFORE IME and clients.
   - Swallow ALL unbound keys so nothing leaks to focused apps or IME.
   - Always pass through VT switches (`XF86Switch_VT_1..12`), pre-existing key releases (keys pressed prior to activation, preventing stuck `Super`/hotkey release), `hyprptr:*` Hyprland binds, and user-configured `passthrough` combos.
   - Optional `[bindings.dispatch]` forwards bound keys directly to Hyprland dispatchers (e.g., workspace switching mid-drag).
   - Auto-exit and **release all held mouse buttons** + restore cursor scale on: `g_pSessionLockManager->m_events.lock`, `Event::bus()->m_events.exit`, plugin unload, `hyprptr:exit` / `hyprptr-ctl exit`, idle timeout (`general.idle_timeout_sec`), or **physical mouse/touchpad movement exceeding `physical_mouse_exit_threshold_px` / physical mouse click**.
3. **Layout-Aware Keybindings (XKB)**:
   - Resolve keys using the sending keyboard's active XKB layout unmodified base keysym (`keyboard->m_xkbSymState`, falling back to `xkb_keymap_key_get_syms_by_level(..., activeLayout, 0, ...)`).
   - Match bindings as `modifiers + unmodified base keysym` (e.g., under Dvorak, QWERTY `i` is bound as `c`; `shift+c` matches Shift + base `c`).
   - Standard modifiers (`Ctrl`, `Shift`, `Alt`) remain synced to clients when not eaten, while speed profiles can be bound to **any key (including ordinary keys like `f` / `d`)** so `Ctrl+Click` / `Shift+Click` work cleanly.
4. **Smooth Movement, Scroll, Click & Drag**:
   - Independent X/Y velocity calculation (4 cardinal directions calculated independently; `normalize_diagonal` defaults to `false`, configurable).
   - Opposite directions pressed simultaneously use **last-key-wins (SOCD override)**, seamlessly reverting to the still-held opposite key on release.
   - Smooth high-frequency timer (default `120 Hz`) with sub-pixel fractional remainder accumulation and optional acceleration ramp.
   - 4-way smooth scrolling (vertical + horizontal), `natural_scroll` defaults to `false` (configurable), supports `high_res` (`v120`/continuous) and discrete fallback.
   - **Extended click semantics**: pressing any mouse button binding (`left`, `right`, `middle`, `side`, `extra`, `forward`, `back`, or `button:<code>`) sends mouse button DOWN; releasing sends mouse button UP. Holding any button while moving = smooth continuous drag for left, right, middle, and extra buttons; tapping 2x/3x = native double/triple click with zero conflict! No lock-drag toggle on double-tap.
   - While dragging (any button held), submode transitions (`detect` / `bisect`) are blocked, and Waybar/IPC emits `dragging: true`.
5. **macOS-style Cursor Magnification (Locate Cursor)**:
   - Replaces screen-center reset: holding `locate_cursor` smoothly magnifies the cursor (e.g. `3.0x`) using Hyprland 0.57.2's `Pointer::mgr()->lockSoftwareAll()` + scaled cursor buffer/size, and quick tap triggers a brief pulse (`pulse_duration_ms`) with smooth fade back (`fade_ms`). Always restores cursor and unlocks software cursor on release/exit.
6. **Submodes (`floating+detect` & `tile+bisect`)**:
   - Scope: `screen` (current monitor) or `window` (current active window).
   - Hint charset: restricted to unique lowercase ASCII `a-z` characters (customizable order in config). Prefix-free code generator guarantees unambiguous multi-letter labels when targets > charset size.
   - **`tile+bisect`**: Stage 1 (`tile`) splits scope into labeled grid cells; selecting a cell enters Stage 2 (`bisect`) recursive subdivision (`2x2` or configurable) with undo stack (`Backspace` pops back up through bisect steps and back to tile; `Enter`/`Space` confirms; `Esc` cancels to normal mode).
   - **`floating+detect`**: Helper captures frame via `wlr-screencopy-v1`, runs **OpenCV 5** edge + dilation + contour detection + NMS, sends labeled target coordinates back to plugin. Typing letters filters/highlights live on overlay; `Backspace` deletes typed char; `Esc` returns to normal mode. If 0 targets found, immediately falls back to normal mode!
   - **Confirmation behavior**: Confirming in either submode **moves cursor only** (no automatic click) and returns to `normal` mode.
7. **Cheatsheet & Debugging**:
   - Holding `cheatsheet` key displays a translucent `layer-shell` overlay listing all currently active keybindings grouped by category; releasing hides it.
   - Structured leveled logging (`trace`/`debug`/`info`/`warn`/`error`) with detailed input->keysym->action->pointer-output tracing, toggleable Debug HUD overlay, OpenCV intermediate image dumping (`debug.dump_detect_images`), and `hyprptr-ctl check` / `bindings` / `debug-hud`.

## NDJSON IPC Protocol (Unix Domain Socket)
Every message is one JSON object terminated by `\n`.
- Client handshake (first message on connect):
  - Helper: `{"type":"hello","role":"helper"}`
  - CTL one-shot: `{"type":"hello","role":"ctl"}`
  - Subscriber (Waybar `--follow`): `{"type":"hello","role":"subscriber"}`
- Plugin -> Subscribers (pushed on connect & every state change):
  ```json
  {
    "type": "status",
    "active": true,
    "mode": "normal",
    "dragging": false,
    "held_buttons": [],
    "speed_profile": "normal",
    "magnified": false,
    "cheatsheet": false,
    "debug_hud": false,
    "cursor_x": 960.0,
    "cursor_y": 540.0,
    "text": "PTR",
    "alt": "normal",
    "class": ["active", "normal"],
    "tooltip": "hyprptr: normal (speed: normal)"
  }
  ```
- Plugin -> Helper commands:
  - `{"type":"overlay_hide"}`
  - `{"type":"overlay_bisect", "monitor":{...}, "scope_rect":{...}, "active_rect":{...}, "stage":"tile"|"bisect", "cells":[{"label":"a","x":...,"y":...,"w":...,"h":...}], "typed":"", "visual":{...}}`
  - `{"type":"detect_request", "request_id":1, "monitor":{...}, "scope_rect":{...}, "hint_chars":"...", "detect_cfg":{...}, "visual":{...}, "dump_images":false, "dump_dir":"/tmp/hyprptr-debug"}`
  - `{"type":"detect_update", "request_id":1, "typed":"a"}`
  - `{"type":"cheatsheet_set", "visible":true, "monitor":{...}, "groups":[{"name":"Movement","entries":[{"key":"c","action":"move_up","desc":"Move Up"}]}], "visual":{...}}`
  - `{"type":"debug_hud_set", "visible":true, "monitor":{...}, "hud":{...}, "visual":{...}}`
- Helper -> Plugin responses:
  - `{"type":"detect_result", "request_id":1, "ok":true, "error":"", "targets":[{"label":"a","cx":100.0,"cy":200.0,"x":80,"y":190,"w":40,"h":20}]}`
- CTL -> Plugin requests (plugin replies with one JSON object and optionally keeps open for `subscribe`):
  - `{"type":"cmd", "cmd":"status"|"exit"|"reload"|"bindings"|"debug_hud"|"dispatch", "arg":"..."}`

## File Ownership Map (for Parallel Implementation)
- `include/hyprptr/*.hpp`, `src/common/*.cpp`, `src/ctl/*.cpp`, `config/default.toml`, `tests/test_common.cpp` -> **Module 1 (Core & CLI)**
- `src/plugin/*.hpp`, `src/plugin/*.cpp`, `tests/test_plugin_logic.cpp` -> **Module 2 (Hyprland 0.57.2 Plugin)**
- `src/helper/*.hpp`, `src/helper/*.cpp`, `tests/test_detector.cpp` -> **Module 3 (Wayland Overlay & OpenCV 5 Helper)**
