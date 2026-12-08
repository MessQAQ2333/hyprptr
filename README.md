# hyprptr

Keyboard-driven pointer simulation suite for **Hyprland**:

- **`libhyprptr.so`** — Hyprland C++23 compositor plugin (multi-keyboard IME-bypassing input grab, smooth 8-way pointer motion, 4-way scroll, and touchpad pinch-to-zoom with SOCD last-input-wins, press/release click+drag semantics for all mouse buttons, macOS-style cursor magnification, lockscreen/physical-mouse/timeout fail-safes, inotify config hot-reload, NDJSON IPC server).
- **`hyprptr-helper`** — Detached Wayland client using click-through `wlr-layer-shell-v1` + `wp_viewporter` + `wp_fractional_scale_v1` + Cairo/PangoCairo + `wlr-screencopy-v1` + **OpenCV 5** for `floating+detect`, `tile+bisect`, hold-to-view keybinding cheatsheet, and live Debug HUD.
- **`hyprptr-ctl`** — CLI utility for Waybar JSON streaming (`status --waybar --follow`), fail-safe `exit`, `reload`, `check`, `bindings`, `debug-hud`, and `dispatch`.

## Build & Test

```bash
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

Build outputs:

- `build/src/plugin/libhyprptr.so`
- `build/src/helper/hyprptr-helper`
- `build/hyprptr-ctl`

## Configuration

Copy the sample configuration and customize your layout-specific keys (bindings match `modifiers + unmodified base keysym` on the sending keyboard's active XKB layout — e.g. under Dvorak, bind `c` for physical QWERTY `i`):

```bash
mkdir -p ~/.config/hypr/hyprptr
cp config/default.toml ~/.config/hypr/hyprptr/config.toml
./build/hyprptr-ctl check
```

Edits to `~/.config/hypr/hyprptr/config.toml` hot-reload automatically without restarting Hyprland.

## Hyprland Integration

### Install via `hyprpm` (Recommended)

```bash
hyprpm add https://github.com/MessQAQ2333/hyprptr
hyprpm enable hyprptr
hyprpm reload -n
```

`hyprpm` builds `libhyprptr.so` and automatically installs `hyprptr-helper` and `hyprptr-ctl` to `~/.local/bin`.

### Manual Load

```bash
hyprctl plugin load /path/to/hyprptr/build/src/plugin/libhyprptr.so
```

### `hyprland.lua` bindings

```lua
-- Recommended: direct plugin function bindings (auto-recognized as toggle binds)
hl.bind("SUPER + M", hl.plugin.hyprptr.toggle)
hl.bind("SUPER + K", function() hl.plugin.hyprptr.detect("screen") end)
hl.bind("SUPER + SHIFT + K", function() hl.plugin.hyprptr.detect("window") end)
hl.bind("SUPER + G", function() hl.plugin.hyprptr.bisect("screen") end)
hl.bind("SUPER + SHIFT + G", function() hl.plugin.hyprptr.bisect("window") end)
```

> Note: Direct `hl.plugin.hyprptr.*` bindings and `hyprptr:*` dispatcher binds are automatically allowed to toggle/switch while `hyprptr` is active. If you wrap `toggle` inside an anonymous Lua closure (`function() ... end`), add that hotkey to `bindings.toggle_keys` in `config.toml` so pressing it again exits cleanly.

### `hyprctl` commands

```bash
hyprctl dispatch hl.plugin.hyprptr.toggle
hyprctl dispatch hl.plugin.hyprptr.detect           # or: hl.plugin.hyprptr.detect("window")
hyprctl dispatch hl.plugin.hyprptr.bisect           # or: hl.plugin.hyprptr.bisect("window")
hyprctl dispatch hl.plugin.hyprptr.exit             # immediate fail-safe exit (ignores debounce)
hyprctl dispatch hl.plugin.hyprptr.reload
hyprctl hyprptr status
```

## Waybar Integration

Zero-polling event-driven module:

```jsonc
"custom/hyprptr": {
  "exec": "hyprptr-ctl status --waybar --follow",
  "return-type": "json",
  "format": "{}"
}
```

CSS classes emitted in `"class"`: `inactive`, `active`, `normal`, `dragging`, `detect`, `bisect`, `magnified`.

## Debugging

- List all bindable key names: `./build/hyprptr-ctl keys` (or `--active` for keys mapped on your current Hyprland keyboards, `--filter print` to search)
- Validate config & print resolved bindings: `./build/hyprptr-ctl check`
- Toggle live Debug HUD overlay: `./build/hyprptr-ctl debug-hud toggle` (or default `F12` in mouse mode)
- Full input/output event tracing: set `debug.trace_input = true` and `debug.log_file = "/tmp/hyprptr.log"` in `config.toml`
- OpenCV detect intermediate dumps (`raw.png`, `edges.png`, `dilated.png`, `boxes.png`): set `debug.dump_detect_images = true`
