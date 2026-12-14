# Changelog

All notable changes to ReTri are listed here.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org). See `CONTRIBUTING.md` for the release steps.

## [Unreleased]

### Changed
- PS4: drive the game's display timing from VideoOut vblank events.
- PS4: report completed display flips alongside submitted frames.
- PS4: use fixed-width copies when converting complete block-linear texture rows.
- PS4: use one vectorized comparison for the game's memory compares.
- PS4: avoid clearing buffers before complete file reads.
- PS4: omit guest function-entry instrumentation in normal builds.
- PS4: render the 3D scene at 75% of the display in Auto, with bilinear upscaling.
- PS4: reuse the startup RomFS walk at the first game mount.
- PS4: start scanning cosmetic textures after the splash and reuse small vertex ranges and zero uniforms where possible.
- PS4: track heap page writes to reuse vertex and index ranges across imported chunks, instead of copying them every frame.
- PS4: log the package version and track where the renderer stages data.
- PS4: copy small compute results within imported heap chunks on the GPU when a uniform can use the copy.
- PS4: run common single-precision vector multiply-adds in AVX, with fused library arithmetic for edge cases.
- PS4: use vector byte shuffles for ARM table lookups.

### Fixed
- PS4: show a native loading screen until the game or setup screen is visible.
- PS4: read only the needed parts of button prompt archives on startup.
- PS4: load the optional cosmetics index in the background when needed.
- PS4: decode the game's WebM videos, including the title sequence.
- PS4: reduce render memory use and handle failed shader allocations.

## [0.2.1] - 2026-12-07

### Fixed
- Windows: `eowrecomp.log` now always shows the latest run. It could stay on an older one.
- Remove tilt-shift blur: the top of the screen is now sharp too in places that blur by distance, such as the
  castle town square, the castle hall and some caves (#190).
- Windows and Linux: shadows on some objects no longer flicker, as seen on the beach when the camera moves (#195).
- Less stutter the first time some places and effects show: 198 more shader variants are prepared on the start
  screen.
- Windows and Linux: NVIDIA RTX 50 cards no longer crash (device lost) with some particle effects, such as
  lighting a fire in the northern Zora camp (#197).
- Windows and Linux: Intel graphics run much faster (#210). The shader cache is rebuilt once on first start.
- Windows and Linux: AMD graphics run faster, most on integrated graphics (#137). The shader cache is rebuilt once
  on first start.
- Windows and Linux: trees and grass no longer pop in and out around Hyrule Castle and in other busy places, and
  cut grass no longer flashes back (#152).

## [0.2.0] - 2026-12-01

### Added
- Updates: release builds on macOS, Windows and Linux now update in place from the start screen (Update in the
  update dialog; macOS through Sparkle). Download stays there too.
- Android: nightly builds now include the APK (`android.apk`), signed with ReTri's own key.
- "Remove tilt-shift blur" setting (General tab, Off by default): the top and bottom of the screen stay sharp (#108).
  It switches live. Cutscenes keep working: it puts the whole screen in focus instead of turning the effect off.
- Menu sounds: the start screen, settings and the F1 menu play the game's own menu sounds (move, select, back, tab,
  open and close), read from your game files. Audio > ReTri menu sounds turns them off.
- Cheats in the in-game menu, in the same place as in LAS Recomp: infinite hearts, energy and rupees, and one-time
  refills. They work on every supported game version.
- Save Editor in the in-game menu, in the same place as in LAS Recomp: max hearts, health, rupees and the energy
  gauge. Changes show at once and are kept when the game saves. Your save folder is backed up first.
- Walk speed setting (Gameplay tab, as in LAS Recomp): Zelda walks and runs up to 2.5x faster. It applies in the
  overworld; turn on Indoors to use it in houses, caves and dungeons too.
- Cosmetics in the in-game menu, from LAS Recomp: colors for Zelda's outfit, hair and hearts, and the
  overworld's leaves, grass, sand, water, fences, walls and houses. Colors change live, shading kept.
- "Text speed" setting (General tab): Normal (the game's own, default), Fast or Instant message text. Each message
  still waits for your button press. From LAS Recomp.
- "HUD" setting (General tab): on windows wider or taller than 16:9 the hearts, energy gauge, D-pad icons, map and
  item buttons can sit at the screen's edges (At edges) instead of in the centred 16:9 area (Centered, the default).
  Phones and tablets now follow it too, with At edges as their default. From LAS Recomp.
- Mirror mode (Gameplay tab, from LAS Recomp): the world is shown mirrored left to right, and the stick follows it.
  The HUD, text and menus read as normal; the D-pad shortcuts stay where they are.
- Difficulty settings (Gameplay tab), as in LAS Recomp: Damage taken (half up to 8x) and One-hit KO. Healing is
  unchanged.
- Controller light (Settings > Controls > Controller, On by default), as in LAS Recomp: on a controller with a light
  bar (DualSense, DualShock 4), the light shows Zelda's health: green when full, through yellow to red, a slow red
  pulse at one heart or less, and a white flash when she is hurt.

### Changed
- Resolution above the window's size (2x-8x) now looks smoother: each window pixel averages all the game pixels it
  covers instead of taking one, so edges and text no longer shimmer. From LAS Recomp.
- Warp tab: laid out as in LAS Recomp. Places are grouped (Overworld, Towns & houses, Dungeons, Small dungeons,
  Still World, Challenges) into areas that open like folders, with search, controller navigation and a map of the
  place under the cursor (the level drawn as land, its places in gold, with a key). The list now holds the game's
  real arrival points, so warps land where they say.

### Removed
- Audio > "Power-up music": a leftover from LAS Recomp. Echoes of Wisdom has no Guardian Acorns or Pieces of Power.

### Fixed
- Android: on phones with three core sizes (Retroid Pocket Duo), the game no longer runs on one core at 30 fps.
  Its threads now use all the big cores Android gives the app. From LAS Recomp.
- Start screen: Back (B or Esc) no longer clears the selected row when there is nothing to go back to.
- Less stutter the first time some places and effects show: 80 more shader variants from players' logs are
  built on the start screen.
- NVIDIA RTX 50 (driver 621.40): the Gerudo boss's spinning attack no longer crashes the game (#169). A
  shader effect in that attack made the driver reset the graphics card. Found and fixed by @WhiteBison1111.
- Vulkan: when the graphics card resets (device lost), the error now says the graphics driver stopped responding,
  not just "ReTri stopped because of an error". On Windows the log now names the game's functions in a crash.
- Linux: the game in Traditional Chinese no longer shows a box for some characters (查, 阱, 哪) when no Switch
  font was imported. ReTri now ships a Traditional Chinese font for Linux, iPhone / iPad and Android.
- The in-game menu's Warp opens again with a save loaded (it showed "Load a save first.").
- The in-game menu's close X no longer shows two sets of corner brackets under the mouse.
- Vulkan, Turnip on Adreno 7xx (Android): fewer black specks along cut-out edges such as grass. From LAS Recomp,
  where it was tested on an Adreno 740; not yet tested in ReTri. `LARECOMP_VK_LATE_DEPTH=0` turns it off.
- Linux: the game no longer crashes when two threads write to the same tracked page at once (seen with RADV, for
  example on a Steam Deck). A write the game was allowed to make was taken for a real crash.
- Setup and the start screen now refuse game files whose exefs and romfs are from two versions, and say which
  (#138). 1.0.0's exefs with 1.1.0's romfs played until the guards took Zelda to the prison, then crashed.
- Linux: AMD graphics (RADV, Mesa 26.3) no longer crash after the Ganondorf fight or when leaving some houses and
  caves (#137). The driver needs a feature turned on to draw shaders that write depth with the settings ReTri uses.
- Vulkan: no more white dots along the edges of models and floors after the light burst when Zelda breaks out of
  the crystal (#147, seen on an RX 9070 XT with Linux).
- Linux with AMD graphics: a rare race could leave a game thread stuck on a memory page until the game checked that
  page again, a stutter or, if it never did, a freeze.
- After the right stick moved the camera, every conversation's camera cut straight to the talking view instead of
  moving there (#134). A controller's stick never rests at exactly the centre, and the game took that as the
  player still moving the camera. The sticks now have a small dead zone, as on the Switch.
- Windows: a minimised game no longer rebuilds its window image every frame and fills the log with "acquire
  failed" lines.
- Vulkan: empty texture slots no longer risk being drawn with a texture that was already freed, which could lose
  the graphics device.

## [0.1.2] - 2026-11-27

### Fixed
- Setup now refuses an incomplete romfs and says so, instead of the game crashing as it starts (#104). It counted
  the files against the wrong total, so a romfs with less than half of the game's files got through. The romfs
  must be the full game's, extracted with the update applied for 1.0.1 and later.
- Vulkan: shadows no longer flicker or vanish after opening a game menu, such as the echo list (#109). Only a
  restart brought them back.
- Remember window size: a remembered window taller or wider than the screen no longer opens with its title bar
  off the screen. It is fitted inside the screen, clear of the taskbar.

## [0.1.1] - 2026-11-25

### Added
- Game version 1.1.0 works too, besides 1.0.0, 1.0.1 and 1.0.2.
- Shader list: 119 more variants from player logs and play tests (fewer stutters).

### Fixed
- Game version 1.1.0: sound is read right, and the game no longer crashes after a while with a signal 11 in
  the audio thread. Its newer audio format has longer voice records, which were read at the old size.
- Setup no longer refuses supported game files whose main and main.npdm are in the romfs folder or another folder
  not named exefs (#92). It said "Wrong version of the game" with a supported build ID. The program files are now
  copied on their own and kept out of the romfs copy.
- Summoning an echo no longer crashes the game with "no function at ..." (#87, #89). The game code build
  cut one of the game's functions in two. The start screen rebuilds the game code once after the update.
- RecompLauncher: on Windows, `eowrecomp.log` is now written next to the exe when the launcher starts the game, and on
  Windows and Linux the launcher's own game output gets the same lines.
- Windows 10: the game no longer crashes as it starts (#81). The game can't use Windows 10's Yu Gothic font, so
  there the game text uses BIZ UDPGothic, now shipped in the Windows zip, until you import the Switch fonts.
- Any font the game can't fully use no longer crashes it: characters it lacks are left out instead.

## [0.1.0] - 2026-11-23

### Added
- Updates from the start screen, as in LAS Recomp: when a newer release is out, its link opens what's new, with
  Download. Windows, Linux (AppImage) and macOS can update in place, checked against a signed update file; this
  stays off for releases until it has been tested on every platform.
- Controls > Configure inputs > ReTri Menu: choose the controller buttons for Confirm, Back, Option and Confirm text
  in ReTri's own menus. Tabs (L / R) and the D-pad stay fixed. Until you change one, the menus follow the Confirm
  button setting.
- Unlocked aspect ratio: the camera fills wide windows.
- Logging of shader records the shipped list lacks, once per run.
- Command line for game launchers (`eowrecomp --help`): set up without a window (`--prepare`), start straight in,
  pick the data folder, change settings for one run. A RecompLauncher profile ships with the Windows zip and the
  Linux files. Windows zips are named `windows-x64` / `windows-arm64`.
- The RecompLauncher profile names what the PC needs (Windows 10, glibc 2.35, Vulkan 1.3), so the launcher can say
  when a PC is too old.
- FPS setting under Resolution: 30 or 60 (default 60), used while Dynamic resolution is off. It switches live.
- Android (arm64): the app ReTri (`com.retri.android`), which installs next to LAS Recomp. The game code
  is built on the device from your own game files, as in LAS Recomp's Android port. Nightly builds only for now.
- iPhone and iPad (ReTri for iOS, bundle ID com.peiikai.retri.ios): the app holds the game code built on a Mac from
  your own game files. Nightly builds only for now (no iOS kit in Beta 1 releases).
- Touch controls for EoW: the whole Switch pad on screen (stick, D-pad, A B X Y, L R ZL ZR, + and -), each
  control movable and resizable in the layout editor. A controller hides them, a touch brings them back.
- Button icons follow the controller, as in LAS Recomp: PlayStation pads show Cross, Circle, Square and Triangle,
  Xbox pads their own letters, in the HUD, menu prompts and text. "Button icons" setting (Controls tab).
- Windows (x86-64, Vulkan): plays Echoes of Wisdom at 60 fps, with the same picture as on Mac. The zip sets the game
  up from your own extracted files and builds the game code on your PC (about an hour the first time).
- Linux (x64 and arm64, Vulkan): an AppImage, `ReTri-<version>-linux-<x64|arm64>.AppImage`, and the same files as a
  tarball. Like the Windows zip, it sets the game up from your own extracted files and builds the game code on your PC.
  arm64 is on nightly builds only for now.
- The EoW touch controls look like the inventory screen's background (its felt and colour, the item slots'
  edges, see-through and lit when pressed as in LAS), laid out as in LAS. Y shows the echo or item on the HUD's Y slot.
- Phones and tablets, EoW: the hearts go to the screen's upper left corner, the mini map to the upper right with the
  Y / X buttons beside it. "Hide X/Y item HUD" works for EoW, and the touch X shows the HUD's X item.
- Phones and tablets, EoW: a drag on the game's screen moves the camera, as the right stick.
- Game versions 1.0.0 and 1.0.1 work too, besides 1.0.2. The start screen shows which version the game files are.

### Changed
- The start screen prepares 890 more shader variants (from play tests), so fewer stutters the first time a
  scene or effect shows.
- Android: the first setup builds the game code faster. Functions the game runs in play are built optimized and the
  rest quickly, as LAS Recomp does, with lists for 1.0.0, 1.0.1 and 1.0.2.
- Language: Portuguese (Brazil) now changes the game's own text too, not just the menus (it stayed English). New
  options Spanish (Latin America) and French (Canada) use the game's own text for them; Auto picks them from your
  computer's region.
- Menus use the EoW colours without LAS Recomp's gold: buttons such as Show in Finder, Import fonts, Return and
  Apply are plain, lit only under the mouse or the controller cursor; headings are bronze, arrows cream. The start
  screen's title and menu are cream and bronze too. The System tab no longer mentions seeds.
- The game always runs at 60 fps: its own switch to 30 fps when frames run long is off (it could get stuck at 30).
  On slower devices, set FPS (under Resolution) to 30, or turn on Dynamic resolution and pick its FPS target.
- The game code generator is part of the app (C++, from LAS Recomp): no release ships Python any more, and setup
  generates the game code in seconds instead of a minute or more.
- Setup no longer spends 10 minutes or more compiling one large function the game runs once at start: it is built
  without optimisation (every platform).
- Menus (from LAS Recomp): the left stick steps one row per push, and a held direction scrolls slower. In Configure
  inputs, the right column is empty while Device is selected, and the Open menu shortcuts are under ReTri Menu.
- With Dynamic resolution on, the FPS target sets EoW's frame rate (60, 30, or 30 outdoors and 60 indoors) and the
  resolution does the rest, as in LAS Recomp; the game's own 60 / 30 switching is off.
- "Button layout" is now "Confirm button" (Right or Bottom). It applies the same way to every controller, in the
  game and in ReTri's menus. Before, ReTri's menus could confirm with the other button when "Button icons" was set
  to a different controller style than the one plugged in.
- The start screen title is in Hylia Serif, a free fan font by Omni Jacala (credited in the README).
- The window and error dialogs are titled "ReTri", the project's new name (a play on recomp and Tri).
- All app text says ReTri: menus, the start screen, error and crash messages, in every language. The app,
  disk image, Windows zip, AppImage and iOS files are named ReTri too (`ReTri.app`, `ReTri-<version>-...`).
  Binaries, the data folder and `LARECOMP_*` env vars keep their names, so saves and settings stay where they are.
- A new app icon of ReTri's own: a staff with a glowing orb on a hill at dusk, a small rift on a far hill,
  in plum and bronze (macOS, Windows, iOS and Android).
- Indirect draws run on the GPU by default (no CPU waits, shadows kept).
- LAS Recomp's 30 fps hold is off (it was made for Link's Awakening).
- EoW's final image and HUD are drawn at the window's size, not larger and then scaled down: less GPU work at
  every resolution setting (on an 11" iPad, 4 million pixels instead of 7.5).
- The start screen has EoW's own look: the title "ReTri", the game's title movie playing behind it (a still
  of it on Vulkan; a plum and bronze background before the game files are set up), and text in the settings menu's
  colours.

### Removed
- LAS Recomp's Link's Awakening randomizer (seed generator, tracker, spoiler log and its game features). The start
  screen's Randomizer row is hidden until EoW has a randomizer of its own.

### Fixed
- Android, Adreno: on the phone's own Qualcomm driver, the start screen recommends a Turnip driver package once,
  and so does the Vulkan driver setting. If the GPU stops responding, the error now says so and what to do.
- The iOS app's licence texts: only SDL3's and FFmpeg's from the build, no leftover ones from before Python was
  removed.
- Recomp for iOS: the page stays open when the export finishes, with where the app went, and the keyboard and a
  controller reach its rows (the cursor starts on the iOS kit row).
- A setup stopped before the game code was built now says "Recompiling the game" when it carries on, not
  "Updating the game".
- Setup and Delete game files never write to your own game files through the data folder's links: a setup that
  can't replace an old link stops instead of writing into it, and on Windows a read-only file stays read-only.
- Unlocked aspect ratio: the map no longer shows unexplored areas beside the 16:9 part on wide windows.
- Aspect ratio Unlocked: rifts no longer flash in wide windows, and their edges are no longer a staircase.
  The outline jumped every few frames while standing still and turned to big steps for a few frames about once a
  second; the rift map now has more pixels in wide windows, so the edges look as they do at 16:9.
- Start screen: Resolution showed 0x0. Each choice now shows the size the game will render at in this window.
- Mac: the frame rate no longer slides from 60 to under 30 after the window loses focus (seen at 5120x1440). The
  GPU slowed its clock because each frame's present deadline was set from when it was sent, which a late frame
  still met. Deadlines now follow the 60 fps schedule, so a late frame asks for a faster clock.
- Ambient occlusion Off removes the soft shadows in corners and around objects (it changed nothing), and High
  draws them sharper.
- Retroid Pocket: the face buttons match their labels (A and B, X and Y were swapped).
- With Aspect ratio Unlocked, the lock-on reticle sits on its target in wide windows (it was pulled toward the
  centre), and so do action prompts and other markers placed over things in the world.
- Mac: trees, bushes and grass cast shadows again.
- Shadow edges no longer show steps at Shadows 2x and 4x.
- Mac: chests and other metal keep their shine in shadow.
- The rift no longer disappears while talking to someone next to it.
- Short frame-time spikes in play (30-47 ms every few seconds): the audio renderer made its 5 ms frames in bursts of
  the audio device's period (21 ms on Mac), so the game updated its audio every 21 ms and its main thread waited
  that long whenever it freed an audio buffer. The frames now keep their own 5 ms clock, as on the Switch.
- A crash at start in a wide window with MetalFX on (MetalFX was asked for an image of no width).
- Wide windows: the first frames at start no longer show an image of no width (the 16:9 box opened from nothing).
- No more drops to 35-55 fps in busy areas (seen on Mac): the game's own dynamic resolution is off, as in LAS Recomp. It
  raised the 3D size on a fast GPU (up to 1.9x the window's pixels at Match display) until frames ran late.
- Vulkan (Windows, Linux, Android): the hearts show as red hearts, not dark hearts in a red box.
- Vulkan: draws that read what a compute pass just wrote get it, as on Mac (EoW's interiors were darker).
- Vulkan: the rifts read the scene's stencil and line their map up, as on Mac.
- Vulkan: chests and other metal keep their shine in shadow (the environment map was black).
- Rift edges are clean lines instead of steps: the rift map now uses the game's final, closer view, as on the Switch.
- On iPhone, iPad and Android the game no longer stays at 30 fps after a brief dip: it tries 60 again after a
  second (the GPU slows its clock at 30, and the game read that as too slow for 60).
- Settings tabs keep their box under the mouse or the controller cursor (it was see-through).
- Memory no longer grows during play: the extra command memory the game runs out of is reused instead of leaked.
- The start screen's game folder help names Echoes of Wisdom and ReTri, not Link's Awakening (all languages).
- The start screen accepts EoW's game files (it said "Wrong version of the game").
- Before any game files are chosen, the start screen has EoW's look and names Echoes of Wisdom (it showed LA's).
- The Shadows setting changes EoW's shadows (it only knew LA's shadow map).
- The 3D image is sharp at Match display: EoW draws its 3D at 792 lines, not LA's 1080, and the resolution settings now scale by that (Match display: your screen's pixels; 1x to 4x: 1080 to 4320 lines).
- The app shows its version as v0.1.0 and looks for updates on ReTri's own releases, not LAS Recomp's.
- A cold first start is much faster on Mac (shader preparation 19.5 min -> about 1 min on an M3 Max).
- The underwater area is no longer black (shader builds run at the default priority).
- The start screen builds EoW's game code with EoW's own layout (it used LA's).
- The start screen's game code generator knows Echoes of Wisdom (the packaged one said "unknown game eow").
- The start screen's shader preparation no longer fails EoW's compute shaders with surface stores.
- Building the game code no longer spends half an hour on one file (a function the game rarely runs is built
  without optimisation).
- The echo list and the pause screen fill windows of any shape with Aspect ratio Unlocked; the echo list's band behind
  the echoes no longer shows the world squeezed (it showed the window's whole width in the 16:9 middle).
