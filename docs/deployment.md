# Build & Deployment Guide

## Prerequisites

- A rooted **LG webOS TV** (SSH access as `root`, [webOS Homebrew Channel](https://github.com/webosbrew/webos-homebrew-channel) installed). See the [LG webOS Rooting Guide](https://tv.slada.sk/guides/rooting-guide).
- Verified target: **LG OLED42C3PJA** (webOS 11.2, kernel `6.12.44-352`).
- Build host (macOS or Linux) with:
  - **Docker** (with `linux/arm64` support) for building static ARM64 `mirakc`
  - **[Zig](https://ziglang.org/)** (`zig cc`) for cross-compiling the ARM32 C helpers

---

## 1. Build Binaries

From the repository root:

```sh
# 1) Build static ARM64 mirakc (+ strings.yml) into ./bin/
./scripts/build-mirakc-arm64.sh

# 2) Build ARM32 hardware OP-TEE ACAS descrambling daemon
make -C src/lg-acas-dec

# 3) Build ARM32 2K MPEG-TS capture helper
make -C src/lg-isdb2k
```

Verify output architectures:
- `bin/mirakc`: `ELF 64-bit LSB executable, ARM aarch64, statically linked`
- `src/lg-acas-dec/lg-acas-dec`: `ELF 32-bit LSB executable, ARM, EABI5, dynamically linked`
- `src/lg-isdb2k/lg-isdb2k`: `ELF 32-bit LSB executable, ARM, EABI5, dynamically linked`

---

## 2. Deploy to the LG TV

Set `TV_HOST=root@<TV_IP>` and create the runtime directories:

```sh
TV_HOST=root@<TV_IP>

ssh "$TV_HOST" 'mkdir -p /media/developer/mirakc-webos-arm64/epg \
    /media/developer/lg-4k-tuner \
    /var/lib/webosbrew/mirakc-systemd \
    /var/lib/webosbrew/init.d'
```

Copy binaries, scripts, systemd units, and configuration:

```sh
# Binaries & resources
scp bin/mirakc bin/strings.yml src/lg-isdb2k/lg-isdb2k scripts/tune-webos \
    "$TV_HOST:/media/developer/mirakc-webos-arm64/"
scp src/lg-acas-dec/lg-acas-dec "$TV_HOST:/media/developer/lg-4k-tuner/"

# Edit config/mirakc-webos.example.yml for your region's GR frequencies first, then copy:
scp config/mirakc-webos.example.yml \
    "$TV_HOST:/media/developer/mirakc-webos-arm64/mirakc-unified.yml"

# systemd units, iepg stub & helper scripts
scp systemd/lgtv-tuner-prepare.service \
    systemd/lgtv-iepg-stub.service \
    systemd/lg-acas-dec.service \
    systemd/mirakc-webos.service \
    scripts/prepare-tuners \
    scripts/iepg-stub.js \
    scripts/wait-acas \
    config/com.webos.service.iepg.stub.json \
    "$TV_HOST:/var/lib/webosbrew/mirakc-systemd/"

# Homebrew Channel boot hook
scp scripts/60-mirakc-systemd "$TV_HOST:/var/lib/webosbrew/init.d/60-mirakc-systemd"

# Permissions
ssh "$TV_HOST" 'chmod +x \
    /media/developer/mirakc-webos-arm64/mirakc \
    /media/developer/mirakc-webos-arm64/lg-isdb2k \
    /media/developer/mirakc-webos-arm64/tune-webos \
    /media/developer/lg-4k-tuner/lg-acas-dec \
    /var/lib/webosbrew/mirakc-systemd/prepare-tuners \
    /var/lib/webosbrew/mirakc-systemd/iepg-stub.js \
    /var/lib/webosbrew/mirakc-systemd/wait-acas \
    /var/lib/webosbrew/init.d/60-mirakc-systemd'
```

---

## 3. Start & Verify on the TV

Run the boot hook manually to register the units in `/run/systemd/system` and start the stack:

```sh
ssh "$TV_HOST" '/var/lib/webosbrew/init.d/60-mirakc-systemd'
ssh "$TV_HOST" 'systemctl status lgtv-tuner-prepare.service lgtv-iepg-stub.service lg-acas-dec.service mirakc-webos.service'
```

Check logs (webOS masks `journald`, so units append to `/tmp/*.log`):

```sh
ssh "$TV_HOST" 'tail -n 30 /tmp/mirakc-webos-acas-systemd.log /tmp/mirakc-webos-iepg-stub.log /tmp/mirakc-webos-systemd.log'
```

Smoke-test streaming from your workstation or upstream server:

```sh
# BS4K (cleartext MMT/TLV)
curl -fsS --max-time 5 "http://<TV_IP>:40774/api/channels/BS4K/BS17_0/stream" | wc -c

# Terrestrial GR (scrambled MPEG-TS)
curl -fsS --max-time 5 "http://<TV_IP>:40774/api/channels/GR/27/stream?decode=0" | wc -c
```

---

## 4. Upstream `mirakc` Integration

1. Build your upstream `mirakc` (e.g. x86_64 Docker container) from `makeding/mirakc` (`5c2a470`) with `patches/mirakc-webos-lg.patch` applied so it supports both `tuner-limits` and BS4K-first resilient EPG collection.
2. Add the LG tuner definitions and BS4K channels from [config/mirakc-upstream.example.yml](../config/mirakc-upstream.example.yml), placing them after any local USB/PCIe tuners (such as PX-W3U4).
3. Ensure `recisdb` and a PC/SC B-CAS reader (`pcscd`) are available in the upstream container for GR/BS/CS descrambling; BS4K streams are already descrambled on the TV and pass through directly.

---

## 5. Rollback / Restoring Stock Live TV

To stop the tuner stack, unmask `legacy-broadcast.sh`, remove the `iepg` stub role, and re-enable LG's built-in Live TV services:

```sh
ssh "$TV_HOST" 'systemctl stop mirakc-webos.service lg-acas-dec.service lgtv-iepg-stub.service lgtv-tuner-prepare.service && \
    umount /etc/systemd/system/scripts/legacy-broadcast.sh 2>/dev/null || true; \
    rm -f /var/luna-service2-dev/roles.d/com.webos.service.iepg.stub.json && \
    /usr/sbin/ls-control scan-services && \
    systemctl start utp.service bam.service iepg.service legacy-broadcast.service'
```

To disable auto-start across reboots, remove `/var/lib/webosbrew/init.d/60-mirakc-systemd`.
