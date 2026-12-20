# GL.iNet Comet Q (GL-RMQ1): H.265 hardware encoding, 60 fps with no dropped frames, and hardware JPEG snapshots

If your GL.iNet **Comet Q / GL-RMQ1** IP-KVM behaves like this, this is for you:

- The WebUI stream is H.264 only, even though the chip (Axera **AX620QP**) has a hardware H.265 encoder.
- Setting `--venc-format=1` / `video_format` does nothing: the stream is still H.264.
- A 1080p60 HDMI source arrives at only **~14–15 fps**, with no errors reported anywhere.
- The "snapshot" endpoint is labelled `image/jpeg` but returns a raw video slice (an H.264/H.265 frame, not a JPEG).

On firmware **V1.8.7 release1** all three have fixes. The vendor's `ustreamer` binary is never modified. Everything below works on a patched copy and is reversible.

> **Unofficial and use at your own risk.** This is reverse-engineered from the device's own firmware, not supported by GL.iNet, and it restarts the KVM's video service. Keep an independent way back in (a second SSH session and the WebUI). Nothing is written to the vendor binaries, and `restore` removes everything this adds. This project is not affiliated with or endorsed by GL.iNet or Axera.

## Results

Measured on one unit (GL-RMQ1, V1.8.7 release1, 1920×1080@60 input), 8 Mbps CVBR ceiling, GOP 50.

| | Stock | After |
|---|---:|---:|
| Delivered frame rate (60 fps input) | 14.7 fps | **60.0 fps** |
| Frames lost before the encoder | 75% | **0%** |
| Codec | H.264 | **H.265 (Main, 8-bit 4:2:0)** |
| Scrolling-code bitrate | 9.35 Mbps (H.264, 8M) | 2.21 Mbps |
| Mixed-scene average bitrate / SSIM | 3.13 Mbps / 0.934 (stock WebUI) | 1.45 Mbps / 0.956 |
| Screenshot | raw video slice labelled JPEG | real 1920×1080 JPEG from the hardware encoder, ~6.5 ms encode |

Long run after the fix: 10,801 frames in from HDMI and 10,801 delivered over 180 s (zero IVPS block misses). Another run delivered 18,002 of 18,003 over 300 s, with every one of 360 GOPs exactly 50 pictures. A Mac hardware decoder (VideoToolbox) decoded 18,000 consecutive pictures with no gaps. The H.265 bitstream was still 8-bit: a Main 10 attempt gave encoder failures (126 of 255 receipts) and no usable stream, so don't bother.

## 0. Requirements (do not skip)

1. **Exactly** GL-RMQ1 firmware **V1.8.7 release1**. Check on the device with `grep RK_ /etc/version`. The patches are byte offsets inside one exact `ustreamer` build. The script refuses to continue unless `sha256sum /usr/bin/ustreamer` is `7b9ca373ee4b8f0498f9f74926950fc6b6175edc966cfc9eef446d57046733b6`. If it differs, **stop**. Update the firmware to V1.8.7 release1 first. Don't try other offsets.
2. **Root SSH** to the device (key-based, so `ssh -o BatchMode=yes root@<kvm>` works).
3. A **live 1080p60 HDMI source** connected and awake (`cat /sys/bus/i2c/devices/0-0058/resolution` should print `1920x1080@60...`).
4. Nobody using the KVM during install: applying restarts `kvmd` for a few seconds. The target machine is not affected.
5. Your workstation needs only `ssh` and `sh`. The snapshot step also needs Zig 0.14.1 and curl to cross-compile.

## 1. Background: how the video pipeline works on this device

```
HDMI → GSV1127 bridge → VIN → IFE → IVPS (scaler / frame pool) → VENC (H.264/H.265/JPEG) → ustreamer → kvmd/nginx → browser
```

Everything is visible in `/proc/ax_proc/` (`vin`, `ife`, `ivps`, `venc`, `pool`, `link_table`). `ustreamer` is a vendor build that links Axera's SDK. The receiver's mode is in `/sys/bus/i2c/devices/0-0058/resolution`. The hardware encoder state is `cat /proc/ax_proc/venc`. Use these when you want to know what is really happening, since the web UI isn't a reliable indicator.

## 2. H.265 hardware encoding, and the 60 fps fix

Both are applied together by one script. The reasons are below, so you can judge them before running anything as root.

### Why H.265 never worked

`ustreamer` reads the video-format option and hands it to the HTTP layer, but **always creates the Axera encoder channel as H.264** (`PT_H264`). The H.265 code path exists in the binary but is never selected. Switching the setting only changes the HTTP headers, so you get H.264 data under the wrong label, or nothing useful. The fix patches a copy of the binary:

| Offset in stock `ustreamer` | Change | Purpose |
|---|---|---|
| `0x23f44` | `mov r2,#96` → `movw r2,#265` | create the channel as H.265 |
| `0x20f24`, `0x21488`, `0x21498` | route HEVC to the already-initialised CVBR attributes | this build has no HEVC case for its default rate-control mode, so the driver rejected it |
| `0x21ef0` | use the CVBR QP fields at `SetRcParam` | otherwise quality updates wrote VBR values into unrelated fields |
| `0x2d6dc` | FOURCC compare becomes HEVC | so the HTTP stream emits real `video/hevc` headers (the stock switch only emits a status line) |

### Why only ~15 of 60 fps got through

The encoder reported **zero drops**, yet 75% of frames were gone. The loss was upstream of it, at the image processor (IVPS), from **buffer-pool exhaustion**:

```
HDMI input 3601 → IFE 2030 → IVPS out 885 → encoder 876 → socket 884   (60 s)
IVPS block misses = 1145 = exactly the IVPS in/out gap
the 8 common buffers were all in use in 40% of samples; the kernel log had allocation failures
```

Two separate queues were responsible, so two more patches (same copy):

1. **Capture queue holding frames nobody reads.** The VIN channel feeds IVPS directly, but `AX_VIN_CHN_ATTR_T.nDepth` was 3, which reserves three raw NV12 frames for a user-space reader that does not exist. Set `data[0x71220] = 0`. This alone took delivery from about 15 to 60 fps.
2. **A two-slot compressed-frame ring per HTTP client.** A large keyframe can take ~200 ms to drain, which is longer than 8 frames at 60 Hz. When the ring fills, ustreamer **discards the whole ring including reference frames**, so later H.265 frames can't be decoded and it also showed up as "output queue full" restarts with several viewers. Set `data[0x2e36c] = 24` (`mov r0,#2` → `#24`, the `us_ring_init` argument). A ring of 8 still lost groups of 8 after big keyframes under load. 24 passed everything.

Things that were tried and did **not** help: reducing to three capture buffers (no change), and giving IVPS a private 4×1080p pool (got to ~42 fps but fought the HDMI helper at startup, and the `nDepth` patch made it unnecessary).

### Install

```sh
export KVM_HOST=root@<your-kvm>          # letters, digits, . _ - @ only

sh rmq1-hevc.sh status                   # expect: profile absent, receiver 1920x1080@60
sh rmq1-hevc.sh apply h265               # patches a COPY, writes the override, restarts kvmd, waits for a verified stream
sh rmq1-hevc.sh verify h265              # must end with "verified: h265 1080p, CVBR 8000 kbps maximum, GOP 50 ..."
```

What `apply` does on the device:

- checks model, firmware and the `ustreamer` hash;
- writes the patched copy to `/etc/kvmd/ustreamer-hevc-60fps` (root, mode 0700; checked against a pinned hash);
- writes `/etc/kvmd/override.d/90-rmq1-hevc.yaml` (a normal kvmd override: streamer command, `video_format=1`, 8000 kbps maximum, GOP 50, zero delay, smart/CVBR, `forever=true`) and `/tmp/bitrate`;
- restarts kvmd (`/etc/init.d/S98kvmd restart`), then requires the live encoder rows, a rising frame counter and a correct HTTP header plus a first HEVC VPS NAL (`00 00 00 01 40 01`);
- **rolls back automatically** if any of that fails.

If it stops with `unexpected configuration paths` and `/tmp/bitrate` doesn't exist on your unit, run `ssh $KVM_HOST touch /tmp/bitrate` and retry.

Other commands: `apply h264` (managed H.264 with the same settings and no patch), `restore` (remove all of this and put `/tmp/bitrate` back). Run `restore` or `apply h264` before a firmware upgrade. The vendor WebUI may not display H.265, so use H.264 mode if you need the browser viewer.

### Prove it: 60 fps, zero drops

`cadence.py` is a read-only audit that runs on the device and reads `/proc/ax_proc`, and optionally counts pictures and GOP lengths on the local stream socket. Use a **moving** source (scrolling text or a video), not a static desktop. Static content repeats frames and hides gaps.

```sh
ssh -T -o BatchMode=yes "$KVM_HOST" 'python3 -B - counters 20' < cadence.py
ssh -T -o BatchMode=yes "$KVM_HOST" 'python3 -B - stream 120'   < cadence.py
```

Healthy output: `vin ≈ ife ≈ ivps_out ≈ socket_pictures ≈ 60 × seconds`, `ivps_block_miss = 0`, `vin_queue_depth = 0`, every entry in `socket_gop_histogram` is 50, no encoder errors. Counters refresh about once a second, so differences of a frame or two at the ends are sampling noise. A signal interruption, like the source display sleeping, invalidates a run, so take a new sample once the signal is stable.

**If you see a single gap and the free-buffer histogram shows 0–2 free blocks, restart the service once** (`ssh $KVM_HOST /etc/init.d/S98kvmd restart`). Buffers stay reserved across streamer restarts. After a clean restart the same run had 4–6 free and no gap.

You can also use `cadence.py` on stock firmware to check whether your own unit is dropping frames. The `vin → ife → ivps_in → ivps_out → encoded` numbers show where.

## 3. Hardware JPEG snapshots

The stock snapshot path returns an encoded video slice mislabelled as JPEG, so a client needs a video decoder just for a screenshot. The AX620QP has a hardware JPEG engine, and the firmware's libraries already export what is needed: `AX_IVPS_GetChnFrame`, `AX_IVPS_ReleaseChnFrame` and `AX_VENC_JpegEncodeOneFrame`.

How it works (`still.c`, `gate.c`):

- **`still.c`** grabs one NV12 frame from IVPS output, discards frames at or before the current hardware timestamp so the image is fresh, expands the limited-range ("video level") NV12 to full range in private memory (otherwise contrast doesn't match the video feed), releases the scarce hardware frame immediately, then JPEG-encodes it at quality 88. It checks the signal, mode, strides and frame age and writes a 24-byte header (`KJ01`, length, PTS, sequence) followed by the JPEG. It touches nothing the video encoder owns. In testing, 100 JPEGs taken while an H.265 stream ran at 60 fps caused zero dropped frames.
- **`gate.c`** is an `LD_PRELOAD` shim for the streamer. It sets the IVPS output FIFO depth to 1 (so a frame can be taken even when the video encoder is off), and **only links the encoder while a client is reading `/stream`** (it polls the streamer's local `/state` about every 100 ms). The encoder is off when nobody is watching, and a snapshot never wakes it.

### Install

Needs the H.265 profile from section 2. Build on your workstation, copy to the device and install:

```sh
sh build.sh                                    # creates out/gate.so and out/still
D=/tmp/snap; ssh "$KVM_HOST" "mkdir -p $D"
for f in out/gate.so out/still snap_install.py; do ssh "$KVM_HOST" "cat > $D/$(basename $f)" < $f; done
ssh "$KVM_HOST" "cd $D && python3 -B snap_install.py install"   # restarts kvmd; no viewers please
```

Take a snapshot:

```sh
ssh "$KVM_HOST" 'printf J | /etc/kvmd/snap/still' | tail -c +25 > shot.jpg
file shot.jpg        # JPEG image data, 1920x1080
```

Run it twice and check that the images differ (the PTS in the header increases). Remove it with `snap_install.py remove` (same place as above). It deletes only its own files and override.

Notes:

- It is deliberately limited to 1920×1080 input, the one mode that was tested. Other modes get an error, not an image.
- `still` starts the SDK each time (~1 s). For many shots per second keep one process and send a `J` byte on stdin for each shot. It answers each with a header and a JPEG.
- With the gate installed the encoder is idle when no one is watching, so `rmq1-hevc.sh verify h265` will report it as unverified. Open a stream reader first, or use `status`.
- Serving it over the device's HTTPS port (reusing the WebUI login) is possible with a small nginx extra under `/usr/share/kvmd/extras/<name>/nginx.ctx-server.conf` that proxies to a local socket after `auth_request /auth_check`. That wasn't needed for the commands above, and isn't included here.

## 4. Roll back

```sh
ssh "$KVM_HOST" "cd /tmp/snap && python3 -B snap_install.py remove"   # snapshot layer only
sh rmq1-hevc.sh restore                                               # everything else
```

If an upgrade leaves a stale override that stops the streamer from starting, SSH in, move the `95-snap.yaml` and `90-rmq1-hevc.yaml` files out of `/etc/kvmd/override.d/`, restart with `/etc/init.d/S98kvmd restart`, then delete `/etc/kvmd/ustreamer-hevc-60fps` and `/etc/kvmd/snap`. Don't reset the USB gadget.

## 5. What was verified, and what wasn't

- The H.265 profile, the 60 fps patches and the diagnostics were run end to end on a real GL-RMQ1 V1.8.7 release1, with the automatic rollback exercised in a simulated startup failure on a separate machine. The numbers above are from those runs.
- The JPEG helpers (`still.c`, `gate.c`) were built and tested on the same unit, as a part of a larger deployment that also included an HTTPS route. This README's simpler installer (`snap_install.py`, a shell wrapper that sets `LD_PRELOAD`) is a re-packaging of that deployment and has **not** been run on hardware. If it misbehaves, run `snap_install.py remove` and report what you saw.
- Only one unit and one firmware build were tested. Different hardware revisions, firmware builds or HDMI modes might need different offsets. The hash checks exist so that this fails safe.
- Main 10 / higher bit depth did not work, and nothing here tests colour accuracy beyond 8-bit 4:2:0.

The vendor binary and SDK headers are not included or redistributed: the script builds the modified copy on your own device from your own `ustreamer`, and `build.sh` downloads the public Axera headers.

## Files

| File | |
|---|---|
| `rmq1-hevc.sh` | install / verify / restore the H.265 + 60 fps profile (runs a Python script on the device over SSH) |
| `cadence.py` | read-only pipeline frame counter and GOP audit, runs on the device |
| `still.c`, `gate.c`, `build.sh` | hardware JPEG helper, idle-encoder gate, and a cross-compile script |
| `snap_install.py` | on-device installer for the snapshot layer |
