#!/bin/sh
set -eu

INSTALL_DIR="${HOME}/.local/share/frame-rechargeables"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/frame-rechargeables"
SYSTEMD_USER_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
STEAMVR_DROPIN_DIR="${SYSTEMD_USER_DIR}/steamvr.service.d"
STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/frame-rechargeables.conf"
UI_SERVICE="${SYSTEMD_USER_DIR}/frame-rechargeables-ui.service"

log() {
    printf '[frame-rechargeables] %s\n' "$1"
}

systemctl_user() {
    USER_RUNTIME_DIR="/run/user/$(id -u)"
    if [ -S "${USER_RUNTIME_DIR}/bus" ] && [ "${XDG_RUNTIME_DIR:-}" != "$USER_RUNTIME_DIR" ]; then
        XDG_RUNTIME_DIR="$USER_RUNTIME_DIR" \
        DBUS_SESSION_BUS_ADDRESS="unix:path=${USER_RUNTIME_DIR}/bus" \
            systemctl --user "$@"
    else
        systemctl --user "$@"
    fi
}

log "Stopping and disabling frame-rechargeables-ui.service..."
systemctl_user disable --now frame-rechargeables-ui.service 2>/dev/null || true
pkill -f "${INSTALL_DIR}/frame-rechargeables-ui" 2>/dev/null || true

log "Removing systemd units and drop-ins..."
rm -f "$UI_SERVICE" "$STEAMVR_DROPIN"
rmdir "$STEAMVR_DROPIN_DIR" 2>/dev/null || true

log "Removing binaries, cached files, and config..."
rm -rf "$CONFIG_DIR" "$INSTALL_DIR"

systemctl_user daemon-reload 2>/dev/null || true
systemctl_user reset-failed frame-rechargeables-ui.service 2>/dev/null || true

if systemctl_user is-active --quiet steamvr.service 2>/dev/null; then
    log "Restarting running steamvr.service to unload libframe_rechargeables.so..."
    systemctl_user restart steamvr.service || true
fi

log "All traces of frame-rechargeables have been removed."
log "Note: restart Steam (or reboot) to clear the injected Settings dropdown from memory."
