<div align="center">
  <img src="assets/icon.svg" width="128" height="128" alt="frame-rechargeables logo" />
  <h1>
    frame-rechargeables
  </h1>
</div>
<img width="1078" height="473" alt="UI Demonstration" src="https://github.com/user-attachments/assets/e6dc60da-3537-498e-ba51-c6b53085660c" />

Fixes Steam Frame's controller battery percentage reporting for rechargeable Ni-MH AA batteries and adds a native **Battery Chemistry** (`Alkaline` / `Ni-MH`) dropdown directly inside **Settings → Controller → Steam Frame Controllers**.

- **Tiny native footprint**: small `LD_PRELOAD` library + static Rust binary
- **Resistant to updates**: hooks only the frozen OpenVR `IVRProperties_001` ABI and dynamically locates Steam's React components
- **Fast switching**: flipping Alkaline ↔ Ni-MH updates battery percentages immediately without restarting
- **Native update alerts**: checks for new releases and lets you update straight from a SteamOS notification inside the headset

> [!WARNING]  
> This tool is ***not*** going to fix reporting for **Li-Ion 1.5V** rechargeable batteries, as they vary too much from brand to brand and are unpredictable.

## Install with Cornice

`frame-rechargeables` is installed and updated through [Cornice](https://github.com/kekkodance/cornice). Open **Konsole** on your Steam Frame and run:

```sh
curl -fsSL https://raw.githubusercontent.com/kekkodance/cornice/main/install.sh | sh -s -- --enable rechargeables
```

This installs Cornice with **Rechargeables** already enabled and keeps your existing chemistry setting if you are upgrading from an older standalone install. Switch **Battery Chemistry** between **Alkaline (1.5V)** and **Ni-MH (1.2V Rechargeable)** anytime in **Settings -> Cornice** or **Settings -> Controller -> Steam Frame Controllers (Details)**.

## How does it work?

1. **[driver/frame_rechargeables.c](driver/frame_rechargeables.c)** → `libframe_rechargeables.so`
   - Loaded into `vrserver` via `~/.config/systemd/user/steamvr.service.d/zz-frame-rechargeables.conf`
   - Intercepts `driver_cv.so`'s `IVRProperties_001::WritePropertyBatch` calls for Steam Frame controller containers only.
   - Valve's `driver_cv.so` maps controller voltage packet `0x23` (`voltage_mv`) linearly from `1100 mV` (0%) to `1500 mV` (100%). In `nimh` mode, `libframe_rechargeables.so` recovers `mV = 1100 + pct * 400` and applies a Ni-MH discharge curve (`1100 mV → 1%`, `1250 mV → 50%`, `1350 mV → 100%`).
   - Watches `~/.config/frame-rechargeables/chemistry` with `inotify` and immediately replays cached readings on change.

2. **[ui/src/main.rs](ui/src/main.rs)** + **[ui/inject.js](ui/inject.js)** → `frame-rechargeables-ui`
   - Zero-dependency static `aarch64` Rust binary
   - Connects to Steam's built-in local CEF debug port (`127.0.0.1:8080`) and injects a native SteamOS `DropdownItem` right below **Battery** on the Steam Frame Controllers page.
   - Checks GitHub Releases daily and dispatches a native SteamOS update notification. Selecting it opens a native confirmation prompt and installs release via `systemd-run`.

<img width="600" height="auto" alt="Update dialog" src="https://github.com/user-attachments/assets/b52ebbe0-038f-425e-b4fe-491be9462fa9" />


## Uninstall

Toggle **Rechargeables** off in **Settings -> Cornice**, or remove Cornice completely from **Konsole**:

```sh
curl -fsSL https://raw.githubusercontent.com/kekkodance/cornice/main/uninstall.sh | sh
```

If you are still on an older standalone install, run `~/.local/share/frame-rechargeables/uninstall.sh`.

## Development

To build locally:

```sh
# On aarch64 Linux (or x86_64 Linux with gcc-aarch64-linux-gnu) + rustup target add aarch64-unknown-linux-musl:
make aarch64

# Or on Windows/macOS/Linux with Zig:
make aarch64-zig

# Run tests (script syntax, driver + RTLD_NEXT tests, cargo clippy + cargo test):
make test
```

## License

**All Rights Reserved.**

Copyright © 2026 [kekkodance](https://github.com/kekkodance)

The source code in this repository is made publicly available for **viewing purposes only**. No license is granted to copy, modify, distribute, sublicense, or use this code in any project, commercial or non-commercial, _without explicit written permission from the author._

Per [GitHub's Terms of Service](https://docs.github.com/en/site-policy/github-terms/github-terms-of-service#5-license-grant-to-other-users), you are permitted to view and fork this repository solely for the purpose of submitting Pull Requests or contributing back to **this** upstream project.
