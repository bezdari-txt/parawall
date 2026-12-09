# parawall

Interactive parallax wallpaper for [Hyprland](https://hyprland.org).

Your regular JPG/PNG wallpaper gently shifts as you move the cursor, using a
spring for smooth, physical-feeling motion. When you stop, it glides back to the center.
It only runs while the desktop is visible; with windows open, it sleeps.

- Works with any JPG or PNG. No depth maps or special assets needed
- Smooth spring motion with configurable stiffness and damping
- The image edges never become visible
- Runs only on an empty workspace and fully sleeps otherwise (0% CPU/GPU)
- Renders in sync with the compositor (frame callbacks), no busy loops
- Native C++20 with Wayland layer-shell and EGL/GLES 3. No GTK, Qt or scripting runtime
- Works on NVIDIA (proprietary and open kernel modules), AMD and Intel
- Reloads its config on `SIGHUP`, no restart needed
- No systemd required

## Requirements

- Hyprland (uses its IPC socket for the cursor position and workspace state)
- A C++20 compiler (GCC 11+ or Clang 14+)
- `meson`, `ninja`, `pkg-config`
- `wayland-client`, `wayland-egl`, `wayland-scanner`, `wayland-protocols`
- EGL and OpenGL ES 3 (`libEGL`, `libGLESv2`, provided by Mesa/libglvnd or your GPU driver)

Package names differ between distros. Roughly:

| Distro | Packages |
|---|---|
| Arch | `wayland wayland-protocols libglvnd meson ninja` |
| Debian / Ubuntu | `libwayland-dev wayland-protocols libegl-dev libgles-dev meson ninja-build g++ pkg-config` |
| Fedora | `wayland-devel wayland-protocols-devel libglvnd-devel meson ninja-build gcc-c++` |
| Gentoo | `dev-libs/wayland dev-libs/wayland-protocols media-libs/libglvnd dev-build/meson` |

## Build and install

```sh
git clone https://github.com/bezdari-txt/parawall.git
cd parawall
meson setup build
meson compile -C build
sudo meson install -C build
```

This installs `parawall` and the `parawall-run` helper to `/usr/local/bin`.
To install only for your user, without root:

```sh
meson setup build --prefix ~/.local
meson compile -C build
meson install -C build
```

Make sure `~/.local/bin` is in your `PATH`.

## Configuration

Copy the example config and set your wallpaper:

```sh
mkdir -p ~/.config/parawall
cp config.example.toml ~/.config/parawall/config.toml
$EDITOR ~/.config/parawall/config.toml
```

At minimum, set `image`:

```toml
image = "~/Pictures/wallpaper.jpg"
```

Everything else is optional. After editing, apply changes without restarting:

```sh
pkill -HUP -x parawall
```

### All options

| Key | Default | Description |
|---|---|---|
| `image` | — | Path to a JPG/PNG. `~` is expanded. Required unless passed as an argument. |
| `shift` | `0.03` | Maximum offset per side as a fraction of the screen (`0.03` ≈ 58 px on 1920 px). The image is scaled up by this margin. Range `0`–`0.25`. |
| `invert` | `true` | `true`: the image moves away from the cursor. `false`: it follows the cursor. |
| `stiffness` | `40.0` | Spring stiffness. Higher values catch up with the cursor faster. |
| `damping` | `0.9` | Damping ratio. `1.0` means no overshoot; lower values add a wobble. |
| `idle_return` | `1.5` | Seconds without movement before gliding back to the center. `0` disables this. |
| `deadzone` | `3` | Cursor movement below this many pixels is ignored, so jitter doesn't wake the GPU. |
| `only_empty_desktop` | `true` | Animate only when the active workspace has no windows. |
| `center_on_window` | `"smooth"` | When a window appears: `"smooth"` glides to the center, `"snap"` jumps. |
| `max_fps` | `180` | Frame rate cap while animating. Lower values (60/90) roughly halve GPU usage. |
| `poll_hz` | `120` | Cursor polling rate while animating. |
| `idle_poll_hz` | `20` | Cursor polling rate while idle. |

Use a custom config location with `parawall --config /path/to/config.toml`.

## Autostart

parawall replaces your wallpaper daemon (e.g. hyprpaper or swaybg). Disable the old daemon's
`exec-once`, then add parawall.

`~/.config/hypr/hyprland.conf`:

```ini
# exec-once = hyprpaper
exec-once = parawall-run
```

If you use the Lua config, start `parawall-run` from your startup hook the same way you start
your other daemons.

`parawall-run` is a small helper that:

- writes logs to `~/.local/state/parawall/parawall.log`
- stops your fallback wallpaper daemon so two don't run at once
- starts the fallback again if parawall ever exits, so you never end up with a blank background

The fallback is `hyprpaper` if it's installed. Change it with `PARAWALL_FALLBACK`:

```ini
exec-once = env PARAWALL_FALLBACK="swaybg -i /path/to/wallpaper.jpg" parawall-run
exec-once = env PARAWALL_FALLBACK=none parawall-run      # no fallback
```

You can also run `parawall` directly, without the helper.

## Usage

```
parawall [options] [IMAGE]

  IMAGE                 JPG or PNG to display (overrides 'image' in the config)
  -c, --config PATH     config file (default: $XDG_CONFIG_HOME/parawall/config.toml)
  -h, --help            show help
  -V, --version         show version
```

| Action | Command |
|---|---|
| Reload config | `pkill -HUP -x parawall` |
| Stop (the helper starts the fallback) | `pkill -x parawall` |
| Stop everything | `pkill -x parawall-run; pkill -x parawall` |
| View log | `tail -f ~/.local/state/parawall/parawall.log` |
| Debug stats | `PARAWALL_DEBUG=1 parawall` |
| Debug stats + Hyprland events | `PARAWALL_DEBUG=2 parawall` |

With `PARAWALL_DEBUG=1`, parawall prints frames drawn and cursor polls per second. Expect
`draw` close to your `max_fps` while moving and `0` at rest.

## How it works

- A fullscreen surface on the `background` layer (wlr-layer-shell), below windows and bars.
  It has an empty input region, so the pointer passes straight through it.
- The image is decoded once with stb_image and uploaded to a mipmapped GPU texture. The
  decoded pixels are then freed from RAM.
- Each frame is one fullscreen triangle. A fragment shader applies the cover fit and the
  offset through texture coordinates.
- The cursor position comes from Hyprland's IPC (`cursorpos`), polled with a `timerfd`.
  A wallpaper never receives pointer events while windows are on top, so IPC is the reliable
  source.
- A damped spring moves the image towards the target offset. Frames are only drawn in
  response to the compositor's frame callbacks. Once the spring settles, rendering stops
  completely.
- Hyprland's event socket (`.socket2.sock`) reports workspace and window changes. When the
  active workspace has windows, or a special workspace is open, cursor polling is switched
  off entirely.
- Everything runs in a single thread around one `poll()` loop: Wayland, signals (`signalfd`),
  the timer and the event socket.

### Performance

Measured on an RTX 3050 at 1920×1080, 180 Hz, `poll_hz = 120`:

| State | CPU | Memory (PSS) |
|---|---|---|
| Moving the mouse on an empty desktop | ~4% of one core | ~60 MB |
| Windows open / idle | 0% | ~60 MB |

Most of the memory is the GPU driver's EGL/GL libraries. For lower load, reduce `max_fps`
and `poll_hz`.

## Limitations

- **Hyprland only.** The cursor and workspace state come from Hyprland's IPC.
- **Single monitor.** The surface goes to the compositor's default output, and the cursor math
  assumes that monitor sits at `(0,0)` in the layout. Multi-monitor support is planned.
- **HiDPI.** The image is rendered at the logical resolution, so it may look softer when
  scaling is above 1.
- JPG and PNG only.

## Troubleshooting

**"Hyprland not detected"**: parawall must run inside a Hyprland session, where
`HYPRLAND_INSTANCE_SIGNATURE` is set. Start it with `exec-once`, not from a TTY.

**Nothing changes / old wallpaper still visible**: another wallpaper daemon may be drawing
on top. Check with `hyprctl layers` and stop the other daemon.

**Cursor keeps a text/resize shape over the desktop**: you're running an old build. Current
versions set an empty input region.

**NVIDIA**: make sure DRM kernel modesetting is enabled (`nvidia_drm.modeset=1`). The
EGL vendor line in the log should say `NVIDIA`.

**Something else**: check the log (`~/.local/state/parawall/parawall.log`) or run
`PARAWALL_DEBUG=1 parawall` in a terminal.

## Uninstall

```sh
sudo ninja -C build uninstall    # or without sudo for a --prefix ~/.local install
rm -r ~/.config/parawall ~/.local/state/parawall
```

## License

MIT. See [LICENSE](LICENSE). Bundled third-party components are listed in
[third_party/LICENSES.md](third_party/LICENSES.md).
