# HCE+PC-Saturn Homebrew

> **Proof of concept · Independent nonprofit homebrew · Community contributions welcome.**
>
> This is an independent, non-commercial, non-profit Sega Saturn homebrew prototype. Community contributions—including bug reports, real-hardware test results, optimizations, and pull requests—are welcome.
>
> **Disclaimer:** This project is **not affiliated with, endorsed by, sponsored by, or supported by** SEGA Corporation, Microsoft Corporation, 343 Industries / Halo Studios, Bungie, or Gearbox Software. **Zero retail game IP, maps, textures, audio, BIOS files, or proprietary Sega SDK/firmware binaries are shipped in this repository.** Users must supply their own legally obtained backups to generate playable files locally. See [NOTICES.md](NOTICES.md).

## Controller layouts

Both the **Saturn 3D Control Pad (`MK-80117`)** and **Standard 6-Button Control Pad (`MK-80116`)** are supported in Port 1 or Port 2 in any pairing, with per-player control presets in `OPTIONS` (regenerate via `python tools/render_controller_diagrams.py` whenever bindings change):

![Saturn 3D Control Pad (MK-80117) Layout](assets/ui/controller-mk80117-3d-pad.png)

![Saturn Standard 6-Button Control Pad (MK-80116) Layout](assets/ui/controller-mk80116-standard-pad.png)

## Overview

HCE+PC-Saturn is a clean-room Sega Saturn runtime and local asset-conversion installer that compiles a unified 19-map multiplayer playtest disc (`scene.cue`, `scene.bin`, `title.bin`) directly from a user's own legally obtained Xbox NTSC-U backup image and PC retail `maps/` folder:

- **All 19 Xbox + PC CE multiplayer maps** in one unified Saturn disc image (supports both stock 2 MB Saturn and 4 MB expansion RAM / SAROO).
- **1P solo & 2P split-screen multiplayer** with up to 4 actor slots (human/bot rosters), Slayer, Team Slayer, Capture the Flag, King of the Hill and Oddball. Team modes require at least two participants.
- **Full weapon, grenade, melee & vehicle sandbox:** all 10 weapons (including PC Fuel Rod Gun and Flamethrower), frag & plasma grenades, melee, sniper/pistol/rocket zoom scopes, 8-wedge radial quick-select action wheel, and 6 articulated 3D vehicles (Warthog, Rocket Warthog, Ghost, Scorpion, Banshee, Shade Turret) with open-seat occupants.
- **Dual Saturn controller support:** NiGHTS 3D Control Pad (analog + digital) and standard 6-button Saturn pads in either port and any pairing.

## Quick Start (Build Your Own Local Disc)

1. Follow the Windows x64 dependency setup in **[INSTALLER-SETUP.md](INSTALLER-SETUP.md)**.
2. Run **`INSTALLER.cmd`**, open **Build setup** -> **Verify and save**.
3. Select your own legally obtained Xbox NTSC-U backup `.iso` and PC retail `maps/` folder.
4. Click **Check game files** -> **Prepare game assets** -> **Build playtest**.
5. Keep the generated `scene.cue`, `scene.bin`, and `title.bin` together for local emulator or SAROO testing.

### Reproduce the 19-map hardware test

Use a **4 MB expansion** for this configuration. Choose **Live + adaptive (4 MB)**. Confirm **Use source mipmaps** is selected and enable **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color**. Install Blender before preparation for close-up vehicle meshes.

For this experimental build, **Filter lighting + color** also prepares a separate diffuse response for local lights on adaptive opaque surfaces. The converter groups the original diffuse texels by their final palette entries before applying the map lightmap. Static lighting and texture indices stay unchanged. Water and special materials keep their existing treatment. The 16 by 8 fallback now matches each color to overlapping diffuse samples from the 32 by 32 tile on the same face. It keeps the original response when the match would be worse. Prepare assets again for this change. Previously prepared data still loads with its earlier response.

Run **Check game files** and **Prepare game assets** again after upgrading, even if you have older prepared files. Earlier banks lack the scoring cues and carried flag and skull sprites for solo and split screen. Then select **Build playtest**. Keep the resulting three disc files together and private. For a stock console choose **Standard** and prepare a separate set of assets. Frame rates vary, especially during vehicle combat and split screen.

## Developer Build & Tests

- **Host C contract suites (`CMakeLists.txt`):**
  ```powershell
  cmake -S . -B build/contracts
  cmake --build build/contracts
  ctest --test-dir build/contracts --output-on-failure
  ```
- **Python unit & cooker tests:**
  ```powershell
  .\.venv\Scripts\python.exe -m unittest discover -s tests -p "test_*.py"
  ```

## Documentation & Notices

- [Windows Installer Setup](INSTALLER-SETUP.md)
- [Legal Notices & Third-Party Licenses](NOTICES.md)
- [Saturn Third-Party Notices](target/saturn/THIRD-PARTY-NOTICES.txt)
- [Implementation Status](IMPLEMENTATION-STATUS.md)
- [Windows Testing Guide](WINDOWS-TESTING.md)
- [Stub Coverage](STUB-COVERAGE.md)
