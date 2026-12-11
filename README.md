# hypr-invisishare

A [Hyprland](https://hyprland.org/) plugin that replaces Hyprland's opaque black privacy box for `no_screen_share` with **true invisible exclusion** — protected windows, layer surfaces, decorations, shadows, and popups disappear completely from monitor/region screen shares and screenshots, revealing whatever is behind them as if they were never there.

![Comparison showing Local Monitor vs Native Hyprland black box vs hypr-invisishare invisible exclusion](assets/demo_comparison.png)

> **Left:** What you see locally (a protected window with `no_screen_share = on` floating over your desktop).
> **Center:** Hyprland's default behavior paints an opaque black privacy box over the window.
> **Right:** With **hypr-invisishare**, the protected window is completely excluded from the capture — viewers only see the clean content underneath.

---

## Use Cases

Hyprland's built-in `no_screen_share` rule keeps sensitive content private, but drawing a solid black rectangle leaves awkward cutouts over your desktop and immediately signals that something is being hidden. `hypr-invisishare` solves this for everyday workflows:

- **Video calls & remote pairing (Discord, Zoom, Google Meet, Slack):** Keep password managers (KeePassXC, Bitwarden), 2FA codes, private DMs, or personal notes open on the same monitor you're sharing without black boxes covering your editor or browser.
- **Live streaming & recording (OBS Studio):** Keep stream chat, OBS controls, local notes, or desktop notification layers visible only to you while viewers see an uninterrupted capture.
- **Presentations & live demos:** Float speaker notes, commands, or checklists over your slides or terminal without revealing them to the audience.
- **Clean screenshots (`grim`, `hyprshot`, XDG portals):** Take full-monitor or region screenshots without closing sensitive windows or hiding notification daemons first.

---

## How It Works

Normally, Hyprland captures the already-composited monitor mirror texture and paints black rectangles on top of `no_screen_share` windows and layers.

`hypr-invisishare` hooks two functions in Hyprland's screenshare pipeline (`CScreenshareManager::onOutputCommit` and `CScreenshareFrame::renderMonitor`):

1. **Zero overhead on normal frames:** If no monitor/region screenshare frame is pending, or no `no_screen_share` window/layer is visible on the captured monitor, Hyprland's native fast path runs untouched.
2. **Synchronous clean offscreen pass:** When protected content *is* present on a captured monitor, the plugin allocates/reuses a per-monitor offscreen framebuffer (matching monitor pixel size, 8-bit/10-bit DRM format, and color-management profile), temporarily masks protected windows and layer surfaces with an RAII guard, and renders a clean workspace pass.
3. **Seamless frame handoff:** `CScreenshareFrame::renderMonitor` draws the clean texture directly into the screenshare frame while preserving monitor transforms, region crop offsets, software cursor overlay, and color-management/sRGB conversion.
4. **Safe window-capture behavior:** Direct single-window capture (`SHARE_WINDOW`) is left untouched and continues to enforce Hyprland's native deny behavior.

---

## Installation

### Option 1: `hyprpm` (Recommended)

```bash
hyprpm update
hyprpm add https://github.com/Pras2005/hypr-invisishare
hyprpm enable invisishare
```

### Option 2: Build from Source

Requires `g++` (C++23) and Hyprland development headers matching your running Hyprland version (`hyprpm update` / `pkg-config hyprland pixman-1 libdrm`).

```bash
git clone https://github.com/Pras2005/hypr-invisishare.git ~/.config/hypr/plugins/hypr-invisishare
cd ~/.config/hypr/plugins/hypr-invisishare
make
```

Load immediately:

```bash
make load
# or:
hyprctl plugin load ~/.config/hypr/plugins/hypr-invisishare/invisishare.so
```

Auto-load on startup by adding this line to your `hyprland.conf`:

```ini
exec-once = hyprctl plugin load $HOME/.config/hypr/plugins/hypr-invisishare/invisishare.so
```

---

## Configuration & Usage

### 1. Mark windows or layers with `no_screen_share`

`hypr-invisishare` uses Hyprland's native `no_screen_share` rules — no custom rule syntax required:

```ini
# Hide password managers, chat apps, or notes from screen shares & screenshots
windowrule = no_screen_share on, match:class ^(org\.keepassxc\.KeePassXC)$
windowrule = no_screen_share on, match:class ^(Bitwarden)$
windowrule = no_screen_share on, match:title ^(.*Private Notes.*)$

# Hide notification popups or HUD overlays (layer surfaces)
layerrule = no_screen_share on, match:namespace ^(notifications)$
layerrule = no_screen_share on, match:namespace ^(swaync-notification-window)$
```

Toggle protection on the currently focused window on the fly:

```bash
hyprctl dispatch setprop active no_screen_share toggle
```

### 2. Enable / disable the plugin at runtime

Switch between invisible exclusion (`true`, default) and Hyprland's native black privacy box (`false`) without unloading the plugin:

```ini
plugin {
    invisishare {
        enabled = true
    }
}
```

```bash
hyprctl keyword plugin:invisishare:enabled false  # fall back to black box
hyprctl keyword plugin:invisishare:enabled true   # invisible exclusion
```

### Make Targets

| Command | Description |
| :--- | :--- |
| `make` | Build `invisishare.so` |
| `make load` | Build and load the plugin into the running Hyprland session |
| `make reload` | Rebuild, unload, and reload the plugin |
| `make unload` | Unload the plugin from Hyprland |
| `make clean` | Remove compiled artifacts |

---

## Compatibility & Notes

- **Hyprland version:** Built and tested against Hyprland **0.55.4**. Because Hyprland plugins must match the running compositor ABI, rebuild (`make reload` or `hyprpm update`) after upgrading Hyprland.
- **Plugin conflicts:** Hooks `CScreenshareManager::onOutputCommit` and `CScreenshareFrame::renderMonitor`; another plugin hooking those same functions will conflict.
- **Mirrored monitors:** Mirrored outputs fall back to Hyprland's default screenshare path.

---

## License

[MIT](LICENSE)
