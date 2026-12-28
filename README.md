<div align="center">
  <img src="assets/icon.svg" width="128" height="128" alt="frame-rechargeables logo" />
  <h1>frame-rechargeables</h1>
</div>

> [!IMPORTANT]
> **`frame-rechargeables` has moved into [Cornice](https://github.com/kekkodance/cornice).**
> All source code, updates, and documentation are now maintained in [kekkodance/cornice/modules/rechargeables](https://github.com/kekkodance/cornice/tree/main/modules/rechargeables). This repository is archived as a redirect so existing links, install commands, and `v0.2.1 -> v0.3.0` migration updates keep working.

<img width="1078" height="473" alt="UI Demonstration" src="https://github.com/user-attachments/assets/e6dc60da-3537-498e-ba51-c6b53085660c" />

## Install with Cornice

Open **Konsole** on your Steam Frame and run:

```sh
curl -fsSL https://raw.githubusercontent.com/kekkodance/cornice/main/install.sh | sh -s -- --enable rechargeables
```

This installs [Cornice](https://github.com/kekkodance/cornice) with **Rechargeables** enabled and keeps your existing Ni-MH / Alkaline battery setting if you are upgrading from an older standalone install.

## Documentation

- [Rechargeables guide](https://github.com/kekkodance/cornice/blob/main/modules/rechargeables/README.md)

## Uninstall

Toggle **Rechargeables** off in **Settings -> Cornice**, or remove Cornice completely:

```sh
curl -fsSL https://raw.githubusercontent.com/kekkodance/cornice/main/uninstall.sh | sh
```

If you are still on an older standalone install, run `~/.local/share/frame-rechargeables/uninstall.sh` or `curl -fsSL https://raw.githubusercontent.com/kekkodance/frame-rechargeables/main/uninstall.sh | sh`.
