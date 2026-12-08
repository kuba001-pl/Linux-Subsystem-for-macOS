#!/usr/bin/env bash
# LSM (Linux Subsystem for macOS) — one-command install for the current user.
#
#   scripts/install.sh [--prefix DIR] [--root DIR] [--no-deps] [--no-reims] [--yes] [--dry-run]
#
# 1. Installs the build and runtime packages (pacman on Arch/CachyOS, apt on Debian/Ubuntu, dnf on
#    Fedora; through sudo, which asks for your password). --no-deps skips this step.
# 2. Builds LSM (CMake + Ninja) and installs lsm, lsmd, lsmlaunch and LsmManager into
#    <prefix>/bin (default ~/.local/bin), with WSM's names (wsm, wsmd, wsmlaunch) linked to them,
#    LSM's icon and its app-menu entry under <prefix>/share.
# 3. Puts the manager UI and the guest scripts in LSM's data root (default ~/.local/share/lsm),
#    where macOS, its disk and LSM's settings live. Reinstalling keeps all of that.
# 4. Builds reims-ctl, the tool that downloads macOS from Apple and runs it, with its QEMU and
#    virtual GPU, from steelbrain/reims-vgpu at the commit WSM ships, with WSM's patches (see
#    packaging/patches/QEMU-SOURCES.txt). This compiles QEMU: expect 15-40 minutes the first time.
#    --no-reims skips it (when it is already installed, or to install LSM's programs alone).
#
# --dry-run prints every command instead of running it. Nothing runs as root except the
# package manager, and only for step 1.
set -euo pipefail

REIMS_REPO=https://github.com/steelbrain/reims-vgpu
REIMS_COMMIT=3731afd9b13416a24f74ec27a90b3913aef2dcc0       # vendor/qemu = 4571bc5, the patches' base
M2V_REPO=https://github.com/steelbrain/metal2vulkan
M2V_COMMIT=0b0ac58eb0f69ed3b37007fbdf3b135a46f90699
QEMU_PATCHES=(qemu-vnc-60hz-refresh qemu-display-latency qemu-usb-kbd-1ms)   # WHPX ones are Windows-only

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="$HOME/.local"
ROOT="${XDG_DATA_HOME:-$HOME/.local/share}/lsm"
DEPS=1 REIMS=1 YES=0 DRY=0

usage() { sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix) PREFIX="${2:?--prefix needs a directory}"; shift ;;
    --root) ROOT="${2:?--root needs a directory}"; shift ;;
    --no-deps) DEPS=0 ;;
    --no-reims) REIMS=0 ;;
    --yes|-y) YES=1 ;;
    --dry-run) DRY=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "install.sh: unknown option $1 (see --help)" >&2; exit 2 ;;
  esac
  shift
done

if [[ -t 1 ]]; then bold=$'\e[1m' dim=$'\e[2m' red=$'\e[31m' yellow=$'\e[33m' off=$'\e[0m'; else bold= dim= red= yellow= off=; fi
say() { printf '%s==>%s %s\n' "$bold" "$off" "$*"; }
warn() { printf '%swarning:%s %s\n' "$yellow" "$off" "$*" >&2; }
die() { printf '%serror:%s %s\n' "$red" "$off" "$*" >&2; exit 1; }
# run CMD...: runs it, or prints it with --dry-run.
run() {
  if [[ $DRY == 1 ]]; then printf '%s+%s' "$dim" "$off"; printf ' %q' "$@"; printf '\n'; else "$@"; fi
}

[[ $EUID -ne 0 ]] || die "run this as your own user, not root: LSM installs for one user (sudo is used for packages only)"
[[ "$(uname -s)" == Linux ]] || die "this installer is for Linux; on Windows use WSM's installer"
[[ "$(uname -m)" == x86_64 ]] || die "LSM runs x86-64 macOS and needs an x86-64 PC (this is $(uname -m))"
case "$PREFIX" in /*) ;; *) die "--prefix must be an absolute path" ;; esac
case "$PREFIX" in *[[:cntrl:]]*) die "--prefix can't contain control characters" ;; esac
case "$PREFIX" in *[\"\`\$\\%]*) die "--prefix can't contain \", \`, \$, \\ or % (the app-menu entry couldn't name it)" ;; esac
case "$ROOT" in /*) ;; *) die "--root must be an absolute path" ;; esac

# ---------- 1. packages ----------
distro_family() {
  local id="" like=""
  if [[ -r /etc/os-release ]]; then
    id=$(. /etc/os-release && echo "${ID:-}")
    like=$(. /etc/os-release && echo "${ID_LIKE:-}")
  fi
  for word in $id $like; do
    case "$word" in
      arch|cachyos|manjaro|endeavouros) echo pacman; return ;;
      debian|ubuntu|linuxmint|pop) echo apt; return ;;
      fedora|rhel|centos) echo dnf; return ;;
    esac
  done
  echo unknown
}

FAMILY=$(distro_family)
if [[ $DEPS == 1 ]]; then
  case "$FAMILY" in
    pacman)
      say "Installing packages with pacman"
      run sudo pacman -S --needed $([[ $YES == 1 ]] && echo --noconfirm) \
        base-devel git cmake ninja pkgconf gtk3 webkit2gtk-4.1 libayatana-appindicator curl openssl \
        openssh 7zip wl-clipboard xclip libnotify zenity desktop-file-utils ;;
    apt)
      say "Installing packages with apt"
      run sudo apt-get update
      run sudo apt-get install $([[ $YES == 1 ]] && echo -y) \
        build-essential git cmake ninja-build pkg-config libgtk-3-dev libwebkit2gtk-4.1-dev \
        libayatana-appindicator3-dev libcurl4-openssl-dev libssl-dev openssh-client p7zip-full \
        wl-clipboard xclip libnotify-bin zenity desktop-file-utils ;;
    dnf)
      say "Installing packages with dnf"
      run sudo dnf install $([[ $YES == 1 ]] && echo -y) \
        gcc-c++ git cmake ninja-build pkgconf-pkg-config gtk3-devel webkit2gtk4.1-devel \
        libayatana-appindicator-gtk3-devel libcurl-devel openssl-devel openssh-clients 7zip \
        wl-clipboard xclip libnotify zenity desktop-file-utils ;;
    *)
      die "this distribution isn't one install.sh knows (Arch/CachyOS, Debian/Ubuntu, Fedora). Install the
packages README.md lists for building LSM yourself, then run: scripts/install.sh --no-deps" ;;
  esac
fi

for tool in cmake ninja pkg-config g++ git; do
  command -v "$tool" >/dev/null || [[ $DRY == 1 ]] || die "$tool is missing: install it (or run without --no-deps)"
done

if [[ ! -e /dev/kvm ]]; then
  warn "/dev/kvm is missing: macOS needs KVM. Turn on virtualization (Intel VT-x or AMD-V) in BIOS/UEFI."
elif [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
  warn "you can't use /dev/kvm yet: add yourself to its group (sudo usermod -aG kvm \"$USER\"), then sign out and in."
fi

# ---------- 2. build and install LSM ----------
BUILD_DIR="${LSM_BUILD_DIR:-$SRC_DIR/build/release}"
say "Building LSM in $BUILD_DIR"
run cmake -S "$SRC_DIR" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release -DLSM_BUILD_RUNTIME=ON
run cmake --build "$BUILD_DIR" --parallel

say "Installing LSM's programs into $PREFIX/bin"
run install -d "$PREFIX/bin"
for prog in lsm lsmd lsmlaunch LsmManager; do
  run install -m 0755 "$BUILD_DIR/bin/$prog" "$PREFIX/bin/$prog"
done
# WSM's names for the same programs, for scripts written for WSM (never over a file of another program).
for pair in wsm:lsm wsmd:lsmd wsmlaunch:lsmlaunch; do
  alias=${pair%%:*} target=${pair#*:}
  if [[ -e "$PREFIX/bin/$alias" && ! -L "$PREFIX/bin/$alias" ]]; then
    warn "$PREFIX/bin/$alias exists and isn't LSM's: left alone"
  else
    run ln -sfn "$target" "$PREFIX/bin/$alias"
  fi
done

for size in 16 24 32 48 64 128 256; do
  run install -D -m 0644 "$SRC_DIR/assets/brand/wsm-$size.png" "$PREFIX/share/icons/hicolor/${size}x${size}/apps/lsm.png"
done

# Desktop Entry Exec: the path in double quotes (the spec's reserved characters are refused above).
MANAGER_EXEC="\"$PREFIX/bin/LsmManager\""
# Named after LsmManager's application id: Wayland desktops find a window's icon and name by it.
DESKTOP_FILE="$PREFIX/share/applications/io.github.lsm.Manager.desktop"
say "Adding LSM to your app menu ($DESKTOP_FILE)"
if [[ $DRY == 1 ]]; then
  echo "+ write $DESKTOP_FILE"
else
  install -d "$(dirname "$DESKTOP_FILE")"
  cat > "$DESKTOP_FILE" <<EOF
[Desktop Entry]
Type=Application
Name=LSM
GenericName=Mac apps on Linux
Comment=Install and open macOS apps in their own windows
Exec=$MANAGER_EXEC
Icon=lsm
Terminal=false
Categories=System;Emulator;
Keywords=macOS;Mac;apps;virtual machine;
StartupWMClass=lsm
StartupNotify=true
Actions=settings;

[Desktop Action settings]
Name=LSM Settings
Exec=$MANAGER_EXEC --settings
EOF
  chmod 0644 "$DESKTOP_FILE"
  if command -v desktop-file-validate >/dev/null; then desktop-file-validate "$DESKTOP_FILE" || warn "desktop-file-validate reported problems with $DESKTOP_FILE"; fi
fi
command -v update-desktop-database >/dev/null && run update-desktop-database -q "$PREFIX/share/applications" || true
command -v gtk-update-icon-cache >/dev/null && run gtk-update-icon-cache -q -f -t "$PREFIX/share/icons/hicolor" || true

say "Installing the manager UI and guest scripts into $ROOT"
run install -d -m 0700 "$ROOT"
run rm -rf "$ROOT/ui.new" "$ROOT/src/wsm-guest.new"
run install -d "$ROOT/src"
run cp -R "$SRC_DIR/src/wsm-manager" "$ROOT/ui.new"
run cp -R "$SRC_DIR/src/wsm-guest" "$ROOT/src/wsm-guest.new"
run rm -rf "$ROOT/ui" "$ROOT/src/wsm-guest"
run mv "$ROOT/ui.new" "$ROOT/ui"
run mv "$ROOT/src/wsm-guest.new" "$ROOT/src/wsm-guest"
for notice in LICENSE NOTICE THIRD_PARTY_NOTICES.md; do run install -m 0644 "$SRC_DIR/$notice" "$ROOT/$notice"; done
run cp -R "$SRC_DIR/LICENSES" "$ROOT/"

# ---------- 3. reims-ctl, its QEMU and the virtual GPU ----------
# fetch_at DIR REPO COMMIT: DIR is a checkout of REPO at exactly COMMIT (shallow).
fetch_at() {
  local dir=$1 repo=$2 commit=$3
  if [[ $DRY == 0 && -d "$dir/.git" && "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" == "$commit" ]]; then return; fi
  run rm -rf "$dir"
  run git init -q "$dir"
  run git -C "$dir" remote add origin "$repo"
  run git -C "$dir" fetch -q --depth 1 origin "$commit"
  run git -C "$dir" checkout -q FETCH_HEAD
}
# patch_once REPO PATCH: applies PATCH unless it already is.
patch_once() {
  local repo=$1 patch=$2
  if [[ $DRY == 0 ]] && git -C "$repo" apply --reverse --check "$patch" 2>/dev/null; then return; fi
  run git -C "$repo" apply "$patch"
}

if [[ $REIMS == 1 ]]; then
  WORK="$ROOT/cache/src"
  say "Building reims-ctl, QEMU and the virtual GPU in $WORK (this takes a while)"
  run install -d "$WORK"
  fetch_at "$WORK/reims-vgpu" "$REIMS_REPO" "$REIMS_COMMIT"
  fetch_at "$WORK/metal2vulkan-wsm" "$M2V_REPO" "$M2V_COMMIT"
  patch_once "$WORK/metal2vulkan-wsm" "$SRC_DIR/packaging/patches/metal2vulkan-vk-incomplete.patch"
  patch_once "$WORK/reims-vgpu" "$SRC_DIR/packaging/patches/reims-vgpu-use-patched-metal2vulkan.patch"
  if [[ $DRY == 1 || ! -f "$WORK/reims-vgpu/vendor/qemu/configure" ]]; then
    run git -C "$WORK/reims-vgpu" submodule update --init --depth 1 vendor/qemu
  fi
  for p in "${QEMU_PATCHES[@]}"; do patch_once "$WORK/reims-vgpu/vendor/qemu" "$SRC_DIR/packaging/patches/$p.patch"; done
  # reims-ctl's own installer: its packages, Rust, the library, QEMU and reims-ctl. Pointed at
  # LSM's data root, so it lays things out as WSM does on Windows.
  export CARGO_HOME="$ROOT/cache/cargo" RUSTUP_HOME="$ROOT/cache/rustup"
  export XDG_DATA_HOME="$ROOT/runtime" XDG_CACHE_HOME="$ROOT/cache"
  export PATH="$CARGO_HOME/bin:$PATH"
  run bash "$WORK/reims-vgpu/scripts/install-ctl.sh" $([[ $YES == 1 ]] && echo --yes)
  [[ $DRY == 1 || -x "$CARGO_HOME/bin/reims-ctl" ]] || die "reims-ctl was not installed at $CARGO_HOME/bin/reims-ctl"
fi

# ---------- done ----------
case ":$PATH:" in
  *":$PREFIX/bin:"*) ;;
  *) warn "$PREFIX/bin isn't on your PATH: open LSM from your app menu, or add it to PATH to use the lsm command." ;;
esac
say "LSM is installed. Open it from your app menu, or run: $PREFIX/bin/LsmManager"
[[ $REIMS == 1 ]] || say "reims-ctl was skipped (--no-reims): setup needs it at $ROOT/cache/cargo/bin/reims-ctl"
