#!/bin/sh
# frame-rechargeables: Steam Frame Ni-MH Controller Battery Mod installer
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/kekkodance/frame-rechargeables/main/install.sh | sh
#   (or run ./install.sh locally from a checkout)
set -eu

REPO="${FRAME_RECHARGEABLES_REPO:-kekkodance/frame-rechargeables}"
VERSION="${FRAME_RECHARGEABLES_VERSION:-latest}"

INSTALL_DIR="${HOME}/.local/share/frame-rechargeables"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/frame-rechargeables"
SYSTEMD_USER_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
STEAMVR_DROPIN_DIR="${SYSTEMD_USER_DIR}/steamvr.service.d"

# ANSI colors (disabled if NO_COLOR is set or stdout is not a terminal)
if [ -z "${NO_COLOR:-}" ] && [ -t 1 ]; then
    C_RESET="$(printf '\033[0m')"
    C_BOLD="$(printf '\033[1m')"
    C_DIM="$(printf '\033[2m')"
    C_RED="$(printf '\033[31m')"
    C_GREEN="$(printf '\033[32m')"
    C_YELLOW="$(printf '\033[33m')"
    C_CYAN="$(printf '\033[36m')"
else
    C_RESET=""
    C_BOLD=""
    C_DIM=""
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

case "$REPO" in
    */*)
        case "$REPO" in
            */*/*|*..*|*[!A-Za-z0-9._/-]*|/*|*/|./*|*/.)
                die "Invalid FRAME_RECHARGEABLES_REPO: '${REPO}' (expected owner/repo)."
                ;;
        esac
        ;;
    *)
        die "Invalid FRAME_RECHARGEABLES_REPO: '${REPO}' (expected owner/repo)."
        ;;
esac
if [ "$VERSION" != "latest" ]; then
    case "$VERSION" in
        v*[!A-Za-z0-9._-]*|*..*|v)
            die "Invalid FRAME_RECHARGEABLES_VERSION: '${VERSION}'."
            ;;
        v*) ;;
        *)
            die "Invalid FRAME_RECHARGEABLES_VERSION: '${VERSION}'."
            ;;
    esac
fi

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

busctl_user() {
    USER_RUNTIME_DIR="/run/user/$(id -u)"
    USER_BUS_ADDR="unix:path=${USER_RUNTIME_DIR}/bus"
    if [ -S "${USER_RUNTIME_DIR}/bus" ] && { [ "${XDG_RUNTIME_DIR:-}" != "$USER_RUNTIME_DIR" ] || [ "${DBUS_SESSION_BUS_ADDRESS:-}" != "$USER_BUS_ADDR" ]; }; then
        XDG_RUNTIME_DIR="$USER_RUNTIME_DIR" \
        DBUS_SESSION_BUS_ADDRESS="$USER_BUS_ADDR" \
            busctl --user "$@"
    else
        busctl --user "$@"
    fi
}

ARCH="$(uname -m)"
if [ "$ARCH" != "aarch64" ] && [ "${FRAME_RECHARGEABLES_ALLOW_NON_AARCH64:-0}" != "1" ]; then
    die "Steam Frame is aarch64, detected '${ARCH}'. Set FRAME_RECHARGEABLES_ALLOW_NON_AARCH64=1 to override."
fi

TMP_DIR="$(mktemp -d)"
BACKUP_DROPIN=""
BACKUP_DROPIN_DST=""
STEAMVR_DROPIN_TMP=""
UI_SERVICE_TMP=""
cleanup() {
    if [ -n "$BACKUP_DROPIN" ] && [ -f "$BACKUP_DROPIN" ] && [ -n "$BACKUP_DROPIN_DST" ]; then
        mv -f "$BACKUP_DROPIN" "$BACKUP_DROPIN_DST" 2>/dev/null || true
        systemctl_user daemon-reload 2>/dev/null || true
    fi
    if [ -n "$STEAMVR_DROPIN_TMP" ]; then
        rm -f "$STEAMVR_DROPIN_TMP"
    fi
    if [ -n "$UI_SERVICE_TMP" ]; then
        rm -f "$UI_SERVICE_TMP"
    fi
    if [ -n "${TMP_DIR:-}" ]; then
        rm -rf "$TMP_DIR"
    fi
}
trap cleanup EXIT
trap 'cleanup; exit 129' HUP
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

# Detect if invoked directly from a local repo checkout (never match /bin/sh when piped)
SCRIPT_DIR=""
case "$0" in
    *install.sh)
        if [ -f "$0" ]; then
            SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
        fi
        ;;
esac

download_file() {
    url="$1"
    dst="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --proto '=https' --tlsv1.2 --connect-timeout 15 --max-time 60 "$url" -o "$dst"
    elif command -v wget >/dev/null 2>&1; then
        wget -q --timeout=15 --tries=2 -O "$dst" "$url"
    else
        die "Neither curl nor wget was found."
    fi
}

resolve_latest_version() {
    latest_url="https://github.com/${REPO}/releases/latest"
    resolved=""
    if command -v curl >/dev/null 2>&1; then
        eff="$(curl -fsSLI --proto '=https' --tlsv1.2 --connect-timeout 10 --max-time 20 -o /dev/null -w '%{url_effective}' "$latest_url" 2>/dev/null || true)"
        eff_lc="$(printf '%s' "$eff" | tr '[:upper:]' '[:lower:]')"
        prefix_lc="$(printf 'https://github.com/%s/releases/tag/' "$REPO" | tr '[:upper:]' '[:lower:]')"
        case "$eff_lc" in
            "${prefix_lc}"*)
                cand="${eff#*/releases/tag/}"
                case "$cand" in
                    *[!A-Za-z0-9._-]*|*..*|v) ;;
                    v*) resolved="$cand" ;;
                esac
                ;;
        esac
    elif command -v wget >/dev/null 2>&1; then
        cand="$(wget --spider --timeout=15 --tries=2 -S "$latest_url" 2>&1 \
            | sed -n 's/^[[:space:]]*[Ll]ocation:.*\/releases\/tag\/\([^[:space:]]*\).*/\1/p' \
            | tr -d '\r' | head -n 1 || true)"
        case "$cand" in
            *[!A-Za-z0-9._-]*|*..*|v) ;;
            v*) resolved="$cand" ;;
        esac
    fi
    if [ -n "$resolved" ]; then
        printf '%s' "$resolved"
    fi
}

RELEASE_BASE=""
ensure_release_base() {
    if [ -n "$RELEASE_BASE" ]; then
        return
    fi
    if [ "$VERSION" = "latest" ]; then
        RESOLVED_VERSION="$(resolve_latest_version)"
        if [ -n "$RESOLVED_VERSION" ]; then
            VERSION="$RESOLVED_VERSION"
            RELEASE_BASE="https://github.com/${REPO}/releases/download/${VERSION}"
        else
            RELEASE_BASE="https://github.com/${REPO}/releases/latest/download"
        fi
    else
        RELEASE_BASE="https://github.com/${REPO}/releases/download/${VERSION}"
    fi
}

log "Installing frame-rechargeables into ${INSTALL_DIR} (no rootfs changes required)"
mkdir -p "$INSTALL_DIR" "$CONFIG_DIR" "$SYSTEMD_USER_DIR" "$STEAMVR_DROPIN_DIR"

atomic_install() {
    src="$1"
    dst="$2"
    tmp="${dst}.tmp.$$"
    if cp -f "$src" "$tmp" && chmod 755 "$tmp" && mv -f "$tmp" "$dst"; then
        return 0
    fi
    rm -f "$tmp"
    return 1
}

# 1. Obtain libframe_rechargeables.so
DOWNLOADED_SO=0
if [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/dist/libframe_rechargeables.so" ]; then
    log "Using local dist/libframe_rechargeables.so"
    cp -f "${SCRIPT_DIR}/dist/libframe_rechargeables.so" "${TMP_DIR}/libframe_rechargeables.so"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/libframe_rechargeables.so" ]; then
    log "Using local libframe_rechargeables.so"
    cp -f "${SCRIPT_DIR}/libframe_rechargeables.so" "${TMP_DIR}/libframe_rechargeables.so"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/driver/frame_rechargeables.c" ] && command -v gcc >/dev/null 2>&1; then
    log "Compiling libframe_rechargeables.so locally with gcc..."
    CPU_FLAG=""
    if [ "$ARCH" = "aarch64" ]; then
        CPU_FLAG="-march=armv8.2-a"
        if gcc -mcpu=cortex-a720+nosve -x c -c /dev/null -o /dev/null 2>/dev/null; then
            CPU_FLAG="-mcpu=cortex-a720+nosve"
        fi
    fi
    VER_SCRIPT=""
    if [ -f "${SCRIPT_DIR}/driver/dlsym.map" ]; then
        VER_SCRIPT="${SCRIPT_DIR}/driver/dlsym.map"
    fi
    gcc -Os -flto ${CPU_FLAG:+"$CPU_FLAG"} -Wall -Wextra -Werror -fPIC -fvisibility=hidden \
        -ffunction-sections -fdata-sections \
        -shared ${VER_SCRIPT:+"-Wl,--version-script=${VER_SCRIPT}"} \
        -Wl,--as-needed -Wl,--gc-sections -Wl,-O1 -Wl,-z,max-page-size=4096 -Wl,--strip-all \
        -o "${TMP_DIR}/libframe_rechargeables.so" \
        "${SCRIPT_DIR}/driver/frame_rechargeables.c" \
        -lpthread -ldl -lm
else
    ensure_release_base
    log "Downloading libframe_rechargeables.so (${REPO} @ ${VERSION})..."
    download_file "${RELEASE_BASE}/libframe_rechargeables.so" "${TMP_DIR}/libframe_rechargeables.so"
    DOWNLOADED_SO=1
fi

# 2. Obtain frame-rechargeables-ui
DOWNLOADED_UI=0
if [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/dist/frame-rechargeables-ui" ]; then
    log "Using local dist/frame-rechargeables-ui"
    cp -f "${SCRIPT_DIR}/dist/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/frame-rechargeables-ui" ]; then
    log "Using local frame-rechargeables-ui"
    cp -f "${SCRIPT_DIR}/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/ui/Cargo.toml" ] && command -v cargo >/dev/null 2>&1; then
    log "Compiling frame-rechargeables-ui locally with cargo..."
    (cd "${SCRIPT_DIR}/ui" && cargo build --release)
    cp -f "${SCRIPT_DIR}/ui/target/release/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
else
    ensure_release_base
    log "Downloading frame-rechargeables-ui (${REPO} @ ${VERSION})..."
    download_file "${RELEASE_BASE}/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
    DOWNLOADED_UI=1
fi

# 3. Save a local copy of uninstall.sh for offline removal
DOWNLOADED_UNINSTALL=0
if [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/uninstall.sh" ]; then
    cp -f "${SCRIPT_DIR}/uninstall.sh" "${TMP_DIR}/uninstall.sh"
else
    ensure_release_base
    if download_file "${RELEASE_BASE}/uninstall.sh" "${TMP_DIR}/uninstall.sh" 2>/dev/null; then
        DOWNLOADED_UNINSTALL=1
    else
        rm -f "${TMP_DIR}/uninstall.sh"
        warn "Could not download uninstall.sh; offline uninstaller was not updated."
    fi
fi

# Verify SHA-256 checksums for downloaded release artifacts
if [ "$DOWNLOADED_SO" = "1" ] || [ "$DOWNLOADED_UI" = "1" ] || [ "$DOWNLOADED_UNINSTALL" = "1" ]; then
    if command -v sha256sum >/dev/null 2>&1; then
        log "Verifying SHA-256 checksums..."
        download_file "${RELEASE_BASE}/SHA256SUMS.txt" "${TMP_DIR}/SHA256SUMS.txt" \
            || die "Failed to download SHA256SUMS.txt for verification."
        : > "${TMP_DIR}/verify.sha256"
        if [ "$DOWNLOADED_SO" = "1" ]; then
            grep -E '^[0-9a-fA-F]{64}[[:space:]]+\*?libframe_rechargeables\.so$' "${TMP_DIR}/SHA256SUMS.txt" >> "${TMP_DIR}/verify.sha256" \
                || die "Missing libframe_rechargeables.so entry in SHA256SUMS.txt."
        fi
        if [ "$DOWNLOADED_UI" = "1" ]; then
            grep -E '^[0-9a-fA-F]{64}[[:space:]]+\*?frame-rechargeables-ui$' "${TMP_DIR}/SHA256SUMS.txt" >> "${TMP_DIR}/verify.sha256" \
                || die "Missing frame-rechargeables-ui entry in SHA256SUMS.txt."
        fi
        if [ "$DOWNLOADED_UNINSTALL" = "1" ]; then
            grep -E '^[0-9a-fA-F]{64}[[:space:]]+\*?uninstall\.sh$' "${TMP_DIR}/SHA256SUMS.txt" >> "${TMP_DIR}/verify.sha256" \
                || die "Missing uninstall.sh entry in SHA256SUMS.txt."
        fi
        if [ -s "${TMP_DIR}/verify.sha256" ]; then
            (cd "$TMP_DIR" && sha256sum -c verify.sha256 >/dev/null) \
                || die "SHA-256 checksum verification failed!"
        fi
    else
        die "sha256sum not found; cannot verify downloaded release files."
    fi
fi

if [ "$DOWNLOADED_SO" = "0" ] && [ "$DOWNLOADED_UI" = "0" ] && [ "$VERSION" = "latest" ]; then
    VERSION="local"
fi

# Atomic install into INSTALL_DIR (same-filesystem rename, safe while running)
atomic_install "${TMP_DIR}/libframe_rechargeables.so" "${INSTALL_DIR}/libframe_rechargeables.so"
atomic_install "${TMP_DIR}/frame-rechargeables-ui" "${INSTALL_DIR}/frame-rechargeables-ui"
if [ -s "${TMP_DIR}/uninstall.sh" ]; then
    atomic_install "${TMP_DIR}/uninstall.sh" "${INSTALL_DIR}/uninstall.sh"
fi

# 4. Initialize default chemistry if not already configured
if [ ! -f "${CONFIG_DIR}/chemistry" ]; then
    printf 'nimh\n' > "${CONFIG_DIR}/chemistry"
fi

# 5. Install steamvr.service systemd user drop-in (preserving any existing LD_PRELOAD)
OUR_SO="${INSTALL_DIR}/libframe_rechargeables.so"
STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/zz-frame-rechargeables.conf"
LEGACY_STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/frame-rechargeables.conf"
if [ -f "$STEAMVR_DROPIN" ]; then
    cp -f "$STEAMVR_DROPIN" "${TMP_DIR}/prev-dropin.conf"
    BACKUP_DROPIN="${TMP_DIR}/prev-dropin.conf"
    BACKUP_DROPIN_DST="$STEAMVR_DROPIN"
elif [ -f "$LEGACY_STEAMVR_DROPIN" ]; then
    cp -f "$LEGACY_STEAMVR_DROPIN" "${TMP_DIR}/prev-dropin.conf"
    BACKUP_DROPIN="${TMP_DIR}/prev-dropin.conf"
    BACKUP_DROPIN_DST="$LEGACY_STEAMVR_DROPIN"
fi
if [ -f "$STEAMVR_DROPIN" ] || [ -f "$LEGACY_STEAMVR_DROPIN" ]; then
    rm -f "$STEAMVR_DROPIN" "$LEGACY_STEAMVR_DROPIN"
    systemctl_user daemon-reload 2>/dev/null || true
fi
EXISTING_PRELOAD=""
PRELOAD_VAL=""
BUS_JSON=""
if command -v busctl >/dev/null 2>&1 && command -v jq >/dev/null 2>&1; then
    systemctl_user show -p Id steamvr.service >/dev/null 2>&1 || true
    BUS_JSON="$(busctl_user --json=short get-property \
        org.freedesktop.systemd1 \
        /org/freedesktop/systemd1/unit/steamvr_2eservice \
        org.freedesktop.systemd1.Service Environment 2>/dev/null || true)"
fi
if [ -n "$BUS_JSON" ]; then
    PRELOAD_VAL="$(printf '%s\n' "$BUS_JSON" \
        | jq -r '(.data // [])[] | select(startswith("LD_PRELOAD=")) | .[11:]' 2>/dev/null \
        | tail -n 1 || true)"
else
    RAW_ENV="$(systemctl_user show -p Environment --value steamvr.service 2>/dev/null || true)"
    if [ -n "$RAW_ENV" ]; then
        PRELOAD_VAL="$(printf '%s\n' "$RAW_ENV" | awk '
            {
                s = $0; n = length(s); i = 1; res = ""
                while (i <= n) {
                    while (i <= n && substr(s, i, 1) ~ /[ \t]/) i++
                    if (i > n) break
                    tok = ""; inq = 0
                    while (i <= n) {
                        c = substr(s, i, 1)
                        if (inq) {
                            if (c == "\\" && i < n) { i++; tok = tok substr(s, i, 1) }
                            else if (c == "\"") { inq = 0 }
                            else { tok = tok c }
                        } else {
                            if (c ~ /[ \t]/) break
                            else if (c == "\"") { inq = 1 }
                            else { tok = tok c }
                        }
                        i++
                    }
                    if (substr(tok, 1, 11) == "LD_PRELOAD=") res = substr(tok, 12)
                }
                if (res != "") print res
            }
        ')"
    fi
fi
if [ -n "$PRELOAD_VAL" ]; then
    EXISTING_PRELOAD="$(
        set -f
        IFS=': '
        out=""
        for item in $PRELOAD_VAL; do
            case "$item" in
                *'$'*) ;;
                /*) [ -f "$item" ] || continue ;;
            esac
            if [ -n "$item" ] && [ "$item" != "$OUR_SO" ]; then
                out="${out:+${out}:}${item}"
            fi
        done
        printf '%s' "$out"
    )"
fi
NEW_LD_PRELOAD="${EXISTING_PRELOAD:+${EXISTING_PRELOAD}:}${OUR_SO}"
ESCAPED_LD_PRELOAD="$(printf '%s' "$NEW_LD_PRELOAD" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/%/%%/g')"

STEAMVR_DROPIN_TMP="${STEAMVR_DROPIN}.tmp.$$"
cat > "$STEAMVR_DROPIN_TMP" <<EOF
[Service]
Environment="LD_PRELOAD=${ESCAPED_LD_PRELOAD}"
EOF
mv -f "$STEAMVR_DROPIN_TMP" "$STEAMVR_DROPIN"
STEAMVR_DROPIN_TMP=""
BACKUP_DROPIN=""
BACKUP_DROPIN_DST=""

# 6. Install standalone Rust UI injector user service
UI_SERVICE_FILE="${SYSTEMD_USER_DIR}/frame-rechargeables-ui.service"
UI_SERVICE_TMP="${UI_SERVICE_FILE}.tmp.$$"
ESCAPED_EXEC_BIN="$(printf '%s' "${INSTALL_DIR}/frame-rechargeables-ui" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/%/%%/g' -e 's/\$/\$\$/g')"
cat > "$UI_SERVICE_TMP" <<EOF
[Unit]
Description=Steam Frame Ni-MH Battery Chemistry System Settings UI
PartOf=graphical-session.target
After=steam.service

[Service]
Type=simple
ExecStart="${ESCAPED_EXEC_BIN}"
Restart=always
RestartSec=3

[Install]
WantedBy=graphical-session.target
EOF
mv -f "$UI_SERVICE_TMP" "$UI_SERVICE_FILE"
UI_SERVICE_TMP=""

# 7. Reload systemd and enable/restart services
systemctl_user daemon-reload
systemctl_user enable frame-rechargeables-ui.service
systemctl_user restart frame-rechargeables-ui.service
cleanup

printf '\n'
ok "Installed frame-rechargeables ${VERSION} successfully!"
log "Current chemistry: ${C_BOLD}$(cat "${CONFIG_DIR}/chemistry")${C_RESET}"
log "In the headset, open: ${C_BOLD}Settings -> Controller -> Steam Frame Controllers (Details)${C_RESET}"
if [ -x "${INSTALL_DIR}/uninstall.sh" ]; then
    log "To uninstall completely: ${C_DIM}${INSTALL_DIR}/uninstall.sh${C_RESET}"
else
    log "To uninstall completely: ${C_DIM}curl -fsSL https://raw.githubusercontent.com/${REPO}/main/uninstall.sh | sh${C_RESET}"
fi

if systemctl_user is-active --quiet steamvr.service 2>/dev/null; then
    printf '\n'
    warn "SteamVR needs to restart to load libframe_rechargeables.so."
    printf '%sNote:%s Restarting SteamVR will briefly blank the headset display and close\n' "$C_BOLD" "$C_RESET"
    printf 'this Desktop/Konsole session (similar to a quick reboot). This is normal.\n\n'
    if [ "${FRAME_RECHARGEABLES_NO_RESTART:-0}" = "1" ]; then
        log "Skipping SteamVR restart (FRAME_RECHARGEABLES_NO_RESTART=1)."
    elif [ "${FRAME_RECHARGEABLES_AUTO_RESTART:-0}" = "1" ] || ! ( : </dev/tty ) 2>/dev/null; then
        wait_for_steamvr_health_window
        log "Restarting steamvr.service..."
        systemctl_user restart steamvr.service || true
    else
        trap 'printf "\n"; log "Skipped SteamVR restart. Reboot or restart SteamVR later to apply."; cleanup; exit 0' INT
        printf '%sPress Enter to restart SteamVR now (or Ctrl+C to do it later)...%s ' "${C_YELLOW}${C_BOLD}" "$C_RESET"
        if read -r _ </dev/tty; then
            trap - INT
            wait_for_steamvr_health_window
            log "Restarting steamvr.service..."
            systemctl_user restart steamvr.service || true
        else
            printf '\n'
            log "Skipped SteamVR restart. Reboot or restart SteamVR later to apply."
        fi
    fi
else
    printf '\n'
    log "steamvr.service is not currently active; libframe_rechargeables.so will load next time SteamVR starts."
fi
