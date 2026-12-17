# ubinder-android: Unprivileged, Binderless, KVM-less ARM64 Android 14 Sandbox

Proof-of-concept demonstrating full Android 14 (`redroid/redroid:14.0.0_64only-latest`) booting to
`sys.boot_completed=1` and rendering real Android GUI apps (`SettingsHomepageActivity`, 1080x1920)
inside a standard unprivileged Linux ARM64 container (`CapEff: 00000000a80425fb`, no `--privileged`,
no `/dev/kvm`, no host `/dev/binder`, no host `/dev/ashmem`, no host eBPF).

## Components
- `ubinderd` (`/tmp/ubinder-android/src/binderd.cpp` in DevPod `p-caut`):
  Static ARM64 C++17 userspace Binder broker listening on `/dev/shm/ubinder/{binder,hwbinder,vndbinder}.sock`.
  Implements 64-bit Binder protocol (`BINDER_CURRENT_PROTOCOL_VERSION=8`), per-process `memfd_create`
  zero-copy transaction ring buffers, `BINDER_TYPE_BINDER`/`HANDLE`/`FD`/`PTR`/`FDA` translation with
  `SCM_RIGHTS` FD passing, `BR_INCREFS`/`BR_ACQUIRE` lifetime notifications, `BR_SPAWN_LOOPER`,
  `BR_DEAD_BINDER`/`BR_DEAD_REPLY`, re-entrant sync transaction stacks, and per-node `async_todo` ordering.
- `libubinder.so` (`/tmp/ubinder-android/src/libubinder.c`):
  69 KB Bionic-native `LD_PRELOAD` shim (zero glibc deps, `LIBC` version script) intercepting
  `/dev/binder*` (`open`/`ioctl`/`mmap`/`close`/`fcntl`), plus minimal unprivileged container shims
  (`mount`/`umount`/`unshare`/`capset`/`capget(CAP_BLOCK_SUSPEND)`/`setpriority`/`fsetxattr(security.selinux)`/
  `timerfd_create(CLOCK_*_ALARM)`/`symlink(/data/user/)`/in-memory `syscall(__NR_bpf)` map metadata).
- `ubinder-netd` (`/tmp/ubinder-android/src/ubinder_netd.c`):
  68 KB `libbinder_ndk` stub registering `netd`, `dnsresolver`, `media.audio_policy`, and
  `media.audio_flinger` so `system_server` boots cleanly without `CAP_NET_ADMIN` or audio hardware.
- `fix_etc` + `ubinder-entrypoint` + `rc-overlay.tar.gz`:
  Flattens `/system/apex/*` into `/apex/*` (mapping `com.android.vndk.current` -> `com.android.vndk.v34`)
  with a generated `/apex/apex-info-list.xml` so `linkerconfig` links all APEXes natively, strips
  unsupported capabilities/negative priorities from `.rc` files, and launches `ubinderd` + `/system/bin/init second_stage`.

## Verified Results (Apple Container, Linux 6.18.56 aarch64, unprivileged, 4 vCPU / 4 GiB)
- `CapEff` / `CapBnd`: `00000000a80425fb` (default unprivileged containerd set)
- `/dev/kvm`: absent; `/dev/binderfs`: absent
- Boot: `sys.boot_completed=1`, `dev.bootcomplete=1` (~45-50s cold boot on 4 vCPU)
- Services: 224 Android 14 Binder services live (`servicemanager`, `hwservicemanager`, `keystore2`,
  `vold`, `installd`, `surfaceflinger`, `hwcomposer@2.1`, `adbd` on `:5555`, `logd`, `zygote64`, `system_server`)
- Apps & UI: `com.android.systemui`, `com.android.permissioncontroller`, `webview_zygote`,
  `com.android.settings` launched via `am start -W` (`Status: ok`), 1080x1920 PNG captured via `screencap`
  (`/tmp/ubinder-screen.png`), 113 packages listed via `pm list packages`
- Memory footprint: ~1.7 GiB total container RAM (supports 4-8+ concurrent sandboxes on a 64 GiB Graviton4 node)
