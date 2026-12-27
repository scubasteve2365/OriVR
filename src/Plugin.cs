using System;
using System.IO;
using BepInEx;
using BepInEx.Configuration;
using HarmonyLib;
using UnityEngine;

namespace OriVR
{
    // Build 22 (1.5 candidate): OpenXR diorama with a settings menu. VR starts by itself once the game has a camera, unless VR.AutoStart is false, and if
    // OpenXR cannot start the game stays flat. Telemetry is stopped, because the lab keeps this game offline.
    [BepInPlugin("com.scubasteve2365.orivr", "OriVR", "1.5.0")]
    public class Plugin : BaseUnityPlugin
    {
        internal static BepInEx.Logging.ManualLogSource Log;
        internal static ConfigEntry<bool> BlockTelemetry;
        internal static int TelemetryBlocked;

        string commandFile;
        RenderTests tests;
        XrRig rig;
        SpeedTest speed;
        internal static int Ticks;
        internal static bool RigActive { get { return instance != null && instance.rig.Active; } }
        static Plugin instance;
        ConfigEntry<bool> autoStart, labCommands;
        ConfigEntry<float> stageWidth, stageDistance, separation;
        ConfigEntry<int> eyeWidth;
        bool triedAutoStart;
        ConfigEntry<float> sharpness, popOut, sharpen;
        LabTools lab;
        const float DefaultWidth = 1.85f, DefaultDistance = 1.0f, DefaultDepth = 1.5f, DefaultSharpen = 0.3f;
        ConfigEntry<bool> matchRefresh;
        ConfigEntry<string> picture, surround;
        ConfigEntry<bool> ambient, ambientSparks;
        ConfigEntry<float> ambientStrength, ambientSpread, ambientFill, ambientBehind, ambientSmoothing, overscan, overscanFade, overscanEffects, ambientReact, ambientAdapt, ambientFlash, overscanReach, overscanThreshold;
        ConfigEntry<bool> catchUp;
        MenuUI menu;
        MenuSound sound;
        ConfigEntry<int> soundLevel;
        ConfigEntry<float> menuSize, menuHeight;
        const string Version = "1.5";
        int ticks;
        int nextCommandCheck;
        int autoProbeFrame = 600;

        void Awake()
        {
            Log = Logger;
            instance = this;
            BlockTelemetry = Config.Bind("Network", "BlockTelemetry", true, "Stop the game sending telemetry to its server.");
            commandFile = Path.Combine(Paths.GameRootPath, "vrlab_command.txt");
            tests = gameObject.AddComponent<RenderTests>();
            tests.ShotDir = Path.Combine(Paths.GameRootPath, "vrlab_shots");
            speed = gameObject.AddComponent<SpeedTest>();
            rig = gameObject.AddComponent<XrRig>();
            rig.PluginDir = Path.GetDirectoryName(Info.Location);
            rig.ShotDir = tests.ShotDir;
            labCommands = Config.Bind("Lab", "Commands", false, "Developer test commands read from a file in the game folder. Leave off.");
            autoStart = Config.Bind("VR", "AutoStart", true, "Start VR by itself once the game has a camera.");
            stageWidth = Config.Bind("VR", "StageWidth", DefaultWidth, "Width of the stage in metres.");
            stageDistance = Config.Bind("VR", "StageDistance", DefaultDistance, "Distance to the stage in metres.");
            separation = Config.Bind("VR", "Separation", DefaultDepth, "Depth strength, 1 is natural.");
            eyeWidth = Config.Bind("VR", "EyeWidth", 2560, "Starting eye image width in pixels. VR works out the real size from the headset and the stage.");
            sharpness = Config.Bind("VR", "ResolutionScale", 1.0f, "1 matches the headset's pixel density across the stage.");
            popOut = Config.Bind("VR", "PopOut", 0f, "0 keeps the gameplay layer on the stage. Higher brings more of the scene toward you.");
            sharpen = Config.Bind("VR", "Sharpen", DefaultSharpen, "Strength of the sharpening pass, 0 is off.");
            rig.PopOut = popOut.Value;
            rig.Sharpen = sharpen.Value;
            lab = gameObject.AddComponent<LabTools>();
            matchRefresh = Config.Bind("VR", "MatchRefresh", true, "Run one game tick per headset frame, at whatever rate OpenXR reports.");
            rig.Sharpness = sharpness.Value;
            rig.MatchRefresh = matchRefresh.Value;
            catchUp = Config.Bind("VR", "FrameCatchUp", true, "When a frame comes late, run up to three game ticks so the game keeps its normal speed. Off: the game slows down a little whenever frames are missed, as the original game does.");
            rig.CatchUp = catchUp.Value;
            picture = Config.Bind("VR", "Picture", "Auto", "How the stage reaches the headset: Auto, Steady or Panel. Auto uses Steady on Virtual Desktop and Panel on everything else.");
            rig.PictureMode = PictureCode(picture.Value);
            surround = Config.Bind("VR", "Surround", "Black", "What you see around the stage: Black, Green (for Virtual Desktop's chroma-key passthrough) or Transparent (asks the headset software to show your room, where it offers that).");
            rig.Surround = SurroundCode(surround.Value);
            ambientStrength = Config.Bind("Ambient", "Strength", 1.0f, "Ambient: brightness of the glow on the wall behind the stage. 0 is off, 1 is the game's own brightness.");
            ambientSpread = Config.Bind("Ambient", "Spread", 1.0f, "Ambient: how far the glow reaches out from the stage, in metres. Larger fills more of the room.");
            ambientFill = Config.Bind("Ambient", "RoomFill", 0.35f, "Ambient: how much the whole virtual room, also to your sides and behind you, takes on the scene's colour. 0 is off.");
            ambientBehind = Config.Bind("Ambient", "WallDistance", 0.3f, "Ambient: how far behind the stage the glowing wall sits, in metres.");
            ambientSmoothing = Config.Bind("Ambient", "Smoothing", 0.3f, "Ambient: how slowly the colours follow the game, in seconds. Higher is calmer. Below 0.25 has no effect, to keep flashing light gentle.");
            overscan = Config.Bind("Ambient", "Overscan", 1.5f, "Ambient sparks: renders this much more of the game world around the stage (1.5 = 1.5 times as wide and tall). Higher costs speed. Used only while Sparks past the edge is on.");
            overscanFade = Config.Bind("Ambient", "OverscanFade", 0.04f, "Ambient: how far past the screen edge the extra background fades out, as a share of the stage width. Small keeps a clear screen edge.");
            overscanEffects = Config.Bind("Ambient", "OverscanEffects", 1.0f, "Ambient: how strongly effects (sparks, embers, spirit light, flashes) carry on past the screen edge. 0 is off.");
            overscanReach = Config.Bind("Ambient", "OverscanEffectsReach", 0.25f, "Ambient: how far past the screen edge effects carry, as a share of the stage width.");
            overscanThreshold = Config.Bind("Ambient", "OverscanEffectsThreshold", 0.06f, "Ambient: how much brighter than its surroundings something must be to escape the screen. Lower lets more through.");
            ambientReact = Config.Bind("Ambient", "React", 0.5f, "Ambient: how strongly the glow flares when the game suddenly brightens (flashes, attacks) and dims when it darkens. 0 follows colours only.");
            ambientFlash = Config.Bind("Ambient", "Flash", 1f, "Ambient: how strongly a sudden flash anywhere in the picture (Charge Flame, Light Burst, explosions) lights up the whole room in its colour. 0 is off. The mod limits how bright a flash can get.");
            ambientAdapt = Config.Bind("Ambient", "AdaptTime", 1.5f, "Ambient: over how many seconds a new brightness counts as normal again, so a flare settles.");
            ambient = Config.Bind("Experimental", "Ambient", false, "Made by a third party (bushnelb), not tested by scubasteve2365. Lights the dark room around the stage with the game's colours. Contains flashing light. Replaces Surround while on.");
            ambientSparks = Config.Bind("Experimental", "AmbientSparks", false, "Made by a third party (bushnelb), not tested by scubasteve2365. With Ambient on, sparks and light carry on past the stage edge. Costs speed.");
            PushAmbient();
            menu = gameObject.AddComponent<MenuUI>();
            menu.Rig = rig;
            var menuKey = Config.Bind("Menu", "OpenKey", "Insert", "Keyboard key that opens and closes the mod menu. Arrow keys choose and change, Enter selects, Esc or Backspace closes. Any Unity KeyCode name, for example Insert or F1.");
            try { menu.OpenKey = (KeyCode)Enum.Parse(typeof(KeyCode), menuKey.Value, true); }
            catch (Exception) { Log.LogWarning("Menu.OpenKey '" + menuKey.Value + "' is not a key name, Insert used"); }
            rig.LoadNative();  // early, so the PlayStation pad reader runs before VR starts
            PadBridge.Rig = rig;
            soundLevel = Config.Bind("Menu", "Sounds", 2, "Menu sounds: 0 Off, 1 Low, 2 Medium, 3 High.");
            menuSize = Config.Bind("Menu", "Size", 1f, "Size of the mod menu, 1 is normal.");
            menuHeight = Config.Bind("Menu", "Height", 0f, "Moves the mod menu up or down on the stage, 0 is the middle.");
            sound = gameObject.AddComponent<MenuSound>();
            sound.Level = soundLevel.Value;
            menu.Sound = sound;
            menu.Size = menuSize.Value;
            menu.Height = menuHeight.Value;
            menu.Version = "OriVR " + Version;
            menu.Problem = () => rig.StartProblem;
            menu.Readout = MenuReadout;
            BuildMenu();
            menu.Closed = () => { rig.ApplyStage(); rig.UpdateResolution(); };
            rig.StageWidth = stageWidth.Value;
            rig.StageDistance = stageDistance.Value;
            rig.Separation = separation.Value;
            rig.EyeWidth = eyeWidth.Value;
            rig.EyeHeight = eyeWidth.Value * 9 / 16;
            new Harmony("com.scubasteve2365.orivr").PatchAll(typeof(Plugin).Assembly);
            Log.LogInfo("OriVR " + Version + " (build 23) loaded. Unity " + Application.unityVersion + ", pointer size " + IntPtr.Size);
        }

        void FixedUpdate() { ticks++; Ticks = ticks; }

        void Update()
        {
            if (Time.frameCount >= nextCommandCheck)
            {
                nextCommandCheck = Time.frameCount + 15;
                ReadCommands();
            }
            if (!triedAutoStart && autoStart.Value && Time.frameCount >= 300 && Game.UI.Cameras.Current != null)
            {
                triedAutoStart = true;
                rig.Begin();
            }
            if (autoProbeFrame > 0 && Time.frameCount >= autoProbeFrame)
            {
                autoProbeFrame = 0;
                Probe();
            }
        }

        // Lab test: made-up reports in each layout with Cross, L3, R3 and d-pad up pressed, left stick full left.
        void PadTest()
        {
            var cases = new[]
            {
                new { Name = "DualSense USB 0x01", Kind = 2, Report = Report(64, 0x01, 1, 8) },
                new { Name = "DualSense Bluetooth 0x31", Kind = 2, Report = Report(78, 0x31, 2, 9) },
                new { Name = "DualSense Bluetooth short 0x01", Kind = 2, Report = Report(10, 0x01, 1, 5) },
                new { Name = "DualSense Bluetooth short 0x01 padded to 78", Kind = 2, Report = Report(78, 0x01, 1, 5) },
                new { Name = "DualShock 4 USB 0x01", Kind = 1, Report = Report(64, 0x01, 1, 5) },
                new { Name = "DualShock 4 Bluetooth 0x11", Kind = 1, Report = Report(78, 0x11, 3, 7) },
            };
            foreach (var c in cases)
            {
                int v = rig.PadParseTest(c.Kind, c.Report);
                bool ok = v == ((1 << 30) | 1 | 16 | 256 | 512);
                Log.LogInfo(string.Format("PADTEST {0}: flags {1}, {2}", c.Name, v, ok ? "ok" : "WRONG"));
            }
        }

        static byte[] Report(int length, byte id, int stick, int buttons)
        {
            var r = new byte[length];
            r[0] = id;
            r[stick] = 0; r[stick + 1] = 128; r[stick + 2] = 128; r[stick + 3] = 128;
            r[buttons] = 0x00 | 0x20;           // d-pad up (0), Cross
            r[buttons + 1] = 0x40 | 0x80;       // L3, R3
            return r;
        }

        // The mod menu (mockup A): Stage, Picture, Menu, and Experimental for third-party features (2026-12-22).
        void BuildMenu()
        {
            var stage = new MenuTab { Name = "STAGE" };
            stage.Rows.Add(new MenuRow { Label = "Stage distance", Value = () => string.Format("{0:F2} m", stageDistance.Value),
                Tip = () => "How far away the stage floats. Closer fills more of your view.",
                Change = d => Set(stageDistance, stageDistance.Value + d * 0.05f, 0.5f, 10f) });
            stage.Rows.Add(new MenuRow { Label = "Stage size", Value = () => string.Format("{0:F2} m", stageWidth.Value),
                Tip = () => "How wide the stage is, in metres. Bigger fills more of your view.",
                Change = d => Set(stageWidth, stageWidth.Value + d * 0.05f, 0.5f, 10f) });
            stage.Rows.Add(new MenuRow { Label = "Depth", Value = () => string.Format("{0:F0}%", separation.Value * 100f),
                Tip = () => "How strong the 3D is. Higher makes the world feel smaller and deeper. If far backgrounds strain your eyes, lower it or raise Pop-out.",
                Change = d => Set(separation, separation.Value + d * 0.05f, 0f, 3f) });
            stage.Rows.Add(new MenuRow { Label = "Pop-out", Value = () => string.Format("{0:F0}%", popOut.Value * 100f),
                Tip = () => "Brings more of the scene out toward you. It also eases far backgrounds.",
                Change = d => Set(popOut, popOut.Value + d * 0.05f, 0f, 1f) });
            stage.Rows.Add(new MenuRow { Label = "Recenter",
                Tip = () => "Puts the stage straight in front of where you are looking now.",
                Press = () => { rig.Recenter(); Log.LogInfo("MENU recenter"); } });

            var pic = new MenuTab { Name = "PICTURE" };
            pic.Rows.Add(new MenuRow { Label = "Resolution", Value = () => string.Format("{0:F0}%", sharpness.Value * 100f),
                Tip = ResolutionTip,
                Change = d => Set(sharpness, sharpness.Value + d * 0.1f, 0.5f, 1.5f) });
            pic.Rows.Add(new MenuRow { Label = "Sharpen", Value = () => string.Format("{0:F0}%", sharpen.Value * 100f),
                Tip = () => "Crisper edges. Too high looks harsh. 0% turns it off.",
                Change = d => Set(sharpen, sharpen.Value + d * 0.1f, 0f, 1f) });
            pic.Rows.Add(new MenuRow { Label = "Picture", Value = PictureText,
                Tip = () => "Auto picks for your headset software: Steady on Virtual Desktop, Floating Panel on everything else. "
                          + "Steady draws the stage into each eye's view and stays still. Floating Panel can look a little sharper, "
                          + "but Virtual Desktop squashes and shears it when you turn your head."
                          + (rig.RuntimeName.Length > 0 ? " Detected: " + rig.RuntimeName + "." : ""),
                Change = d => { CyclePicture(d); Changed(); rig.LogPicture(); return true; } });
            pic.Rows.Add(new MenuRow { Label = "Surround", Value = SurroundText, Tip = SurroundTip,
                Change = d => { CycleSurround(d); Changed(); return true; } });
            pic.Rows.Add(new MenuRow { Label = "Frame catch-up", Value = () => catchUp.Value ? "On" : "Off",
                Tip = () => "On: when your PC misses a headset frame, the game makes up the lost time on the next one, so it never runs in slow motion. "
                          + "Off: the game slows down a little whenever frames are missed, as the original game does. Leave it On unless motion looks jumpy.",
                Change = d => { catchUp.Value = !catchUp.Value; Changed(); return true; } });

            var menuTab = new MenuTab { Name = "MENU" };
            menuTab.Rows.Add(new MenuRow { Label = "Sounds", Value = () => SoundNames[Mathf.Clamp(soundLevel.Value, 0, 3)],
                Tip = () => "A soft tone when you move, change a setting, switch tabs, open or close this menu. Off, Low, Medium or High.",
                Change = d => { int v = Mathf.Clamp(soundLevel.Value + d, 0, 3); if (v == soundLevel.Value) return false; soundLevel.Value = v; sound.Level = v; return true; } });
            menuTab.Rows.Add(new MenuRow { Label = "Menu size", Value = () => string.Format("{0:F0}%", menuSize.Value * 100f),
                Tip = () => "Makes this menu bigger or smaller. The stage does not change.",
                Change = d => { bool c = Set(menuSize, menuSize.Value + d * 0.05f, 0.6f, 1.4f); menu.Size = menuSize.Value; menu.ApplyPlacement(); return c; } });
            menuTab.Rows.Add(new MenuRow { Label = "Menu height", Value = () => string.Format("{0:+0;-0;0}", Mathf.RoundToInt(menuHeight.Value * 10f)),
                Tip = () => "Moves this menu up or down on the stage. 0 is the middle.",
                Change = d => { bool c = Set(menuHeight, menuHeight.Value + d * 0.1f, -1.5f, 1.5f); menu.Height = menuHeight.Value; menu.ApplyPlacement(); return c; } });
            menuTab.Rows.Add(new MenuRow { Label = "Reset to defaults",
                Tip = () => "Puts every setting on all tabs back to how it started.",
                Press = ResetDefaults });
            menuTab.Rows.Add(new MenuRow { Label = "Close",
                Tip = () => "Closes this menu and goes back to the game. Clicking both sticks or pressing " + menu.OpenKey + " also opens and closes it.",
                Press = () => menu.Close() });

            menu.Tabs.Add(stage);
            menu.Tabs.Add(pic);
            menu.Tabs.Add(menuTab);

            var lab3 = new MenuTab { Name = "EXPERIMENTAL" };
            const string thirdParty = "Made by a third party (bushnelb). NOT tested by scubasteve2365. ";
            lab3.Rows.Add(new MenuRow { Label = "Ambient room light", Value = () => !ambient.Value ? "Off" : rig.AmbientFailed ? "Off (cannot run here)" : "On",
                Tip = () => thirdParty + (ambient.Value && rig.AmbientFailed ? "It could not start on this PC, so Surround is used instead."
                    : "Lights the dark room around the stage with the game's colours. Contains flashing light. Uses Steady, and replaces Surround while on."),
                Change = d => { ambient.Value = !ambient.Value; Changed(); rig.LogPicture(); return true; } });
            lab3.Rows.Add(new MenuRow { Label = "Sparks past the edge", Value = () => ambientSparks.Value ? (ambient.Value ? "On" : "On (needs Ambient)") : "Off",
                Tip = () => thirdParty + "With Ambient on, sparks and light carry on a little past the stage edge. Costs speed: the game draws a picture more than twice as large.",
                Change = d => { ambientSparks.Value = !ambientSparks.Value; Changed(); return true; } });
            menu.Tabs.Add(lab3);
        }

        static readonly string[] SoundNames = { "Off", "Low", "Medium", "High" };

        // Sets a value within its limits; false when it was already at the limit, so the menu plays the refused tone.
        bool Set(ConfigEntry<float> entry, float value, float min, float max)
        {
            float v = Mathf.Clamp(value, min, max);
            if (Mathf.Abs(v - entry.Value) < 0.0001f) return false;
            entry.Value = v;
            Changed();
            return true;
        }

        void Changed()
        {
            PushSettings();
            Log.LogInfo(string.Format("MENU stage {0:F2} m wide at {1:F2} m, depth {2:F2}, pop-out {3:F2}, sharpen {4:F2}, resolution {5:F2}, picture {6}, surround {7}, catch-up {8}, ambient {9}, sparks {10}",
                stageWidth.Value, stageDistance.Value, separation.Value, popOut.Value, sharpen.Value, sharpness.Value, picture.Value, surround.Value, catchUp.Value, ambient.Value, ambientSparks.Value));
        }

        string ResolutionTip()
        {
            int next = rig.WantedWidth();
            int nextH = rig.EyeWidth > 0 ? next * rig.EyeHeight / rig.EyeWidth : 0;
            return string.Format("100% matches your headset at this stage size. Higher costs speed and adds little in this game. Now {0} x {1}{2}.",
                rig.EyeWidth, rig.EyeHeight, next != rig.EyeWidth ? string.Format(", {0} x {1} when this menu closes", next, nextH) : "");
        }

        string MenuReadout()
        {
            var parts = new System.Collections.Generic.List<string>();
            if (rig.HeadsetHz > 0f) parts.Add(string.Format("Headset {0:F0} Hz", rig.HeadsetHz));
            parts.Add(string.Format("eye {0} x {1}", rig.EyeWidth, rig.EyeHeight));
            if (rig.RecommendedWidth > 0) parts.Add("headset asks " + rig.RecommendedWidth + " wide");
            if (rig.PadKind != 0) parts.Add(rig.PadKind == 2 ? "DualSense" : "DualShock 4");
            if (rig.RuntimeName.Length > 0) parts.Add(rig.RuntimeName);
            return string.Join("   ·   ", parts.ToArray());
        }

        void ResetDefaults()
        {
            stageDistance.Value = DefaultDistance;
            stageWidth.Value = DefaultWidth;
            separation.Value = DefaultDepth;
            popOut.Value = 0f;
            sharpen.Value = DefaultSharpen;
            sharpness.Value = 1f;
            picture.Value = "Auto";
            surround.Value = "Black";
            ambient.Value = false;
            ambientSparks.Value = false;
            catchUp.Value = true;
            soundLevel.Value = 2;
            menuSize.Value = 1f;
            menuHeight.Value = 0f;
            sound.Level = 2;
            menu.Size = 1f;
            menu.Height = 0f;
            menu.ApplyPlacement();
            Changed();
            Log.LogInfo("MENU defaults");
        }

        string PictureText()
        {
            string name = picture.Value == "Steady" ? "Steady" : picture.Value == "Panel" ? "Floating Panel" : "Auto";
            return picture.Value == "Auto" || !(picture.Value == "Steady" || picture.Value == "Panel")
                ? name + " (" + rig.ActiveLayerName + ")"
                : name;
        }

        void CyclePicture(int dir)
        {
            var order = new[] { "Auto", "Steady", "Panel" };
            int i = Array.IndexOf(order, picture.Value);
            if (i < 0) i = 0;
            picture.Value = order[(i + dir + order.Length) % order.Length];
        }

        void PushAmbient()
        {
            rig.Ambient = ambient.Value;
            rig.Sparks = ambientSparks.Value;
            rig.AmbientStrength = Mathf.Max(0f, ambientStrength.Value);
            rig.AmbientSpread = Mathf.Clamp(ambientSpread.Value, 0.05f, 20f);
            rig.AmbientFill = Mathf.Clamp(ambientFill.Value, 0f, 2f);
            rig.AmbientBehind = Mathf.Clamp(ambientBehind.Value, 0f, 10f);
            rig.AmbientSmoothing = Mathf.Clamp(ambientSmoothing.Value, 0f, 5f);
            rig.Overscan = Mathf.Clamp(overscan.Value, 1f, 2f);
            rig.OverscanFade = Mathf.Clamp(overscanFade.Value, 0.01f, 1f);
            rig.OverscanEffects = Mathf.Clamp(overscanEffects.Value, 0f, 1f);
            rig.OverscanReach = Mathf.Clamp(overscanReach.Value, 0f, 2f);
            rig.OverscanThreshold = Mathf.Clamp(overscanThreshold.Value, -1f, 1f);
            rig.AmbientReact = Mathf.Clamp(ambientReact.Value, 0f, 5f);
            rig.AmbientAdapt = Mathf.Clamp(ambientAdapt.Value, 0.1f, 10f);
            rig.AmbientFlash = Mathf.Clamp(ambientFlash.Value, 0f, 50f);
        }

        string SurroundText()
        {
            if (surround.Value == "Green") return "Green";
            if (surround.Value == "Transparent")
                return rig.SeeThroughKnown && !rig.CanSeeThrough ? "Transparent (not offered)" : "Transparent";
            return "Black";
        }

        string SurroundTip()
        {
            if (surround.Value == "Green")
                return "Mixed reality: green fills everything around the stage. In Virtual Desktop, turn on passthrough with the chroma key set to green, and your room shows around the game.";
            if (surround.Value == "Transparent")
                return rig.SeeThroughKnown && !rig.CanSeeThrough
                    ? "Transparent: your headset software does not offer see-through for games, so the surround stays black. Try Green with Virtual Desktop's chroma key instead."
                    : "Transparent asks your headset software to show your room around the game itself. Not every headset software offers it.";
            return "What you see around the stage. Black is the original look. Green is for Virtual Desktop's chroma-key passthrough. Transparent asks your headset software to show your room.";
        }

        void CycleSurround(int dir)
        {
            var order = new[] { "Black", "Green", "Transparent" };
            int i = Math.Max(0, Array.IndexOf(order, surround.Value));
            surround.Value = order[(i + dir + order.Length) % order.Length];
        }

        static int SurroundCode(string value) { return value == "Green" ? 1 : value == "Transparent" ? 2 : 0; }

        static int PictureCode(string value) { return value == "Steady" ? 1 : value == "Panel" ? 2 : 0; }

        void PushSettings()
        {
            rig.StageWidth = stageWidth.Value;
            rig.StageDistance = stageDistance.Value;
            rig.Separation = separation.Value;
            rig.Sharpness = sharpness.Value;
            rig.PopOut = popOut.Value;
            rig.Sharpen = sharpen.Value;
            rig.PictureMode = PictureCode(picture.Value);
            rig.Surround = SurroundCode(surround.Value);
            rig.CatchUp = catchUp.Value;
            PushAmbient();
            rig.ApplyStage();
        }

        void ReadCommands()
        {
            if (!labCommands.Value || !File.Exists(commandFile)) return;
            string[] lines;
            try
            {
                lines = File.ReadAllLines(commandFile);
                File.Delete(commandFile);
            }
            catch (IOException) { return; } // the harness is still writing it: try again next check
            foreach (var raw in lines)
            {
                var line = raw.Trim();
                if (line.Length == 0) continue;
                Log.LogInfo("command: " + line);
                if (line == "probe") Probe();
                else if (line == "compare") tests.Compare();
                else if (line == "sizes") tests.Sizes();
                else if (line == "compare2") tests.CompareSameSway();
                else if (line == "vr on") rig.Begin();
                else if (line == "vr off") rig.End();
                else if (line == "xrshot") rig.Shot();
                else if (line == "eyecheck") rig.EyeCheck();
                else if (line == "fixes 0" || line == "fixes 1") rig.StereoFixes = line == "fixes 1";
                else if (line.StartsWith("dump ")) rig.Dump(Path.Combine(tests.ShotDir, line.Substring(5)));
                else if (line.StartsWith("sharpen ")) { sharpen.Value = float.Parse(line.Substring(8), System.Globalization.CultureInfo.InvariantCulture); PushSettings(); }
                else if (line.StartsWith("popout ")) { popOut.Value = float.Parse(line.Substring(7), System.Globalization.CultureInfo.InvariantCulture); PushSettings(); }
                else if (line.StartsWith("depth ")) { separation.Value = float.Parse(line.Substring(6), System.Globalization.CultureInfo.InvariantCulture); PushSettings(); }
                else if (line.StartsWith("stage ")) { var v = line.Split(' '); stageWidth.Value = float.Parse(v[1], System.Globalization.CultureInfo.InvariantCulture); stageDistance.Value = float.Parse(v[2], System.Globalization.CultureInfo.InvariantCulture); PushSettings(); rig.UpdateResolution(); }
                else if (line.StartsWith("scenes ")) lab.ListScenes(line.Substring(7));
                else if (line.StartsWith("goto ")) lab.GoTo(line.Substring(5));
                else if (line.StartsWith("loadslot ")) lab.LoadSlot(int.Parse(line.Substring(9)));
                else if (line.StartsWith("cfg "))
                {
                    // cfg Section.Key value: sets any setting of this mod live, for tuning in the lab.
                    var v = line.Split(' ');
                    var dot = v[1].IndexOf('.');
                    var def = new BepInEx.Configuration.ConfigDefinition(v[1].Substring(0, dot), v[1].Substring(dot + 1));
                    if (Config.ContainsKey(def))
                    {
                        var entry = Config[def];
                        entry.SetSerializedValue(v[2]);
                        PushSettings();
                        rig.UpdateResolution();
                        Log.LogInfo("CFG " + v[1] + " = " + entry.GetSerializedValue());
                    }
                    else Log.LogWarning("CFG no setting " + v[1]);
                }
                else if (line.StartsWith("crossfade ")) lab.CrossFade(float.Parse(line.Substring(10), System.Globalization.CultureInfo.InvariantCulture));
                else if (line == "catchup 0" || line == "catchup 1") { catchUp.Value = line == "catchup 1"; PushSettings(); }
                else if (line == "surround black" || line == "surround green" || line == "surround transparent")
                {
                    surround.Value = line == "surround green" ? "Green" : line == "surround transparent" ? "Transparent" : "Black";
                    PushSettings();
                }
                else if (line == "picture auto" || line == "picture steady" || line == "picture panel")
                {
                    picture.Value = line == "picture steady" ? "Steady" : line == "picture panel" ? "Panel" : "Auto";
                    PushSettings();
                    rig.LogPicture();
                }
                else if (line.StartsWith("xrjson ")) rig.TestRuntime(line == "xrjson none" ? "" : line.Substring(7), false);
                else if (line.StartsWith("xrnofallback ")) rig.TestRuntime(line == "xrnofallback none" ? "" : line.Substring(13), true);
                else if (line == "padtest") PadTest();
                else if (line.StartsWith("padfeed ")) StartCoroutine(new PadFeed(rig, menu).Run(line.Substring(8)));
                else if (line == "ambientfail") rig.TestAmbientFail();
                else if (line == "picturetest")
                {
                    foreach (var name in new[] { "SteamVR/OpenXR", "VirtualDesktopXR", "Virtual Desktop", "virtual-desktop", "VisionALVR (VDXR)", "Oculus", "Windows Mixed Reality Runtime", "Pimax", "", null })
                        Log.LogInfo("PICTURETEST runtime \"" + name + "\": auto picks " + (XrRig.AutoPicksSteady(name) ? "Steady" : "Floating Panel"));
                }
                else if (line == "menu") { if (menu.IsOpen) menu.Close(); else menu.Open(); }
                else if (line.StartsWith("menutab ")) { var v = line.Split(' '); menu.Select(int.Parse(v[1]), v.Length > 2 ? int.Parse(v[2]) : 0); }
                else if (line.StartsWith("rate "))
                {
                    var parts = line.Split(' ');
                    speed.SetRate(int.Parse(parts[1]), parts.Length > 2 ? int.Parse(parts[2]) : 0);
                }
                else if (line == "gamesync 0" || line == "gamesync 1") { SyncFramesTest.EnabledForceFixedUpdate = line == "gamesync 1"; Log.LogInfo("game frame sync nudging " + (SyncFramesTest.EnabledForceFixedUpdate ? "allowed" : "blocked")); }
                else if (line == "vsync 0" || line == "vsync 1") QualitySettings.vSyncCount = line == "vsync 1" ? 1 : 0;
                else if (line.StartsWith("speed ")) speed.Run(float.Parse(line.Substring(6), System.Globalization.CultureInfo.InvariantCulture));
                else if (line == "force 0" || line == "force 1") rig.ForceRender = line == "force 1";
                else if (line == "flip 0" || line == "flip 1") rig.FlipY = line == "flip 1";
                else if (line == "stamp 0" || line == "stamp 1") rig.Stamp = line == "stamp 1";
                else if (line == "freeze 1" || line == "freeze 0")
                {
                    RenderTests.FreezeTurbulenceSetting = line == "freeze 1";
                    Log.LogInfo("freeze turbulence during our renders: " + RenderTests.FreezeTurbulenceSetting);
                }
                else if (line.StartsWith("stereo "))
                {
                    float sep;
                    try { sep = float.Parse(line.Substring(7), System.Globalization.CultureInfo.InvariantCulture); }
                    catch (System.FormatException) { Log.LogWarning("bad number: " + line); continue; }
                    tests.Stereo(sep);
                }
                else Log.LogWarning("unknown command: " + line);
            }
        }

        void Probe()
        {
            Log.LogInfo(string.Format("PROBE frame {0} ticks {1} time {2:F2} fixedDelta {3:F5} maxDelta {4:F5} targetFps {5} vsync {6} screen {7}x{8} telemetryBlocked {9}",
                Time.frameCount, ticks, Time.time, Time.fixedDeltaTime, Time.maximumDeltaTime, Application.targetFrameRate,
                QualitySettings.vSyncCount, Screen.width, Screen.height, TelemetryBlocked));
            foreach (var cam in Camera.allCameras)
            {
                var p = cam.transform.position;
                Log.LogInfo(string.Format("CAM {0} depth {1} ortho {2} fov {3:F2} aspect {4:F3} near {5} far {6} pos ({7:F2},{8:F2},{9:F2}) rot {10} mask {11:X8} clear {12} target {13}",
                    cam.name, cam.depth, cam.orthographic, cam.fieldOfView, cam.aspect, cam.nearClipPlane, cam.farClipPlane,
                    p.x, p.y, p.z, cam.transform.rotation.eulerAngles, cam.cullingMask, cam.clearFlags,
                    cam.targetTexture != null ? cam.targetTexture.name : "screen"));
            }
            var cur = Game.UI.Cameras.Current;
            if (cur != null)
            {
                var c = cur.Camera;
                var slots = FindObjectOfType<SaveSlotsUI>();
                Log.LogInfo("SLOTUI " + (slots != null ? slots.CurrentSlotIndex.ToString() : "none"));
                Log.LogInfo("GAMEPLAY state " + (GameStateMachine.Instance != null ? GameStateMachine.Instance.CurrentState.ToString() : "none") + " ori " + (Game.Characters.Current != null ? Game.Characters.Current.Position.ToString() : "none") + " camera " + c.name + " widthUnits " + cur.CameraWidthWorldUnits.ToString("F2") + " bounds " + cur.CameraBoundingBox);
                Log.LogInfo("VIEW\n" + c.worldToCameraMatrix);
                Log.LogInfo("PROJ\n" + c.projectionMatrix);
            }
            else Log.LogInfo("GAMEPLAY camera not set yet");
        }
    }

    // SteamTelemetry.Awake sends an event at once, then deaths and achievements follow (decomp SteamTelemetry.cs).
    // Steam achievements and stats go through Steam and are not touched by this.
    [HarmonyPatch(typeof(SteamTelemetry), "Send")]
    static class TelemetryPatch
    {
        static bool Prefix()
        {
            if (!Plugin.BlockTelemetry.Value) return true;
            Plugin.TelemetryBlocked++;
            return false;
        }
    }

    // TurbulenceManager.OnRenderObject moves the plant sway on by real time at every render of the main camera
    // (decomp TurbulenceManager.cs). The second eye must see the sway the first eye saw, so our extra renders skip it.
    [HarmonyPatch(typeof(TurbulenceManager), "OnRenderObject")]
    static class TurbulencePatch
    {
        static bool Prefix() { return !RenderTests.SkipTurbulenceNow && !(XrRig.SuppressFlat && !XrRig.InEyeRender); }
    }

    // With VR on, the flat render draws nothing and post-processing is skipped, so the eyes can use their own size.
    [HarmonyPatch(typeof(UberPostProcess), "OnPreRender")]
    static class FlatPreRenderPatch
    {
        static bool Prefix(UberPostProcess __instance) { return __instance.IsSubCam || !XrRig.SuppressFlat || XrRig.InEyeRender; }
    }

    [HarmonyPatch(typeof(UberPostProcess), "OnRenderImage")]
    static class FlatImagePatch
    {
        static bool Prefix(UberPostProcess __instance, RenderTexture source, RenderTexture destination)
        {
            if (__instance.IsSubCam || !XrRig.SuppressFlat || XrRig.InEyeRender) return true;
            Graphics.Blit(source, destination);
            return false;
        }
    }

    // Overscan shows more of the world than the flat camera. The game switches off objects outside the camera (plus a
    // margin), so with overscan on, the margin grows by the extra width, and objects in the border stay on.
    [HarmonyPatch(typeof(CameraFrustumOptimizer), "ExpansionAmount", MethodType.Getter)]
    static class FrustumMarginPatch
    {
        static void Postfix(ref float __result)
        {
            var rig = PadBridge.Rig;
            if (rig == null || !rig.Active || rig.EffOverscan <= 1.001f) return;
            var cur = Game.UI.Cameras.Current;
            if (cur == null) return;
            __result += (rig.EffOverscan - 1f) * 0.5f * cur.CameraWidthWorldUnits;
        }
    }

    // SteamVR takes window focus. The game would pause and mute, so in VR it is told it still has focus.
    [HarmonyPatch(typeof(GameController), "OnApplicationFocus")]
    static class FocusPatch
    {
        static void Prefix(ref bool focusStatus)
        {
            if (Plugin.RigActive) focusStatus = true;
        }
    }

    // Cross fades alternate two views frame by frame and blend with the last one kept in a buffer. With VR on, each eye
    // needs its own buffer, the empty flat render must not take part, and the alternation moves on once per frame.
    [HarmonyPatch(typeof(UberPostProcessingCrossFade), "OnRenderImage")]
    static class CrossFadePatch
    {
        static readonly RenderTexture[] Buffers = new RenderTexture[2];
        internal static readonly bool[] Used = new bool[2];
        static readonly System.Reflection.FieldInfo CurrentField = AccessTools.Field(typeof(UberPostProcessingCrossFade), "m_currentFrame");
        static readonly System.Reflection.FieldInfo NextField = AccessTools.Field(typeof(UberPostProcessingCrossFade), "m_nextFrame");
        static readonly System.Reflection.FieldInfo CounterField = AccessTools.Field(typeof(UberPostProcessingCrossFade), "m_frameCounter");

        internal static int CurrentView(UberPostProcessingCrossFade fade) { return (int)CurrentField.GetValue(fade) == 1 ? 1 : 0; }

        static bool Prefix(UberPostProcessingCrossFade __instance, RenderTexture from, RenderTexture to)
        {
            if (!XrRig.SuppressFlat) return true;
            if (!XrRig.InEyeRender)
            {
                Graphics.Blit(from, to);
                return false;
            }
            int eye = XrRig.EyeIndex;
            var buffer = Buffers[eye];
            if (buffer == null || buffer.width != from.width || buffer.height != from.height)
            {
                if (buffer != null) UnityEngine.Object.Destroy(buffer);
                buffer = new RenderTexture(from.width, from.height, 0, RenderTextureFormat.ARGB32);
                Buffers[eye] = buffer;
                Used[eye] = false;
            }
            int current = (int)CurrentField.GetValue(__instance);
            int next = (int)NextField.GetValue(__instance);
            var mat = __instance.Material;
            float alpha = current == 1 ? 1f - __instance.TweenTime : __instance.TweenTime;
            mat.SetFloat(UberPostCacheIds.Alpha, Used[eye] ? alpha : 0f);
            mat.SetTexture(UberPostCacheIds.Buf, buffer);
            Graphics.Blit(from, to, mat);
            if (current != next)
            {
                Graphics.Blit(from, buffer);
                Used[eye] = true;
            }
            if (eye == 1)
            {
                CurrentField.SetValue(__instance, next);
                CounterField.SetValue(__instance, (int)CounterField.GetValue(__instance) + 1);
            }
            return false;
        }
    }

    [HarmonyPatch(typeof(UberPostProcessingCrossFade), "StartCrossFade")]
    static class CrossFadeStartPatch
    {
        static void Postfix()
        {
            CrossFadePatch.Used[0] = false;
            CrossFadePatch.Used[1] = false;
        }
    }
}
