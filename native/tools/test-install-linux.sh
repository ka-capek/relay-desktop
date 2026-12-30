#!/bin/bash
# Check Linux packaging and upgrades with a fake SDK and disposable payloads.
# Builds and starts nothing.
set -euo pipefail
tools=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
script="$tools/../packaging/preview/linux-install.sh"
# An invalid installer option makes accidental execution fail immediately.
source "$tools/install-linux.sh" --source-test-only
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
root=$(cd "$root" && pwd -P)
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

# Exercise the real ldd pipeline, including its environment, with a symlinked
# library directory, spaces in the SDK path and a mix of SDK and host paths.
qt_dir="$root/linked SDK"
qt_lib="$root/Qt 6.11.1/gcc_64/lib"
mkdir -p "$qt_dir" "$qt_lib" "$qt_lib-other"
ln -s "$qt_lib" "$qt_dir/lib"
forbidden=(
  libc.so.6 libm.so.6 libdl.so.2 librt.so.1 libpthread.so.0 libresolv.so.2
  ld-linux-x86-64.so.2 libstdc++.so.6 libgcc_s.so.1 libGL.so.1 libGLX.so.0 libOpenGL.so.0
  libEGL.so.1 libdrm.so.2 libwayland-client.so.0 libX11.so.6 libX11-xcb.so.1
  libxcb.so.1 libxcb-cursor.so.0 libdbus-1.so.3 libsecret-1.so.0 libglib-2.0.so.0
  libgio-2.0.so.0 libgobject-2.0.so.0 libgthread-2.0.so.0 libunrelated.so.1
)
for name in "${forbidden[@]}" libQt6Core.so.6.11.1 libQt6Gui.so.6 libicudata.so.73 libicuuc.so.73; do
  : > "$qt_lib/$name"
done
ln -s libQt6Core.so.6.11.1 "$qt_lib/libQt6Core.so.6"
ln -s libc.so.6 "$qt_lib/libQt6Alias.so.6"
: > "$qt_lib-other/libQt6Other.so.6"
ln -s "$qt_lib-other/libQt6Other.so.6" "$qt_lib/libQt6External.so.6"
ldd() {
  [ "$LD_LIBRARY_PATH" = "$qt_lib" ] || return 1
  # The fake libc in this directory would prevent cat itself from starting.
  unset LD_LIBRARY_PATH
  cat <<LDD
$1:
  linux-vdso.so.1 (0x00007fff)
  libQt6Core.so.6 => $qt_lib/libQt6Core.so.6 (0x00007faa)
  libQt6Gui.so.6 => $qt_lib/libQt6Gui.so.6 (0x00007fab)
  libicudata.so.73 => $qt_lib/libicudata.so.73 (0x00007fac)
  libicuuc.so.73 => $qt_lib/libicuuc.so.73 (0x00007fad)
  libc.so.6 => /lib/x86_64-linux-gnu/libc.so.6 (0x00007fae)
  libc.so.6 => /usr/lib/libc.so.6 (0x00007faf)
  libstdc++.so.6 => /usr/lib/libstdc++.so.6 (0x00007fb0)
  libGLX.so.0 => /usr/lib/libGLX.so.0 (0x00007fb1)
  libwayland-client.so.0 => /usr/lib/libwayland-client.so.0 (0x00007fb2)
  libxcb.so.1 => /usr/lib/libxcb.so.1 (0x00007fb3)
  libdbus-1.so.3 => /usr/lib/libdbus-1.so.3 (0x00007fb4)
  libQt6Other.so.6 => $qt_lib-other/libQt6Other.so.6 (0x00007fb5)
  libQt6External.so.6 => $qt_lib/libQt6External.so.6 (0x00007fb6)
  libQt6Alias.so.6 => $qt_lib/libQt6Alias.so.6 (0x00007fb7)
  libQt6Core.so.6 => $qt_lib/libQt6Core.so.6 (0x00007fb8)
  libQt6Missing.so.6 => not found
  /lib64/ld-linux-x86-64.so.2 (0x00007fff)
LDD
  # Even paths inside the selected prefix can point to host libraries.
  for name in "${forbidden[@]}"; do
    printf '  %s => %s/%s (0x00007fc0)\n' "$name" "$qt_lib" "$name"
  done
}
expected=$(printf '%s\n' "$qt_lib"/{libQt6Core.so.6,libQt6Gui.so.6,libicudata.so.73,libicuuc.so.73} | sort)
actual=$(qt_libraries "$root/Relay")
[ "$actual" = "$expected" ] || fail "unexpected deployment list: $actual"
awk() { unset RELAY_QT_LIB_ROOT; command awk "$@"; }
if qt_libraries "$root/Relay" >/dev/null; then fail 'empty awk library root accepted'; fi
unset -f awk
ldd() { return 1; }
if qt_libraries "$root/Relay" >/dev/null; then fail 'ldd failure ignored'; fi
unset -f ldd

stage="$root/fake stage/relay-native"
mkdir -p "$stage/lib"
while IFS= read -r library; do cp -L "$library" "$stage/lib/"; done <<< "$actual"
check_archive() {
  tar -C "$root/fake stage" -czf "$root/test.tar.gz" relay-native
  tar -tzf "$root/test.tar.gz" | verify_qt_libraries relay-native/lib
}
verify_staged_libraries "$stage/lib"
check_archive
for name in "${forbidden[@]}"; do
  : > "$stage/lib/$name"
  if verify_staged_libraries "$stage/lib" 2>/dev/null; then fail "staged $name accepted"; fi
  if [ "$name" = libc.so.6 ] && check_archive 2>/dev/null; then fail 'archived libc accepted'; fi
  rm "$stage/lib/$name"
done
rm "$stage/lib/libQt6Core.so.6"
if verify_staged_libraries "$stage/lib" 2>/dev/null; then fail 'stage missing Qt Core accepted'; fi
if check_archive 2>/dev/null; then fail 'archive missing Qt Core accepted'; fi
ln -s "$qt_lib/libQt6Core.so.6" "$stage/lib/libQt6Core.so.6"
if verify_staged_libraries "$stage/lib" 2>/dev/null; then fail 'staged link into SDK accepted'; fi
echo 'Linux Qt library and archive checks passed.'

# A shim lets other hosts run the payload installer tests.
mkdir "$root/bin"
cat > "$root/bin/uname" <<'SHIM'
#!/bin/sh
case "$1" in -s) echo Linux ;; -m) echo x86_64 ;; *) echo Linux ;; esac
SHIM
printf '#!/bin/sh\nexit 1\n' > "$root/bin/pgrep"
chmod +x "$root/bin/uname" "$root/bin/pgrep"
export PATH="$root/bin:$PATH"
export HOME="$root/home"
export XDG_DATA_HOME="$root/data"
mkdir -p "$HOME"

ln -s / "$root/root-symlink"
for prefix in / /usr //usr "$root/root-symlink/usr"; do
  if message=$(bash "$tools/install-linux.sh" --no-install --qt-dir "$prefix" --compiler missing-compiler 2>&1); then
    fail "system Qt prefix accepted: $prefix"
  fi
  [[ "$message" == *'needs a standalone Qt'* ]] || fail "wrong failure for $prefix: $message"
done

payload() {  # payload DIRECTORY VERSION
  mkdir -p "$1/lib"
  : > "$1/lib/libQt6Core.so.6"
  printf '#!/bin/sh\necho %s\n' "$2" > "$1/Relay"
  chmod +x "$1/Relay"
  printf '{\n  "product": "dev.relay.native",\n  "version": "%s"\n}\n' "$2" > "$1/installation.json"
  : > "$1/dev.relay.gitclient.png"
  cp "$script" "$1/install.sh"
}
destination="$XDG_DATA_HOME/relay-native"
entry="$XDG_DATA_HOME/applications/dev.relay.gitclient.desktop"

payload "$root/first/relay-native" 0.6.4
bash "$root/first/relay-native/install.sh" --no-open >/dev/null
[ "$("$destination/Relay")" = 0.6.4 ] || fail 'fresh installation'
grep -qxF "Exec=\"$destination/Relay\"" "$entry" || fail 'desktop entry Exec'
grep -qxF "Icon=$destination/dev.relay.gitclient.png" "$entry" || fail 'desktop entry Icon'
[ -d "$root/first/relay-native" ] || fail 'the extracted folder must stay'

# Version 0.6.4 shipped its build host's libc. It must stay in the backup only.
: > "$destination/lib/libc.so.6"
: > "$XDG_DATA_HOME/unrelated.txt"
payload "$root/second/relay-native" 2.0.0
: > "$root/second/relay-native/lib/libc.so.6"
if bash "$root/second/relay-native/install.sh" --no-open >/dev/null 2>&1; then fail 'stale extraction accepted'; fi
[ "$("$destination/Relay")" = 0.6.4 ] || fail 'stale extraction replaced the existing app'
rm "$root/second/relay-native/lib/libc.so.6"
bash "$root/second/relay-native/install.sh" --no-open >/dev/null
[ "$("$destination/Relay")" = 2.0.0 ] || fail 'upgrade'
[ -f "$destination/lib/libQt6Core.so.6" ] || fail 'upgraded Qt Core missing'
[ ! -e "$destination/lib/libc.so.6" ] && [ ! -L "$destination/lib/libc.so.6" ] || fail '0.6.4 libc survived upgrade'
previous=$(find "$XDG_DATA_HOME" -maxdepth 1 -name 'relay-native.previous-*')
[ -n "$previous" ] && [ "$("$previous/Relay")" = 0.6.4 ] || fail 'previous installation kept'
[ -f "$previous/lib/libc.so.6" ] || fail '0.6.4 backup incomplete'
[ -f "$XDG_DATA_HOME/unrelated.txt" ] || fail 'unrelated files kept'
[ -z "$(find "$XDG_DATA_HOME" -maxdepth 1 -name '.relay-native-install.*')" ] || fail 'staging folder removed'

# Running the installed copy again only refreshes the menu entry.
rm "$entry"
bash "$destination/install.sh" --no-open >/dev/null
[ -f "$entry" ] && [ "$("$destination/Relay")" = 2.0.0 ] || fail 'reinstall in place'

# Exercise the force flag even on Ubuntu 24.04, whose mv lacks --exchange.
# Only a real atomic swap may publish the read-only installation's replacement.
if [[ "$OSTYPE" == linux* ]]; then
(
  export XDG_DATA_HOME="$root/exchange data"
  destination="$XDG_DATA_HOME/relay-native"
  payload "$destination" 0.6.4
  chmod a-w "$destination"
  trap 'chmod u+w "$XDG_DATA_HOME"/relay-native*' EXIT
  mkdir "$root/exchange"
  export real_mv
  real_mv=$(command -v mv)
  cat > "$root/exchange/mv" <<'SHIM'
#!/bin/bash
if [[ "$*" == '--exchange --no-copy --help' ]]; then exit 0; fi
if [[ "$*" != *--exchange* ]]; then exec "$real_mv" "$@"; fi
[[ "$1 $2 $3 $4" == '-f -T --exchange --no-copy' ]] || exit 1
[[ ! -w "$6" ]] || exit 1
if "$real_mv" --exchange --no-copy --help >/dev/null 2>&1; then
  "$real_mv" "$@" || exit 1
else
  python3 - "$5" "$6" <<'PYTHON' || exit 1
import ctypes, os, sys
a, b = map(os.fsencode, sys.argv[1:])
sys.exit(ctypes.CDLL(None).renameat2(-100, a, -100, b, 2) != 0)
PYTHON
fi
touch "$XDG_DATA_HOME/exchanged"
SHIM
  chmod +x "$root/exchange/mv"
  PATH="$root/exchange:$PATH" timeout 10 bash "$root/second/relay-native/install.sh" --no-open >/dev/null
  [ -f "$XDG_DATA_HOME/exchanged" ] || fail 'atomic exchange skipped'
  [ "$("$destination/Relay")" = 2.0.0 ] || fail 'read-only upgrade'
  [ "$("$XDG_DATA_HOME"/relay-native.previous-*/Relay)" = 0.6.4 ] || fail 'read-only backup'
)
fi

# Simulate a host without directory exchange, first with a failed publication.
(
  export XDG_DATA_HOME="$root/fallback data"
  destination="$XDG_DATA_HOME/relay-native"
  payload "$destination" 0.6.4
  : > "$destination/lib/libc.so.6"
  mkdir "$root/no-exchange"
  real_mv=$(command -v mv)
  export real_mv
  printf '#!/bin/sh\nexit 1\n' > "$root/no-exchange/python3"
  cat > "$root/no-exchange/mv" <<'SHIM'
#!/bin/sh
[ "$1" != -T ] || shift
[ "$1" != --exchange ] || exit 1
case "$1" in
  */.relay-native-install.*/relay-native)
    if [ "${FAIL_PUBLISH:-}" = 1 ] && [ "$2" = "$XDG_DATA_HOME/relay-native" ]; then exit 1; fi ;;
esac
exec "$real_mv" "$@"
SHIM
  chmod +x "$root/no-exchange/"*
  export PATH="$root/no-exchange:$PATH"
  if FAIL_PUBLISH=1 bash "$root/second/relay-native/install.sh" --no-open >/dev/null 2>&1; then fail 'failed rename ignored'; fi
  [ "$("$destination/Relay")" = 0.6.4 ] && [ -f "$destination/lib/libc.so.6" ] || fail 'upgrade rollback'
  bash "$root/second/relay-native/install.sh" --no-open >/dev/null
  [ "$("$destination/Relay")" = 2.0.0 ] && [ ! -e "$destination/lib/libc.so.6" ] || fail 'fallback upgrade'
)

# A folder that is not Relay's is refused and left alone.
export XDG_DATA_HOME="$root/other"
mkdir -p "$XDG_DATA_HOME/relay-native"
echo keep > "$XDG_DATA_HOME/relay-native/notes.txt"
if bash "$root/second/relay-native/install.sh" --no-open >/dev/null 2>&1; then fail 'unrelated folder accepted'; fi
[ "$(cat "$XDG_DATA_HOME/relay-native/notes.txt")" = keep ] || fail 'unrelated folder changed'
[ ! -e "$XDG_DATA_HOME/applications" ] || fail 'menu entry written after a refusal'

# So is a symbolic link, a running Relay, and a folder that is not a payload.
export XDG_DATA_HOME="$root/linked"
mkdir -p "$XDG_DATA_HOME"
ln -s "$destination" "$XDG_DATA_HOME/relay-native"
if bash "$root/second/relay-native/install.sh" --no-open >/dev/null 2>&1; then fail 'symbolic link accepted'; fi
export XDG_DATA_HOME="$root/running"
printf '#!/bin/sh\nexit 0\n' > "$root/bin/pgrep"
if bash "$root/second/relay-native/install.sh" --no-open >/dev/null 2>&1; then fail 'installed over a running Relay'; fi
[ ! -e "$XDG_DATA_HOME/relay-native" ] || fail 'running Relay was replaced'
printf '#!/bin/sh\nexit 1\n' > "$root/bin/pgrep"
mkdir "$root/empty"
cp "$script" "$root/empty/install.sh"
if bash "$root/empty/install.sh" --no-open >/dev/null 2>&1; then fail 'non-payload folder accepted'; fi
echo 'Linux installer safety checks passed.'
