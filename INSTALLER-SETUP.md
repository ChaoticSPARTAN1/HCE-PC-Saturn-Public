# Build a local Saturn disc

**Proof-of-concept build.** Community contributions are welcome.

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

## Run the installer

1. Run `INSTALLER.cmd`. Open **Build setup** and choose **Verify and save**. The default paths match the steps above. Leave **External layout reader** blank to use the built-in reader and the included `installer/layout-manifest.json`.
2. Select your own Xbox backup image and PC maps folder. Use **Check game files**, **Prepare game assets**, then **Build playtest**.
3. Open `scene.cue` from the output directory shown in the installer. Keep it together with `scene.bin` and `title.bin`. The combined playtest contains 19 maps.

The backup image, PC game files, dependency checkouts, receipts, and generated disc stay local.
