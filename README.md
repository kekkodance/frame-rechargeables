<div align="center">
  <h1>
    frame-rechargeables
  </h1>
</div>
<img width="1078" height="473" alt="{FAAA5486-D95B-4A9E-A694-871623182A89}" src="https://github.com/user-attachments/assets/e6dc60da-3537-498e-ba51-c6b53085660c" />

Fixes Steam Frame's controller battery percentage reporting for rechargeable Ni-MH AA batteries and adds a native **Battery Chemistry** (`Alkaline` / `Ni-MH`) dropdown directly inside **Settings → Controller → Steam Frame Controllers**.

- **No Decky Loader / no Python / no third-party crates**
- **No read-only rootfs edits**: everything installs cleanly inside `$HOME`
- **Tiny native footprint**: ~10 KB C `LD_PRELOAD` library + ~390 KB static Rust binary
- **Update-resistant**: hooks only the frozen OpenVR `IVRProperties_001` ABI and dynamically locates Steam's React components
- **Live switching**: flipping Alkaline ↔ Ni-MH updates battery percentages immediately without restarting SteamVR

> [!WARNING]  
> This tool is ***not*** intended to be used with **Li-Ion 1.5V** rechargeable batteries, as those will report correctly <ins>by themselves.</ins>

## Install

Open **Konsole** on your Steam Frame, and type in:

```sh
curl -fsSL https://raw.githubusercontent.com/kekkodance/frame-rechargeables/main/install.sh | sh
```

Then in the headset, open **Settings → Controller → Steam Frame Controllers (Details)** to switch **Battery Chemistry** between **Alkaline (1.5V)** and **Ni-MH (1.2V Rechargeable)**.

## How It Works

1. **[driver/frame_rechargeables.c](driver/frame_rechargeables.c)** → `libframe_rechargeables.so`
   - Loaded into `vrserver` via `~/.config/systemd/user/steamvr.service.d/frame-rechargeables.conf`
   - Intercepts `driver_cv.so`'s `IVRProperties_001::WritePropertyBatch` calls for Steam Frame controller containers only.
   - Valve's `driver_cv.so` maps controller voltage packet `0x23` (`voltage_mv`) linearly from `1100 mV` (0%) to `1500 mV` (100%). In `nimh` mode, `libframe_rechargeables.so` recovers `mV = 1100 + pct * 400` and applies a monotonic piecewise-linear AA Ni-MH discharge curve (`1100 mV → 1%`, `1250 mV → 50%`, `1350 mV → 100%`).
   - Watches `~/.config/frame-rechargeables/chemistry` with `inotify` and immediately replays cached readings on change.

2. **[ui/src/main.rs](ui/src/main.rs)** + **[ui/inject.js](ui/inject.js)** → `frame-rechargeables-ui`
   - Zero-dependency static `aarch64` Rust binary
   - Connects to Steam's built-in local CEF debug port (`127.0.0.1:8080`) and injects a native SteamOS `DropdownItem` right below **Battery** on the Steam Frame Controllers details page.

## Uninstall (removes all traces)

Open **Konsole** on your Steam Frame, and type in:

```sh
curl -fsSL https://raw.githubusercontent.com/kekkodance/frame-rechargeables/main/uninstall.sh | sh
```

Or offline from the headset:

```sh
~/.local/share/frame-rechargeables/uninstall.sh
```

## Development

To build locally:

```sh
# On Linux with gcc-aarch64-linux-gnu + rustup target add aarch64-unknown-linux-musl:
make aarch64

# Or on Windows/macOS/Linux with Zig:
make aarch64-zig
```

