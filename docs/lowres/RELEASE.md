# OBS Studio Low-Resource `33.0.1-lowres.3` (Ubuntu 26.04)

> **Target workload:** Ubuntu 26.04 x86_64 (X11/EGL) on low-power hardware
> (reference machine `t3os-1`: AMD A4-9125, Radeon R3, 7 GB RAM), streaming
> 1080p30 H.264 via hardware VAAPI to RTMP.

---

## What changed

Built from `YashasVM/obs-studio` branch `low-resource` (based on OBS 33.0.1,
preserving `libobs` 33.0.1 ABI so existing plugins continue to load):

- **Hotkey polling (`libobs`):** Skips X11 modifier-key polling when no hotkeys
  are bound.
- **V4L2 GPU decode capture (`linux-v4l2`)** (#1): Adds a
  VAAPI GPU-decoded MJPEG/H.264 V4L2 source with cached DRM PRIME/DMA-BUF
  imports and deadline-paced frame presentation. **Add it as "Video Capture Device
  (V4L2, GPU decode)"**; the standard "Video Capture Device (V4L2)" source is
  unchanged and does not get this saving.
- **OpenGL render & VAAPI encode loop (`libobs-opengl`, `libobs`, `obs-ffmpeg`)**
  (#2): Uses invalidated PBO `glTexSubImage2D` uploads,
  caches VAAPI DMA-BUF texture imports per surface, skips redundant `gs_begin_frame`
  and hidden-preview work, and caches X11 child-window geometry.
- **Audio mixing, volume meters & FLV/RTMP send (`libobs`, `obs-outputs`)**
  (#3): Clears and mixes only active audio tracks, skips
  unclamped copies when unused, fuses SSE2 volmeter peak/RMS passes, and removes
  per-packet allocations/copies on the FLV/RTMP send path.
- **Frontend idle wakeups & opt-in Low Resource Mode (`frontend`)**
  (#4): Pauses hidden/minimized displays and idle volume
  meters, reduces media-control polling, and adds opt-in **Settings > Advanced >
  Low resource mode** (`--low-resource`) with ~10 Hz meters and staggered ~10 fps
  preview (program output stays at full frame rate).
- **VAAPI bitrate fix (`obs-ffmpeg`)** (#2): On AMD, the encoder used only a
  fraction of the configured bitrate in the first seconds (1.2 Mbps or less with
  12 Mbps set), which looked blurry. It now starts at about 10 Mbps and holds 12.
- **Clean exit with SRT sources:** Ubuntu's FFmpeg and OBS each loaded a
  different build of the SRT library, which corrupted memory and crashed OBS on
  exit after an SRT source such as OpenStream had been used. This package loads
  only one.
- **Background videos without copying (`libobs`, `obs-ffmpeg`)** (#7): A Media
  Source with hardware decoding on now hands its picture straight to the GPU
  through VAAPI. Scenes need no changes. HDR, transparent video, deinterlacing
  and async filters still use the copied picture.
- **HDMI capture recovery (`linux-v4l2`, `linux-alsa`)** (#6): Hardware decoding
  restarts after damaged frames instead of staying on the CPU. Sound returns
  after the capture stick is unplugged and plugged back in, and OBS no longer
  hangs on exit when the sound device is missing.
- **Side-by-side Ubuntu 26.04 packaging:** Installs under `/opt/obs-studio-lowres`
  as package `obs-studio-lowres` with launcher `obs-lowres`, a separate desktop
  entry, and version string `33.0.1-lowres.3` in About and logs.

### Measured on the reference machine (`t3os-1`)

**Looping 1080p30 background video** (new in this version, three 60-second runs):

| | Without #7 | With #7 |
|---|---:|---:|
| OBS CPU, average | 32–33% | 8% |
| GPU busy | 65% | 56% |
| Skipped frames | 0 | 0 |

The figures below were measured with the unreleased `33.0.1-lowres.1` build and
were not repeated for this version.

1080p30, AMD VAAPI H.264. CPU is a percentage of one core; the machine has two,
so its total is 200%.

| | Ubuntu's OBS 32.1 | `33.0.1-lowres.1` |
|---|---:|---:|
| HDMI capture stick (simulated), streaming: OBS CPU, average | 46–56% | 15% |
| Same, highest 1-second value | 47–60% | 19% over 10 minutes |
| Same, lost frames | 0 in 50 s | 0 in 10 minutes |
| Same, whole-system CPU | 58–85% | 27% |
| Same, OBS memory | 211–213 MB | 179 MB |
| Phone through OpenStream (simulated), recording: OBS CPU, average | 43–45% | 40–41% |

The HDMI source was a virtual V4L2 device playing recorded MJPEG, and the phone
was a simulated SRT sender. The phone row also compares two OpenStream plugins:
before and after the v1.7.0 fixes. The new one shows every frame, where the old
one repeated and skipped about four a second.

A 10-minute YouTube stream from the simulated phone (1080p30, 8 Mbps, also
recording) averaged 45% CPU with a 51% peak. No frames were lost to rendering,
encoding or the network, and no frame was repeated or skipped after the first
three seconds.

---

## How to install

### Option 1: `.deb` package (recommended, installs alongside distro `obs-studio`)

1. Download `obs-studio-lowres_33.0.1-lowres.3_ubuntu26.04_amd64.deb` and
   `SHA256SUMS` from the release assets and verify the checksum:

   ```bash
   sha256sum -c --ignore-missing SHA256SUMS
   ```

2. Install with `apt` so runtime dependencies (including `qt6-svg-plugins`) are
   resolved automatically:

   ```bash
   sudo apt update
   sudo apt install ./obs-studio-lowres_33.0.1-lowres.3_ubuntu26.04_amd64.deb
   ```

3. Launch from the terminal or application menu:

   ```bash
   obs-lowres
   # or with opt-in low-resource UI throttling:
   obs-lowres --low-resource
   ```

   Or select **OBS Studio (Low-Resource)** from your desktop launcher.
   Verify the build version with `obs-lowres --version` (prints
   `OBS Studio - 33.0.1-lowres.3`) or **Help > About**.

### Option 2: Portable `.tar.zst` archive

1. Verify `SHA256SUMS`, then extract anywhere:

   ```bash
   tar --zstd -xf obs-studio-lowres_33.0.1-lowres.3_ubuntu26.04_amd64.tar.zst
   cd obs-studio-lowres-33.0.1-lowres.3-ubuntu26.04-amd64
   ./obs-lowres
   ```

   Note: the tarball requires the Ubuntu 26.04 runtime libraries (including
   `qt6-svg-plugins` and `qt6-qpa-plugins`) to be installed on the system.

---

## Plugins & OpenStream

Because `obs-studio-lowres` is installed with prefix `/opt/obs-studio-lowres`,
OBS's Linux plugin loader (`PluginModuleLoader_Linux`) searches:

| Location | Loaded by `obs-lowres`? | Notes |
|---|---|---|
| `~/.config/obs-studio/plugins/<name>/bin/64bit/<name>.so` | **Yes** | Legacy XDG user plugin path (prefix-independent) |
| `~/.local/share/obs-studio/plugins/<name>/<name>.so` | **Yes** | New XDG user plugin path (prefix-independent) |
| `/opt/obs-studio-lowres/lib/obs-plugins/<name>.so` | **Yes** | System plugin path for this prefix |
| `/opt/obs-studio-lowres/lib/obs-modules/plugins/<name>.so` | **Yes** | New system plugin path for this prefix |
| `/usr/lib/x86_64-linux-gnu/obs-plugins/` | **No** | Distro prefix `/usr` is not scanned automatically |

### Using the OpenStream plugin

- **Per-user install (recommended — works with both `obs` and `obs-lowres`):**
  Run OpenStream's Linux installer with default flags (no `--system`):

  ```bash
  ./install-openstream-plugin-linux.sh
  ```

  This installs `openstream-obs.so` into
  `~/.config/obs-studio/plugins/openstream-obs/bin/64bit/openstream-obs.so`,
  which `obs-lowres` loads automatically without extra configuration.
- **If you previously installed OpenStream system-wide (`--system`):**
  That copy lives in `/usr/lib/x86_64-linux-gnu/obs-plugins/openstream-obs.so`
  and will **not** be loaded automatically by `obs-lowres`. Either re-run
  `./install-openstream-plugin-linux.sh` without `--system`, or install a copy
  into this prefix:

  ```bash
  sudo ./install-openstream-plugin-linux.sh --dest-dir /opt/obs-studio-lowres/lib/obs-plugins
  ```

- **ABI note:** `obs-studio-lowres` exposes `LIBOBS_API_VER` 33.0.1 and ships
  both `libobs.so.30` and the legacy `libobs.so.0` symlink under
  `/opt/obs-studio-lowres/lib`, so OpenStream plugins built against Ubuntu 26.04
  `libobs` (32.x or 33.0.x) and FFmpeg 8 load without rebuilding.

---

## How to go back

- **Switch back immediately without uninstalling:** Run the distro `obs` command
  (or the standard **OBS Studio** launcher). `obs-studio-lowres` does not
  overwrite any files from Ubuntu's `obs-studio` package.
- **Uninstall completely:**

  ```bash
  sudo apt remove obs-studio-lowres
  ```

- **Profiles and scenes:** Both `obs` and `obs-lowres` share
  `~/.config/obs-studio`. If you want to back up your configuration before
  testing, copy `~/.config/obs-studio` first, or launch with an isolated config
  directory:

  ```bash
  XDG_CONFIG_HOME="$HOME/.config-obs-lowres" obs-lowres
  ```

---

## Known limits

- **Platform:** Built and tested only for **Ubuntu 26.04 (`x86_64`)**. Older
  Ubuntu releases have different FFmpeg/Qt6 SONAMEs and are not supported by
  this `.deb`.
- **Disabled features (matching low-resource build flags):** Browser source
  (`obs-browser`), WebRTC/WHIP (`obs-webrtc`), VLC video source (`vlc-video`),
  NVENC (`obs-nvenc`), Lua/Python scripting (`ENABLE_SCRIPTING=OFF`), AJA,
  DeckLink, and VST3 (`obs-vst3`) are disabled.
- **System-wide distro plugins:** Third-party plugins installed only in
  `/usr/lib/x86_64-linux-gnu/obs-plugins/` are not loaded automatically (see
  *Plugins & OpenStream* above).
- **Hardware validation:** Measured on X11 on one AMD machine, with a simulated
  capture stick. No measurements exist for real capture sticks, Wayland, or
  Intel and NVIDIA GPUs.
- **Ubuntu's own OBS** still loads two SRT libraries and can crash on exit; only
  this package is fixed.

