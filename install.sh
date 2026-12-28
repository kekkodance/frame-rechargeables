#!/bin/sh
# frame-rechargeables: Steam Frame Ni-MH Controller Battery Mod installer
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/kekkodance/frame-rechargeables/main/install.sh | sh
#   (or run ./install.sh locally from a checkout)
set -eu

DEFAULT_REPO=kekkodance/frame-rechargeables
REPO="${FRAME_RECHARGEABLES_REPO:-$DEFAULT_REPO}"
VERSION="${FRAME_RECHARGEABLES_VERSION:-latest}"
EXPLICIT_VERSION="${FRAME_RECHARGEABLES_VERSION:-}"

INSTALL_DIR="${HOME}/.local/share/frame-rechargeables"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/frame-rechargeables"
SYSTEMD_USER_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
STEAMVR_DROPIN_DIR="${SYSTEMD_USER_DIR}/steamvr.service.d"
LOCK_PATH="${HOME}/.local/state/frame-rechargeables/operation.lock"
RELEASE_REPO_FILE="${CONFIG_DIR}/release-repo"
RELEASE_KEY_FILE="${CONFIG_DIR}/release-signing.pub"
STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/zz-frame-rechargeables.conf"
LEGACY_STEAMVR_DROPIN="${STEAMVR_DROPIN_DIR}/frame-rechargeables.conf"
UI_SERVICE_FILE="${SYSTEMD_USER_DIR}/frame-rechargeables-ui.service"
UI_WANTS="${SYSTEMD_USER_DIR}/graphical-session.target.wants/frame-rechargeables-ui.service"
MIGRATE_SCRIPT="${INSTALL_DIR}/migrate-to-cornice.sh"
MIGRATE_HOME_LINK="${HOME}/upgrade-to-cornice.sh"
DESKTOP_DIR="${XDG_DATA_HOME:-${HOME}/.local/share}/applications"
MIGRATE_DESKTOP="${DESKTOP_DIR}/cornice-migrate.desktop"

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

command -v flock >/dev/null 2>&1 || die "flock is required to coordinate installation and removal."
(umask 077; mkdir -p "$(dirname "$LOCK_PATH")")
# The detached updater already holds this same open file description.
if [ ! /proc/self/fd/9 -ef "$LOCK_PATH" ]; then
    exec 9>>"$LOCK_PATH"
fi
flock -n 9 || die "Another install, update, or uninstall is in progress."

if [ -z "${FRAME_RECHARGEABLES_REPO:-}" ] && [ -f "$RELEASE_REPO_FILE" ]; then
    REPO="$(cat "$RELEASE_REPO_FILE")"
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
REPO="$(printf '%s' "$REPO" | tr '[:upper:]' '[:lower:]')"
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

check_legacy_updaters() {
    legacy_updaters="$(systemctl_user list-units --no-legend --plain \
        --state=active,activating,reloading,deactivating 'frame-rechargeables-updater-*.service')" ||
        die "Could not check for a legacy update in progress."
    # A published older UI can launch this very installer in its own transient unit.
    own_unit="$(awk -F/ '$NF ~ /^frame-rechargeables-updater-[0-9]+-[0-9]+\.service$/ {print $NF; exit}' \
        "/proc/$$/cgroup")"
    if printf '%s\n' "$legacy_updaters" | awk -v own="$own_unit" 'NF && $1 != own { found = 1 } END { exit !found }'; then
        die "A legacy update is in progress. Try installing again after it finishes."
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
ROLLBACK=0
VR_RESTART_ATTEMPTED=0
PENDING_FILE=""

managed_files() {
    "$1" "$INSTALL_DIR/libframe_rechargeables.so" driver
    "$1" "$INSTALL_DIR/frame-rechargeables-ui" ui
    "$1" "$INSTALL_DIR/uninstall.sh" uninstaller
    "$1" "$RELEASE_REPO_FILE" repo
    "$1" "$RELEASE_KEY_FILE" release-key
    if [ "$RESET_RELEASE_STATE" = 1 ]; then
        "$1" "$CONFIG_DIR/notified_version" notified
        "$1" "$CONFIG_DIR/update-status" update-status
    fi
    "$1" "$STEAMVR_DROPIN" dropin
    "$1" "$LEGACY_STEAMVR_DROPIN" old-dropin
    "$1" "$UI_SERVICE_FILE" ui-unit
    "$1" "$UI_WANTS" ui-wants
    "$1" "$MIGRATE_SCRIPT" migrate-script
    "$1" "$MIGRATE_HOME_LINK" migrate-home-link
    "$1" "$MIGRATE_DESKTOP" migrate-desktop
}

backup_file() {
    if [ -e "$1" ] || [ -L "$1" ]; then
        if [ ! -f "$1" ] && [ ! -L "$1" ]; then
            die "Expected a file at $1."
        fi
        cp -a -- "$1" "$TMP_DIR/previous/$2"
    fi
}

restore_file() {
    rm -f -- "$1" || rollback_failed=1
    if [ -e "$TMP_DIR/previous/$2" ] || [ -L "$TMP_DIR/previous/$2" ]; then
        cp -a -- "$TMP_DIR/previous/$2" "$1" || rollback_failed=1
    fi
}

cleanup() {
    if [ -n "$PENDING_FILE" ]; then rm -f -- "$PENDING_FILE" || true; fi
    if [ "$ROLLBACK" = 1 ]; then
        warn "Activation failed; restoring the previous installation."
        rollback_failed=0
        if [ "$UI_TOUCHED" = 1 ]; then
            systemctl_user stop frame-rechargeables-ui.service || rollback_failed=1
        fi
        if [ "$FILES_TOUCHED" = 1 ]; then
            managed_files restore_file
            if [ "$CREATED_CHEMISTRY" = 1 ]; then
                rm -f -- "$CONFIG_DIR/chemistry" || rollback_failed=1
            fi
            systemctl_user daemon-reload || rollback_failed=1
        fi
        if [ "$UI_TOUCHED" = 1 ] && [ "$UI_WAS_ACTIVE" = 1 ]; then
            systemctl_user start frame-rechargeables-ui.service || rollback_failed=1
        fi
        if [ "$VR_RESTART_ATTEMPTED" = 1 ]; then
            wait_for_steamvr_health_window
            systemctl_user restart steamvr.service || rollback_failed=1
        fi
        if [ "$rollback_failed" = 1 ]; then
            warn "Rollback incomplete; backups retained in $TMP_DIR/previous."
            return
        fi
    fi
    rm -rf -- "$TMP_DIR"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Detect if invoked directly from a local repo checkout (never match /bin/sh when piped)
SCRIPT_DIR=""
case "$0" in
    *install.sh)
        if [ -f "$0" ]; then
            SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
        fi
        ;;
esac
if [ -n "$EXPLICIT_VERSION" ]; then
    SCRIPT_DIR=""
fi

download_file() {
    url="$1"
    dst="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --proto '=https' --tlsv1.2 --connect-timeout 15 --max-time 60 "$url" -o "$dst"
    elif command -v wget >/dev/null 2>&1; then
        wget -q --https-only --timeout=15 --tries=2 -O "$dst" "$url"
    else
        die "Neither curl nor wget was found."
    fi
}

# Interactive `curl ... | sh` installs from old links go straight to Cornice with Rechargeables enabled.
if [ "${FRAME_RECHARGEABLES_BRIDGE_ONLY:-0}" != "1" ] &&
   [ "${FRAME_RECHARGEABLES_AUTO_RESTART:-0}" != "1" ] &&
   [ -z "$SCRIPT_DIR" ] && [ -z "$EXPLICIT_VERSION" ] &&
   [ "$REPO" = "$DEFAULT_REPO" ] && ( : </dev/tty ) 2>/dev/null; then
    CORNICE_REPO_TARGET="${CORNICE_REPO:-kekkodance/cornice}"
    log "frame-rechargeables is now part of Cornice. Installing Cornice with Rechargeables enabled..."
    download_file "https://raw.githubusercontent.com/${CORNICE_REPO_TARGET}/main/install.sh" "$TMP_DIR/cornice-install.sh"
    exec 9>&-
    sh "$TMP_DIR/cornice-install.sh" --enable rechargeables </dev/tty
    exit 0
fi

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
        VERSION="$(resolve_latest_version)"
        [ -n "$VERSION" ] || die "Could not resolve a specific release tag for $REPO."
    fi
    RELEASE_BASE="https://github.com/${REPO}/releases/download/${VERSION}"
}

atomic_install() {
    PENDING_FILE="$(mktemp "$2.tmp.XXXXXX")" || return 1
    cp -- "$1" "$PENDING_FILE" && chmod "$3" "$PENDING_FILE" &&
        mv -fT -- "$PENDING_FILE" "$2" || return 1
    PENDING_FILE=""
}

use_built_artifact() {
    artifact="$1"
    shift
    for source in "$@"; do
        if [ "$source" -nt "$artifact" ]; then
            die "$artifact is older than its sources. Rebuild it or select a release explicitly."
        fi
    done
}

load_release_key() {
    key="${FRAME_RECHARGEABLES_RELEASE_KEY:-}"
    if [ -z "$key" ] && [ -f "$RELEASE_KEY_FILE" ] && [ -f "$RELEASE_REPO_FILE" ] &&
       [ "$(cat "$RELEASE_REPO_FILE")" = "$REPO" ]; then
        key="$RELEASE_KEY_FILE"
    fi
    if [ -z "$key" ] && [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/.github/release-signing.pub" ]; then
        key="${SCRIPT_DIR}/.github/release-signing.pub"
    fi
    if [ -z "$key" ] && [ "$REPO" = "$DEFAULT_REPO" ] && [ "$DOWNLOADED_SO" = 1 ] &&
       [ "$VERSION" != v0.2.1 ] &&
       download_file "https://raw.githubusercontent.com/${DEFAULT_REPO}/main/.github/release-signing.pub" \
           "$TMP_DIR/fetched-key.pub" 2>/dev/null; then
        key="$TMP_DIR/fetched-key.pub"
    fi
    if [ -n "$key" ]; then
        LC_ALL=C awk '
            NF && ++lines == 1 && $1 == "ssh-ed25519" && $2 ~ /^[A-Za-z0-9+\/=]+$/ { pub = $1 " " $2 }
            END { if (lines != 1 || pub == "") exit 1; print pub }
        ' "$key" > "$TMP_DIR/release-signing.pub" || die "Invalid Ed25519 release public key: $key"
    fi
}

# 1. Obtain libframe_rechargeables.so
DOWNLOADED_SO=0
if [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/dist/libframe_rechargeables.so" ]; then
    use_built_artifact "${SCRIPT_DIR}/dist/libframe_rechargeables.so" \
        "${SCRIPT_DIR}/driver/frame_rechargeables.c" "${SCRIPT_DIR}/driver/dlsym.map"
    log "Using local dist/libframe_rechargeables.so"
    cp -f "${SCRIPT_DIR}/dist/libframe_rechargeables.so" "${TMP_DIR}/libframe_rechargeables.so"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/libframe_rechargeables.so" ]; then
    use_built_artifact "${SCRIPT_DIR}/libframe_rechargeables.so" \
        "${SCRIPT_DIR}/driver/frame_rechargeables.c" "${SCRIPT_DIR}/driver/dlsym.map"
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
    use_built_artifact "${SCRIPT_DIR}/dist/frame-rechargeables-ui" "${SCRIPT_DIR}/ui/src/main.rs" \
        "${SCRIPT_DIR}/ui/inject.js" "${SCRIPT_DIR}/ui/Cargo.toml" "${SCRIPT_DIR}/ui/Cargo.lock" \
        "${SCRIPT_DIR}/ui/.cargo/config.toml"
    log "Using local dist/frame-rechargeables-ui"
    cp -f "${SCRIPT_DIR}/dist/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/frame-rechargeables-ui" ]; then
    use_built_artifact "${SCRIPT_DIR}/frame-rechargeables-ui" "${SCRIPT_DIR}/ui/src/main.rs" \
        "${SCRIPT_DIR}/ui/inject.js" "${SCRIPT_DIR}/ui/Cargo.toml" "${SCRIPT_DIR}/ui/Cargo.lock" \
        "${SCRIPT_DIR}/ui/.cargo/config.toml"
    log "Using local frame-rechargeables-ui"
    cp -f "${SCRIPT_DIR}/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
elif [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/ui/Cargo.toml" ] && command -v cargo >/dev/null 2>&1; then
    log "Compiling frame-rechargeables-ui locally with cargo..."
    (cd "${SCRIPT_DIR}/ui" && cargo build --locked --release)
    cp -f "${SCRIPT_DIR}/ui/target/release/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
else
    ensure_release_base
    log "Downloading frame-rechargeables-ui (${REPO} @ ${VERSION})..."
    download_file "${RELEASE_BASE}/frame-rechargeables-ui" "${TMP_DIR}/frame-rechargeables-ui"
    DOWNLOADED_UI=1
fi
if [ "$DOWNLOADED_SO" != "$DOWNLOADED_UI" ]; then
    die "Cannot mix a local binary with a released binary. Build both or select a release explicitly."
fi

# 3. Save a local copy of uninstall.sh for offline removal
DOWNLOADED_UNINSTALL=0
if [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/uninstall.sh" ]; then
    cp -f "${SCRIPT_DIR}/uninstall.sh" "${TMP_DIR}/uninstall.sh"
else
    ensure_release_base
    download_file "${RELEASE_BASE}/uninstall.sh" "${TMP_DIR}/uninstall.sh"
    DOWNLOADED_UNINSTALL=1
fi

# The only unsigned bootstrap is the exact manifest already published for v0.2.1.
load_release_key
if [ "$DOWNLOADED_SO" = "1" ] || [ "$DOWNLOADED_UI" = "1" ] || [ "$DOWNLOADED_UNINSTALL" = "1" ]; then
    if command -v sha256sum >/dev/null 2>&1; then
        log "Verifying SHA-256 checksums..."
        download_file "${RELEASE_BASE}/SHA256SUMS.txt" "${TMP_DIR}/SHA256SUMS.txt" \
            || die "Failed to download SHA256SUMS.txt for verification."
        if [ "$REPO" = "$DEFAULT_REPO" ] && [ "$VERSION" = v0.2.1 ]; then
            (cd "$TMP_DIR" && printf '%s  SHA256SUMS.txt\n' \
                faefea8671d3e5f3041a24b1aef4b86a7abda79c8b994cb1cc68a0c09dc4eaab |
                sha256sum -c - >/dev/null) || die "The pinned v0.2.1 manifest does not match."
        else
            [ -s "$TMP_DIR/release-signing.pub" ] || die "No trusted release key. Set FRAME_RECHARGEABLES_RELEASE_KEY."
            download_file "${RELEASE_BASE}/SHA256SUMS.txt.sig" "${TMP_DIR}/SHA256SUMS.txt.sig"
            [ "$(head -n 1 "$TMP_DIR/SHA256SUMS.txt")" = "# frame-rechargeables $REPO $VERSION" ] ||
                die "The release manifest identifies a different repository or version."
            printf 'frame-rechargeables %s\n' "$(cat "$TMP_DIR/release-signing.pub")" > "$TMP_DIR/allowed_signers"
            ssh-keygen -Y verify -f "$TMP_DIR/allowed_signers" -I frame-rechargeables \
                -n frame-rechargeables-release -s "$TMP_DIR/SHA256SUMS.txt.sig" \
                < "$TMP_DIR/SHA256SUMS.txt" >/dev/null || die "Release signature verification failed."
        fi
        : > "${TMP_DIR}/verify.sha256"
        if [ "$DOWNLOADED_SO" = "1" ]; then
            grep -E '^[0-9a-fA-F]{64} [ *]libframe_rechargeables\.so$' "${TMP_DIR}/SHA256SUMS.txt" >> "${TMP_DIR}/verify.sha256" \
                || die "Missing libframe_rechargeables.so entry in SHA256SUMS.txt."
        fi
        if [ "$DOWNLOADED_UI" = "1" ]; then
            grep -E '^[0-9a-fA-F]{64} [ *]frame-rechargeables-ui$' "${TMP_DIR}/SHA256SUMS.txt" >> "${TMP_DIR}/verify.sha256" \
                || die "Missing frame-rechargeables-ui entry in SHA256SUMS.txt."
        fi
        if [ "$DOWNLOADED_UNINSTALL" = "1" ]; then
            grep -E '^[0-9a-fA-F]{64} [ *]uninstall\.sh$' "${TMP_DIR}/SHA256SUMS.txt" >> "${TMP_DIR}/verify.sha256" \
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

if [ "$DOWNLOADED_SO" = "0" ] && [ "$DOWNLOADED_UI" = "0" ]; then
    VERSION="local"
fi

read_service_preload() {
    if command -v busctl >/dev/null 2>&1 && command -v jq >/dev/null 2>&1 &&
       bus_json="$(busctl_user --json=short get-property org.freedesktop.systemd1 \
           /org/freedesktop/systemd1/unit/steamvr_2eservice \
           org.freedesktop.systemd1.Service Environment 2>/dev/null)" &&
       bus_preload="$(printf '%s\n' "$bus_json" | jq -er '
           select(.type == "as" and (.data | type == "array")) |
           [.data[] | select(startswith("LD_PRELOAD=")) | .[11:]] | last // ""
       ' 2>/dev/null)"; then
        printf '%s' "$bus_preload"
        return
    fi
    raw_env="$(systemctl_user show -p Environment --value steamvr.service)" || return 1
    printf '%s\n' "$raw_env" | awk '
            function unescape(c) {
                if (c == "t") return "\t"
                if (c == "n") return "\n"
                if (c == "r") return "\r"
                return c
            }
            {
                s = $0; n = length(s); i = 1; res = ""
                while (i <= n) {
                    while (i <= n && substr(s, i, 1) ~ /[ \t]/) i++
                    if (i > n) break
                    tok = ""; inq = 0
                    while (i <= n) {
                        c = substr(s, i, 1)
                        if (inq) {
                            if (c == "\\" && i < n) { i++; tok = tok unescape(substr(s, i, 1)) }
                            else if (c == "\"") { inq = 0 }
                            else { tok = tok c }
                        } else {
                            if (c ~ /[ \t]/) break
                            else if (c == "\"") { inq = 1 }
                            else { tok = tok c }
                        }
                        i++
                    }
                    if (inq) exit 1
                    if (substr(tok, 1, 11) == "LD_PRELOAD=") res = substr(tok, 12)
                }
                if (res != "") print res
            }
        '
}

log "Installing frame-rechargeables into ${INSTALL_DIR} (no rootfs changes required)"
check_legacy_updaters
mkdir -p "$INSTALL_DIR" "$CONFIG_DIR" "$SYSTEMD_USER_DIR" "$STEAMVR_DROPIN_DIR" "$DESKTOP_DIR" "$TMP_DIR/previous"
ui_state="$(systemctl_user show -p ActiveState --value frame-rechargeables-ui.service)" ||
    die "Cannot query the UI service."
vr_state="$(systemctl_user show -p ActiveState --value steamvr.service)" ||
    die "Cannot query SteamVR."
UI_WAS_ACTIVE=0
case "$ui_state" in active|activating|reloading) UI_WAS_ACTIVE=1 ;; esac
UI_TOUCHED=0
FILES_TOUCHED=0
CREATED_CHEMISTRY=0
RESET_RELEASE_STATE=0
previous_repo="$DEFAULT_REPO"
if [ -f "$RELEASE_REPO_FILE" ]; then previous_repo="$(cat "$RELEASE_REPO_FILE")"; fi
if [ "$previous_repo" != "$REPO" ]; then RESET_RELEASE_STATE=1; fi
managed_files backup_file
ROLLBACK=1
if [ "$UI_WAS_ACTIVE" = 1 ]; then
    UI_TOUCHED=1
    systemctl_user stop frame-rechargeables-ui.service
    check_legacy_updaters
fi

# Temporarily remove only our drop-ins so `Environment` reports the other owners' settings.
FILES_TOUCHED=1
if [ -e "$STEAMVR_DROPIN" ] || [ -L "$STEAMVR_DROPIN" ] ||
   [ -e "$LEGACY_STEAMVR_DROPIN" ] || [ -L "$LEGACY_STEAMVR_DROPIN" ]; then
    rm -f -- "$STEAMVR_DROPIN" "$LEGACY_STEAMVR_DROPIN"
    systemctl_user daemon-reload
fi
PRELOAD_VAL="$(read_service_preload)" || die "Could not read the existing SteamVR preload."
OUR_SO="${INSTALL_DIR}/libframe_rechargeables.so"
EXISTING_PRELOAD=""
if [ -n "$PRELOAD_VAL" ]; then
    EXISTING_PRELOAD="$(
        set -f
        IFS="$(printf ': \t')"
        out=""
        for item in $PRELOAD_VAL; do
            if [ -n "$item" ] && [ "$item" != "$OUR_SO" ]; then
                out="${out:+${out}:}${item}"
            fi
        done
        printf '%s' "$out"
    )"
fi
NEW_LD_PRELOAD="${EXISTING_PRELOAD:+${EXISTING_PRELOAD}:}${OUR_SO}"
ESCAPED_LD_PRELOAD="$(printf '%s' "$NEW_LD_PRELOAD" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/%/%%/g')"

cat > "$TMP_DIR/steamvr.conf" <<EOF
[Service]
Environment="LD_PRELOAD=${ESCAPED_LD_PRELOAD}"
EOF

SKIP_BRIDGE_VR_RESTART=0
if [ -f "$TMP_DIR/previous/driver" ] && [ -f "$TMP_DIR/previous/dropin" ] &&
   [ ! -e "$TMP_DIR/previous/old-dropin" ] &&
   cmp -s "$TMP_DIR/previous/dropin" "$TMP_DIR/steamvr.conf"; then
    SKIP_BRIDGE_VR_RESTART=1
fi

ESCAPED_EXEC_BIN="$(printf '%s' "${INSTALL_DIR}/frame-rechargeables-ui" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/%/%%/g' -e 's/\$/\$\$/g')"
cat > "$TMP_DIR/ui.service" <<EOF
[Unit]
Description=Steam Frame Ni-MH Battery Chemistry System Settings UI
PartOf=graphical-session.target
After=steam.service

[Service]
Type=exec
ExecStart="${ESCAPED_EXEC_BIN}"
Environment=FRAME_RECHARGEABLES_REPO=${REPO}
Restart=always
RestartSec=3

[Install]
WantedBy=graphical-session.target
EOF

cat > "$TMP_DIR/migrate-to-cornice.sh" <<'EOF'
#!/bin/sh
set -u

CORNICE_REPO="${CORNICE_REPO:-kekkodance/cornice}"
CORNICE_INSTALL_URL="https://raw.githubusercontent.com/${CORNICE_REPO}/main/install.sh"

printf '\n'
printf '==========================================\n'
printf '  Switching frame-rechargeables to Cornice\n'
printf '==========================================\n\n'
printf 'Your battery chemistry setting will be kept.\n'
printf 'If asked for a password, type it with the on-screen keyboard and press Enter.\n'
printf '(Characters stay hidden while you type.)\n\n'

TMP_SCRIPT="$(mktemp)"
cleanup() {
    rm -f -- "$TMP_SCRIPT" || true
}
trap cleanup EXIT

download_installer() {
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --proto '=https' --tlsv1.2 --connect-timeout 15 --max-time 60 "$1" -o "$2"
    elif command -v wget >/dev/null 2>&1; then
        wget -q --https-only --timeout=15 --tries=2 -O "$2" "$1"
    else
        return 1
    fi
}

if ! download_installer "$CORNICE_INSTALL_URL" "$TMP_SCRIPT"; then
    printf '\nCould not download the Cornice installer.\n'
    printf 'Check your Wi-Fi connection and try again.\n\n'
    printf 'Press Enter to close... '
    read -r _ </dev/tty 2>/dev/null || sleep 10
    exit 1
fi

if sh "$TMP_SCRIPT" --enable rechargeables </dev/tty; then
    printf '\nDone! Rechargeables is now managed in Settings -> Cornice.\n'
    printf 'Closing in a few seconds...\n'
    sleep 4
    exit 0
else
    rc=$?
    printf '\nCornice setup did not finish (exit code %s).\n' "$rc"
    printf 'You can retry anytime from Settings -> Controller -> Steam Frame Controllers.\n\n'
    printf 'Press Enter to close... '
    read -r _ </dev/tty 2>/dev/null || sleep 15
    exit "$rc"
fi
EOF

cat > "$TMP_DIR/cornice-migrate.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Install Cornice
Comment=Switch frame-rechargeables to Cornice
Exec=/usr/bin/konsole --separate -e /bin/sh ${MIGRATE_SCRIPT}
Icon=utilities-terminal
Terminal=false
Categories=System;Utility;
EOF

atomic_install "$TMP_DIR/libframe_rechargeables.so" "$INSTALL_DIR/libframe_rechargeables.so" 0755
atomic_install "$TMP_DIR/frame-rechargeables-ui" "$INSTALL_DIR/frame-rechargeables-ui" 0755
atomic_install "$TMP_DIR/uninstall.sh" "$INSTALL_DIR/uninstall.sh" 0755
atomic_install "$TMP_DIR/migrate-to-cornice.sh" "$MIGRATE_SCRIPT" 0755
atomic_install "$TMP_DIR/cornice-migrate.desktop" "$MIGRATE_DESKTOP" 0644
if [ ! -d "$MIGRATE_HOME_LINK" ] || [ -L "$MIGRATE_HOME_LINK" ]; then
    ln -sfT "$MIGRATE_SCRIPT" "$MIGRATE_HOME_LINK"
fi
printf '%s\n' "$REPO" > "$TMP_DIR/release-repo"
atomic_install "$TMP_DIR/release-repo" "$RELEASE_REPO_FILE" 0600
if [ -s "$TMP_DIR/release-signing.pub" ]; then
    atomic_install "$TMP_DIR/release-signing.pub" "$RELEASE_KEY_FILE" 0644
else
    rm -f -- "$RELEASE_KEY_FILE"
fi
if [ "$RESET_RELEASE_STATE" = 1 ]; then
    rm -f -- "$CONFIG_DIR/notified_version" "$CONFIG_DIR/update-status"
fi
if [ ! -f "$CONFIG_DIR/chemistry" ]; then
    printf 'nimh\n' > "$TMP_DIR/chemistry"
    atomic_install "$TMP_DIR/chemistry" "$CONFIG_DIR/chemistry" 0600
    CREATED_CHEMISTRY=1
fi
atomic_install "$TMP_DIR/steamvr.conf" "$STEAMVR_DROPIN" 0644
atomic_install "$TMP_DIR/ui.service" "$UI_SERVICE_FILE" 0644

HAD_MIGRATION_PROMPTED=0
if [ -f "$CONFIG_DIR/migration_prompted" ]; then
    HAD_MIGRATION_PROMPTED=1
fi
systemctl_user daemon-reload
UI_TOUCHED=1
systemctl_user enable frame-rechargeables-ui.service
systemctl_user restart frame-rechargeables-ui.service
systemctl_user is-active --quiet frame-rechargeables-ui.service || die "The UI service did not stay active."

restart_steamvr() {
    wait_for_steamvr_health_window
    log "Restarting steamvr.service..."
    VR_RESTART_ATTEMPTED=1
    # Konsole may close when SteamVR restarts.
    trap '' HUP
    if ! systemctl_user restart steamvr.service || ! systemctl_user is-active --quiet steamvr.service; then
        die "SteamVR did not restart with the new installation."
    fi
    if [ "$HAD_MIGRATION_PROMPTED" = 0 ]; then
        rm -f -- "$CONFIG_DIR/migration_prompted"
    fi
    trap 'exit 129' HUP
}

case "$vr_state" in
    active|activating|reloading)
        if [ "${FRAME_RECHARGEABLES_NO_RESTART:-0}" = 1 ]; then
            log "SteamVR restart deferred. The new driver will load at its next start."
        elif [ "$SKIP_BRIDGE_VR_RESTART" = 1 ]; then
            log "Existing driver already active; skipping SteamVR restart for Cornice switch."
        elif [ "${FRAME_RECHARGEABLES_AUTO_RESTART:-0}" = 1 ] || ! ( : </dev/tty ) 2>/dev/null; then
            restart_steamvr
        else
            warn "Restarting SteamVR briefly blanks the headset display and can close this Konsole session."
            trap 'ROLLBACK=0; printf "\n"; log "Installed; restart SteamVR later to load the new driver."; exit 0' INT
            printf 'Press Enter to restart SteamVR (or Ctrl+C to defer)... '
            if read -r _ </dev/tty; then
                trap 'exit 130' INT
                restart_steamvr
            else
                log "SteamVR restart deferred. The new driver will load at its next start."
            fi
        fi
        ;;
    *)
        log "The new driver will load next time SteamVR starts."
        ;;
esac
ROLLBACK=0

ok "Installed frame-rechargeables ${VERSION}."
log "Current chemistry: ${C_BOLD}$(cat "${CONFIG_DIR}/chemistry")${C_RESET}"
log "In the headset, open: ${C_BOLD}Settings -> Controller -> Steam Frame Controllers (Details)${C_RESET}"
log "To uninstall: ${C_DIM}${INSTALL_DIR}/uninstall.sh${C_RESET}"
