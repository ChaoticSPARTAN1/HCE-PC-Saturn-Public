# Build a local Saturn disc

> **Independent Non-Profit Homebrew Prototype — Community Contributions Welcome.**
> Unaffiliated with and not endorsed by SEGA Corporation, Microsoft Corporation, 343 Industries / Halo Studios, Bungie, or Gearbox Software. Zero retail game assets, BIOS files, or firmware are distributed with this project; users supply their own legally obtained backups for local conversion. See [NOTICES.md](NOTICES.md).

Run these steps from the checkout on Windows x64. The installer uses Python with Tk, Git, two Python packages, and locally verified build tools. [Publisher and third-party notices](NOTICES.md)

## Set up Windows dependencies

1. Install [Python 3.14 for Windows](https://www.python.org/downloads/windows/) with Tk and the Python launcher, and [Git for Windows](https://gitforwindows.org/). Create the local virtual environment and install the verified package versions.

   ```powershell
   py -3.14 -m venv .venv
   .\.venv\Scripts\python.exe -m pip install --require-hashes --only-binary=:all: -r requirements-installer-win-x64.txt
   ```

2. Check out the pinned [Jo Engine](https://github.com/johannes-fetz/joengine) and [Invader](https://github.com/SnowyMouse/invader) revisions. The installer verifies the Jo compiler, startup files, and image tools from its checkout. It reads the Invader definitions and palette from that checkout.

   ```powershell
   git clone https://github.com/johannes-fetz/joengine.git .private/deps/joengine
   git -C .private/deps/joengine checkout --detach 0da145db6181111cd4aa7ac033ff5c9d1b26b3de
   git clone https://github.com/SnowyMouse/invader.git .private/deps/invader
   git -C .private/deps/invader checkout --detach 696830ff80af227e84e7237c2ef26eb2301ed110
   ```

3. Obtain a trusted Windows build of `ffmpeg.exe` and `ffprobe.exe` with Xbox IMA ADPCM and Vorbis support. Record the digests of the verified executables in a local receipt. [FFmpeg downloads](https://ffmpeg.org/download.html)

   ```powershell
   $ffmpeg = Get-Item -LiteralPath (Read-Host 'Full path to ffmpeg.exe')
   $ffprobe = Get-Item -LiteralPath (Read-Host 'Full path to ffprobe.exe')
   $receipt = @{
       ffmpeg = @{ path = $ffmpeg.FullName; sha256 = (Get-FileHash -LiteralPath $ffmpeg.FullName).Hash.ToLowerInvariant() }
       ffprobe = @{ path = $ffprobe.FullName; sha256 = (Get-FileHash -LiteralPath $ffprobe.FullName).Hash.ToLowerInvariant() }
   }
   New-Item -ItemType Directory -Force .private/toolchain | Out-Null
   $receipt | ConvertTo-Json | Set-Content -Encoding utf8 .private/toolchain/audio-decoder-tools.json
   ```

4. *(Optional, recommended)* Install [Blender](https://www.blender.org/download/) for Windows to cook 3D hybrid close-up vehicle hulls (`VEHHYBR.HCB`). **Build setup** auto-detects Blender from `PATH` or `Program Files\Blender Foundation`; if left blank, the installer still builds the complete 19-map disc using 2D directional vehicle sprites (`VEHICLES.HCS`).

## Required backup inputs

- **Xbox backup image (`.iso`):** Original Xbox NTSC-U retail backup image (build `01.10.12.2276`). The full playable build requires the `.iso` image so the installer can extract and verify `default.xbe`, `ui.map`, and all 13 Xbox multiplayer maps. Selecting a loose Xbox maps folder only enables map-bank preparation (`Prepare Saturn maps`).
- **PC maps folder:** Original PC retail `maps/` folder (build `01.00.00.0564`) containing the 6 PC multiplayer maps (`dangercanyon`, `icefields`, `timberland`, `gephyrophobia`, `deathisland`, `infinity`) plus `ui.map`, `a50.map`, `bitmaps.map`, and `sounds.map`.

## Run the installer

1. Run `INSTALLER.cmd`. Open **Build setup** and choose **Verify and save**. The default paths match the steps above. Leave **External layout reader** blank to use the built-in reader and the included `installer/layout-manifest.json`.
2. Select your own Xbox backup image and PC maps folder. Use **Check game files**, **Prepare game assets**, then **Build playtest**.
3. Open `scene.cue` from the output directory shown in the installer. Keep it together with `scene.bin` and `title.bin`. The combined playtest contains 19 maps.

The backup image, PC game files, dependency checkouts, receipts, and generated disc stay local.
