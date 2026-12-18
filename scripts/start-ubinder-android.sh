#!/usr/bin/env bash
# Boot full Android 14 ARM64 inside an unprivileged Linux ARM64 container
# (no KVM, no host Binder, no host ashmem, no --privileged, no CAP_SYS_ADMIN).
#
# Designed to run directly inside an ephemeral Ubuntu/Debian ARM64 CI pod
# (such as Buildkite's wallet-16cpu-arm64-tooling).
set -euo pipefail

UBINDER_VERSION="${UBINDER_VERSION:-v0.1.0}"
UBINDER_RELEASE_URL="${UBINDER_RELEASE_URL:-https://github.com/tian000/ubinder-android/releases/download/${UBINDER_VERSION}/ubinder-android-arm64.tar.gz}"
REDROID_REPO="${REDROID_REPO:-redroid/redroid}"
REDROID_TAG="${REDROID_TAG:-14.0.0_64only-latest}"
REDROID_LAYER_SHA256="${REDROID_LAYER_SHA256:-bbb77fa6888e49ec242c8d72b9d017fdd9a365f5f59bc1589b999a48e9d8abe0}"
BOOT_TIMEOUT_SECONDS="${BOOT_TIMEOUT_SECONDS:-120}"
WORK_DIR="${UBINDER_WORK_DIR:-/tmp/ubinder-setup}"

mkdir -p "$WORK_DIR"

echo "--- :android: Downloading ubinder-android (${UBINDER_VERSION})"
curl -fsSL --retry 3 --retry-delay 2 "$UBINDER_RELEASE_URL" -o "$WORK_DIR/ubinder-android-arm64.tar.gz"
mkdir -p "$WORK_DIR/ubinder"
tar -xzf "$WORK_DIR/ubinder-android-arm64.tar.gz" -C "$WORK_DIR/ubinder"

echo "--- :package: Fetching ${REDROID_REPO}:${REDROID_TAG} (arm64) rootfs"
TOKEN=$(curl -fsSL "https://auth.docker.io/token?service=registry.docker.io&scope=repository:${REDROID_REPO}:pull" | node -e 'const d = JSON.parse(require("fs").readFileSync(0,"utf8")); console.log(d.token);')
ARM64_DIGEST=$(curl -fsSL \
  -H "Authorization: Bearer ${TOKEN}" \
  -H "Accept: application/vnd.docker.distribution.manifest.list.v2+json, application/vnd.oci.image.index.v1+json" \
  "https://registry-1.docker.io/v2/${REDROID_REPO}/manifests/${REDROID_TAG}" \
  | node -e 'const d = JSON.parse(require("fs").readFileSync(0,"utf8")); console.log(d.manifests.find(m => m.platform?.architecture === "arm64").digest);')
LAYER_DIGEST=$(curl -fsSL \
  -H "Authorization: Bearer ${TOKEN}" \
  -H "Accept: application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json" \
  "https://registry-1.docker.io/v2/${REDROID_REPO}/manifests/${ARM64_DIGEST}" \
  | node -e 'const d = JSON.parse(require("fs").readFileSync(0,"utf8")); console.log(d.layers[0].digest);')

curl -fsSL --retry 3 --retry-delay 2 \
  -H "Authorization: Bearer ${TOKEN}" \
  "https://registry-1.docker.io/v2/${REDROID_REPO}/blobs/${LAYER_DIGEST}" \
  -o "$WORK_DIR/redroid-arm64.tar.gz"
if [ -n "$REDROID_LAYER_SHA256" ]; then echo "$REDROID_LAYER_SHA256  $WORK_DIR/redroid-arm64.tar.gz" | sha256sum -c -; fi

echo "--- :wrench: Overlaying Android 14 rootfs onto / (preserving host /usr, /bin, /lib, /etc, /dev, /proc, /sys)"
# Extract only Android-specific top-level directories/files that do not collide with Ubuntu/Debian
tar -xzf "$WORK_DIR/redroid-arm64.tar.gz" -C / \
  --exclude='./dev' --exclude='./dev/*' \
  --exclude='./proc' --exclude='./proc/*' \
  --exclude='./sys' --exclude='./sys/*' \
  --exclude='./etc' --exclude='./etc/*' \
  --exclude='./bin' --exclude='./bin/*' \
  --exclude='./lib' --exclude='./lib/*' \
  --exclude='./lib64' --exclude='./lib64/*' \
  --exclude='./sbin' --exclude='./sbin/*' \
  --exclude='./usr' --exclude='./usr/*' \
  --exclude='./var' --exclude='./var/*' \
  --exclude='./tmp' --exclude='./tmp/*' \
  --exclude='./root' --exclude='./root/*' \
  --exclude='./home' --exclude='./home/*' \
  --exclude='./run' --exclude='./run/*' \
  --exclude='./opt' --exclude='./opt/*' \
  2>/dev/null || true
rm -f "$WORK_DIR/redroid-arm64.tar.gz"

# Install ubinder binaries + rc overlay
install -m 0755 "$WORK_DIR/ubinder/ubinderd" /system/bin/ubinderd
install -m 0755 "$WORK_DIR/ubinder/ubinder-netd" /system/bin/ubinder-netd
[ -f "$WORK_DIR/ubinder/ubinder-lmkd" ] && install -m 0755 "$WORK_DIR/ubinder/ubinder-lmkd" /system/bin/ubinder-lmkd || true
[ -f "$WORK_DIR/ubinder/ubinder-dnsproxyd" ] && install -m 0755 "$WORK_DIR/ubinder/ubinder-dnsproxyd" /usr/local/bin/ubinder-dnsproxyd || true
install -m 0755 "$WORK_DIR/ubinder/ubinder-entrypoint" /system/bin/ubinder-entrypoint
install -m 0644 "$WORK_DIR/ubinder/libubinder.so" /system/lib64/libubinder.so
install -m 0644 "$WORK_DIR/ubinder/libubinder.so" /vendor/lib64/libubinder.so
tar -xzf "$WORK_DIR/ubinder/rc-overlay.tar.gz" -C /

# Link non-conflicting Android /system/etc/* entries into /etc/ and copy cgroups/task_profiles as real files
cp -f /system/etc/cgroups.json /etc/cgroups.json
cp -f /system/etc/task_profiles.json /etc/task_profiles.json
for item in /system/etc/*; do
  name="$(basename "$item")"
  if [ ! -e "/etc/$name" ] && [ ! -L "/etc/$name" ]; then
    ln -s "$item" "/etc/$name"
  elif [ -d "$item" ] && [ -d "/etc/$name" ]; then
    for sub in "$item"/*; do
      [ -e "$sub" ] || continue
      sname="$(basename "$sub")"
      if [ ! -e "/etc/$name/$sname" ] && [ ! -L "/etc/$name/$sname" ]; then
        ln -s "$sub" "/etc/$name/$sname"
      fi
    done
  fi
done

# Populate /apex/* as real directories + generate /apex/apex-info-list.xml for linkerconfig
mkdir -p /apex
{
  echo '<?xml version="1.0" encoding="utf-8"?>'
  echo '<apex-info-list>'
  for src_dir in /system/apex /system_ext/apex /vendor/apex; do
    [ -d "$src_dir" ] || continue
    for entry in "$src_dir"/*; do
      [ -d "$entry" ] || continue
      ename="$(basename "$entry")"
      mname="$ename"
      if [ "$ename" = "com.android.vndk.current" ]; then
        mname="com.android.vndk.v34"
      fi
      rm -rf "/apex/$mname"
      cp -a "$entry" "/apex/$mname"
      mkdir -p "/apex/$mname/lib64"
      cp -f /system/lib64/libubinder.so "/apex/$mname/lib64/libubinder.so"
      echo "  <apex-info moduleName=\"$mname\" modulePath=\"$entry\" preinstalledModulePath=\"$entry\" versionCode=\"1\" versionName=\"1\" isFactory=\"true\" isActive=\"true\" lastUpdateMillis=\"0\" provideSharedApexLibs=\"false\"></apex-info>"
    done
  done
  echo '</apex-info-list>'
} > /apex/apex-info-list.xml
chmod 0644 /apex/apex-info-list.xml
cp -f /system/lib64/libubinder.so /apex/com.android.runtime/lib64/bionic/libubinder.so

# Ensure /bin/sh & /bin/rm exist for redroid.common.rc (already present on Ubuntu)
echo "--- :rocket: Booting ubinder-android (Android 14 ARM64, unprivileged, no KVM, no host binder)"
(cd / && exec setsid /system/bin/ubinder-entrypoint) > "$WORK_DIR/entrypoint.log" 2>&1 &
UBINDER_PID=$!

START_TS=$(date +%s)
BOOTED=0
for _ in $(seq 1 "$BOOT_TIMEOUT_SECONDS"); do
  if [ "$(/system/bin/getprop sys.boot_completed 2>/dev/null || true)" = "1" ]; then
    BOOTED=1
    break
  fi
  sleep 1
done
END_TS=$(date +%s)

if [ "$BOOTED" != "1" ]; then
  echo "ERROR: ubinder-android did not reach sys.boot_completed=1 within ${BOOT_TIMEOUT_SECONDS}s" >&2
  echo "=== abort.log ===" >&2
  cat /dev/shm/ubinder/abort.log 2>/dev/null | head -n 30 >&2 || true
  echo "=== binderd.log ===" >&2
  tail -n 25 /dev/shm/ubinder/binderd.log 2>/dev/null >&2 || true
  echo "=== Exit zygote / Watchdog / Fatal signal / system_server crashes ===" >&2
  /system/bin/logcat -d 2>/dev/null | grep -E "Exit zygote|Watchdog|FATAL EXCEPTION IN SYSTEM PROCESS|Fatal signal.*system_server|JNI FatalError|Abort message" | head -n 30 >&2 || true
  echo "=== Context BEFORE Fatal signal 6 (SIGABRT) in system_server ===" >&2
  /system/bin/logcat -d 2>/dev/null | grep -B 20 -A 2 "Fatal signal 6 (SIGABRT).*system_server" | head -n 30 >&2 || true
  echo "=== Any F (Fatal) lines in logcat ===" >&2
  /system/bin/logcat -d 2>/dev/null | grep " F " | head -n 25 >&2 || true
  echo "=== dumpsys window / user ===" >&2
  LD_PRELOAD=libubinder.so /system/bin/dumpsys window 2>/dev/null | grep -iE "mSystemReady|mSystemBooted|mDisplayEnabled|mCurrentFocus" | head -n 8 >&2 || true
  LD_PRELOAD=libubinder.so /system/bin/dumpsys user 2>/dev/null | grep -E "State:|Unlock time:" | head -n 4 >&2 || true
  echo "=== service count: $(LD_PRELOAD=libubinder.so /system/bin/service list 2>/dev/null | wc -l) ===" >&2
  exit 1
fi

echo "ubinder-android booted to sys.boot_completed=1 in $((END_TS - START_TS))s (init pid=${UBINDER_PID})"
if [ -x /usr/local/bin/ubinder-dnsproxyd ]; then /usr/local/bin/ubinder-dnsproxyd >/dev/null 2>&1 & fi

# Install adb if not present (Ubuntu/Debian ARM64)
if ! command -v adb >/dev/null 2>&1; then
  echo "--- :wrench: Installing adb (arm64)"
  DEBIAN_FRONTEND=noninteractive apt-get update -qq >/dev/null
  DEBIAN_FRONTEND=noninteractive apt-get install -y -qq adb >/dev/null
fi

# Connect adb over TCP loopback to adbd (:5555)
adb start-server >/dev/null 2>&1 || true
for _ in $(seq 1 15); do
  adb connect 127.0.0.1:5555 >/dev/null 2>&1 || true
  if adb -s 127.0.0.1:5555 get-state 2>/dev/null | grep -qx "device"; then
    break
  fi
  sleep 1
done

adb devices -l
echo "adb shell getprop sys.boot_completed = $(adb -s 127.0.0.1:5555 shell getprop sys.boot_completed | tr -d '\r')"
