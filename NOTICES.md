# HCE+PC-Saturn Legal Notices & Attribution

**Independent Non-Profit Homebrew Prototype — Community Contributions Welcome.**

HCE+PC-Saturn is an independent, non-commercial, non-profit Sega Saturn homebrew prototype created for educational, preservation, and technical research purposes. Community contributions, bug reports, hardware test reports, and pull requests are welcome.

## Non-Affiliation & Trademark Disclaimers

This project is **not affiliated with, endorsed by, sponsored by, authorized by, or supported by** any of the following companies or rightsholders:

- **Microsoft Corporation / 343 Industries / Halo Studios:** *Halo: Combat Evolved*, *Halo*, and *Xbox* are registered trademarks and © Microsoft Corporation. *Halo: Combat Evolved* was originally developed by **Bungie** (Xbox) and ported to PC by **Gearbox Software**, and is managed by **343 Industries / Halo Studios**. All original game names, assets, and trademarks remain the exclusive property of their respective owners.
  - Reference: [Microsoft Game Content Usage Rules](https://www.xbox.com/en-US/developers/rules) (note: publisher guidelines describe conditions on fan works and do not constitute an endorsement or blanket license for this project).
- **SEGA Corporation:** *SEGA*, the *SEGA* logo, *Sega Saturn*, and *NiGHTS* are registered trademarks of SEGA CORPORATION. They are referenced solely to identify target hardware and controller compatibility.
  - Reference: [SEGA Gameplay Video Guidelines](https://support.sega.com/hc-en-gb/articles/44194402112529-STREAMING-GUIDELINES)
- **Bungie** and **Gearbox Software:** Referenced strictly for historical identification of the original Xbox and PC source editions.

## Zero Retail IP Shipped (User-Owned Backups Required)

This repository contains **source code, build scripts, and conversion tools only**. It contains **zero retail game assets, maps, models, textures, audio, BIOS files, SAROO firmware, or proprietary Sega SDK binaries**.

To build a playable disc image, users must run the local installer on their own computer using their own legally obtained copies of the original Xbox backup image and PC retail maps. Any resulting converted assets or disc images are strictly for the user's private personal use and must not be redistributed.

## Third-Party Components & Licenses

All third-party tools and libraries retain their own respective licenses and copyright notices and are fetched/verified locally by the user rather than bundled as binaries in this repository:

- **Jo Engine** (pinned revision `0da145db6181111cd4aa7ac033ff5c9d1b26b3de` — MIT License & retained BSD-3-Clause source headers) and **GCC Runtime Library Exception 3.1**: see [Saturn third-party notices](target/saturn/THIRD-PARTY-NOTICES.txt).
- **Invader** (pinned revision `696830ff80af227e84e7237c2ef26eb2301ed110` — GPL-3.0-only tag layout schemas, read locally by user setup; not bundled here).
- **FFmpeg / FFprobe**, **Blender** (optional for 3D vehicle hull baking), **Pillow**, and **NumPy**: installed locally by the user under their respective open-source licenses.

This repository does not assert a blanket license over third-party dependencies or user-converted retail assets.
