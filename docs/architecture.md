# Technical Architecture & Reverse-Engineering Notes

This document summarizes the kernel interfaces, vendor HAL calls, and `mirakc` modifications discovered and verified on an **LG OLED42C3PJA** running webOS 11.2 (Linux `6.12.44-352`, AArch64 kernel with 32-bit ARM EABI userspace).

---

## 1. Mixed-Architecture Execution Model

LG's webOS runs an **AArch64 kernel** with a **32-bit ARM (`arm-linux-gnueabi`) userspace**:

- Vendor shared libraries (`libhal_lg115x.so.2`, OP-TEE client libraries) are 32-bit ARM ELF binaries.
- Because the kernel is 64-bit, a **static `aarch64-unknown-linux-musl` binary** (`mirakc`) runs natively alongside 32-bit ARM helpers (`lg-acas-dec` and `lg-isdb2k`) without needing any 64-bit libc or graphics stack on the TV.
- Both C helpers are cross-compiled with `zig cc -target arm-linux-gnueabi.2.28` and dynamically load `libhal_lg115x.so.2` via `dlopen` at runtime.

---

## 2. Stock Broadcast Stack Ownership & System UI Coexistence

On boot, Japanese webOS starts four broadcast-related services (`utp.service`, `bam.service`, `iepg.service`, and `legacy-broadcast.service`). Stopping all four blindly frees `/dev/dvb/adapter0/*`, but breaks non-broadcast TV features because webOS couples external HDMI input state and the remote's input-source overlay to parts of that stack:

| Component | Holds `/dev/dvb/adapter0/*`? | Coupling to Non-Broadcast TV Features | Strategy |
| --- | --- | --- | --- |
| `legacy-broadcast-arib` | **Yes** (`frontend0–2`, `demux0`, `acas0` exclusively) | Spawned on demand by `ls-hubd` (`Type=dynamic`, `/etc/systemd/system/scripts/legacy-broadcast.sh`) | **Mask launcher script via runtime `mount --bind` and terminate daemon** |
| `bam.service` | No | Stock Live TV app lifecycle only | **Stop** |
| `utp.service` (`utp-arib`) | **No** (0 `/dev/dvb` fds) | Provides `com.webos.service.utp.extinputs` (`getSignalState`), required by `com.webos.app.hdmi*` to unmute `videooutputd` after app switches or sleep/wake | **Keep running** |
| `iepg.service` (`iepg`) | **No** (0 `/dev/dvb` fds) | Flutter Quick Input Picker (`com.webos.app.quickinputpicker`) blocks UI rendering on `luna://com.webos.service.iepg/getChannelList` | **Stop stock daemon; replace with `lgtv-iepg-stub.service`** |

### Three Interlocking Pitfalls & How `prepare-tuners` Solves Them

1. **Stopping `utp.service` causes HDMI black screens after app switches or sleep/wake**:
   - Even though HDMI physical link training and HDCP 2.2 succeed (`3840x2160@120Hz`), `com.webos.app.hdmi*` (`inputcommon`) logs `com.webos.service.utp.extinputs is not running` and leaves `videooutput`'s `MAIN` sink stuck at `"muted": true`. Keeping `utp.service` active preserves HDMI switching and wake recovery without touching `/dev/dvb`.
2. **Keeping `utp.service` causes `ls-hubd` to respawn `legacy-broadcast-arib`**:
   - `com.webos.service.legacybroadcast-arib.service` is registered in LS2 as `Type=dynamic`. Whenever `utp-arib` probes `com.webos.service.legacybroadcast.*`, `ls-hubd` executes `/etc/systemd/system/scripts/legacy-broadcast.sh`, which respawns `/usr/sbin/legacy-broadcast-arib` and steals back `frontend0–2` and `acas0`.
   - `scripts/prepare-tuners` bind-mounts a read-only-safe `/tmp/noop-legacy-broadcast.sh` (`exit 0`) over `/etc/systemd/system/scripts/legacy-broadcast.sh` before killing `legacy-broadcast-arib`, preventing respawns until reboot or manual unmount. It also ignores existing `mirakc` / `lg-isdb2k` PIDs in `fuser` checks so re-runs remain idempotent during active streams.
3. **Masking `legacy-broadcast-arib` (or stopping `iepg.service`) stalls the remote's Input Source overlay**:
   - `ls-monitor` traces show `com.webos.app.quickinputpicker` calls `luna://com.webos.service.iepg/getChannelList` at startup and waits for a reply before painting its transparent Flutter overlay. If `iepg.service` is stopped, LS2 stalls waiting for the static service; if stock `iepg` stays up without `legacy-broadcast-arib`, it queues `getChannelList` forever waiting for initial broadcast channel sync.
   - `scripts/iepg-stub.js` (`systemd/lgtv-iepg-stub.service`), authorized via `/var/luna-service2-dev/roles.d/com.webos.service.iepg.stub.json` on the TV's built-in `/usr/bin/node` + `webos-service`, claims `com.webos.service.iepg` (`idleTimeout = 0`) and immediately returns an empty channel list (~3 ms) while holding zero `/dev/dvb` handles.

---

## 3. BS4K (ISDB-S3 MMT/TLV) Tuning & Capture

Implemented directly inside `mirakc` (`mirakc/src/isdbs3/lg.rs` via `patches/mirakc-webos-lg.patch`).

### 3.1 Frontend Tuning (`FE_SET_PROPERTY`)

LG's `lg1k-te` / Sony CXD2878 DVB driver requires vendor-specific `dtv_property` commands alongside standard Linux DVB properties:

1. Enable LNB power via `FE_SET_VOLTAGE` (`0x6f43`, `SEC_VOLTAGE_13`).
2. Issue `FE_SET_PROPERTY` with:
   - `DTV_CLEAR` (`2`) = `0`
   - `DTV_DELIVERY_SYSTEM` (`17`) = `9` (`SYS_ISDBS`)
   - Vendor cmd `94` = `20` (store ISDB-S3)
   - Vendor cmd `103` = `1` (enable ISDB-S3)
   - `DTV_FREQUENCY` (`3`) = IF frequency in kHz
   - Vendor cmd `130` = IF frequency in kHz (ISDB-S IF)
   - `DTV_STREAM_ID` (`42`) = relative TS/TLV stream ID (e.g. `45328` / `0xb110`)
   - Vendor cmd `125` = PLL frequency
   - Vendor cmd `126` = `0` (demodulator)
   - `DTV_TUNE` (`1`) = `0`
3. Poll `FE_GET_PROPERTY` on vendor cmd `129` until bit `0x10` (`FE_HAS_LOCK`) is set.

### 3.2 `delivery` Device Capture

Standard `/dev/dvb/adapter0/dvr*` does not deliver ARIB 2.0 MMT/TLV streams. Instead, LG exposes `/dev/dvb/adapter0/delivery{0,1}` controlled via ioctl `0xc010610a`:

```c
struct DeliveryControl {
    uint32_t id;
    uint32_t size;
    uint64_t value;
};
```

Sequence:
1. `id = 1, value = 2` — select **ARIB 2.0** mode.
2. `id = 2, size = 12, value = &[2, port, 2]` — route external demodulator (`2`), port `0` (`frontend0` → `delivery0`) or `1` (`frontend2` → `delivery1`), parallel interface (`2`).
3. `id = 7, value = 1` — start delivery.
4. `read()` continuously yields raw `0x7f`-framed MMT/TLV packets (~34–35 Mbps per BS4K transponder).
5. On drop/exit, `id = 8, value = 1` stops delivery.

---

## 4. Hardware OP-TEE ACAS Descrambling (`lg-acas-dec`)

On OLED42C3, the embedded ACAS chip rejects public/leaked master key IDs (such as `00008AF7` used by software decoders) and instead authenticates against keys sealed inside LG's **OP-TEE** secure world (`00000008 / 01000F31`). Rather than extracting keys, `lg-acas-dec` delegates both KCL authentication and AES-CTR payload descrambling to the TV's own ACAS chip + OP-TEE HAL.

### 4.1 Smart Card Interface (`/dev/dvb/adapter0/acas0`)

Controlled via ioctl `0x40106f00` (`ext_control_t`):
- `id = 0`, `id = 1`: reset/activate card interface.
- `id = 2`: APDU exchange (`sci_ext_apdu_t`), wrapped in T=1 framing (`0x00`, toggling PCB `0x00`/`0x40`, length, APDU, XOR LRC).

### 4.2 Global KCL Handshake

At daemon startup (and automatically on recovery if the chip returns a non-`0x0800` status such as `0xa202`):

1. Send `INT` APDU (`90 30 00 01 00`) to `acas0`.
2. Call `HAL_ACAS_LIB_Initialize(0)` and `HAL_ACAS_LIB_ReadSecureData()`.
3. Call `HAL_ACAS_LIB_GetScrambleKeyProtectCommandParam(0, kcl_param, &len)` to obtain the OP-TEE KCL challenge.
4. Send `KCL` APDU (`90 A0 00 01 <len> <kcl_param> 00`) to `acas0`.
5. Feed the chip response (`rx + 6`, `rx_len - 8`) into `HAL_ACAS_LIB_SetScrambleKeyProtectCommandRes(0, ...)`.
6. Open both hardware descrambling slots: `HAL_ACAS_LIB_Open(0)` and `HAL_ACAS_LIB_Open(1)`.

### 4.3 Streaming Protocol & Batched Descrambling

`lg-acas-dec` listens on `/tmp/lg-acas-dec.sock`:
- First byte sent by each client selects the ACAS slot (`0` or `1`).
- Client streams raw MMT/TLV packets; daemon writes descrambled MMT/TLV packets back on the same bidirectional socket.
- **ECM handling**: extracts MMT signaling (`payload_type == 2`, table `0x82`/`0x83`), deduplicates against the last ECM, sends `90 34 00 01 <len> <ecm> 00` to `acas0`, and passes the 32-byte protected key response + ECM to `HAL_ACAS_LIB_SetDescrambleKey(slot, rx + 6, 32, ecm, ecm_len)`.
- **Media payload descrambling**: parses TLV (`0x01`/`0x02`/`0x03`, compressed and uncompressed IPv4/IPv6+UDP) → MMTP header → scramble control extension (`0x0001`). Scrambled packets (`sc_ctrl == 2` Even / `3` Odd) are accumulated into batches of up to 128 `DescrambleInfo` entries and descrambled in-place via `HAL_ACAS_LIB_Descramble_ext(slot, batch, count)`, then the scramble control bits are cleared to `0`.

---

## 5. 2K (ISDB-T / ISDB-S / CS) Capture (`lg-isdb2k`)

Standard Linux DVB DVR reads on `/dev/dvb/adapter0/dvr*` fail with `invalid user` because the kernel driver requires the DVR file descriptor to be registered through LG's PVR HAL.

`src/lg-isdb2k/lg-isdb2k.c` solves this cleanly:
1. Locks `/tmp/lg-isdb2k.frontend{N}.lock` with `flock` and tunes `/dev/dvb/adapter0/frontend{N}` using `SYS_ISDBT` (GR, 6 MHz) or `SYS_ISDBS` (BS/CS, 13V LNB + TSID).
2. Calls `HAL_PVR_InitializeModule()` and `HAL_PVR_OpenDownloadDevice(download)` from `libhal_lg115x.so.2`.
3. Locates the HAL-opened `/dev/dvb/adapter0/dvr{N}` file descriptor via `/proc/self/fd/*` and switches it to `O_NONBLOCK`.
4. Routes `demux{N}` via vendor ioctl `0x40106f35` (`id = 7`, `input = {1, port, mode}`):
   - `frontend1`: serial external port `2` (`mode = 0`)
   - `frontend0` / `frontend2`: parallel external ports `0` / `1` (`mode = 2`)
5. Installs `DMX_SET_PES_FILTER` (`DMX_OUT_TS_TAP`) for core SI PIDs (`0x00`, `0x01`, `0x10`, `0x11`, `0x12`, `0x14`, `0x23`, `0x24`, `0x26`–`0x29`). Because wildcard PID `0x2000` only delivers PAT on this driver, `lg-isdb2k` parses PAT, CAT, and PMT sections in real time (with CRC-32 verification) and dynamically adds filters for all PMT, PCR, elementary stream, and CA (ECM/EMM) PIDs.
6. Calls `HAL_PVR_StartDownload(download)` and reads **192-byte DVR frames** (4-byte timestamp prefix + 188-byte `0x47`-synced TS packet), stripping the 4-byte prefix and writing standard 188-byte MPEG-TS to `stdout`.
7. Scrambled 2K MPEG-TS is forwarded over HTTP to the upstream server, where `recisdb decode` descrambles it using a standard PC/SC B-CAS reader.

---

## 6. `mirakc` Patches (`patches/mirakc-webos-lg.patch`)

Applied on top of `makeding/mirakc` (`tlv` branch, commit `5c2a470`):

1. **Native LG ISDB-S3 driver (`mirakc/src/isdbs3.rs`, `mirakc/src/isdbs3/lg.rs`)**:
   - Adds `--lg-delivery`, `--lg-port`, `--lg-acas-slot`, and `--lg-acas-socket` flags to `mirakc isdb-s3`, keeping stock Linux DVB `--demux`/`--dvr` mode intact.
2. **Tuner pool concurrency caps (`tuner-limits` in `mirakc-core/src/config.rs`, `mirakc-core/src/tuner.rs`)**:
   - Allows declaring `max-active` per channel type set and optional tuner name list.
   - Enforces the 2-PVR-slot hardware limit across the 3 physical frontends (`frontend1` + `frontend0` + `frontend2`) without reserving `frontend0`/`frontend2` exclusively for BS4K.
3. **BS4K-first resilient EPG collection (`mirakc-core/src/epg/eit_feeder.rs`)**:
   - Collects and immediately persists `StreamFormat::Tlv` (BS4K) schedules before starting the long-running `StreamFormat::Ts` pass.
   - Treats `Error::TunerUnavailable` on an individual multiplex as a warning and continues collecting remaining multiplexes instead of aborting the entire EPG cycle.
