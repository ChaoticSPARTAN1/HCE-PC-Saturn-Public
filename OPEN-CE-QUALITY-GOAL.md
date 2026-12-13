# Open CE Saturn quality goal

## Needler supercombine and sky boundary trial

Run **Check game files** on your own Xbox and PC backups and **prepare game data again** before building the combined 19-map disc. This supersedes older guidance about reusing data. Previous effect banks lack the detonation references and will omit the new blast layers. The same preparation step supports all graphics profiles.

The installer follows the projectile's super detonation to its cloud and electric particles. The runtime uses two compact additive animations for each of the last two detonations. This approximates the original emitters within the existing visible impact budget. The damage tint can obscure the burst. During heavy fire the mixer preferentially keeps the detonation playing while preserving dedicated channels. If every eligible voice is already playing a blast, another sound can still interrupt one.

Test repeated hits on a single target on Death Island. Check the burst and audio under sustained fire. On Boarding Action, look down past the deck edge in single and split screen. The panorama and foreground blend sampler now leave one row of margin at the bottom of the sky bitmap. Verify on a console before relying on emulator results.


## Sky and foreground blending trial

Use the combined 19-map build with the same verified game data. Rebuild the disc for this change. No additional artwork or new installer setting is required. The renderer reads the existing sky panorama where the foreground is clear under reticles, first-person flashes and charge glows. It also handles up to two eligible luminous projectile heads per view. Extra projectiles and distorted trails retain their normal hardware rendering path.

Check Death Island with two players looking across the water. Charge, turn separately, then release. Check for dark marks against bright clouds, visible effects over terrain, and correct view boundaries. Compare with an enclosed map such as Chill Out. Verify line alignment and performance on hardware.


## Death Island plasma audio trial

Use the combined 19-map build and the filtered terrain settings below. You can reuse verified data from the filtered terrain color trial. For a new install, verify your own backups and prepare the data first. Rebuild the disc to include the audio fix.

The normal sound layout remains the first choice. If weapon and vehicle sounds would overflow the available memory with a plasma pistol in the loadout, the loader retries with a smaller reservation for the charge clips. It keeps the usual 11,025 Hz filtered sample rate and selects the combination of 8-bit and 16-bit clips that keeps the most 16-bit data within that space. This can add quantization noise. Grenade, announcer and feedback memory remain reserved.

For a console check, start Death Island with three bots, a plasma pistol and a pistol. Hold and release a charge, check the meter, then try the same match without a secondary weapon. Listen for missing or distorted effects, including vehicle loops and the announcer. Keep your previous disc for comparison.


## Filtered terrain color trial

For this trial, verify your backups and **prepare the data again** before building. Previously prepared maps keep their previous colors. Select Live + adaptive (4 MB), Blend source terrain detail, Prioritize playable areas, and Filter lighting + color. Enable vehicle driving and hybrid vehicles for the combined 19-map driving tests.

The filtered, opaque terrain path keeps the full product of source color and light until conversion to Saturn RGB555. The installer compares palette candidates with the previous result for each texel before relief shading. It preserves the old color if a substitution would worsen squared RGB error or create a new black texel. For higher resolution tiles with relief, the converter also checks for new black texels after grouping by normal. If it finds any, it retains the previous tile and its matching lighting record together. True darkness can remain. This changes neither the number of colors nor the texture dimensions. Compare shaded floors while turning and flying inland toward active players. Keep your previous disc for comparison.

Earlier preparation reuse notes below apply only to their respective trials.


## Inland flight and texture transfer trial

Use the same settings as the vehicle trial below. Rebuild the combined 19-map disc with the existing verified breaking waves preparation. The converter, texture resolutions and lighting banks do not change. New users should verify their backups and run preparation first.

The renderer can fetch complete 96-byte textures from the two RAM regions once the loader has validated their sectors. It keeps sector padding, protected slots, lighting and upload order. Unverified data follows the ordinary checked reader. Check inland Banshee passes with active players on Death Island, turns across the base, Scorpion movement on Blood Gulch and split-screen driver, gunner and passenger views. Keep the previous build until verified on hardware.

## Vehicle movement checks

Build the combined 19-map profile with Live + adaptive (4 MB), vehicle driving and hybrid vehicles. Use the terrain, placement and filtering options below. Verified data with the breaking waves update can be reused. If preparing from older data, verify your own originals and run preparation again before building.

The optional collision cache calculates a conservative upper bound for the length of the map's plane normals at load time. During movement each chassis sphere can skip a detailed contact calculation only when both endpoints and the entire swept volume are proven clear. Unknown cases use the existing collision routines. This change keeps all vehicle probes and controls, including passenger and gunner controls. Test tight turns, slopes, landings, reversing, split-screen play and inland flight with active players.

## Death Island breaking waves

Select Live + adaptive (4 MB) and Filter lighting + color, then verify and prepare your backups again. Use the combined 19-map settings below. An earlier prepared bank retains its earlier shore. The source wave mask, both foam samples and the fine detail layer now use their original scales and offsets. The installer blends them with the beach and water pixels stored in the fallback textures underneath, keeping existing wave geometry and cutouts.

This is a static approximation. It cannot follow the camera through a transparent wave, move the foam over time or account for the higher resolution texture selected at runtime. Surfaces with no matching beach or seabed keep the original conversion. Inspect both shores and both player windows.

## Death Island water sampling

For this change verify your own backups and run preparation again. Use the combined 19-map profile with Live + adaptive (4 MB), Blend source terrain detail, Prioritize playable areas and Filter lighting + color. Build the disc after preparation. A build using previously prepared textures will retain the earlier water.

The adaptive conversion reads both original ocean shaders. It uses each ripple's bitmap, map offset, repeat count and relative contribution at the static starting phase. Ripple scale comes directly from the shader. The converter filters the source pixels according to their area on each surface. This changes the baked textures without adding geometry, runtime animation or camera-dependent reflections. Compare views at the beach and from low flight in both player windows.

## Vehicle clearance optimization

Use the same GUI settings and inputs as the rigid collision trial below. Rebuild the combined disc with vehicle driving enabled. The worker computes the bounds from the selected mass points and any rigid support vertices at build time. The prepared maps and vehicle art do not change.

A bounded map traversal can prove that the entire vehicle movement lies in empty space. It checks both positions and includes room for the rotating supports. A possible contact, a full traversal stack or a missing bound uses the normal detailed checks. This shortcut does not alter the simulation tick rate or draw distance. Compare turns near walls, ramps, hill crests, air turns and split-screen crew views with the earlier build. Keep both discs until console performance is verified.

## Rigid vehicle collision trial

For the combined build, keep the original vehicle driving and hybrid vehicle options enabled. Use the 19-map settings in the next section. The GUI build worker reads the verified hybrid bank and selects exposed chassis vertices for both Ghost variants, the Scorpion and the Banshee. The cooker excludes rotating gun and turret sections. Original physics spheres remain enabled. The extra points are compiled into the driving header, so prepared vehicle data from the previous shoreline build can be reused. For a new installation verify your backups and prepare the assets first.

Compare low passes, takeoff, wall turns, stationary turns and reversing on slopes. A narrow point probe can miss a contact on an edge or between two selected vertices. Vehicle rotation can stop sooner at a wall. Warthog wheel rendering is unchanged. Check terrain draw order and both views in split screen. Keep this trial separate from a known working disc until console performance and steering are verified.

## Vehicle and shoreline test

Use **Live + adaptive (4 MB)**, **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color** for the 19-map comparison. Check your original files and prepare again before building. Keep your previous prepared data and disc separate. The older 14-pose bank still works with its earlier rider behavior.

The installer adds six original multiplayer biped clips in both editions. The Warthog driver, gunner and passenger, Ghost driver, Shade operator and Scorpion left front passenger use the first frame of the corresponding mounted animation at five mirrored view angles. Passenger poses use the rifle posture. Different held-weapon postures, animated steering, recoil and exact per-pixel occlusion are outside this trial. The Banshee pilot stays part of the closed model. The Scorpion driver stays inside the hatch.

The match places parked vehicle collision hulls against the original map before drawing them. Check slopes and walls while boarding, driving, reversing and exiting. A clear hull does not guarantee correct mesh sorting.

On Death Island the adaptive texture pass projects the original water material onto submerged beach and seabed samples. It uses filtered reflection and ripple textures with a fixed water height. This is static shading on existing geometry. Check both player views and transitions between near and distant surfaces.

## Dynamic lighting on lower-resolution surfaces

Use **Live + adaptive (4 MB)** and **Filter lighting + color**. For the 19-map comparison also enable **Blend source terrain detail** and **Prioritize playable areas**. Check your original game files, prepare the data again and build the combined disc in the GUI. This creates version 7 prepared lighting. Earlier preparations can still be used with their original features. The new lighting requires another preparation. Keep an older working disc for comparison.

On a surface with no existing low-resolution light record, each opaque base color can use a normal from the matching area of its source-derived detail tile. The base palette stays intact. Missing normals and masked tiles do not receive this extra response. The extra data shares the existing 1 MB per-map lighting limit and does not allocate additional texture slots. Check projectile lights, explosions, muzzle flashes and split screen near large surfaces. Lighting is still sampled at the patch center and limited to the available palette budget. The original surface and detail palettes are processed first. Up to sixteen matching base-surface requests can wait per batch. The renderer evaluates up to eight additional base palettes per view using only space left in the existing 24-palette buffer. Full output parity and console performance need testing.

## Experimental near-surface detail

For this 19-map test select **Live + adaptive (4 MB)**, **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color**. Use the GUI file check, preparation and combined disc build with the original backups. A verified version 6 preparation using the same options can be reused. Keep the previous disc for comparison. Standard mode remains available.

The renderer clips close surfaces to each viewport plus a six-pixel margin where the viewport fits inside the original limit. For a large narrow crop of a 64 by 64 source tile it can occupy two adjacent texture slots and sample 64 by 32 or 32 by 64 instead of 32 by 32. At most one crop per draw batch gets this extra space, and only when fewer than twelve slots are requested. No additional texture memory or private artwork is required. Existing prepared assets supply the colors, normals and lighting.

Watch the Boarding Action deck stripes, nearby floors in Chill Out and Wizard, and the ground in Blood Gulch while walking and turning. Check split screen and vehicle views. Detail can still change when the crop, projected area or available slots change. Console timing and physical controls need separate testing.

## Experimental collision and streaming comparison

With **Live + adaptive (4 MB)** the game keeps 128 decoded collision nodes in 4 KB of work memory. It checks the full node number and invalidates the table on map load. Rays and moving bodies use the same source planes, uncertainty and children. The original traversal remains available for older collision formats and configurations without the cache.

The renderer groups adjacent video memory writes from verified RAM in the existing sector buffer. It drains the buffer before a sector read, slot discontinuity or wrap. Unverified reads still require their normal validation.

When one frame evicts at least the entire texture pool, later batches try to reuse the same upload area. Slots required by the current draw remain protected. The area moves each frame and ordinary rotation resumes once evictions drop to half the pool or less. Check distant and nearby surfaces during rapid camera changes and two-player matches.

Use the same verified version 6 prepared data with **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color**. For new setups verify the original files and prepare them in the GUI as usual. This is a separate comparison build. Preserve your previous disc and installer. Console timing, the inland flight over Death Island, the Warthog camera and indoor floor stability still need review.

## Experimental split-screen flash isolation

In a two-player match each view receives its own damage and shield color offset. The HUD switches VDP2 color banks in the divider using SCU timer 0 during a flash. Keep this timer free when adding other features. Single player retains the full-screen offset. Rebuild the disc using the same prepared data and settings as the perspective trial below. No new assets or conversion steps are required.

On a console check both players taking damage separately and together, then return to single player. Look for color bleeding into the other view, tinted borders or a line at the split. Verify driver road visibility, gunner alignment and passenger sight changes for both Warthogs in both player slots. Hardware validation is pending.

## Experimental perspective build

The **Live + adaptive (4 MB)** setting in this package also corrects the texture coordinates of large clipped quads using relative camera depth. It uses the original source images, including the close-up tiles, and reuses matching texture uploads when draw order changes. The sampler estimates the perspective across sixteen blocks per eligible sprite. Small polygons, unclipped surfaces and triangle sampling retain the previous path. A clipped quad can still change shape or detail as the camera moves.

For the 19-map test enable **Blend source terrain detail**, **Prioritize playable areas** and **Filter lighting + color** as well. A version 6 prepared set from the preceding package with these same options can be rebuilt directly. For fresh installations use the normal game file check, preparation and disc build steps. No extra conversion or asset files are needed. Standard mode remains the default. Use the previous installer for a comparison without the new perspective and upload changes.

This preview is for comparison. A steeply angled surface can still shimmer, especially when walking across the striped platform on Boarding Action. Frame rate varies with camera, gameplay and map. Physical console testing is pending.


Improve map texture clarity, source-matched light response and vehicle frame times across all 19 maps. Keep the original game and the current playable build intact during development.

## Required for every change

1. **Use Open CE as the visual reference.** Trace every texture, normal, color, animation, mask, material and light to an identified source, edition, dependency and conversion rule from the supplied backups. Never invent missing detail, mix unrelated effects, paint in highlights or substitute generated material. Record unresolved references and retain the prior verified path. Mark hardware approximations explicitly.
2. **Keep the GUI installer current in the same change.** All required extraction, conversion, options, defaults, size checks, hashes, readback tests and setup instructions belong in the installer path. No developer-only conversion step or prebuilt private bank may be required. Support a clean run from the user's own verified backups. Recheck old prepared data and make incompatible caches request regeneration.
3. **Verify before promotion.** Build with the GUI workers, verify 19 maps and the disc payloads, exercise map changes, split screen and both pad types, compare matched gameplay and timing, and inspect actual captures. Keep all source-derived assets, captures, disc images and private receipts out of the installer source package. Keep hardware results separate from emulator results.
4. **Retain gameplay and visual quality.** Preserve vehicle types, camera behavior, seats, steering, physics, effects, collisions, audio, bots and multiplayer. No detail removal or change in gameplay rules to inflate performance. Record regressions and retain the known build until checks pass.

## Work list

- [ ] Reproduce dark patches and rapid floor changes while walking forward, reversing and strafing across indoor maps. Check identical routes with live palette updates on and off. Track isolated black pixels, near-texture switches, visibility errors and return-to-pose stability separately.
- [ ] Correct vehicle cameras and targeting reticles per occupied seat. Start with the regular and rocket Warthog driver, then cover gunner, passenger and all other supported vehicles. Trace the original seat, camera marker, track, pitch limits, HUD and mounted weapon through the supplied Open CE sources and GUI installer. Check whether the seat should have a reticle at all. Reject unrelated handheld fallbacks. Align targeting feedback with the actual seat aim, check camera clipping and road visibility, and verify boarding, switching and exiting in both single view and split screen. Save matched emulator captures and measure timing.
  - [ ] **Driver framing first, regular and rocket Warthog.** Treat the reported road view and overlapping driver marker as two separate issues. Match the same seat, location, heading and field of view in the supplied original and the Saturn build. Check the horizon, turret clearance and marker registration at boarding, while steering and on slopes. Verify whether the source auto-level pitch also applies at entry, how quickly the camera returns on throttle and whether the extra split-screen pullback is justified. Do not move the HUD to hide a camera error.
  - [ ] **Seat changes and targeting.** Confirm driver unit marker, mounted gunner sight and passenger held-weapon sight independently. Check target feedback at near and far range and during entry, exit and re-entry. Test both controller assignments, each split viewport and solo play. Record matching captures and verify source HUD and camera extraction in a fresh GUI preparation before accepting adjustments.
- [x] Measure texture representation, source UV coverage and normal-map limits across 19 maps.
- [ ] Test footprint-aware sampling and palette allocation against direct source renders on Chill Out, Blood Gulch and Timberland. Guard alpha-tested edges, decals, lightmaps and emissive surfaces. Do not smooth the final framebuffer.
- [ ] Compare selective larger near-surface textures and better texel allocation against the current fixed patches. Update bank versioning, sector packing, cache budget, VDP1 commands, clipped surfaces, normal lookup and GUI validation together. Check streaming, cache misses, memory limits and distant transitions on all 19 maps.
- [ ] Qualify baked relief as a separate GUI option alongside standard and live shading. Measure live lighting separately from the texture pass.
- [x] Verify the shipped light records and direct source attachments in all 19 supplied maps.
- [ ] Match muzzle attachments, projectile travel, world and actor impacts, detonation and sustained effects separately. Include frag and sticky grenades, Needler supercombine, rockets, flame burn, plasma pistol charge and charged release, and vehicle effects. Require an actual source dependency for each. Check intensity, timing, color ranges, radius, falloff, occlusion and simultaneous lights using captures and counters.
- [x] Benchmark duplicate vehicle pose staging. Reverted the trial after no measurable gain.
- [ ] Profile transforms, face submission, scene sorting, lighting, cache transfers, background simulation and split-screen work independently. Investigate reusing unchanged per-tick state, static geometry and palette work. Preserve camera-dependent work per view. Compare fixed and moving routes before accepting a change.

## Source color sampling trial, 12 December 2026

The opt-in Filter lighting + color path now prepares version 6. Earlier version 5 assets keep their original textures. The current GUI can build either set. Select Live + adaptive (4 MB), Blend source terrain detail, Prioritize playable areas and Filter lighting + color, then prepare again. The new sampler uses a bounded grid of two, four or eight taps per axis in the selected original mip. It follows the source UVs, wrapping the original color and blend weight together. It only replaces a verified opaque patch with a retained mip chain after an exact match against the unfiltered conversion. No framebuffer filter is used. The runtime executable, reticles, geometry, surface references, tile assignments, lights and floor ordering data match the preceding vehicle HUD trial.

Across 18 large upward-facing patches per map, RGB root mean square error against a 12×12 integration of the original full-resolution base per output texel fell from 4.24 to 2.85 on 16×8 grids and from 3.79 to 2.95 on 32×32 grids. The reference uses the same detail layers and lightmap sampling. The comparison includes palette conversion before bump shading. Eleven of 684 comparisons got worse. Palette allocation and true in-motion transitions still need separate review.

Across 19 matched emulator pans the fixed-screen reversal count fell from 1,460 to four. All four were at the Boarding Action stripe. Both versions reproduced the sampled pixels on returning to each settled camera pose. The 19-map pan test found no isolated near-black pixels in either version. The filter can reduce fine contrast, including the yellow stripe. Blood Gulch gained 91 changes of exactly 32 luminance steps at one pose without an immediate reversal. Investigate the tile transition before promotion.

Three moving routes matched in both directions. Boarding Action still had 96 transient dark samples, previously 369. Rat Race and Derelict had none under the same test. The peak change in mean brightness on Derelict increased from 10.99 to 11.77. Two additional routes drifted and five were stationary. No claim of fully stable floor rendering is warranted.

Over 26 emulator scenes the previous vehicle HUD trial and this trial averaged 8.73 and 8.75 FPS respectively. Nine vehicle scenes averaged 6.87 and 6.82 FPS. Four split views averaged 6.32 and 6.27 FPS. The largest individual loss was five frames on Wizard. Treat this as a texture quality experiment. Confirm frame time, marker visibility, seat pitch and transitions with both controllers on physical hardware before promotion.

## Indoor movement and effect lighting trial, 12 December 2026

Select Filter lighting and prepare the source data again for version 5. The GUI build retains the earlier data path for existing packages. The new format extends each lighting bank by 60 bytes before padding. The original map textures, normal fields, surface colors, floor tables and earlier light records remain unchanged.

A close clipped surface can fill the view when the center of that surface is beside or behind the camera. A single specular response from that center could then flash across the whole visible floor. Using a shared camera ray removed much of the flash while walking but introduced 333 threshold crossings during the Rat Race turn. That experiment was rejected. The current trial retains the surface half vector and fades just its specular strength by the squared positive alignment between the direction to the patch center and the current view. Both cameras supply their own direction. The adjustment can darken highlights and does not smooth the final image.

At a fixed downward pitch, sampled positions from forward movement were replayed in the emulator in both directions. The largest step in mean 8-bit brightness of the 99 by 63 floor region decreased from 30.54 to 16.41 on Rat Race, 25.90 to 10.99 on Derelict and 15.95 to 5.80 on Hang 'Em High. Wizard and Boarding Action were unchanged at 22.00 and 11.61. These five forward comparisons used 46 matched transitions each. Movement of objects and changes in visibility can also affect this measure. Dark patches and shimmer elsewhere remain open.

The installer checks source attachments, vehicle mounts, individual triggers and projectile dependencies. Filtered banks include the attachment records for both grenade bodies, fuel rod exhaust, the Warthog and Scorpion flashes and the Ghost bolt. Six PC banks also include the rocket Warthog flash, both Banshee projectile lights and the Shade bolt. The PC handheld donor follows the gameplay conversion. Unsupported slots remain zero. Runtime lighting tracks projectile position up to contact and grenade position while attached. Four concurrent pulses, one strongest direction per patch, the upper source color, approximate attenuation and a limited palette budget remain constraints. A changed palette does not establish that a particular pixel was visible.

## Vehicle seat and HUD trial, 12 December 2026

Prepare the data again in the GUI. The installer follows the seat unit HUD for the driver and follows the actual mount to the weapon HUD for the gunner and single-seat vehicles. It reads the source sprite registration, scale, color, offset and viewport rules. Both Warthogs share a driver marker. The active mounted weapon distinguishes the regular and rocket gunner sights. A passenger retains the selected handheld sight. The driver overlay has no targeting color changes. A rider cannot select another occupant of the same vehicle for target feedback. The targeting calculation now reuses the rendered camera instead of performing a second collision sweep.

The Warthog driver starts at the seat auto-level angle. Vertical input follows the seat rate and range. Returning toward this angle under throttle with no vertical input is an approximation. The third-person camera uses the existing source track and the passenger camera uses the rider marker and source pitch limits. The existing split-screen pullback remains. Verify framing on physical hardware and compare track interpolation, aim parallax, rider clearance and seat changes against the original before promotion.

The 19 verified maps produced the same 188 vehicle overlays as their edition's selected source banks, including both layouts. The 36 original handheld images and 28 scope payloads remain identical. When all colors fit, the new reticle bank stores a lossless 256-entry table and byte indices. More colors select the uncompressed layout. The two representations in the test were 19,578 and 54,044 bytes. All 21,562 decoded pixels and 204 host-render comparisons matched. No reticle atlas is included in the source package.

## Earlier vehicle seat audit, 12 December 2026

The private source check followed 75 Warthog seat records in the 19 supplied maps. Those records cover 19 regular and six rocket variants. Tag availability does not establish that a vehicle spawns in a particular match.

| Occupant | Source path to verify at build time | Status |
| --- | --- | --- |
| Driver | Seat unit HUD background, reticle atlas sequence 14. Both variants use a pitch auto-level field of -18 degrees. | The renderer substitutes an assault-rifle ring. The camera applies a separate fixed downward rotation of about five degrees. The targeting check omits that rotation. |
| Gunner | Neutral crosshair from the mounted weapon HUD, sequence 2 for the regular vehicle and 16 for the rocket vehicle. | Uses the same handheld fallback as the driver. Verify turret orientation and target feedback in both viewport sizes. |
| Passenger | Seat unit HUD has no background reticle. Follow the held weapon HUD and the rider camera marker. | Check the current handheld path, zoom and marker placement with both players. |

For the next installer change, read the seat HUD and mounted weapon references from the supplied maps. Verify atlas sequence, color, scale, registration, view type and anchor. Include the selected presentation in the prepared data receipt and retain a migration path for existing data. Do not use a sequence number by itself to identify an image. Read the seat auto-level field separately from camera track position and orientation. It is not a fixed render pitch. Reconcile camera and targeting transforms before testing. Check vehicle and on-foot transitions per controller and compare against source views. The floor trial predates the vehicle HUD changes above.

## Static collision search trial, 12 December 2026

The adaptive 4 MB build can reuse a proven starting path through the immutable collision tree. The installer accepts the same version 4 data. The runtime binds 128 records when loading the map. Queries must fit the tested radius around a two-unit cell. A full cell key comparison precedes reuse. The stored path only spans planes with strict clearance for both endpoints, the swept body and the bevel threshold. The skipped nodes still count toward depth and visit limits. Near a boundary the regular traversal continues. The separate branch cache uses the validated normal bound to reject far planes before the bevel pass. Actor and vehicle contacts, dynamic objects and visibility remain separate.

All 51,439 collision calls captured during the 26 instrumented scenes matched the uncached reference and the recorded results, including 14,323 contacts. Additional tests around map geometry matched 1,045,468 successful calls and 63,782 error cases across all 19 maps. The comparisons check status, visit count, plane, fraction, contact flags and normal. Capacity errors preserve the caller's output. The timing builds and recordings are excluded from the installer.

The previous filtered build and this trial averaged 8.23 and 8.74 FPS across 26 emulator action replays. Nine vehicle routes went from 6.16 to 6.77, four split-screen encounters from 5.41 to 5.73 and 17 on-foot routes from 9.52 to 9.97. The Blood Gulch Ghost lost three frames over 246 video fields. Four on-foot sections also lost frames. Solo navigation averaged 17.04 and 17.08 FPS across all 19 maps. Three two-player navigation runs averaged 9.17 in both. These are equal-field comparisons in a 4 MB emulator. Timing can change simulation and visible action. Real hardware, map switching and both physical pad types remain to be verified.

## Filtered lighting directions, 12 December 2026

Filter lighting version 4 includes the earlier indoor ordering work. A five-map diagnostic isolated the moving bright flecks on Rat Race. Removing only the specular response reduced 199 rapid brightness reversals to zero in the test window, while Prisoner and Boarding Action were unchanged. The diagnostic build is excluded.

When validated source normal levels are available for an opaque patch with a specular key, the installer averages the four half-texel samples around each center. It stores the mean source direction for each palette entry without stretching it back to unit length. This softens the response of variable normals to both highlights and dynamic lighting. The operation happens during conversion. All 19 texture payloads and the baked palette colors match version 3. Only the direction tables and checksums changed. Use the same GUI options and prepare again. Keep the earlier version for comparison.

## Indoor platform ordering trial, 12 December 2026

The filtered trial now uses version 3. On Wizard the depth change below removed the first flash but two supports still drew through an opaque platform. The installer finds conservative interiors of horizontal quads in the verified projection geometry and records the unique patches entirely below each interior. Only an eye inside that column and above an emitted platform can trigger the ordering correction. Both views keep all their draw commands. Matching patch references, lighting and texture bytes were verified against the depth trial. The 19 banks hold 115 regions and 1,074 links, with three banks growing by one sector each. Earlier data without these tables follows the previous renderer path.

In an expanded Wizard window the count of pixel brightness reversals fell from 383 to 265. All 21 additional views around and below the platform matched the previous build. Reversals include moving edges. The smaller floor sample below still has 1,659 across 19 maps, including 1,437 where the camera crosses the Boarding Action stripe. No isolated near-black samples were detected in that window. This is limited emulator evidence. Inspect moving transitions, other platforms, split screen and real hardware before promotion.

Across 26 equal-duration emulator action comparisons, combined FPS went from 8.19 to 8.23. The nine vehicle runs went from 6.28 to 6.16 and four split-screen runs went from 5.46 to 5.41. Treat this as a visibility experiment. A separate timed run attributed about 16% of vehicle frame time to map texture binding. Timers overlap and the instrumented executable is excluded from the test build.

## Clipped surface depth trial, 12 December 2026

The latest adaptive experiment includes the filtered normals and shared highlight tables below. A trace on Wizard found an opaque floor at height -2.75 interleaved with a separate metal strip below -3.14. For large, close, textured clipped pieces sorted by center, evaluate depth at the average projected vertex position by averaging reciprocal depths. Keep the other sorting paths and the same geometry. This fixed the measured strip flash. Another Wizard view still shows some underlying geometry. These results do not establish perfect visibility.

In the same 19 forward and reverse sweeps the fixed floor region dropped from 13,464 reversals to 1,659. The transient triangle on Wizard dropped from 322 to zero in that region. The rest were on Boarding Action (1,437), Rat Race (199) and Prisoner (23). Returning to the same pose matched all 1,159 regions in each build. Other views may still show artifacts.

The 19 camera pans averaged 19.86 and 19.92 rendered FPS in Yabause. Death Island dropped from 14.17 to 13.17. Across 26 action tests matched to the shortest of three runs, the previous build averaged 8.25 and this experiment 8.19. Six action clips lost one to nine frames. Nine vehicle clips averaged 6.23 and 6.28, four split-screen clips 5.57 and 5.46. No hardware pass is claimed. Keep the earlier packages for comparison.

## Indoor floor stability, 12 December 2026

Select Filter lighting in the GUI and prepare again for filter version 2. Lightmaps still use the previous interpolation. On verified opaque patches, the source bump texture now uses the local UV footprint to select and interpolate retained levels before applying the original tangent basis. Invalid vectors and missing levels retain the prior sampler. A repeated clipped surface may share its changed highlight palette only within one camera and draw list, with the same resolution and lighting record and no active local lights. Texture slot limits are unchanged. The separate full 64×64 output trial is excluded.

The Xbox Longest and Rat Race floor samples reference the same metal plate bump bitmap. Disabling highlights in a diagnostic reduced the bright and dark changes on those surfaces. The test disc keeps highlights enabled. Across the 19 maps, 60,892 fallback patch evaluations used source normal mips. Disc readback found changes to 54,088 fallback tiles, 8,045 near tiles and 3,165 fine tiles versus filter version 1. Scene geometry, light attachment data and title audio were preserved.

Yabause with 4 MB expansion rendered 61 camera poses in forward then reverse order per map. Each pose settled for four rendered frames. Positions and angles matched across both builds. The 104×57 region at x 62, y 136 avoids the reticle, gun and tracker in these poses. An 8-bit RGB luma change of at least 32 followed by a return within four levels counted as a reversal. This measures fixed screen pixels, so real edges moving through the region also count. Across the 19 forward sweeps, reversals fell from 13,464 to 1,981. Returning to the same pose reproduced every sampled pixel in both builds. The four-neighbor isolated near-black test fell from three hits to zero. This does not prove that all floor artifacts are gone.

Remaining reversals included Boarding Action (1,437, including hazard stripes), Wizard (322, including a transient triangle), Rat Race (199) and Prisoner (23). Check distant transitions and ground detail during live play. Rat Race still looks dark. Filtered highlights can appear softer.

| Matched emulator route | Version 1 FPS | Floor trial FPS |
| --- | ---: | ---: |
| 19 camera pans | 19.86 | 19.89 |
| 26 action replays | 8.24 | 8.29 |
| Nine vehicle encounters | 6.23 | 6.26 |
| Four split-screen replays | 5.57 | 5.46 |

Five action clips lost frames and the Death Island camera pan lost 1 FPS. All nine vehicle encounters recorded boarding. The action tests compare equal field counts per pair and can diverge during play. Recheck hardware, split screen, motion and the remaining defects before promotion.

## Filtered lightmaps and collision cache, 12 December 2026

The adaptive renderer selects up to 12 eligible large projected faces per draw list. Each has a 32×32 slot and can use a cropped 64×64 source. Texture coordinates and geometry remain unchanged. On Blood Gulch patch 4100, the source metal panel covered just nine distinct nearest lightmap samples. Interpolating the supplied lightmap before palette reduction softened the visible steps. Filter lightmaps is optional and changes no cutout or emissive art. The default stays off.

Across 639 sampled patches from 19 maps, texel-weighted mean absolute channel error against an independent bilinear source color and lighting calculation fell from 2.86 to 2.28 on 96 patches without bump shading and 4.68 to 4.33 on 543 with it. The reference omits directional bump shading and is not a console capture. Palette reduction increased error on 91 patches. Inspect highlights, shadow edges and transitions before promotion.

Adaptive builds also cache 128 conservative single-child collision decisions (3,584 bytes). Rebinding the collision planes invalidates the cache. Across 1,109,250 host queries on 19 map banks, results matched the previous traversal including 63,782 matching error returns.

Matched emulator averages for the playable-area baseline and filtered build with cache follow. The lightmap filter alone averaged 19.82 FPS on camera pans. The small differences do not establish a reliable speedup.

| Route | Count | Baseline FPS | Filter and cache FPS |
| --- | ---: | ---: | ---: |
| Camera pan | 19 | 19.83 | 19.86 |
| Solo navigation | 19 | 16.75 | 16.79 |
| Split navigation | 3 | 9.03 | 9.07 |
| Action | 26 | 8.09 | 8.24 |
| Vehicle subset | 9 | 6.11 | 6.23 |

Six action clips lost one to three frames, including two vehicle clips. Keep testing vehicle and split-screen performance. The installer and trial conversions matched across all 19 map and light banks. Disc readback matched 58 files. Physical hardware and controllers remain unverified for this experiment.

## Faster adaptive sampler, 12 December 2026

The current experimental build includes faster 32×32 and 64×64 sampling on clipped faces. It uses the bounds of the packed triangle coordinates to move endpoint checks out of the inner loop, retains the general path for collapsed edges, and handles packed 64×64 quad pixels directly. The installer selects the optimized code when **Live + adaptive (4 MB)** is active. For the right-hand column, enable both **Blend source terrain detail** and **Prioritize playable areas** before preparing game assets. Standard remains the default. Rebuild the disc for the sampler change. Changing the priority option requires preparing assets again.

| 4 MB Yabause | Previous terrain build | Placement priority and faster sampler |
|---|---:|---:|
| 19 camera pans | 20.04 FPS | 19.83 FPS |
| 19 solo navigation runs | 16.71 FPS | 16.75 FPS |
| Three split navigation runs | 8.93 FPS | 9.03 FPS |
| 26 action replays | 7.93 FPS | 8.09 FPS |
| Nine vehicle replays | 5.85 FPS | 6.11 FPS |
| Four split action replays | 5.09 FPS | 5.20 FPS |

With priority held fixed, the sampler alone changed the pan mean from 19.14 to 19.83 FPS. The revised build made 18,695 near submissions, including 10,135 fine crops across these pans. The input camera traces matched in the 19 paired runs. On the host a longer run of the same coordinate contract verified 67,108,864 output pixels against direct interpolation, including near-degenerate triangles. In a separate comparison with the slower sampler, 56 of 57 selected stationary frames matched exactly. The one Boarding Action frame matched the preceding capture. Timing can change which frame is displayed. The test does not establish equivalence of every animation or hardware behavior.

There are still individual slowdowns, especially on the outdoor pans. Danger Canyon went from 27.33 to 23.33 FPS, Blood Gulch from 22.33 to 19.83 FPS and Infinity from 19.33 to 17.67 FPS. Large dark regions, transfer misses, texture coverage beyond the sampled paths, source lightmap accuracy, console performance, controller pairings and gameplay timing remain open. No scenario positions, models, physics, effects, controls or audio were changed for this experiment.

## Placement priority trial, 12 December 2026

The **Prioritize playable areas (4 MB)** checkbox ranks each eligible face by twice its area divided by one plus the squared distance between the closest original scenario placement and the face's axis-aligned bounds. Upward-facing surfaces keep an additional factor of two. The earlier rule gives upward-facing surfaces a factor of four without any distance weighting. Asset selection is independent of the test cameras. Points come from player starts, multiplayer equipment, netgame flags and vehicles in the verified map. No new placement is generated. The runtime still selects tiles dynamically by screen area. The new option stays off by default.

Comparing the two terrain conversions, the 19 banks kept their individual byte counts. All fallback textures, base lighting records and retained tiles matched. Of 10,441 near entries, 4,139 changed which surface they cover. Of 4,256 finer entries, 2,136 changed. This does not increase memory or provide on-demand streaming.

In a separate instrumented copy of the earlier build, the recorder collected projected area and patch ID before lookup and admission, for each command above the area threshold. No recorder entries were lost. The estimate caps each command at one screen before computing the fraction with a prepared 32×32 tile. Averaged across the 19 scripted views, the weighted match rose from 66.93% to 87.79%. These estimates include occluded and off-screen geometry. The camera paths helped compare candidate ranking rules, so these are development measurements. Actual adaptive submissions rose from 15,186 to 18,024, including 7,092 and 9,691 fine crops respectively.

| Yabause with 4 MB, source terrain blend on | Earlier allocation | Placement priority |
|---|---:|---:|
| 19 six-second camera pans | 20.04 FPS | 19.14 FPS |
| 19 ten-second solo routes | 16.71 FPS | 16.50 FPS |
| Three split navigation routes | 8.93 FPS | 8.83 FPS |
| 26 matched action replays | 7.92 FPS | 7.83 FPS |
| Nine vehicle replays | 5.85 FPS | 5.93 FPS |
| Four split action replays | 5.09 FPS | 5.20 FPS |

The action comparisons use the shorter common run for each pair. The small vehicle and split differences do not establish a speedup. Danger Canyon's pan fell from 27.33 to 22.00 FPS. Blood Gulch gained detail but a very dark region persists. Priority can displace tiles needed elsewhere. Inspect other routes, investigate source lightmap sampling and verify on hardware before considering a default change.

## Filtered terrain and adaptive textures, 12 December 2026

Enable **Blend source terrain detail (experimental, 4 MB)** before preparing game assets. The installer selects **Live + adaptive (4 MB)** and source mipmaps. Clear the blend option to compare the same rendering code using the previous terrain. Standard remains the default.

The optional conversion uses the original [environment shader](https://c20.reclaimers.net/h1/tags/shader/shader_environment/), base opacity and primary and secondary diffuse layers at their own UV scales. It only accepts verified blended materials in the supported multiply mode. It estimates the footprint along both patch axes, samples bilinearly and interpolates the retained source mip levels. It uses the same material on eligible distant patches. Self-lit or cutout surfaces, rescale modes, unresolved dependencies and micro detail remain outside this pass.

Disc comparison found 24,378 altered 16×8 patches, 2,728 altered 32×32 tiles and 1,148 altered 64×64 sources. Battle Creek, Blood Gulch, Sidewinder, Danger Canyon, Timberland, Death Island and Infinity contained supported blends. The remaining twelve map pairs, executable and title audio were byte-identical. The runtime still selects patches by projected area. Its 64×64 input supplies a crop to a 32×32 slot only when near clipping retains half a face or less. Large uncut walls and cropped faces without a finer entry can still show large texels. This is a fixed per-map pool. It does not stream missing tiles during play.

| 4 MB Yabause | Adaptive lighting | Adaptive lighting with filtered terrain |
|---|---:|---:|
| 19 solo navigation routes | 16.71 FPS | 16.71 FPS |
| Three split navigation routes | 8.93 FPS | 8.93 FPS |
| 26 action replays | 7.93 FPS | 7.93 FPS |
| Nine vehicle replays | 5.85 FPS | 5.85 FPS |
| Four split action replays | 5.09 FPS | 5.09 FPS |

These matched comparisons isolate the additional terrain blending. They do not measure the cost of enabling the adaptive renderer or lighting. The conversion changes texel and palette data without increasing the record sizes. The pan tests still show blockiness on some outdoor floors. Hardware, controls, transition stability, coverage of uncut walls, micro detail and vehicle frame rates need further work.

In a separate instrumented copy of the adaptive lighting build, 26 replays produced 868 timed frames with no missing VBlank samples. Collision sweeps occupied 30.1% of total measured frame time across 233 vehicle frames and 22.5% across 635 other frames. Vehicle stepping occupied 17.1% in the vehicle runs. These measurements overlap because vehicle code also calls the sweep routine. Keep the instrumentation out of the playtest. Verify any acceleration against hit ordering, normals, contact fractions and gameplay replays.

## Surface lighting test, 12 December 2026

**Live + adaptive (4 MB)** now generates JRL6. The earlier game image remains separate. All 10,441 near and 4,256 cropped source textures match the earlier image byte for byte. For 2,823 near tiles and 1,379 fine crops without a compatible bump texture, the installer interpolates source mesh normals using the texture grid and accumulates them by palette entry. No invented normal map or specular term is added. Four original corners per face allow the renderer to evaluate the local light at the center of a clipped strip. The installer picks the smallest coordinate shift for each face. Disc readback matched all source corners and centers within half a quantization step. Of the 217 unusually large faces, 210 used 1/64 world unit precision and seven used 1/16. All other faces kept 1/128.

A pending muzzle attachment can survive until the first shared presentation within the existing sprite latch window. A bolt continues to use its current position. The installer records lower and upper source colors, flags and falloff for audit. On Saturn the lights still use their upper colors and approximate linear attenuation. The renderer selects one direction per tile and combines matching directions. A palette can change in a hidden surface. An effect can share a contribution mask with a brighter co-located effect. The counters check for an actual RGB555 difference from specular alone. These counters do not prove that each effect is visible on screen.

Across 16 ten-second runs on instrumented 4 MB Yabause builds, near palettes changed 419 times before and 727 after the update. A further 12 downward views, eight pickup runs and 26 action replays covered all 19 populated light slots. The empty fuel rod muzzle slot remains empty. The projectile exhaust is a separate source attachment. Six pickup tests produced a plasma grenade detonation and two used frag. Supercombine appeared in the Chill Out action replay. The 4,700 distinct per-map material impact effect references checked across all 19 maps contained decal, sound and damage parts. There was no separate light tag or nested effect part in that set. Bolts, flame and explosion lights use their own dependencies.

| Matched emulator routes | Close crop | Surface lighting |
|---|---:|---:|
| 19 solo routes | 16.91 FPS | 16.71 FPS |
| Three split routes | 9.03 FPS | 8.93 FPS |
| 26 action replays | 8.03 FPS | 7.92 FPS |
| Nine vehicle replays | 5.78 FPS | 5.85 FPS |

The replay comparison uses equal field counts per pair. Timing and movement can diverge. All nine vehicle replays recorded boarding. The performance difference is small and does not establish a vehicle speedup. The main outstanding issues are seams between independently lit tiles, overlapping lights, source attenuation and animation, occlusion, vehicle effect coverage, frame time and hardware qualification.

## Close surface trial, 12 December 2026

Choose **Live + adaptive (4 MB)** and prepare assets again. The option was previously called Live + 32×32. JRL4 preserves all 10,441 existing near tiles and adds up to 224 finer source tiles per map. The installer samples the original UVs, retained mip levels, lightmap and applicable normal data at 64×64. All 4,256 additional tiles were checked against their bank inventory and layout. Of these, 3,110 have upward-facing normals. The runtime can sample this extra level when near clipping leaves half a face or less. The threshold uses the clipped polygon area in source coordinates. The projected area ranking, twelve 32×32 slots per list and fallback patches are unchanged. This consumes up to 1 MiB of expansion memory for the whole per-map bank and leaves less room for variable pose caching. The two-slot pose reserve remains in effect.

The GUI build worker used the verified prepared base assets with regenerated lighting and texture banks. Disc readback matched all 58 checked payloads, including 19 complete map sets. The host coordinate test checked 2,097,152 samples against direct triangle and quad interpolation. On a 4 MB Yabause setup, 19 ten-second solo routes averaged 17.07 FPS previously and 16.91 FPS with crops. Three split routes averaged 9.17 and 9.03 FPS. The largest solo drop was Chill Out at 24.9 to 24.3 FPS. No patch, scene or map faults were recorded. All maps submitted fine crops. Danger Canyon and Infinity required a separate check looking down at a source player start. A submitted crop may be hidden by another surface. The comparisons on Damnation and Chill Out show clearer texture edges. Several views on Timberland and Blood Gulch remain nearly unchanged.

Keep this mode experimental. A full clean conversion, console and vehicle timings, transition stability, uncut faces, coverage on large outdoor maps and original detail layers still need work. No new visual assets were authored.

## Vehicle submission and texture clipping, 12 December 2026

The second adaptive trial reserves scene commands for one vehicle hull at a time, keeps face order and depth keys and commits only faces that survived the same visibility checks. Wheels and moving parts retain their original transforms. The near quad sampler unpacks the existing 32 by 32 indices once before performing corner interpolation. Its clamp shortcut relies on strictly positive pixel center weights and coordinates already bounded to 0 through 128. The triangle path remains separate. No change to the asset conversion or GUI selection is required. Previously prepared adaptive assets remain usable.

| 4 MB emulator run | First adaptive | With batching and clipping changes |
|---|---:|---:|
| 19 solo navigation routes | 16.87 FPS | 17.07 FPS |
| Three split navigation routes | 9.03 FPS | 9.17 FPS |
| 26 combat clips | 8.27 FPS | 8.62 FPS |
| Nine vehicle clips | 5.95 FPS | 6.01 FPS |
| Four split combat clips | 5.14 FPS | 5.14 FPS |

Instrumentation in a separate build measured 9.52 to 5.21 free-running timer ticks per input face after batching. Mean clip timing fell from 1,646 to 1,501 ticks after the sampler change. These are costs for individual routines. The action samples differ in motion, so the small total FPS change needs repetition. Seventeen of 22 navigation trials were faster, three unchanged, and two slower. Damnation dropped from 17.0 to 16.8 and Infinity from 13.0 to 12.9 FPS. All 19 map and lighting banks matched the previous disc. All nine vehicle replays confirmed boarding.

The host comparison exercised 1,052,672 synthetic projected faces and matched 406,914 emitted commands and sort keys. A separate test checked 1,048,576 texture samples including clamped edges. Of 54 vehicle screenshot pairs, 47 matched byte for byte. In a follow-up with repeated position assignments 23 of 36 frames matched. Player coordinates at sample time do not guarantee identical camera state across simulation ticks. The tests establish command equivalence under identical inputs but leave full visual parity and hardware performance open. Further work includes reducing map staging time, checking varying camera heights and confirming split-screen behavior on a console.

## Adaptive near texture experiment, 12 December 2026

**Live + 32×32 (4 MB)** adds a second resolution to the live mipmap path. At conversion the installer samples original UVs, retained base mip levels, lightmap coordinates and compatible normal maps. It checks that the original base/lightmap pass reproduces the 16 by 8 reference bytes before admitting a surface. It excludes self-illuminating, alpha-tested, shared and unresolved patches. The larger bank uses source-space area with extra weight for upward-facing faces. Upward orientation alone does not establish walkability. Each 32 by 32 tile carries its own indexed palette and optional normal data. The original patch bank stays intact.

The JRL3 sidecar contains the original light records, a per-ID lookup and 628 bytes per admitted tile. The CRC covers the complete unpadded body. The 512 KiB cap limits coverage to 10,441 tiles total, including 6,320 with upward-facing normals. The renderer ranks eligible projected polygons by area, starting at 2,304 square pixels before screen cropping. Twelve slots per physical draw list alternate between two VDP1 regions. Distant surfaces, missing entries and excess requests use the original 16 by 8 textures. There is no background fetch of absent high resolution tiles. A cropped polygon can sample a small fraction of the source patch. The switch may be noticeable during motion. Base, lightmap and normal sampling still omit primary, secondary and micro detail blending. The Battle Creek ground material references all three.

| Yabause, 4 MB | Live mipmaps | Live plus adaptive textures |
|---|---:|---:|
| 19 solo routes, ten seconds each | 17.58 FPS | 16.87 FPS |
| Three split-screen routes, ten seconds each | 10.13 FPS | 9.03 FPS |
| 26 action encounters | 9.01 FPS | 8.27 FPS |
| Nine vehicle encounters | 6.13 FPS | 5.95 FPS |

These are rendered frames per emulated second. Action sequences use equal field counts per pair and can diverge in timing. All 19 maps have confirmed higher resolution submissions. Infinity had none during the measured portion of its solo route and required a different camera angle for confirmation. All nine vehicle encounters reported boarding. Map, patch and scene fault counters stayed clear. The near-plane clipping test checked 1,048,576 source coordinates against direct interpolation. On-device performance, controller pairings, transition stability, universal texture coverage and full material matching remain open. This option stays experimental.

## Earlier mipmap build, 12 December 2026

The GUI worker chain generated a new image from the verified backups with **Baked + live (4 MB)** and **Use source mipmaps**. Readback matched 58 disc payloads, the image, cue and title track. The image matched the emulator comparison build. The standard mode remains the default.

- **Sampling.** The optional converter selects an existing lower source mip on 28,014 surface references across 19 maps, excluding alpha-tested and emitting materials. The result has 96,435 distinct 16 by 8 patches. Mip choice is fixed during conversion. Live camera-dependent resolution changes remain open.
- **Larger patches.** A conversion experiment sampled 187 opaque surfaces across Chill Out, Blood Gulch, Timberland and Damnation. The 16 by 8 samples matched their pre-relief banks byte for byte. Against a 128 by 64 direct base and lightmap sample of each footprint, mean absolute 8-bit channel error was 4.01 with original sampling, 3.88 with source mips, 3.55 at 16 by 16 and 3.45 at 32 by 16. The latter two use the same indexed palette budget. This measures resampling error before relief, excluding detail layers and rasterization. Larger sizes are offline experiments only.
- **Residency.** Yabause with 4 MB, one player, no bots and a short turn on all maps left 952 to 221,784 bytes in the VDP1 texture region. Six levels had enough sampled space to replace all resident patches at 16 by 16. Twelve had less than 1,400 bytes free. These are upper bounds before additional allocations. Test a small near-surface cache with fallback, including both views, before changing the disc format.
- **Streaming.** Sparse misses from verified expansion RAM now copy the requested 96 bytes. CD reads still use entire sectors. In a ten-second Death Island split-screen test, 7,033 patch copies used 675,168 bytes compared with 2,037 sector copies using 4,171,776 bytes before the change. These counts measure staging work. They do not establish reduced disc traffic.
- **Effect lights.** Readback matched source-derived records in 19 populated slots per map, including the verified PC flame donor for Xbox levels. The separate quickflash, supercombine, pistol charge, charged projectile, flame and shell paths now emit events. Four pulses can coexist. The approximation uses upper color bounds. Check visible surface response, falloff, timing and overlap independently. Projectile attachment color does not establish the correct world impact light.
- **Performance.** Over 26 scripted encounters, previous and experimental live builds averaged 8.93 and 9.01 FPS. The nine vehicle encounters averaged 6.23 and 6.13 FPS. Across split-screen clips the averages were 5.41 and 5.30 FPS. Timing and simulation can diverge. These runs show no reliable performance improvement. All nine vehicle tests boarded and all 26 encounters reported zero map, scene and patch faults. Hardware checks and broader input qualification remain open.

## Baseline audit before these changes, 12 December 2026

The test disc has 96,714 unique patches. Most environment surfaces use one 16 by 8 indexed patch with up to 14 opaque colors. Of 98,564 qualifying rendered environment surface references with at least one texel of source UV area, 76,588 span more than 128 source texels and 69,842 span more than 512. Reused patches count once per reference. UV area measures potential undersampling, not visible screen area or lost detail. A detail bitmap is referenced on 86,423 of these surfaces. Presence alone does not establish which detail layer is visible. Chill Out uses base planes up to 1024 by 256 among the sampled materials.

| Indexed patch | Texels | Bytes with 32-byte palette | Whole patches per 2048-byte sector |
|---|---:|---:|---:|
| 16 by 8 | 128 | 96 | 21 |
| 16 by 16 | 256 | 160 | 12 |
| 32 by 16 | 512 | 288 | 7 |

Increasing both dimensions twofold would triple patch storage and cut the number of slots in a fixed memory budget to roughly one third. Current source sampling, cache stride, clipped texture buffers and lighting tables assume fixed dimensions. Enlarging an already reduced patch will not restore lost texture information.

### Effect lights

All 19 disc banks match the converter's source-derived upper color bounds for 11 populated light slots. This validates stored values only. The live renderer uses a bounded palette approximation, has four pulse slots, and does not reproduce the full source color curves. Sprite colors and illumination on nearby geometry are separate.

| Effect | Source RGB upper bound, 8-bit | Current world-light path |
|---|---|---|
| Assault rifle and sniper flashes | 245, 232, 175 | Mapped. Pistol, shotgun and rocket launcher also reference the assault rifle light, but their slots are empty. |
| Needler, plasma rifle, plasma pistol flashes | 255, 55, 255 / 128, 255, 255 / 21, 255, 15 | Mapped. Verify duration and effective light origin in motion. |
| Frag explosion and quickflash | 255, 206, 91 / 254, 171, 46 | Main pulse mapped. Quickflash missing. Rocket explosion references the main frag light. |
| Sticky grenade explosion | 134, 243, 249 | Main pulse mapped. Check attached and free detonations. |
| Needler supercombine | 248, 86, 236 | The super detonation references this light. The renderer currently responds to individual needle detonations and misses the dedicated supercombine event. |
| Plasma rifle and plasma pistol bolts | 128, 255, 255 / 67, 255, 4 | Projectile attachment colors reused on world impacts. A bolt attachment alone does not prove a matching impact light. |
| Plasma pistol overcharge and charged bolt | 21, 255, 15 / 26, 255, 31 | Charge attachment missing from the live pass. Charged bolt stored, but charged impacts take the normal branch. |
| Flame detonation | 255, 203, 45 | Burning light confirmed in the six PC maps. No corresponding world-light event. Verify cross-edition use through the actual PC weapon dependency. |
| Vehicle effects | Per source effect | Vehicle events currently skipped by the live pass. Verify each dependency separately. |

### Vehicle test

The GUI build worker rebuilt all 19 maps using existing verified game data. All non-executable disc members and title audio were identical. A diagnostic removed the repeated pose copy and relied on the existing vehicle motion read. Nine Yabause encounters covered eight variants with a 4 MB expansion, including split screen. Each reported boarding and zero recorded map, scene and patch faults. Over 2,368 comparable fields the baseline averaged 6.23 FPS and the trial 6.21 FPS. Runs diverged in timing and three scores differed. This is inconclusive for a small speed change and insufficient for visual equivalence. The trial was reverted and excluded from the installer. No console pass is claimed.
