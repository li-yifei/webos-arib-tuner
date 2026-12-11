# webos-arib-tuner

Turn a rooted **Japanese LG webOS TV** (verified on **OLED42C3PJA**, webOS 11.2 / Linux 6.12) into a headless **4K (BS4K / ISDB-S3)** and **2K (GR / BS / CS)** broadcast tuner server for [`mirakc`](https://github.com/mirakc/mirakc), with **on-device hardware OP-TEE ACAS descrambling** for BS4K — no external ACAS master keys required.

> **Region / Standard Notice (Japan ARIB Only)**: This project targets **Japanese ARIB broadcast standards only** (ISDB-T, ISDB-S, ISDB-S3 / MMT-TLV, ACAS, B-CAS) and Japanese-market LG TV hardware/firmware. It is **not** applicable to DVB (Europe/Asia/Oceania), ATSC (North America/Korea), or DTMB (China) models from other regions.

## Highlights

- **Native 4K (ISDB-S3 MMT/TLV) capture** via LG's vendor DVB `frontend` + `delivery` ioctls, integrated directly into a patched static ARM64 `mirakc` binary.
- **Hardware OP-TEE ACAS descrambling (`lg-acas-dec`)**: persistent dual-slot ARM32 daemon bridging `/dev/dvb/adapter0/acas0` and `libhal_lg115x.so.2` (`HAL_ACAS_LIB_*`) over a Unix socket. Supports **2 concurrent BS4K streams** with automatic KCL recovery.
- **2K (ISDB-T / ISDB-S / 110° CS) capture (`lg-isdb2k`)**: ARM32 helper using `HAL_PVR_*` download slots, dynamic PAT/CAT/PMT/CA PID filtering, and 192-byte DVR frame stripping. Outputs raw MPEG-TS for host-side B-CAS descrambling (`recisdb` + PC/SC).
- **Fair 3-tuner pool scheduling**: all three physical frontends are pooled under a single `mirakc` instance (`mirakc-webos.service`). A `tuner-limits` patch enforces the TV's 2-PVR-channel hardware limit, allowing **2× BS4K + 1× 2K** or **1× BS4K + 2× 2K** simultaneously.
- **On-demand hardware usage**: frontends stay closed when idle; EPG jobs are disabled on the TV and delegated to an upstream `mirakc` host (which also gets a BS4K-first resilient EPG collection patch).
- **Supervised via systemd**: boots cleanly via webOS Homebrew Channel's `init.d` hook with automatic restart and surgical broadcast teardown that keeps HDMI external inputs (`utp.extinputs`) and the remote's Quick Input Picker (`iepg` stub) working normally.

## Architecture

```mermaid
flowchart LR
    subgraph TV["LG OLED42C3PJA (AArch64 kernel / ARM32 webOS userspace)"]
        FE0["frontend0 / delivery0"] --> M["mirakc (ARM64 static)\n:40774"]
        FE2["frontend2 / delivery1"] --> M
        FE1["frontend1 / demux1 / dvr1"] --> H2K["lg-isdb2k (ARM32)\nHAL_PVR + PID filter"]
        FE0 -. "2K fallback" .-> H2K
        FE2 -. "2K fallback" .-> H2K
        H2K --> M
        M <-->|"Unix socket\n/tmp/lg-acas-dec.sock"| ACAS["lg-acas-dec (ARM32)\nacas0 SCI + OP-TEE HAL\n(2 slots)"]
    end

    subgraph Host["Upstream Server (e.g. x86_64 Linux)"]
        M -->|"BS4K: cleartext MMT/TLV"| UM["mirakc (upstream)"]
        M -->|"GR/BS/CS: scrambled TS"| REC["recisdb decode\n(PC/SC B-CAS)"] --> UM
        UM --> Client["KonomiTV / HonomiTV / Plex / etc."]
    end
```

## Hardware Mapping (OLED42C3PJA)

| Physical Frontend | BS4K (ISDB-S3 TLV) | 2K (GR / BS / CS MPEG-TS) | ACAS Slot |
| --- | --- | --- | --- |
| `frontend0` | `delivery0` (external port 0, parallel) | `demux0` → `dvr0` (PVR slot 0) | Slot 0 |
| `frontend1` | — (2K only) | `demux1` → `dvr1` (PVR slot 1, serial port 2) | — |
| `frontend2` | `delivery1` (external port 1, parallel) | `demux2` → `dvr2` (PVR slot 2) | Slot 1 |

> **Hardware constraint**: LG's PVR driver exposes 2 hardware download channels. You can run up to **2× BS4K + 1× 2K** or **1× BS4K + 2× 2K** distinct multiplexes concurrently (multiple clients watching the same multiplex share a single tuner).

> **Model note**: Device mappings and vendor ioctl numbers were verified on **LG OLED42C3PJA** (webOS 11.2, kernel `6.12.44-352`). Other webOS generations (C1/C2/C4/G-series) may use different frontend/delivery indices or HAL library names.

## Measured Load on OLED42C3PJA

- **1× BS4K live stream (~34.8 Mbps over Wi-Fi)**:
  - Overall CPU average: **16.5%** (`lg-acas-dec`: ~15.4% of 1 core; `mirakc` + tuner child: ~6.1% of 1 core)
  - Available RAM: **~660 MiB** (no swap activity; `lg-acas-dec` ~5.8 MiB RSS)
- **2× BS4K live streams simultaneously (~34–35 Mbps each)**:
  - Overall CPU idle: **~76.4%** (hardware OP-TEE descrambling keeps CPU usage low)
- **Idle**: 0 open frontend handles, ~0% CPU.

## Repository Layout

```text
├── docs/
│   ├── architecture.md          # Reverse-engineering notes: ioctls, OP-TEE ACAS, PVR HAL, mirakc patches
│   └── deployment.md            # Build, deploy, systemd setup, and upstream mirakc integration
├── src/
│   ├── lg-acas-dec/             # ARM32 persistent dual-slot hardware ACAS descrambling daemon
│   └── lg-isdb2k/               # ARM32 ISDB-T / ISDB-S / CS MPEG-TS capture helper
├── patches/
│   └── mirakc-webos-lg.patch    # Patch against makeding/mirakc (tlv @ 5c2a470)
├── scripts/
│   ├── build-mirakc-arm64.sh    # Reproducible Docker build for static ARM64 mirakc
│   ├── prepare-tuners           # Masks legacy-broadcast-arib & frees DVB nodes while keeping HDMI alive
│   ├── iepg-stub.js             # Lightweight com.webos.service.iepg responder for Quick Input Picker
│   ├── tune-webos               # Unified tuner dispatch wrapper for mirakc
│   ├── wait-acas                # Socket readiness check for systemd
│   └── 60-mirakc-systemd        # webOS Homebrew Channel init.d boot hook
├── systemd/                     # systemd unit files for webOS (prepare, iepg-stub, acas, mirakc)
└── config/                      # Sanitized mirakc example configs & LS2 dev role for iepg-stub
```

## Quick Start

> **Rooting prerequisite**: Your LG webOS TV must be rooted with SSH access enabled. See the [LG webOS Rooting Guide](https://tv.slada.sk/guides/rooting-guide).

1. **Build the binaries** (requires Docker + [`zig`](https://ziglang.org/) on your build host):
   ```sh
   ./scripts/build-mirakc-arm64.sh
   make -C src/lg-acas-dec
   make -C src/lg-isdb2k
   ```
2. **Deploy to a rooted LG TV** and register the systemd units — see [docs/deployment.md](docs/deployment.md).
3. **Connect an upstream `mirakc` server** using [config/mirakc-upstream.example.yml](config/mirakc-upstream.example.yml).

## Credits & Upstream Projects

- [`mirakc`](https://github.com/mirakc/mirakc) and [`makeding/mirakc`](https://github.com/makeding/mirakc) (`tlv` branch) + [`makeding/libaribtlv`](https://github.com/makeding/libaribtlv) for ISDB-S3 MMT/TLV support.
- [webOS Homebrew Channel](https://github.com/webosbrew/webos-homebrew-channel) for root access and `init.d` boot hooks.

## Disclaimer

This project is intended for personal, lawful reception of broadcasts you are authorized to watch on hardware you own. No proprietary LG libraries, firmware, or cryptographic keys are included in this repository. Use at your own risk; stopping the stock webOS broadcast stack disables the TV's built-in Live TV app while active.

## License

[MIT](LICENSE)
