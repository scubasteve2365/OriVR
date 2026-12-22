OriVR
VR mod for Ori and the Blind Forest: Definitive Edition (Steam).
Native stereo, played with a gamepad, as a diorama floating in front of you.

You need
- The game on Steam.
- A PC VR headset with a 32-bit OpenXR runtime. Tested: SteamVR 2.17 or newer, set as your OpenXR runtime in SteamVR settings, and Virtual Desktop's VDXR. The installer warns you if this looks missing.
- A gamepad.

Install
1. Unzip this folder anywhere.
2. Double click "Install OriVR.bat" and type 1.

Play
1. Start SteamVR or connect Virtual Desktop.
2. Start Ori from Steam. VR starts by itself. The game may freeze for a few seconds while it connects.
3. Load a save. A stage floats in front of you.

Settings
Click both sticks at once to open the menu (Xbox pad, or a PlayStation DualSense or DualShock 4), or press Insert on the keyboard. The game pauses while it is open and gets no input. LB and RB (L1 and R1, or Page Up and Page Down) switch between the Stage, Picture and Menu tabs. Keyboard: arrow keys choose and change, Enter selects, Insert, Esc or Backspace closes.
Up and down choose a setting. Left and right change it. A selects. B closes.
- Stage distance and Stage size: where the stage sits and how big it is.
- Depth: how strong the 3D is. Higher makes the world feel smaller and deeper. If your eyes strain on far backgrounds, lower it.
- Pop-out: moves more of the scene out toward you. It also eases far backgrounds.
- Sharpen: crisper edges. Too high looks harsh.
- Resolution: 100% matches your headset. Higher costs speed and adds little in this game.
- Picture: Auto picks Steady on Virtual Desktop and Floating Panel on everything else. Steady draws the stage into each eye's view and holds still under Virtual Desktop. Floating Panel can look a little sharper, but Virtual Desktop squashes and shears it when you turn your head.
- Surround: what you see around the stage. Black is the original look. Green fills it with pure green for Virtual Desktop's chroma-key passthrough, so your room shows around the game. Transparent asks your headset software to show your room itself, where it offers that, otherwise black.
- Frame catch-up: On keeps the game at normal speed when your PC misses headset frames. Off lets it slow down instead, as the original game does.
- SteamVR: in Settings, Video, Per-application video settings, set Ori's Throttling Behavior to Fixed at your refresh rate and Motion Smoothing off.
- Refresh rate: use 72, 80 or 90 Hz. Ori gains nothing above 90 Hz, and over a wireless stream a higher rate mostly adds late frames and hitches.
- PlayStation pads: not fully verified yet. Best with Steam Input ON for Ori (Steam, right-click Ori, Properties, Controller, Enable Steam Input), so Steam presents the pad as an Xbox controller.
- Recenter: puts the stage in front of you again.

Uninstall
Double click "Install OriVR.bat" and type 2. No game files are changed by this mod.

If something goes wrong
- The game stays flat: click both sticks to open the menu. If VR did not start, the menu says why. This game is 32-bit, so it has its own OpenXR runtime setting, separate from 64-bit games. If that setting is empty or broken, the mod uses SteamVR for this game when SteamVR is installed. Check your OpenXR runtime is set (SteamVR or VDXR). Then look in BepInEx\LogOutput.log in the game folder. Lines starting "OpenXR layer" list the OpenXR add-ons this game sees.
- Windows warns about the bat file: this mod is not signed, so Windows may ask you to confirm. Read the bat file first if you like. It is plain text.
- Smart App Control: if it is on, Windows can block unsigned mod DLLs and the game runs flat. Windows does not make this easy to turn back on, so decide for yourself. There is no workaround in the mod.
- When SteamVR starts, its dashboard may appear in front of the stage. Close it as usual.
- Far backgrounds strain your eyes: lower Depth or raise Pop-out.

Tested on
Pimax Dream Air through SteamVR, and Meta Quest 3 through Virtual Desktop's VDXR. Others should work through OpenXR but have not been tried. AMD and Intel graphics have not been tried.

Known limits
- Steam version only.
- No DLSS or other upscaler. The game is 32-bit.
- No motion controls. A gamepad is required.
- The game itself keeps many CPU threads busy, with or without this mod.

Notes
- The game runs one tick per headset frame, so it follows your headset's refresh rate. If your PC cannot keep up, SteamVR may halve the rate for a moment.
- The mod stops the game's telemetry.
- Settings are saved in BepInEx\config\com.scubasteve2365.orivr.cfg in the game folder.

Version 1.4.1 (the mod files are the same as 1.4, so the menu still says 1.4). Credits and licences are in THIRD-PARTY-NOTICES.txt. OriVR is MIT licensed, by scubasteve2365.
This is a fan mod, not made or approved by Moon Studios or Xbox Game Studios.
