# Windows Saturn testing

A portable RetroArch 1.22.2 frontend and the project's pinned Yabause core are set up under the private testing directory. The default launcher opens the same 14-map renderer repair as `HCE_TEST_00_COMBINED` on the Saturn card. The prior combined image is archived under `SAROO/BUILD_BACKUPS/HCE_TEST_00_COMBINED`. Physical controller and console performance qualification are pending.

## Launch

- Double-click [RUN-SATURN.cmd](RUN-SATURN.cmd) to run the latest locally verified default image.
- Double-click [TEST-CONTROLLERS.cmd](TEST-CONTROLLERS.cmd) for the separate controller diagnostic.
- Double-click [TEST-AUDIO.cmd](TEST-AUDIO.cmd) for the complete source-clip sound diagnostic.
- Double-click [TEST-MENU.cmd](TEST-MENU.cmd) for the separate logical-menu/controller diagnostic.
- Double-click [TEST-INTERACTION.cmd](TEST-INTERACTION.cmd) for the source-viewpoint/fire-input/sound diagnostic.
- Double-click [TEST-NAVIGATION.cmd](TEST-NAVIGATION.cmd) for continuous first-person free-camera movement and turning.
- Double-click [OPEN-SATURN-EMULATOR.cmd](OPEN-SATURN-EMULATOR.cmd) to open the frontend menu.
- Command line: `python -B tools/run_saturn.py --pads analog-digital`.
- Other pairings: `--pads digital-analog`, `--pads digital-digital` or `--pads analog-analog`.
- Another local image: `--cue <local-cue-file>`; add `--verbose` for developer logging.
- Choose a diagnostic explicitly with `--fixture proof`, `--fixture input`, `--fixture world` (older 8×8 image), `--fixture world-clut` (current 16×8 image), `--fixture audio`, `--fixture menu` or `--fixture interaction` or `--fixture navigation`.
- Run `python tools/run_saturn.py --fixture vdp1-diagnostic` for the original VDP1 stress scene.
- Run `python tools/run_saturn.py --fixture geometry-benchmark` for the original one-versus-two SH-2 benchmark.
- Run `python tools/run_saturn.py --fixture clip-diagnostic` for the near-plane texture comparison.

Default devices are an emulated 3D pad in P1 and a regular pad in P2. Connected Windows XInput gamepads can use the frontend's control settings; actual USB adapters/controller mappings still need testing. This setup does not imply the physical Saturn controllers are connected to Windows.

| Keyboard control | Emulated P1 action |
|---|---|
| Arrow keys | D-pad |
| Z / X / C | Saturn A / B / C |
| A / S / D | Saturn X / Y / Z |
| Q / E | L / R |
| Enter | Start |
| I / K / J / L | Analog stick up / down / left / right |
| F1 | Quick Menu; also available through Command → Menu Toggle |
| F8 | Screenshot to private screenshots folder |
| P | Pause |

The separate input diagnostic also appears on the card as `HALO_CE_SATURN_INPUT`. Both ports start in 3D Precision. Set the 3D pad to O, release the buttons and let the stick center, then hold D-pad Up while moving the stick sideways. `MOVE` and `AIM` should both change. Use the D-pad and face buttons for the same check on the regular pad. The test shows raw reports, action transitions and capture losses.

Tap Start for the diagnostic menu. Down starts calibration, A confirms each measurement, and B cancels. If a drifting 3D stick leaves `NEUTRAL WAIT` at 1, switch to +, release the controls, tap Start, then switch back to O in the menu before selecting calibration. Each port keeps its calibration for the current session. Physical controller verification is pending.

To test the switch, hold D-pad Up while changing the 3D pad from O to + or back. That port should clear `MOVE` and `AIM` and show `NEUTRAL WAIT 1` until you release its controls. The other port should continue reporting movement and aim. The emulator passed both switch directions on each port.

## Scope and provenance

The VDP1 diagnostic also appears on the Saturn card as `SATURN_VDP1_DIAGNOSTIC`. It runs automatically. Expect separate blue and red panels, a white mark near the upper left of each panel, and a moving yellow and cyan checker in each panel. `FRAME` should keep increasing with `BATCHES 4` and `STATUS 0`. For a frozen or corrupt display, record whether each panel appears, whether `FRAME` advances, and any visible `STATUS`, `PHASE`, `EDSR`, `COPR` and `DETAIL` values. Phases 10 through 13 identify command DMA, VDP1 draw completion, initial framebuffer presentation and the VDP1 end-command address. The display passed the pinned Windows emulator checks. Console behavior is pending.

In that diagnostic, A deliberately ends a batch early. Both panels should remain visible and stop moving at `STATUS 8`, `PHASE 13`. B should resume the animation and return both readings to zero. The normal diagnostic runs until A is pressed.

The optional `SATURN_GEOMETRY_BENCHMARK` card entry runs once and displays its results. Expect `MISMATCHES 0`, `RESULT 8A7175EA` and two distinct stack addresses. `SERIAL` and `SPLIT` are the last round's CPU timer ticks. Console values can differ from the emulator.

The `SATURN_TRIANGLE_WINDING` card entry displays original geometry on black. The upper row should show a yellow-green shape and a purple shape. The middle row should show blue and green triangles and a yellow quad. The lower area should show red and white triangles with a teal shape near the bottom center. All eight shapes should stay visible. Extra orange, cyan or magenta faces indicate an unexpected result.

The `SATURN_TEXTURE_CLIP` card entry alternates between three and four corners automatically. Expect matching outlines on both sides and `STATUS 0`. With three corners, the stripes should match on both sides. With four corners, the right shape should omit the white stripe. The Windows emulator passed all four sampled poses.

The separate audio diagnostic plays one complete original pistol sound at its original 22,050 Hz mono rate. It repeats automatically after 240 V-blanks; A requests replay when idle. This repetition is a test pattern, not weapon fire timing. The image is also available on the revalidated card under `SAROO/ISO/HCE_PC_SATURN_AUDIO`, with readback verification and its own backup folder. Emulated output has been captured and reproduced; the full game mixer, spatial sound, long-clip streaming and physical-console sound remain unqualified.

The setup uses HLE BIOS emulation, with no BIOS download. HLE is adequate for the current fixture; compatibility differs from a real BIOS and hardware. A serial core build can log an unavailable thread-option query; it does not prevent the tested display route. Use the separate automated capture harness for reproducible checks and real hardware for eventual frame-time qualification.

Official frontend [Windows download](https://www.retroarch.com/platforms.html), version 1.22.2 (69a4f0e). [Yabause core documentation](https://docs.libretro.com/library/yabause/) describes optional BIOS/HLE behavior. Core source remains pinned to [8926b0c6c347f8c5c755911ddb0ac695420ffbf8](https://github.com/libretro/yabause/tree/8926b0c6c347f8c5c755911ddb0ac695420ffbf8). Archive, executable and core hashes are recorded privately. Dependency binaries and their bundled notices remain private; nothing was installed system-wide or published.


The logical-menu diagnostic starts at a title screen. A or Start on either pad claims menu ownership; use the D-pad, A to select and B to go back. Quick Battle retains all 19 map choices and adds LOCAL HUMANS; bots can be reduced to zero. Settings adds EDIT PLAYER for independent profile/control choices. Saving, launching and calibration are recorded requests in this fixture, not completed operations. No profile is written. The separate controller diagnostic provides measured calibration. The menu test uses platform-font labels while original menu art and font rendering remain unfinished. It is also copied/readback-verified under SAROO/ISO/HCE_PC_SATURN_MENU, with its own older-build folder.


The current private retail-menu proof is under `build/saturn-retail-menu-v12`. Open `menu.cue` in the Windows Saturn emulator and keep `menu.bin` and `title.bin` beside it. Start opens the original four-row main menu. Select Multiplayer, then Split Screen to reach the Saturn match setup and map cards. This proof verifies the moving ring, original music and cues, and the launch request. The physical Saturn has yet to run this mixed-mode image. The offline ring asset cook uses NumPy and Pillow.

The interaction diagnostic combines one 304×80 source-world viewport, two authored viewpoint choices and original pistol sound requests from either pad. Tap Start for its menu; Left/Right toggles viewpoints, Up resets the first pose, A cycles the preset, Down starts optional session calibration, and B/Start resumes after released controls. Calibration uses A to confirm and B to cancel. R requests a complete sound when idle; busy requests are counted without cutting the original tail. This image has no free movement, aiming, collision, weapon model, hit detection, damage or game firing cadence. It is copied/readback-verified under SAROO/ISO/HCE_PC_SATURN_INTERACTION. HCE_PC_SATURN_TESTS.txt at the card root lists all five diagnostic entries and their controls.

The navigation prototype is copied/readback-verified at SAROO/ISO/HCE_PC_SATURN_NAVIGATION. See NAVIGATION-TESTING.txt and the updated card-root HCE_PC_SATURN_TESTS.txt. It supports continuous camera movement, yaw/pitch, rise/descent, reset, both ports, calibrated stick input and the original complete pistol sound. It has no body collision, game movement physics, weapon hits/damage or multiplayer match. Complex views reach the unchanged command limit and stop visibly; reset the console to retry. The attempted full-turn sweep did not pass. No physical-console FPS or fidelity result is claimed.
