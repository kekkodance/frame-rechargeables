#!/bin/sh
set -eu

INSTALL_DIR="${HOME}/.local/share/frame-rechargeables"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/frame-rechargeables"
SYSTEMD_USER_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
STEAMVR_DROPIN_DIR="${SYSTEMD_USER_DIR}/steamvr.service.d"
STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/zz-frame-rechargeables.conf"
LEGACY_STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/frame-rechargeables.conf"
UI_SERVICE="${SYSTEMD_USER_DIR}/frame-rechargeables-ui.service"
MIGRATE_HOME_LINK="${HOME}/upgrade-to-cornice.sh"
MIGRATE_DESKTOP="${XDG_DATA_HOME:-${HOME}/.local/share}/applications/cornice-migrate.desktop"
LOCK_PATH="${HOME}/.local/state/frame-rechargeables/operation.lock"
UPDATER_UNIT=frame-rechargeables-updater.service

# ANSI colors (disabled if NO_COLOR is set or stdout is not a terminal)
if [ -z "${NO_COLOR:-}" ] && [ -t 1 ]; then
    C_RESET="$(printf '\033[0m')"
    C_BOLD="$(printf '\033[1m')"
    C_RED="$(printf '\033[31m')"
    C_GREEN="$(printf '\033[32m')"
    C_YELLOW="$(printf '\033[33m')"
    C_CYAN="$(printf '\033[36m')"
else
    C_RESET=""
    C_BOLD=""
    C_RED=""
    C_GREEN=""
    C_YELLOW=""
    C_CYAN=""
fi

log() {
    printf '%s[frame-rechargeables]%s %s\n' "${C_CYAN}${C_BOLD}" "$C_RESET" "$1"
}

ok() {
    printf '%s[frame-rechargeables]%s %s%s%s\n' "${C_GREEN}${C_BOLD}" "$C_RESET" "$C_GREEN" "$1" "$C_RESET"
}

warn() {
    printf '%s[frame-rechargeables]%s %s%s%s\n' "${C_YELLOW}${C_BOLD}" "$C_RESET" "$C_YELLOW" "$1" "$C_RESET"
}

die() {
    printf '%s[frame-rechargeables] ERROR:%s %s\n' "${C_RED}${C_BOLD}" "$C_RESET" "$1" >&2
    exit 1
}

if [ "$(id -u)" -eq 0 ]; then
    die "Do not run as root or with sudo; run as your regular user."
fi

command -v flock >/dev/null 2>&1 || die "flock is required to coordinate installation and removal."
(umask 077; mkdir -p "$(dirname "$LOCK_PATH")")
exec 9>>"$LOCK_PATH"
flock -n 9 || die "An install or update is in progress. Try uninstalling again after it finishes."

wait_for_steamvr_health_window() {
    uid_runtime="/run/user/$(id -u)"
    tracker="${uid_runtime}/steamvr-short-session-tracker"
    if [ ! -f "$tracker" ] && [ -n "${XDG_RUNTIME_DIR:-}" ]; then
        tracker="${XDG_RUNTIME_DIR}/steamvr-short-session-tracker"
    fi
    if [ -f "$tracker" ]; then
        now="$(date +%s 2>/dev/null || printf '0')"
        mtime="$(date +%s -r "$tracker" 2>/dev/null || printf '0')"
        if [ "$now" -gt 0 ] && [ "$mtime" -gt 0 ]; then
            age=$((now - mtime))
            if [ "$age" -ge 0 ] && [ "$age" -lt 11 ]; then
                wait_sec=$((11 - age))
                log "Waiting ${wait_sec}s before restarting SteamVR (health-check guard)..."
                sleep "$wait_sec"
            fi
        fi
    fi
}

systemctl_user() {
    USER_RUNTIME_DIR="/run/user/$(id -u)"
    USER_BUS_ADDR="unix:path=${USER_RUNTIME_DIR}/bus"
    if [ -S "${USER_RUNTIME_DIR}/bus" ] && { [ "${XDG_RUNTIME_DIR:-}" != "$USER_RUNTIME_DIR" ] || [ "${DBUS_SESSION_BUS_ADDRESS:-}" != "$USER_BUS_ADDR" ]; }; then
        XDG_RUNTIME_DIR="$USER_RUNTIME_DIR" \
        DBUS_SESSION_BUS_ADDRESS="$USER_BUS_ADDR" \
            systemctl --user "$@"
    else
        systemctl --user "$@"
    fi
}

unit_present() {
    load_state="$(systemctl_user show -p LoadState --value "$1")" ||
        [ "$load_state" = not-found ] || die "Could not query $1."
    [ "$load_state" != not-found ]
}

check_legacy_updaters() {
    legacy_updaters="$(systemctl_user list-units --no-legend --plain \
        --state=active,activating,reloading,deactivating 'frame-rechargeables-updater-*.service')" ||
        die "Could not check for a legacy update in progress."
    [ -z "$legacy_updaters" ] || die "A legacy update is in progress. Try uninstalling again after it finishes."
}

check_legacy_updaters
log "Stopping the update service and disabling frame-rechargeables-ui.service..."
if unit_present "$UPDATER_UNIT"; then
    systemctl_user stop "$UPDATER_UNIT"
fi
if unit_present frame-rechargeables-ui.service; then
    systemctl_user stop frame-rechargeables-ui.service
    check_legacy_updaters
    systemctl_user disable frame-rechargeables-ui.service
fi
# Drain an update request that reached systemd while the UI was stopping.
if unit_present "$UPDATER_UNIT"; then
    systemctl_user stop "$UPDATER_UNIT"
fi
ESCAPED_INSTALL_DIR="$(printf '%s' "$INSTALL_DIR" | sed -e 's/[][\.^$*+?(){}|]/\\&/g')"
pkill -u "$(id -u)" -f "^${ESCAPED_INSTALL_DIR}/frame-rechargeables-ui([[:space:]]|\$)" 2>/dev/null || true

log "Removing systemd units and drop-ins..."
rm -f "$UI_SERVICE" "${SYSTEMD_USER_DIR}/graphical-session.target.wants/frame-rechargeables-ui.service" "$STEAMVR_DROPIN" "$LEGACY_STEAMVR_DROPIN" "$MIGRATE_DESKTOP" "$MIGRATE_HOME_LINK"
rmdir "$STEAMVR_DROPIN_DIR" 2>/dev/null || true

log "Removing binaries, cached files, and config..."
rm -rf "$CONFIG_DIR" "$INSTALL_DIR"

systemctl_user daemon-reload
systemctl_user reset-failed frame-rechargeables-ui.service 2>/dev/null || true

printf '\n'
ok "Removed the frame-rechargeables files and services."
log "Note: restart Steam (or reboot) to clear the injected Settings dropdown from memory."

if systemctl_user is-active --quiet steamvr.service 2>/dev/null; then
    printf '\n'
    warn "SteamVR needs to restart to unload libframe_rechargeables.so."
    printf '%sNote:%s Restarting SteamVR will briefly blank the headset display and close\n' "$C_BOLD" "$C_RESET"
    printf 'this Desktop/Konsole session (similar to a quick reboot). This is normal.\n\n'
    if [ "${FRAME_RECHARGEABLES_NO_RESTART:-0}" = "1" ]; then
        log "Skipping SteamVR restart (FRAME_RECHARGEABLES_NO_RESTART=1)."
    elif [ "${FRAME_RECHARGEABLES_AUTO_RESTART:-0}" = "1" ] || ! ( : </dev/tty ) 2>/dev/null; then
        wait_for_steamvr_health_window
        log "Restarting steamvr.service..."
        systemctl_user restart steamvr.service || die "SteamVR could not restart. Restart it to finish unloading the driver."
    else
        trap 'printf "\n"; log "Skipped SteamVR restart. Reboot or restart SteamVR later to finish unloading."; exit 0' INT
        printf '%sPress Enter to restart SteamVR now (or Ctrl+C to do it later)...%s ' "${C_YELLOW}${C_BOLD}" "$C_RESET"
        if read -r _ </dev/tty; then
            trap - INT
            wait_for_steamvr_health_window
            log "Restarting steamvr.service..."
            systemctl_user restart steamvr.service || die "SteamVR could not restart. Restart it to finish unloading the driver."
        else
            printf '\n'
            log "Skipped SteamVR restart. Reboot or restart SteamVR later to finish unloading."
        fi
    fi
fi
