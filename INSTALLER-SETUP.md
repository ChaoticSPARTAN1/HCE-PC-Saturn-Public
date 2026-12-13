# Build a local Saturn disc

> **Independent Non-Profit Homebrew Prototype — Community Contributions Welcome.**
> Unaffiliated with and not endorsed by SEGA Corporation, Microsoft Corporation, 343 Industries / Halo Studios, Bungie, or Gearbox Software. Zero retail game assets, BIOS files, or firmware are distributed with this project; users supply their own legally obtained backups for local conversion. See [NOTICES.md](NOTICES.md).

Run these steps from the checkout on Windows x64. The installer uses Python with Tk, Git, two Python packages, and locally verified build tools. [Publisher and third-party notices](NOTICES.md)

[Windows setup](#set-up-windows-dependencies) · [Required files](#required-backup-inputs) · [Build steps](#run-the-installer)

## Set up Windows dependencies

1. Install [Python 3.14 for Windows](https://www.python.org/downloads/windows/) with Tk and the Python launcher, and [Git for Windows](https://gitforwindows.org/). Create the local virtual environment and install the verified package versions.

   ```powershell
   py -3.14 -m venv .venv
   .\.venv\Scripts\python.exe -m pip install --require-hashes --only-binary=:all: -r requirements-installer-win-x64.txt
   ```

2. Check out the pinned [Jo Engine](https://github.com/johannes-fetz/joengine) and [Invader](https://github.com/SnowyMouse/invader) revisions. The installer verifies the Jo compiler, startup files, and image tools from its checkout. It reads the Invader definitions and palette from that checkout. The commands below set Windows line endings for these checkouts only. The installer checks the exact bytes of the Invader files. If a different checkout fails verification, use a fresh checkout at the specified revision with these settings. Keep the supplied hashes intact.

   ```powershell
   git clone --filter=blob:none --no-checkout -c core.autocrlf=true https://github.com/johannes-fetz/joengine.git .private/deps/joengine
   git -C .private/deps/joengine sparse-checkout set --cone Compiler/COMMON Compiler/WINDOWS jo_engine
   git -C .private/deps/joengine checkout --detach 0da145db6181111cd4aa7ac033ff5c9d1b26b3de
   git clone -c core.autocrlf=true https://github.com/SnowyMouse/invader.git .private/deps/invader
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

4. *(Optional)* Install [Blender](https://www.blender.org/download/) for Windows to prepare 3D close-up vehicle hulls (`VEHHYBR.HCB`). **Build setup** looks for Blender on `PATH` and under `Program Files\Blender Foundation`. Leaving the field blank repeats that search during asset preparation. If Blender is unavailable, the installer uses directional vehicle sprites (`VEHICLES.HCS`). To repeat a build, keep the same Blender selection and version.

## Required backup inputs

- **Xbox backup image (`.iso`):** Original Xbox NTSC-U retail backup image (build `01.10.12.2276`). The full playable build requires the `.iso` image so the installer can extract and verify `default.xbe`, `ui.map`, and all 13 Xbox multiplayer maps. Selecting a loose Xbox maps folder only enables map-bank preparation (`Prepare Saturn maps`).
- **PC maps folder:** Original PC retail `maps/` folder (build `01.00.00.0564`) containing the 6 PC multiplayer maps (`dangercanyon`, `icefields`, `timberland`, `gephyrophobia`, `deathisland`, `infinity`) plus `ui.map`, `a50.map`, `bitmaps.map`, and `sounds.map`.

### Reproduce the 19-map hardware test

Use a **4 MB expansion** for this configuration. Choose **Live + adaptive (4 MB)**. Confirm **Use source mipmaps** is selected and enable **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color**. Install Blender before preparation for close-up vehicle meshes.

Run **Check game files** and **Prepare game assets** again after upgrading, even if you have older prepared files. Earlier banks lack the scoring cues and carried flag and skull sprites for solo and split screen. Then select **Build playtest**. Keep the resulting three disc files together and private. For a stock console choose **Standard** and prepare a separate set of assets. Frame rates vary, especially during vehicle combat and split screen.

## Run the installer

1. Run `INSTALLER.cmd`. Open **Build setup** and choose **Verify and save**. The default paths match the steps above. Leave **External layout reader** blank to use the built-in reader and the included `installer/layout-manifest.json`.
2. Select your own Xbox backup image and PC maps folder. Use **Check game files** and confirm that all 24 required files were identified.
3. Select **Standard** (default), **Baked relief** (static source lighting), **Baked + live (4 MB)** (static lighting and dynamic highlights with a 4 MB expansion), or **Live + adaptive (4 MB)** (experimental higher resolution on selected nearby surfaces). All relief modes include source-colored base signs and lamp panels. All modes prepare dedicated one-way receivers and Timberland tree cutouts. **Use source mipmaps** is off by default. Adaptive mode selects and requires this option. It chooses existing source levels for eligible opaque surfaces at conversion time. It can reduce aliasing and soften fine patterns. The standard patch is 16 by 8. Adaptive mode switches selected large surfaces to 32×32. When the camera clips a surface down to half its area or less, the renderer can sample a 64×64 source into the same 32×32 slot. The installer prepares up to 224 such source tiles per map from your backup. Most surfaces still use the original bank. Live lights use the original mesh normals on compatible near tiles without bump maps. For clipped tiles the sample follows the visible area. Rebuild earlier adaptive assets to prepare the new lighting coordinates. A loose Xbox maps folder only supports **Prepare Saturn maps**.
   **Blend source terrain detail (experimental, 4 MB)** also selects adaptive textures and source mipmaps. It uses the base alpha channel and original primary and secondary texture scales for supported blended terrain. It filters the layers using retained source mips and also updates compatible distant patches to limit visible transitions. Micro detail, rescaled layers, cutouts and self-lit materials are excluded from this extra pass. Leave it off to compare with the unblended image. Changing modes requires preparing assets again.
   **Prioritize playable areas** is a separate experimental option. It enables adaptive textures and source mipmaps, and works with or without the terrain blend. The installer ranks original textures using surface area and proximity to player starts, multiplayer equipment, flags and vehicle placements. This can improve nearby walls and floors, especially in large levels. The renderer may spend more time sampling detailed surfaces. Leave it off to use the earlier area-based ordering. Changing the option requires preparing assets again. For the unfiltered baseline enable both the terrain blend and playable area priority.
   **Vehicle seats** use the same preparation step for all graphics options. Prepare again to include the Warthog driver marker, both gunner sights, single-seat vehicle sights and camera pitch data. Older prepared data lacks these records and will omit the vehicle sights. Passengers retain their held weapon sight. Use vertical look to adjust the Warthog driver camera. With throttle held and vertical look released, it returns toward the source auto-level angle. The split-screen camera remains experimental.

   **Filter lighting + color** selects adaptive textures and source mipmaps. It interpolates the original lightmap before palette conversion on eligible opaque patches. It also samples retained source normal map levels based on the UV footprint. Large surfaces can lose fine highlight contrast. This adds preparation time and can soften shadow edges. The previous Filter lightmaps option only filtered the lightmaps. Earlier prepared data stays usable. Prepare again for version 6. The new color pass integrates two to eight samples per axis from the selected source level, including the blend weight, on verified opaque patches with retained mips. This reduces aliasing but can soften narrow stripes. It adds conversion time. Original source checks still use point samples. Existing version 5 builds retain their original color sampling. It includes the version 3 floor ordering data and the version 4 filtering of lighting directions during conversion. Version 5 also reduces the strength of highlights from surfaces whose centers are outside the viewing direction. It tracks verified grenade, projectile and vehicle light attachments. The normal, color and texture tables are unchanged from version 4. The lighting approximation can make highlights dimmer. On opaque surfaces with verified source normal levels, neighboring directions are averaged inside each patch. This can soften narrow highlights and the response to moving lights. The installer checks the source geometry for opaque platforms with fully covered surfaces underneath. This lets the renderer order those surfaces separately for each camera. Older prepared sets lack this ordering data. It is off by default. For the filtered 19-map test choose **Live + adaptive (4 MB)** and enable **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color** together. Prepare assets again, then build the disc. A 4 MB expansion is required.

   During play, each draw list can promote up to 12 eligible large projected faces from 16×8 to 32×32. Moving close can reveal more detail even when looking down. The finer 64×64 source is used for limited close crops. There is no universal 64×64 display mode. This adaptive build also uses perspective depth for large, nearby clipped faces. Select Filter lighting + color and rebuild to reproduce the combined indoor floor test. The 4 MB adaptive build also caches the first part of collision searches through the static map. The cache resets on map load. After upgrading, prepare all game assets again to include the current effect bindings.
4. Choose **Prepare game assets** and check the reported options. Prepare again after changing any texture option or upgrading from a previous build. Each run writes a separate folder under `.private/installer/game-builds/`. Its `GAME_DATA.json` records component hashes, including `relief/MANIFEST.json` for either relief mode. Both live modes include per-map light banks. For the 19-map near texture experiment, select **Live + adaptive (4 MB)** before preparing. For comparison, use **Baked + live (4 MB)** with **Use source mipmaps**. Adaptive mode can reduce frame rate, particularly in split screen. The installer leaves earlier builds in their own folders.
5. Choose **Build playtest**. Open `scene.cue` from the output directory shown in the installer. Keep it together with `scene.bin` and `title.bin`. The combined playtest contains 19 maps.

The backup image, PC game files, dependency checkouts, receipts, and generated disc stay local.
