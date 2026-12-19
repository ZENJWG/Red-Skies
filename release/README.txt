RED SKIES - native PC recompilation of Crimson Skies: High Road to Revenge
==========================================================================

Red Skies is an unofficial native Windows port of Crimson Skies: High Road to Revenge (original Xbox, 2003), made by static
recompilation with Xbox XBE Recomp. No emulator. This download contains none of the game's data or code: you need
your own copy of the game, and the game's code is translated on your own PC from your own copy.

New in 1.24.0
  Modern Sky adds branching lightning and sparks during storms. Strikes light
  clouds, aircraft, buildings and terrain. Thunder keeps its original timing.
  Rain spreads outward in forward flight and follows turns and rolls.
  Reduced DXR shadow popping when turning back toward scenery and corrected
  dark triangles caused by damaged Lost City texture mip levels.
  When the cinematic bars retract, the renderer can briefly reuse the last
  lit scene to cover a blank frame.
  Open Graphics > Advanced graphics > Lighting mode in the launcher or the
  Insert menu. Auto selects DXR on GPUs with DXR 1.1 and Shader Model 6.5.
  Other GPUs use Raster for shadows, ambient occlusion, indirect lighting
  and water reflections. Restart after changing modes in game.
  Waves now wash up the beach and recede. Foam and wet sand follow the waterline.
  Precompiled sky and water shaders reduce compilation work at mission start.
  Fixed a free camera issue that sent movement to an invisible view. During a
  mission, press Insert and choose Minimize to fly. Press Insert to hold the
  view and reopen the menu, then Insert again to return to the plane.

New in 1.23.0
  Distant meshes and ray-traced shadows now share a depth calculation on matching
  draws. Fog and mist follow the same camera jitter to reduce visible flicker.
  Matching replacement meshes stay active at every distance. Dump meshes is off
  by default. Optional LOD aliases can extend coverage to lower-detail models.
  Effects Quality offers Manual, Balanced and Performance profiles.
  Aircraft leave wakes on water and stir nearby smoke, clouds and mist.
  Real-time cinematics use synchronized side bars and reset history on camera cuts.
  Updated HDR calibration, DLSS sizing, sky lighting and loading-screen textures.
  Normal startup is restored. Texture packs load individual images as the game needs them.
  Optional scenery meshes add coastal ridges, layered mesas, cave walls, rubble and
  window trim. Build them from your own extracted game with the tools in the source
  repository. See docs/MESH_PACKS.md and enable Graphics > Mesh pack. Collision stays
  the same. Extra triangles may affect performance, especially with ray tracing.
  During single-player, open Insert > Cheats > Campaign missions. The first tab
  shows five Sea Haven entries. Click another region or press Tab, Shift+Tab,
  Page Down, Page Up or LB/RB to see the other scenes. Select one of the 20 entries
  with Enter or A. Resume or press Insert to start it from the beginning.
  Clear selection cancels the jump. The selection applies once.
  Save first. Unsaved progress is lost and normal autosaves may affect the active pilot.
  Subsequent achievements in this session count as Casual.
  Press Insert during a mission and choose Minimize. Only the winged Red Skies badge stays
  in the lower left. Press Insert once to restore the menu and again to close it.
  Modern water combines wind waves and swell with a GPU simulation of shallow water
  and drifting foam. Adjust wind, choppiness and foam in Graphics.

Optional frame generation
  Keep an upscaler or native AA active, select Auto for the generator and restart.
  Available multipliers depend on your GPU and driver.
  For the experimental RTX 20/30 option, see the requirements and limitations at
  https://github.com/sdli1995/dlssg_for_sm86/blob/main/README.en.md
  Use only for offline play on Windows x64 with hardware-accelerated GPU scheduling
  enabled and NVIDIA driver R580 or newer. Close the game. In the extracted release
  folder review Install-SM86.ps1 and use PowerShell to run it.

  To disable it, close Red Skies and move the installed version.dll, dlssg_sm86.ini
  and dlssg_sm86 folder out of the game directory.

Support
  If you enjoy Red Skies, you can support Zeneric's work on it on Patreon: https://www.patreon.com/cw/zeneric09

Optional asset packs
  Open the pre-game launcher > Graphics > Download asset packs, then choose either pack.
  RecompLauncher also offers optional setup checkboxes. Nothing downloads unless selected.
  Mesh replacements: https://drive.google.com/file/d/1X1_m_gFlclwi-FTThhgcoydqnrSYLuSp/view?usp=sharing
  Texture + PBR replacements: https://drive.google.com/file/d/1qUoh5kB0__B4w8zE8b-AdBAzVJjFKAp0/view?usp=sharing
  The installer extracts into meshes\replacement or textures\replacement beside RedSkies.exe.
  Matching asset keys are replaced; unrelated local files are preserved. The pack is enabled on success.
  If Drive blocks automatic download, open its page and choose Install archive from file after downloading.
  Windows tar.exe must support the archive (ZIP, 7z or RAR). Close other Red Skies instances first.
  Allow space for the archive and extracted files. Turn off the corresponding Graphics setting to disable.

What you need
  - Your own Crimson Skies: High Road to Revenge disc for the original Xbox (the USA retail release), dumped to a
    disc image (.iso, a whole dump or an xiso) or extracted to its files. Other releases and betas won't work: the
    program matches that exact game executable.
  - Windows 10 or 11, 64-bit, and a GPU with Direct3D 12. Or a Steam Deck or Linux PC through Proton: see
    "Steam Deck and Linux" below. There is no native Linux build.
  - About 200 MB of free space next to the program for the game's translated code (plus about 4.5 GB if you
    extract the game files instead of using the .iso).

First run
  1. Unzip this folder anywhere you like. It is fully portable.
  2. Run RedSkies.exe. The launcher opens. On its "Game" row, pick your disc image (.iso) or the extracted
     game's default.xbe, wherever it is. (Or put the .iso or the extracted files in the "assets" folder: the
     launcher finds them there by itself.)
  3. Pick your settings, then START GAME.
  4. The very first start translates the game's code for your PC, behind a progress window. It takes a few
     minutes (about 1 on an 8-core CPU), and only happens once (if you close it, the next start carries on).
     After that the game starts in a few seconds.

RecompLauncher
  This release works with RecompLauncher (recomplauncher.com): it picks and checks your disc, shows the settings
  below on the game's page, and keeps the game up to date itself (the in-game update check stays off there).
  Shortcuts and other launchers can name the game too: RedSkies.exe --game "D:\path\to\your game.iso"
  (or the extracted game's folder) uses that copy for the run.

Achievements
  When RecompLauncher starts the game, its 24 achievements unlock as you play, each with a popup at the bottom
  right of the screen. Progress already in your save unlocks them too, without a popup, the first time you play.
  Cheats mark the session as casual. Without RecompLauncher there are none; logs\ shows which would have unlocked.

Steam Deck and Linux (Proton)
  Players run it at a steady 60 fps on the Steam Deck. In Desktop Mode:
  1. Download the -Windows-x64.zip and extract it with Ark (right-click it, Extract, Extract archive here). Check that
     the new folder has RedSkies.exe next to the assets, compiler and licenses folders. Some SteamOS unzip
     tools drop the folders and leave every file in one place: if so, delete it and extract again with Ark.
  2. Optional: copy your .iso into the assets folder (or pick it in the launcher later).
  3. In Steam: Games, Add a Non-Steam Game to My Library, and pick RedSkies.exe. In its Properties,
     Compatibility, tick "Force the use of a specific Steam Play compatibility tool" and pick Proton
     (Proton Experimental or the newest version).
  Then in Gaming Mode:
  4. Start it. The launcher works with the Deck's controls. Pick your game on the Game row and your settings
     (Display mode Fullscreen, 1280x800, Frame rate 60), then START GAME.
  5. The first start translates the game's code (several minutes on the Deck, once). After that the intro
     movies play and the game starts.
  Longer battery life: Render resolution 75%, Upscaling FSR 1 and Sharpening 50% look close to native at 1280x800.
  The program comes with Microsoft's shader compiler (d3dcompiler_47.dll, next to RedSkies.exe), because
  Proton's own one leaves the screen black. You no longer need Protontricks or launch options for it (releases
  before 1.9.1 did). If the game warns that shaders could not be compiled, check that d3dcompiler_47.dll is next
  to RedSkies.exe (extract the zip again), or install d3dcompiler_47 for the game with Protontricks.
  Updates from the launcher work the same as on Windows.

Controls
  Launcher        : arrows or D-pad to move, Left/Right to change, Enter or A to start, Esc or B to quit.
                    The mouse works too.
  In game         : the game's own Xbox controls (RT main guns, LT secondary, Y afterburner). Xbox,
                    PlayStation and Switch controllers work through SDL, with the game's rumble.
                    F2 shows or hides the FPS counter.
                    F12 saves a screenshot (PNG) in the screenshots folder next to the program.
                    F5-F10 turn the cheats on and off while you play (see the cheat rows below).
                    Alt+F4 quits the game (in a window, the close button works too). The game's menus have
                    no quit option. On a Steam Deck, use the Steam button, then Exit game.

Settings (saved to settings.toml next to the program; the launcher writes it)
  Game                        your disc image or game folder (game_path in settings.toml)
  Updates                     the launcher asks GitHub for a newer release when it opens and offers it in a
                              popup: Update now downloads it, checks it and restarts the launcher (settings,
                              saves and your game stay). Left/Right turns the check off (check_updates).
  Display mode, resolution    borderless, fullscreen or a window
  Aspect ratio                Fill the screen (default) uses your screen's shape; Original 4:3 shows the
                              game as on a 4:3 TV, with black bars at the sides
  Render resolution           of your screen's height; above 100% renders bigger and averages down (supersampling)
  Anti-aliasing               FXAA on the final image
  Upscaling                   FSR 1 (default): AMD's upscaler for a picture stretched to your screen
                              (render resolution below 100%, or widened to a wide screen); Bilinear is a
                              plain stretch
  Sharpening                  FSR 1 sharpening of the final picture, Off (default) to 100%
  Texture filtering           anisotropic filtering, up to 16x
  Texture pack                On (default): images in textures\replacement\ are drawn instead of the
                              game's own, at any resolution (see "Texture packs" below). "On, save the
                              game's textures" also writes each texture the game uses to textures\dumps\.
  Video upscaling             cutscenes and stills: bicubic upscaling and deinterlacing instead of a plain stretch
  Dump textures and videos    writes every texture in your game's level files to textures\dumps\ and every
                              video to movies\dumps\ (see "Dumping textures and videos" below).
  Frame rate                 30 (the original) to 240. Set it to your monitor's refresh rate. The game's speed
                              stays right at any of them.
  Camera sway                 the camera's turbulence sway: lower it, or turn it off, if the motion makes you
                              feel sick (100% is the original)
  Alive camera                On (default): the camera reacts to your plane: it leans into turns, kicks with
                              your guns, thumps with rockets, shakes when you are hit or crash and pulls back
                              when you boost. Alive camera motion (turns, speed, drift) and Alive camera
                              shake (guns, hits, boost) each go from Off to 200%.
  Field of view               80% to 130% of the original view; wider can help with motion sickness.
                              On a widescreen or ultrawide monitor (up to 32:9) the 3D view fills the
                              screen at its true shape.
  HUD                         Fit: on a widescreen or ultrawide monitor the HUD and menus keep their
                              shape and layout, centered. Stretch: drawn across the width.
  Input device                Auto: keyboard, mouse and controller all work, and the controller only
                              vibrates when you used it last. Or Controller only, or Keyboard and mouse.
  Keyboard player             the player the keyboard and mouse fly as. Player 2 plays split-screen
                              against controller 1; with 3 controllers, use Player 4.
  Key bindings                every keyboard and mouse control: pick one, press the new key
  Mouse moves                 Off (the keys steer), Left stick (steer) or Right stick (roll, speed and
                              the maneuvers); holding Ctrl puts the mouse on the right stick any time
  Mouse sensitivity, pitch    how far the mouse pushes the stick; pitch: on the left stick, up/down too
  Trigger rumble              Xbox One / Series controllers: the right trigger vibrates with the main guns (RT),
                              the left with the secondary weapon (LT), both lightly with the afterburner (Y) and
                              with crashes
  Crash rumble                Stronger makes crashes a real jolt (the game's own is very short)
  Cheat rows (all Off by default):
    unlimited health          the game's own god cheat, on from your next spawn
    unlimited ammo            your secondary weapon never runs out
    unlimited boost           your afterburner never runs out
    all planes                every plane unlocked and upgradable; the unlocks aren't written to your
                              save (upgrades you buy are), and saving still works
    unlimited money           999,999 money and buying costs nothing; your save keeps its real money,
                              and money earned while it's on isn't kept
    unlimited tokens          999 upgrade tokens and upgrades cost none; same for your save
    cheat keys in game        On: F5 health, F6 ammo, F7 boost, F8 planes, F9 money, F10 tokens turn
                              each cheat on or off while you play, with a note on screen; the hangar
                              shows money, tokens and planes changes when you next open its screen
  Language                    English, German or French (text and voices), Korean or Chinese (text,
                              English voices)
  Launcher at startup         Off starts the game directly (launcher = true in settings.toml brings it back)
  Reset settings              Enter twice: every setting back to its default; your game, key bindings and saves stay
  Recommended: frame rate = your monitor's refresh, FXAA on, 16x filtering, video upscaling on; 150% or 200%
  render resolution if your GPU has room. On a slow GPU: 75% with sharpening at 50%.

Texture packs (HD textures, a sharper HUD and menus)
  1. Set Texture pack to "On, save the game's textures" and play the parts you want to change. Each
     texture the game uses is saved once to textures\dumps\, as a PNG named like
     256x256_0123456789abcdef_DXT1.png. The 16-digit part is that texture's name.
  2. Edit or upscale the images (any size: 2x or 4x is typical; keep the same picture layout, as many
     images hold several HUD pieces side by side). PNG or DDS both work.
  3. Put the edited files in textures\replacement\ (subfolders are fine). Only the 16-digit part of the
     name has to stay the same.
  4. Set Texture pack back to On; the game picks up new or changed files while it runs.
  To use someone else's pack, unzip it into textures\replacement\. Packs hold the game's own images,
  edited: share them only as far as the game's rights allow.

Dumping textures and videos
  On the Dump textures and videos row, Enter writes the game's files out for you to look at, edit or upscale,
  read straight from your game (no playing needed first):
  1. Every texture in the game's level files as a PNG into textures\dumps\, named the way a replacement must be
     (names.txt there lists each file's name in the game). A minute or two.
  2. Every cutscene into movies\dumps\ as an MP4, frame for frame (the 60 of them). It downloads FFmpeg
     (119 MB) from GitHub into the tools folder once, checked against its known SHA-256 first, and needs about
     3 GB of free disk space. (The trailers in the disc's videos folder are not dumped: only the Demos launcher
     plays them, which does not run here.)
  The launcher shows how far it is. Enter again, or starting the game, stops it; what is written stays, and the
  next time it carries on. To use an edited copy, put it under the same name into textures\replacement\ (see
  "Texture packs") or, for a cutscene, movies\replacement\: the game plays it with the original sound and timing.
  A replacement image may be any size. A replacement cutscene must keep the same number of frames (one more or
  fewer is fine) and the same shape, at the same size or larger; otherwise the original is played (the log says
  why). If it has a sound track, that is played instead of the original sound (a remastered or dubbed track);
  without one the original sound plays.
  Dump video codec chooses what the cutscenes are written as: H.264 (plays everywhere), or HEVC or AV1 (about
  half the size at the same quality; Windows needs its free HEVC or AV1 Video Extension from the Microsoft Store
  to play them). Cutscenes already dumped stay as they are: delete them from movies\dumps\ to write them again.
  The fonts, menu pictures and loading screens the game loads itself are not in the level files: set Texture pack
  to "On, save the game's textures" and play to save each as it is drawn (into textures\dumps\ too, under the same
  kind of name, so they are replaced the same way). In RecompLauncher, tick "Dump textures and videos" when you set the
  game up (or under Set Up Again).
  Command line: RedSkies.exe --dump-game [--game <your game>] does the same without a window.

Command-line options
  --no-launcher   start the game directly this once
  --launcher      show the launcher even when it is turned off
  --no-update-check  no update check this time
  --dump-game     dump the textures and videos (see above), then exit

Everything stays in this folder
  assets\        your game, if you put it here instead of picking it in the launcher
  compiler\      the translator, and in compiler\work\ the game's translated code (safe to delete; rebuilt)
  RedSkies.dll  the translated game code, built on first start
  textures\      texture packs (replacement\) and saved game textures (dumps\), when you use them
  movies\        dumped videos (dumps\) and your replacement cutscenes (replacement\); tools\ FFmpeg, when you dump
  hdd\           the Xbox hard disk: saves (hdd\E\UDATA) and the game's cache (hdd\Z)
  settings.toml  settings
  logs\          a log of each run
  CrashDumps\    crash dumps, if it ever crashes
  Delete the folder and it's all gone. The launcher's Updates row updates in place; to update by hand, copy the
  new files over the old ones and keep assets\, hdd\ and settings.toml.

Keyboard and mouse (change any of these in the launcher's Key bindings page)
  W / S          nose down / nose up          A / D          turn left / right
  Q / E          roll left / right            R / F          speed up / slow down
  Left mouse     main guns                    Right mouse    secondary weapon
  Shift          boost                        Space          brake
  V, middle mouse  R3 (right stick click)     1 / 2 / Z / X / C  A / X / black / white / L3
  Mouse 4        Immelmann (both sticks back + R3)
  Aerial maneuvers, one key each (they click R3 and make the stick moves for you):
    3            Split S                      4              Snap Turn
    5            Power Climb                  6              Back Stall Loop
    7            High-Speed Yo-Yo
    T / Y        Snap Roll left / right       G / H          Double Snap left / right
    U / I        Barrel Roll clockwise / counter-clockwise
    J / K        Double Barrel clockwise / counter-clockwise
  Ctrl (hold)    the mouse moves the right stick
  Arrows         D-pad                        Esc            pause (START)
  Enter / Backspace  menu accept / back       Tab            BACK

Known issues
  - "Demos" on the main menu starts Microsoft's demo launcher (trailers and a Voodoo Vince demo), which is not
    translated: the game restarts at its intro and says so in a note.
  - The game was made for 30 fps. Higher frame rates were tested through the campaign without problems, but if
    something feels too fast or slow, set the frame rate to 30 and report it.
  - The game restarts itself between the menus and each level (the Xbox rebooted there too), so the NVIDIA app
    shows its "Press Alt+Z" overlay notice each time, at the Pandora hub for example. Turn the notice off in the
    NVIDIA app's settings (notifications for the in-game overlay).
  - For the same reason, streaming the game window (Discord's "Applications" tab) can stop at a loading screen.
    Share your whole screen instead (the "Screens" tab).

Reporting a problem
  Open an issue on the project's GitHub page and attach the newest file from logs\ (and from CrashDumps\ if it
  crashed). Never upload game files.

Credits and licenses
  AI-assisted: the code, build scripts, debugging and documentation were written by Claude (Anthropic's AI, via
  Claude Code), directed and play-tested by nacholuver1.
  Built on Xbox XBE Recomp by TGP482 (https://github.com/TGP482/XboxXBERecomp), with fixes from its open pull
  requests by maxscipio (XDK 5659 signatures), paulohenriquesn and yacineolivier-maker. The frame rate unlock
  follows crazyriddler's patches for this game in xbased; the menu text fix follows the diagnosis in xemu issue
  #2902 and its fix by abaire; the launcher's design is adapted from darkuni's MIT-licensed recomp menus; achievements use
  Ripalda's Recomp Achievements, with rcheevos and cJSON. See the licenses folder. The Steam Deck steps follow StealthRook's and ROCraiderny's notes in issue #2.
  Videos are dumped with FFmpeg (https://ffmpeg.org, Gyan Doshi's Windows build), downloaded on your request and not
  part of this release.
  Crimson Skies is a trademark of Microsoft; this project is not affiliated with or endorsed by Microsoft.
