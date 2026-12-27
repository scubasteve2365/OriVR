using System;
using System.Collections;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;

namespace OriVR
{
    // Renders the game camera once per eye from one game tick and hands both images to OriVRNative.
    //
    // The diorama: a flat rectangle fixed in the room (the stage) shows what the flat game shows at z 0. Each eye looks
    // through that rectangle from its own place, so z 0 stays at the stage, background sits behind and foreground in front.
    internal class XrRig : MonoBehaviour
    {
        const string Dll = "OriVRNative";
        const int EventInit = 1, EventSubmit = 2, EventShutdown = 3, EventResize = 4;

        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        struct EyeView { public float px, py, pz, qx, qy, qz, qw, left, right, up, down; }

        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        struct FrameInfo
        {
            public int running, shouldRender, viewsValid, sessionState;
            public float periodMs;
            public EyeView eye0, eye1;
        }

        [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Ansi)] static extern IntPtr LoadLibraryA(string path);
        [DllImport("kernel32", CharSet = CharSet.Ansi, ExactSpelling = true)] static extern IntPtr GetProcAddress(IntPtr module, string name);

        // Unity's Mono will not bind a DllImport to a DLL in the plugin folder, so the functions are fetched by hand.
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate IntPtr GetRenderEventFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int StateFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetStageFn(float cx, float cy, float cz, float width, float height, float qy, float qw);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetSizeFn(int width, int height);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetSharpenFn(float amount);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void DumpNextFn([MarshalAs(UnmanagedType.LPStr)] string basePath);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int RecommendedWidthFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void StartFn(IntPtr left, IntPtr right, int width, int height);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int BeginFrameFn(out FrameInfo info, IntPtr left, IntPtr right);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int PopLogFn(StringBuilder buffer, int size);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void StatsFn(out uint frames, out uint layers, out uint skipped);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetLayerModeFn(int mode);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int LastErrorFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void FailedLayersFn(StringBuilder text, int size);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void VoidFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int ParseTestFn(int kind, byte[] report, int length);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void TestRuntimeFn([MarshalAs(UnmanagedType.LPStr)] string manifest, int noFallback);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int ActiveLayerFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void RuntimeInfoFn(StringBuilder runtime, int runtimeSize, StringBuilder system, int systemSize);

        GetRenderEventFn OriXR_GetRenderEvent;
        StateFn OriXR_State;
        SetStageFn OriXR_SetStage;
        SetSizeFn OriXR_SetSize;
        SetSharpenFn OriXR_SetSharpen;
        DumpNextFn OriXR_DumpNext;
        RecommendedWidthFn OriXR_RecommendedWidth;
        StartFn OriXR_Start;
        BeginFrameFn OriXR_BeginFrame;
        PopLogFn OriXR_PopLog;
        StatsFn OriXR_Stats;
        SetLayerModeFn OriXR_SetLayerMode;
        ActiveLayerFn OriXR_ActiveLayer;
        RuntimeInfoFn OriXR_RuntimeInfo;
        LastErrorFn OriXR_LastError;
        FailedLayersFn OriXR_FailedLayers;
        SetLayerModeFn OriXR_SetSurround;
        ActiveLayerFn OriXR_CanSeeThrough, OriXR_AmbientState;
        VoidFn OriXR_TestAmbientFail;
        internal void TestAmbientFail() { OriXR_TestAmbientFail(); }
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetAmbientFn(float strength, float spread, float fill, float behind, float smoothing);
        SetAmbientFn OriXR_SetAmbient;
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetOverscanFn(float factor, float fade, float effects, float reach, float threshold);
        SetOverscanFn OriXR_SetOverscan;
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void SetReactFn(float react, float slowTime, float flash);
        SetReactFn OriXR_SetReact;
        TestRuntimeFn OriXR_TestRuntime;
        VoidFn OriPad_Start;
        ActiveLayerFn OriPad_Buttons, OriPad_Kind, OriPad_Stick;
        ParseTestFn OriPad_ParseTest, OriPad_Feed;

        static T Fn<T>(IntPtr module, string name) where T : class
        {
            var p = GetProcAddress(module, name);
            if (p == IntPtr.Zero) throw new EntryPointNotFoundException(name);
            return Marshal.GetDelegateForFunctionPointer(p, typeof(T)) as T;
        }

        internal string PluginDir;
        internal string ShotDir;
        internal float StageWidth = 2.0f, StageDistance = 2.0f, Separation = 1.0f;
        internal float Sharpness = 1.0f;     // resolution scale: 1 matches the headset's pixel density across the stage
        internal float PopOut;               // 0 keeps the gameplay plane on the stage. Above 0, a deeper layer sits there.
        internal float Sharpen = 0.3f;       // strength of the sharpen pass, 0 is off
        internal bool StereoFixes = true;    // lab switch: the second-eye fixes below
        internal bool MatchRefresh = true;   // run one game tick per headset frame
        // Frame catch-up: a frame that comes late may run up to this many ticks, so lost time is made up and game speed
        // holds when frames arrive below the headset rate or unevenly (Virtual Desktop at 90 Hz: 75 to 89 a second, the
        // game at 0.78 to 0.97 of normal speed, 2026-11-10). Off: at most one tick per frame, the game slows instead.
        internal bool CatchUp = true;
        // 6 headset frames: covers Virtual Desktop's stalls on a Quest 3 (frames 25 ms or more late at 120 Hz, build 17).
        const int CatchUpTicks = 6;
        float StepLimit(float period) { return CatchUp ? period * CatchUpTicks : period; }
        // How the stage reaches the headset. Steady draws it into each eye's full view (one projection layer). Floating
        // Panel hands it to the runtime as one quad layer per eye, which Virtual Desktop squashes and shears when the head
        // moves. Auto chooses by OpenXR runtime.
        internal int PictureMode;  // 0 Auto, 1 Steady, 2 Floating Panel
        internal int Surround;     // 0 Black, 1 Green (chroma-key passthrough), 2 Transparent (runtime see-through)
        // Experimental, contributed by bushnelb (PR 4): Ambient takes the place of Surround while it is on (native code 3).
        // Sparks is the overscan part, which renders a larger picture. Both are off by default.
        internal bool Ambient, Sparks;
        internal bool AmbientFailed { get { return nativeLoaded && OriXR_AmbientState() < 0; } }
        bool AmbientOn { get { return Ambient && !AmbientFailed; } }
        int EffSurround { get { return AmbientOn ? 3 : Surround; } }
        // Ambient surround: how bright the wall glow is, how far it reaches (metres), how much the whole room takes the
        // scene's colour, how far behind the stage the glowing wall sits (metres), and how slowly colours follow (seconds).
        // Overscan (Ambient only): the game is rendered this many times wider and taller than the stage, and the border
        // fades out around it, bright effects last. 1 is off.
        internal float Overscan = 1.5f, OverscanFade = 0.04f, OverscanEffects = 1.0f, OverscanReach = 0.25f, OverscanThreshold = 0.06f;
        // How strongly the glow flares when the game brightens and dims when it darkens, against the last few seconds.
        internal float AmbientReact = 0.5f, AmbientAdapt = 1.5f, AmbientFlash = 1f;
        // Only while the native side really draws Ambient into the eyes. In every other case (it failed, no tracking, the
        // floating panel) the picture must cover exactly the stage, or it would be squeezed onto it.
        internal float EffOverscan { get; private set; }
        internal float AmbientStrength = 1.0f, AmbientSpread = 1.0f, AmbientFill = 0.35f, AmbientBehind = 0.3f, AmbientSmoothing = 0.3f;
        // Known once OpenXR has started: whether the runtime offers a see-through blend mode for Transparent.
        internal bool SeeThroughKnown { get { return RuntimeName.Length > 0; } }
        internal bool CanSeeThrough { get { return OriXR_CanSeeThrough != null && OriXR_CanSeeThrough() != 0; } }
        // Lab only: SpeedTest's frame cap test sets this so the VSync guard leaves its cap alone.
        internal static bool AllowFrameCap;
        bool savedForceFixed = true;
        internal string RuntimeName = "", HeadsetName = "";
        float firstValidView = -1f;

        // The rule: projection for Virtual Desktop, quad for every other runtime. Reference mods record
        // VDXR's runtime name as "VirtualDesktopXR"; the match is loose because runtimes change exact names between versions.
        internal static bool AutoPicksSteady(string runtime)
        {
            string name = (runtime ?? "").ToLowerInvariant().Replace(" ", "").Replace("-", "").Replace("_", "");
            return name.IndexOf("virtualdesktop", StringComparison.Ordinal) >= 0 || name.IndexOf("vdxr", StringComparison.Ordinal) >= 0;
        }

        // Ambient is drawn into the eyes' views, so it always uses Steady.
        internal bool WantSteady { get { return AmbientOn || PictureMode == 1 || (PictureMode == 0 && AutoPicksSteady(RuntimeName)); } }

        // What the headset is really being sent right now, for the menu.
        internal string ActiveLayerName
        {
            get
            {
                int a = OriXR_ActiveLayer != null ? OriXR_ActiveLayer() : -1;
                return a == 1 ? "Steady" : a == 0 ? "Floating Panel" : (active ? (WantSteady ? "Steady" : "Floating Panel") : "not running");
            }
        }

        // Where the viewer was when the stage was placed, and which way they faced. Eye poses are read relative to this.
        Vector3 viewPoint;
        Quaternion viewTurn = Quaternion.identity;
        bool wantRecenter = true;
        float eyeTanSpan;  // width of the headset's eye view on a flat plane one metre away
        float savedFixed = -1f, savedMax;
        internal int EyeWidth = 2560, EyeHeight = 1440;
        internal bool FlipY = true, Stamp, Mirror = true;
        internal bool ForceRender;  // lab test: keep rendering eyes when the runtime is not asking for images

        // While these hold, the game camera's own flat render draws nothing and skips post-processing. The camera stays
        // enabled because SoundController2D and GUIController read Camera.main, which is null for a disabled camera.
        internal static bool SuppressFlat, InEyeRender;

        bool nativeLoaded, active, wantShot, loggedPose;
        int savedMask = -1;
        IntPtr renderEvent;
        RenderTexture[] eyeRender = new RenderTexture[2];
        RenderTexture[] eyeOut = new RenderTexture[2];
        UberAlphaBuffer[] eyeAlpha = new UberAlphaBuffer[2];
        // During a cross fade the game alternates two views, so each eye keeps one buffer per view.
        UberAlphaBuffer[,] fadeAlpha = new UberAlphaBuffer[2, 2];
        Material copyMat;
        Texture2D stampTex;
        Camera cam;
        int savedTargetFps, savedVsync;
        readonly StringBuilder logBuf = new StringBuilder(512);
        uint renderedPairs;
        int lastState = -1;

        internal bool Active { get { return active; } }

        internal bool LoadNative()
        {
            if (nativeLoaded) return true;
            var path = Path.Combine(PluginDir, Dll + ".dll");
            var module = LoadLibraryA(path);
            if (module == IntPtr.Zero)
            {
                Plugin.Log.LogError("could not load " + path + ", error " + Marshal.GetLastWin32Error());
                return false;
            }
            OriXR_GetRenderEvent = Fn<GetRenderEventFn>(module, "OriXR_GetRenderEvent");
            OriXR_State = Fn<StateFn>(module, "OriXR_State");
            OriXR_SetStage = Fn<SetStageFn>(module, "OriXR_SetStage");
            OriXR_SetSize = Fn<SetSizeFn>(module, "OriXR_SetSize");
            OriXR_SetSharpen = Fn<SetSharpenFn>(module, "OriXR_SetSharpen");
            OriXR_DumpNext = Fn<DumpNextFn>(module, "OriXR_DumpNext");
            OriXR_RecommendedWidth = Fn<RecommendedWidthFn>(module, "OriXR_RecommendedWidth");
            OriXR_Start = Fn<StartFn>(module, "OriXR_Start");
            OriXR_BeginFrame = Fn<BeginFrameFn>(module, "OriXR_BeginFrame");
            OriXR_PopLog = Fn<PopLogFn>(module, "OriXR_PopLog");
            OriXR_Stats = Fn<StatsFn>(module, "OriXR_Stats");
            OriXR_SetLayerMode = Fn<SetLayerModeFn>(module, "OriXR_SetLayerMode");
            OriXR_ActiveLayer = Fn<ActiveLayerFn>(module, "OriXR_ActiveLayer");
            OriXR_RuntimeInfo = Fn<RuntimeInfoFn>(module, "OriXR_RuntimeInfo");
            OriXR_LastError = Fn<LastErrorFn>(module, "OriXR_LastError");
            OriXR_FailedLayers = Fn<FailedLayersFn>(module, "OriXR_FailedLayers");
            OriXR_SetSurround = Fn<SetLayerModeFn>(module, "OriXR_SetSurround");
            OriXR_CanSeeThrough = Fn<ActiveLayerFn>(module, "OriXR_CanSeeThrough");
            OriXR_AmbientState = Fn<ActiveLayerFn>(module, "OriXR_AmbientState");
            OriXR_TestAmbientFail = Fn<VoidFn>(module, "OriXR_TestAmbientFail");
            OriXR_SetAmbient = Fn<SetAmbientFn>(module, "OriXR_SetAmbient");
            OriXR_SetOverscan = Fn<SetOverscanFn>(module, "OriXR_SetOverscan");
            OriXR_SetReact = Fn<SetReactFn>(module, "OriXR_SetReact");
            OriXR_TestRuntime = Fn<TestRuntimeFn>(module, "OriXR_TestRuntime");
            OriPad_Start = Fn<VoidFn>(module, "OriPad_Start");
            OriPad_Buttons = Fn<ActiveLayerFn>(module, "OriPad_Buttons");
            OriPad_Kind = Fn<ActiveLayerFn>(module, "OriPad_Kind");
            OriPad_Stick = Fn<ActiveLayerFn>(module, "OriPad_Stick");
            OriPad_ParseTest = Fn<ParseTestFn>(module, "OriPad_ParseTest");
            OriPad_Feed = Fn<ParseTestFn>(module, "OriPad_Feed");
            OriPad_Start();
            renderEvent = OriXR_GetRenderEvent();
            nativeLoaded = true;
            return true;
        }

        internal void Begin()
        {
            ResetPacing();
            EffOverscan = 1f;
            StartProblem = null;
            renderedPairs = 0;
            if (active || !LoadNative()) return;
            var cur = Game.UI.Cameras.Current;
            if (cur == null) { Plugin.Log.LogWarning("vr on: no gameplay camera yet"); return; }
            cam = cur.Camera;

            var shader = Shader.Find("Hidden/BlitCopy");
            if (shader == null) { Plugin.Log.LogError("no Hidden/BlitCopy shader"); return; }
            copyMat = new Material(shader);
            for (int i = 0; i < 2; i++)
            {
                eyeRender[i] = new RenderTexture(EyeWidth, EyeHeight, 24, RenderTextureFormat.ARGB32);
                eyeRender[i].name = "OriVR eye render " + i;
                eyeRender[i].Create();
                eyeOut[i] = new RenderTexture(EyeWidth, EyeHeight, 0, RenderTextureFormat.ARGB32);
                eyeOut[i].name = "OriVR eye out " + i;
                eyeOut[i].Create();
                eyeAlpha[i] = new UberAlphaBuffer();
                fadeAlpha[i, 0] = new UberAlphaBuffer();
                fadeAlpha[i, 1] = new UberAlphaBuffer();
            }
            stampTex = new Texture2D(32, 1, TextureFormat.RGB24, false);
            stampTex.filterMode = FilterMode.Point;

            savedTargetFps = Application.targetFrameRate;
            savedVsync = QualitySettings.vSyncCount;
            Application.targetFrameRate = -1;
            QualitySettings.vSyncCount = 0;  // xrWaitFrame paces the game now
            // The game's own frame sync (SyncFramesTest) nudges timeScale to 1.5 or 0.5 with thresholds made for a 60 Hz
            // tick. With VR's shorter ticks it made the game run 1.2 to 1.4 times too fast. The headset paces the
            // game now, so it stays off while VR runs.
            savedForceFixed = SyncFramesTest.EnabledForceFixedUpdate;
            SyncFramesTest.EnabledForceFixedUpdate = false;

            ApplyStage();
            OriXR_Start(eyeOut[0].GetNativeTexturePtr(), eyeOut[1].GetNativeTexturePtr(), EyeWidth, EyeHeight);
            GL.IssuePluginEvent(renderEvent, EventInit);
            active = true;
            Plugin.Log.LogInfo(string.Format("VR starting: eye {0}x{1}, stage {2} m wide at {3} m, separation x{4}", EyeWidth, EyeHeight, StageWidth, StageDistance, Separation));
            StartCoroutine(Loop());
        }

        internal void End()
        {
            if (!active) return;
            active = false;
            ShowFlat();
            if (savedFixed >= 0f)
            {
                Time.fixedDeltaTime = savedFixed;
                Time.maximumDeltaTime = savedMax;
                savedFixed = -1f;
            }
            Application.targetFrameRate = savedTargetFps;
            QualitySettings.vSyncCount = savedVsync;
            SyncFramesTest.EnabledForceFixedUpdate = savedForceFixed;
            Time.timeScale = Time.timeScale > 0f ? 1f : 0f;
            GL.IssuePluginEvent(renderEvent, EventShutdown);
            Plugin.Log.LogInfo("VR stopped after " + renderedPairs + " eye pairs");
        }

        internal void Shot() { wantShot = true; }

        // Set when VR failed to start, so the menu can say why instead of the game just being flat.
        internal string StartProblem;

        static string DescribeStartFailure(int error, string layers)
        {
            const string log = " Details are in BepInEx\\LogOutput.log.";
            if (error == -32)
                return "The game is flat because an OpenXR add-on could not load in this 32-bit game (error -32)" + (layers.Length > 0 ? ": " + layers : "")
                     + ". Switch that add-on off for VR games, for example with the free OpenXR API Layers tool, and restart the game." + log;
            if (error == -51)
                return "The game is flat because no usable 32-bit OpenXR runtime was found (error -51). Update SteamVR, then in SteamVR Settings, under OpenXR, set SteamVR as the OpenXR runtime, and restart the game." + log;
            return "The game is flat because OpenXR could not start" + (error != 0 ? " (error " + error + ")" : "") + ". Check your headset is on and its VR software is running, then restart the game." + log;
        }

        // PlayStation pad read by the native DLL: PadBit flags (0 when none), kind 0 none, 1 DualShock 4, 2 DualSense.
        internal int PadButtons { get { return OriPad_Buttons != null ? OriPad_Buttons() : 0; } }
        internal int PadKind { get { return OriPad_Kind != null ? OriPad_Kind() : 0; } }
        internal int PadStick { get { return OriPad_Stick != null ? OriPad_Stick() : unchecked((int)0x80808080); } }
        internal int PadParseTest(int kind, byte[] report) { return OriPad_ParseTest(kind, report, report.Length); }
        internal int PadFeed(int kind, byte[] report) { return OriPad_Feed(kind, report, report.Length); }

        internal void TestRuntime(string manifest, bool noFallback) { OriXR_TestRuntime(manifest, noFallback ? 1 : 0); }

        internal void Recenter() { wantRecenter = true; firstValidView = -1f; }

        void ReadRuntime()
        {
            var runtime = new StringBuilder(128);
            var headset = new StringBuilder(256);
            OriXR_RuntimeInfo(runtime, runtime.Capacity, headset, headset.Capacity);
            RuntimeName = runtime.ToString();
            HeadsetName = headset.ToString();
            ApplyStage();
            LogPicture();
        }

        internal void LogPicture()
        {
            string mode = PictureMode == 1 ? "Steady" : PictureMode == 2 ? "Floating Panel" : "Auto";
            Plugin.Log.LogInfo(string.Format("PICTURE setting {0}, runtime \"{1}\", headset \"{2}\", layer {3}", mode, RuntimeName, HeadsetName, WantSteady ? "Steady (projection)" : "Floating Panel (quad)"));
        }

        internal void Dump(string basePath) { if (nativeLoaded) OriXR_DumpNext(basePath); }

        // Lab: renders the next frame with both eyes in the same place. The two images must then match exactly,
        // so any difference is an effect that behaves differently for the second eye.
        // They are held together for a few frames first, because each eye's alpha buffer comes from its previous frame.
        internal void EyeCheck() { eyeCheckFrames = 4; }
        int eyeCheckFrames;

        static readonly System.Reflection.FieldInfo DistortField = HarmonyLib.AccessTools.Field(typeof(UberPostProcess), "m_renderDistort");
        static readonly System.Reflection.FieldInfo ZonesField = HarmonyLib.AccessTools.Field(typeof(UberPostProcess), "m_renderZones");
        static readonly System.Reflection.FieldInfo LastPosField = HarmonyLib.AccessTools.Field(typeof(UberPostProcess), "m_lastPos");
        internal static int EyeIndex;

        internal int WantedWidth()
        {
            int rec = OriXR_RecommendedWidth != null ? OriXR_RecommendedWidth() : 0;
            if (rec <= 0 || eyeTanSpan <= 0f) return EyeWidth;
            // The stage is flat, so pixel density across it compares directly with the headset's flat eye image.
            // The eye image covers the overscan border too, at the same pixel density.
            int w = Mathf.RoundToInt(rec * (StageWidth * EffOverscan / StageDistance) / eyeTanSpan * Sharpness);
            return Mathf.Clamp(w / 16 * 16, 1280, 6144);
        }

        // Rebuilds the eye textures when the stage or sharpness calls for a size more than 3 percent away.
        internal void UpdateResolution()
        {
            if (!active || OriXR_State() != 2) return;
            int w = WantedWidth();
            if (Mathf.Abs(w - EyeWidth) <= EyeWidth * 0.03f) return;
            Resize(w);
        }

        void Resize(int width)
        {
            int height = width * 9 / 16;
            for (int i = 0; i < 2; i++)
            {
                var r = eyeRender[i];
                var o = eyeOut[i];
                eyeRender[i] = new RenderTexture(width, height, 24, RenderTextureFormat.ARGB32);
                eyeRender[i].name = "OriVR eye render " + i;
                eyeRender[i].Create();
                eyeOut[i] = new RenderTexture(width, height, 0, RenderTextureFormat.ARGB32);
                eyeOut[i].name = "OriVR eye out " + i;
                eyeOut[i].Create();
                Destroy(r);  // frames already queued hold their own reference to the old texture
                Destroy(o);
            }
            EyeWidth = width;
            EyeHeight = height;
            OriXR_SetSize(width, height);
            GL.IssuePluginEvent(renderEvent, EventResize);
            ApplyStage();
            Plugin.Log.LogInfo(string.Format("RESOLUTION eye {0}x{1}, stage {2:F2} m at {3:F2} m, sharpness {4:F2}", width, height, StageWidth, StageDistance, Sharpness));
        }

        bool loggedStepRestore;
        bool loggedCatchUp = true;

        internal float HeadsetHz;  // last rate OpenXR reported, for the menu readout
        internal int RecommendedWidth { get { return OriXR_RecommendedWidth != null ? OriXR_RecommendedWidth() : 0; } }

        // Real frame pacing. A Steam Frame kept reporting 90 Hz while it delivered frames at 80 and then a steady 72 a second
        // (edigs, 1.3, 2026-11-11). Catch-up kept the speed right but fitted 90 ticks into 72 frames, so every fourth frame
        // jumped two ticks: a regular stutter. When frames settle steadily slower than the reported rate, the tick follows the
        // real frame interval instead, one tick per real frame. Uneven frames (Virtual Desktop's bursts) keep a median near
        // the reported period and stay on catch-up.
        readonly float[] frameGaps = new float[90];
        int gapCount, gapIndex, sinceCheck, slowChecks;
        float lastFrameT = -1f, pacedMs;  // pacedMs 0: follow the reported period
        static readonly float[] CommonHz = { 45f, 60f, 72f, 75f, 80f, 90f, 100f, 120f, 144f };

        void ResetPacing()
        {
            gapCount = gapIndex = sinceCheck = slowChecks = 0;
            lastFrameT = -1f;
            pacedMs = 0f;
        }

        float PacedPeriod(float reportedMs)
        {
            float t = Time.realtimeSinceStartup;
            if (lastFrameT > 0f)
            {
                frameGaps[gapIndex] = (t - lastFrameT) * 1000f;
                gapIndex = (gapIndex + 1) % frameGaps.Length;
                if (gapCount < frameGaps.Length) gapCount++;
            }
            lastFrameT = t;
            if (++sinceCheck >= 30 && gapCount >= 60)
            {
                sinceCheck = 0;
                var sorted = new float[gapCount];
                Array.Copy(frameGaps, sorted, gapCount);
                Array.Sort(sorted);
                float median = sorted[gapCount / 2];
                if (median > reportedMs * 1.04f)
                {
                    float snapped = median;
                    foreach (var hz in CommonHz)
                        if (Mathf.Abs(1000f / hz - median) < median * 0.02f) snapped = 1000f / hz;
                    if (pacedMs > 0f && Mathf.Abs(snapped - pacedMs) < pacedMs * 0.03f) slowChecks = 0;
                    else if (++slowChecks >= 2)
                    {
                        slowChecks = 0;
                        pacedMs = snapped;
                        Plugin.Log.LogInfo(string.Format("PACING the headset reports {0:F1} Hz but frames arrive at {1:F1} a second: one game tick per real frame ({2:F2} ms)",
                            1000f / reportedMs, 1000f / median, snapped));
                    }
                }
                else
                {
                    slowChecks = 0;
                    if (pacedMs > 0f)
                    {
                        pacedMs = 0f;
                        Plugin.Log.LogInfo(string.Format("PACING frames match the headset's {0:F1} Hz again", 1000f / reportedMs));
                    }
                }
            }
            return pacedMs > 0f ? Mathf.Max(pacedMs, reportedMs) : reportedMs;
        }

        void MatchTick(float periodMs)
        {
            if (periodMs > 0f) HeadsetHz = 1000f / periodMs;
            if (!MatchRefresh || periodMs <= 0f) return;
            periodMs = PacedPeriod(periodMs);
            float period = periodMs / 1000f;
            if (Mathf.Abs(Time.fixedDeltaTime - period) < 0.00002f)
            {
                // The game's PhysicsLimitTest sets its own step limit (1/60 or 1/30) now and then; the Frame catch-up setting
                // can change too. Keep the mod's limit.
                float limit = StepLimit(period);
                if (Mathf.Abs(Time.maximumDeltaTime - limit) > 0.00002f)
                {
                    if (CatchUp != loggedCatchUp)
                    {
                        loggedCatchUp = CatchUp;
                        Plugin.Log.LogInfo(CatchUp ? "CATCHUP on: a late frame runs up to " + CatchUpTicks + " game ticks, so game speed holds" : "CATCHUP off: one game tick per frame at most, missed frames slow the game");
                    }
                    else
                    {
                        if (!loggedStepRestore) Plugin.Log.LogInfo(string.Format("STEP the game set its step limit to {0:F2} ms, set back to {1:F2} ms (logged once)", Time.maximumDeltaTime * 1000f, limit * 1000f));
                        loggedStepRestore = true;
                    }
                    Time.maximumDeltaTime = limit;
                }
                return;
            }
            if (savedFixed < 0f)
            {
                savedFixed = Time.fixedDeltaTime;
                savedMax = Time.maximumDeltaTime;
            }
            Time.fixedDeltaTime = period;
            Time.maximumDeltaTime = StepLimit(period);
            loggedCatchUp = CatchUp;
            Plugin.Log.LogInfo(string.Format("REFRESH headset {0:F2} Hz, one game tick per headset frame, frame catch-up {1}", 1f / period,
                CatchUp ? "on (up to " + CatchUpTicks + " ticks for a late frame)" : "off"));
        }

        void TakeView(FrameInfo info)
        {
            var a = new Vector3(info.eye0.px, info.eye0.py, info.eye0.pz);
            var b = new Vector3(info.eye1.px, info.eye1.py, info.eye1.pz);
            viewPoint = (a + b) * 0.5f;
            var forward = new Quaternion(info.eye0.qx, info.eye0.qy, info.eye0.qz, info.eye0.qw) * new Vector3(0f, 0f, -1f);
            viewTurn = Quaternion.Euler(0f, Mathf.Atan2(-forward.x, -forward.z) * Mathf.Rad2Deg, 0f);
            eyeTanSpan = Mathf.Tan(info.eye0.right) - Mathf.Tan(info.eye0.left);
            ApplyStage();
            Plugin.Log.LogInfo("headset recommends " + OriXR_RecommendedWidth() + " wide over " + eyeTanSpan.ToString("F2") + " of flat view");
            Plugin.Log.LogInfo(string.Format("RECENTER view ({0:F2},{1:F2},{2:F2}), turned {3:F0} degrees", viewPoint.x, viewPoint.y, viewPoint.z, viewTurn.eulerAngles.y));
        }

        void ShowFlat()
        {
            SuppressFlat = false;
            if (cam != null && savedMask != -1) cam.cullingMask = savedMask;
            savedMask = -1;
        }

        bool ambientFailLogged;

        // Once per frame, before the eyes are drawn: follows what the native side can really do with Ambient.
        void CheckAmbient()
        {
            if (Ambient && AmbientFailed && !ambientFailLogged)
            {
                ambientFailLogged = true;
                Plugin.Log.LogWarning("AMBIENT could not start here, so it is off and Surround is used instead");
                ApplyStage();
            }
            bool wide = AmbientOn && Sparks && OriXR_AmbientState() == 1;
            float want = wide ? Mathf.Clamp(Overscan, 1f, 2f) : 1f;
            if (want == EffOverscan) return;
            EffOverscan = want;
            ApplyStage();
            Plugin.Log.LogInfo(string.Format("AMBIENT picture {0:F2} times the stage", want));
            // A moment without tracking must not rebuild the eye images, so only a chosen change does.
            if (wide || !Ambient || !Sparks || AmbientFailed) UpdateResolution();
        }

        internal void ApplyStage()
        {
            if (!nativeLoaded) return;
            OriXR_SetSharpen(Sharpen);
            OriXR_SetLayerMode(WantSteady ? 1 : 0);
            OriXR_SetSurround(EffSurround);
            OriXR_SetAmbient(AmbientStrength, AmbientSpread, AmbientFill, AmbientBehind, AmbientSmoothing);
            OriXR_SetOverscan(EffOverscan, OverscanFade, OverscanEffects, OverscanReach, OverscanThreshold);
            OriXR_SetReact(AmbientReact, AmbientAdapt, AmbientFlash);
            var c = viewPoint + viewTurn * new Vector3(0f, 0f, -StageDistance);
            OriXR_SetStage(c.x, c.y, c.z, StageWidth, StageWidth * EyeHeight / EyeWidth, viewTurn.y, viewTurn.w);
        }

        void Update()
        {
            if (!nativeLoaded) return;
            while (OriXR_PopLog(logBuf, logBuf.Capacity) != 0)
            {
                Plugin.Log.LogInfo("XR: " + logBuf);
                logBuf.Length = 0;
            }
            logBuf.Length = 0;
        }

        IEnumerator Loop()
        {
            var wait = new WaitForEndOfFrame();
            float nextStat = Time.realtimeSinceStartup + 5f;
            int ticksAtStat = Plugin.Ticks, framesAtStat = Time.frameCount;
            float gameAtStat = Time.time;
            int loggedVsync = 0, loggedTarget = -1;
            bool speedWarned = false;
            int fastFrames = 0, slowFrames = 0, statFrames = 0;  // frames where the game's own frame sync sped time up or slowed it
            int lateOne = 0, lateSome = 0, lateFar = 0;
            float longestGapMs = 0f, lastFrameReal = -1f;
            float tickAtStat = -1f;  // -1: the first window after VR starts, when the tick is still being matched
            while (active)
            {
                yield return wait;
                if (!active) break;
                var cur = Game.UI.Cameras.Current;
                if (cur == null) continue;
                if (cam != cur.Camera)
                {
                    ShowFlat();
                    cam = cur.Camera;
                }

                int state = OriXR_State();
                if (state != lastState)
                {
                    lastState = state;
                    Plugin.Log.LogInfo("XR native state " + state);
                }
                if (state == 3)
                {
                    if (renderedPairs == 0)
                    {
                        var layers = new StringBuilder(512);
                        OriXR_FailedLayers(layers, layers.Capacity);
                        StartProblem = DescribeStartFailure(OriXR_LastError(), layers.ToString());
                    }
                    End();
                    yield break;
                }
                if (state == 2 && RuntimeName.Length == 0) ReadRuntime();
                if (state != 2) continue;

                for (int i = 0; i < 2; i++)
                {
                    if (!eyeRender[i].IsCreated()) eyeRender[i].Create();
                    if (!eyeOut[i].IsCreated()) eyeOut[i].Create();
                }
                FrameInfo info;
                bool frame = OriXR_BeginFrame(out info, eyeOut[0].GetNativeTexturePtr(), eyeOut[1].GetNativeTexturePtr()) != 0;
                if (!frame)
                {
                    // Session idle: leave the flat game running.
                    ShowFlat();
                    continue;
                }
                MatchTick(info.periodMs);
                // Place the stage once the session is FOCUSED (5): before that, Virtual Desktop reports a stand-in head pose
                // (x 0, z 0, facing 0, 1.1-1.6 m below the real head) marked valid, and the stage landed there. A session that
                // never gets focus still gets a stage after 20 seconds.
                if (info.viewsValid != 0 && wantRecenter && firstValidView < 0f) firstValidView = Time.realtimeSinceStartup;
                if (info.viewsValid != 0 && wantRecenter && (info.sessionState == 5 || Time.realtimeSinceStartup - firstValidView > 20f))
                {
                    wantRecenter = false;
                    TakeView(info);
                    UpdateResolution();
                }
                CheckAmbient();
                if (info.shouldRender != 0 || ForceRender) RenderEyes(cur, info);
                else ShowFlat();
                GL.IssuePluginEvent(renderEvent, EventSubmit);

                // The game's own settings menu can turn VSync or a frame cap back on while VR runs. Then the game waits for
                // the desktop monitor and misses headset frames. Log it whenever it changes.
                // The game's VSync menu writes QualitySettings directly, and its Reset to defaults turns VSync on. Either would
                // make the game wait for the desktop monitor and miss headset frames, so the mod turns them back off.
                bool guarded = false;
                if (QualitySettings.vSyncCount != 0) { QualitySettings.vSyncCount = 0; guarded = true; }
                if (Application.targetFrameRate > 0 && !AllowFrameCap) { Application.targetFrameRate = -1; guarded = true; }
                if (guarded) Plugin.Log.LogInfo("GAMESET the game turned VSync or a frame cap on during VR. Turned off again: the headset paces the game");
                if (QualitySettings.vSyncCount != loggedVsync || Application.targetFrameRate != loggedTarget)
                {
                    loggedVsync = QualitySettings.vSyncCount;
                    loggedTarget = Application.targetFrameRate;
                    Plugin.Log.LogInfo(string.Format("GAMESET during VR: VSync {0}, frame cap {1}{2}", loggedVsync, loggedTarget,
                        loggedVsync != 0 || loggedTarget > 0 ? ". The game now waits for the desktop monitor or its cap, so headset frames can be missed" : ""));
                }

                statFrames++;
                // How late each frame came, in headset frames: on time, 1 missed, 2 to 5 missed, 6 or more (beyond catch-up).
                float frameNow = Time.realtimeSinceStartup;
                if (lastFrameReal > 0f && info.periodMs > 0f)
                {
                    float gapMs = (frameNow - lastFrameReal) * 1000f;
                    float periods = gapMs / info.periodMs;
                    if (periods >= 6.5f) lateFar++;
                    else if (periods >= 2.5f) lateSome++;
                    else if (periods >= 1.5f) lateOne++;
                    if (gapMs > longestGapMs) longestGapMs = gapMs;
                }
                lastFrameReal = frameNow;
                if (Time.timeScale > 1.01f) fastFrames++;
                else if (Time.timeScale > 0f && Time.timeScale < 0.99f) slowFrames++;

                float now = Time.realtimeSinceStartup;
                if (now >= nextStat)
                {
                    uint frames, layers, skipped;
                    OriXR_Stats(out frames, out layers, out skipped);
                    float span = now - (nextStat - 5f);
                    float fps = (Time.frameCount - framesAtStat) / span;
                    float gameSpeed = (Time.time - gameAtStat) / span;  // game seconds per real second, 1.000 is normal speed
                    float headsetHz = info.periodMs > 0f ? 1000f / info.periodMs : 0f;
                    Plugin.Log.LogInfo(string.Format("XRSTAT state {0} shouldRender {1} period {2:F2} ms, unity {3:F1} fps, ticks {4:F1}/s, submitted {5}, with images {6}, skipped {7}, pairs {8}, game speed {9:F3}, tick {10:F2} ms, timeScale {11:F2}, game sync {12} (fast {13:F0}% slow {14:F0}% of frames), max step {15:F2} ms, late frames: 1 missed {16}, 2 to 5 missed {17}, 6 or more {18}, longest {19:F0} ms, at {20:F0} s",
                        info.sessionState, info.shouldRender, info.periodMs, fps, (Plugin.Ticks - ticksAtStat) / span, frames, layers, skipped, renderedPairs + " eye " + EyeWidth,
                        gameSpeed, Time.fixedDeltaTime * 1000f, Time.timeScale,
                        PhysicsLimitTest.IsSynced && SyncFramesTest.EnabledForceFixedUpdate ? "on" : "off",
                        statFrames > 0 ? 100f * fastFrames / statFrames : 0f, statFrames > 0 ? 100f * slowFrames / statFrames : 0f, Time.maximumDeltaTime * 1000f,
                        lateOne, lateSome, lateFar, longestGapMs, now));
                    lateOne = lateSome = lateFar = 0;
                    longestGapMs = 0f;
                    int fastShare = statFrames > 0 ? 100 * fastFrames / statFrames : 0, slowShare = statFrames > 0 ? 100 * slowFrames / statFrames : 0;
                    fastFrames = slowFrames = statFrames = 0;
                    // Normal speed needs the frames the headset asks for. Paused (menu) or the game's own slow motion is not a fault.
                    // A window in which the tick length changed (VR start, a new headset rate) is not judged.
                    bool settled = tickAtStat == Time.fixedDeltaTime;
                    bool off = settled && Time.timeScale != 0f && Mathf.Abs(gameSpeed - 1f) > 0.05f;
                    if (off && !speedWarned)
                        Plugin.Log.LogWarning(string.Format("SPEED the game ran at {0:F2} of normal speed. Headset {1:F1} Hz, frames {2:F1} a second, the game's own frame sync sped time up on {3}% and slowed it on {4}% of frames.{5}",
                            gameSpeed, headsetHz, fps, fastShare, slowShare,
                            fps < headsetHz * 0.95f ? " Frames are arriving slower than the headset asks, and each missed frame slows the game." : ""));
                    speedWarned = off;
                    nextStat = now + 5f;
                    ticksAtStat = Plugin.Ticks;
                    framesAtStat = Time.frameCount;
                    gameAtStat = Time.time;
                    tickAtStat = Time.fixedDeltaTime;
                }
            }
        }

        void RenderEyes(GameplayCamera cur, FrameInfo info)
        {
            if (info.viewsValid != 0 && !loggedPose)
            {
                loggedPose = true;
                Plugin.Log.LogInfo(string.Format("XRVIEW left pos ({0:F3},{1:F3},{2:F3}) fov L {3:F3} R {4:F3} U {5:F3} D {6:F3}; right pos ({7:F3},{8:F3},{9:F3}) fov L {10:F3} R {11:F3} U {12:F3} D {13:F3}",
                    info.eye0.px, info.eye0.py, info.eye0.pz, info.eye0.left, info.eye0.right, info.eye0.up, info.eye0.down,
                    info.eye1.px, info.eye1.py, info.eye1.pz, info.eye1.left, info.eye1.right, info.eye1.up, info.eye1.down));
            }
            if (cam.cullingMask != 0) savedMask = cam.cullingMask;
            SuppressFlat = true;
            InEyeRender = true;
            if (savedMask != -1) cam.cullingMask = savedMask;
            var post = cur.CameraPostProcessing.UberPostProcess;
            var savedAlpha = post.CurrentAlphaBuffer;
            bool crossFading = Game.UI.Cameras.System != null && Game.UI.Cameras.System.CrossFadeManager.IsCrossFading;
            var view = cam.worldToCameraMatrix;
            float dist = -cam.transform.position.z;
            float unitsPerMetre = cur.CameraWidthWorldUnits / StageWidth;
            float planeZ = PopOut * dist;
            bool checking = eyeCheckFrames > 0;
            bool compareNow = eyeCheckFrames == 1;
            if (eyeCheckFrames > 0) eyeCheckFrames--;

            // The game queues these once per frame and clears them in the first render, so the second eye gets a copy.
            var distort = StereoFixes ? new System.Collections.Generic.List<MeshFilter>((System.Collections.Generic.List<MeshFilter>)DistortField.GetValue(post)) : null;
            var zones = StereoFixes ? new System.Collections.Generic.List<UberMotionBlurInterestZone>((System.Collections.Generic.List<UberMotionBlurInterestZone>)ZonesField.GetValue(post)) : null;
            // Camera velocity is worked out from the last render's position, so the second eye starts from the same place.
            object lastPos = LastPosField.GetValue(post);

            // Overscan widens only the gameplay camera. The HUD camera and the helper cameras that the game's post-process
            // renders into the same image keep their own view, so they are shrunk to the stage in the middle of it.
            float k = EffOverscan;
            var shrunk = k > 1.001f ? ShrinkToStage(1f / k) : null;

            for (int i = 0; i < 2; i++)
            {
                EyeIndex = i;
                if (i == 1 && StereoFixes)
                {
                    DistortField.SetValue(post, distort);
                    ZonesField.SetValue(post, zones);
                    LastPosField.SetValue(post, lastPos);
                }
                var e = i == 0 ? info.eye0 : info.eye1;
                // Without valid tracking, stand at the stage's normal viewing spot with a fixed eye gap.
                var local = checking ? Vector3.zero : info.viewsValid != 0
                    ? Quaternion.Inverse(viewTurn) * (new Vector3(e.px, e.py, e.pz) - viewPoint)
                    : new Vector3(i == 0 ? -0.0315f : 0.0315f, 0f, 0f);
                float x = local.x * unitsPerMetre * Separation;
                float y = local.y * unitsPerMetre * Separation;
                float eyeDist = Mathf.Max(dist + local.z * unitsPerMetre, dist * 0.25f);

                cam.worldToCameraMatrix = Matrix4x4.TRS(new Vector3(-x, -y, -(eyeDist - dist)), Quaternion.identity, Vector3.one) * view;
                cam.projectionMatrix = RenderTests.EyeProjection(cam, x, y, eyeDist, planeZ, EffOverscan);
                var alpha = crossFading ? fadeAlpha[i, CrossFadePatch.CurrentView(Game.UI.Cameras.System.UberPostProcessingCrossFade)] : eyeAlpha[i];
                post.CurrentAlphaBuffer = alpha;
                alpha.SetCurrentAlphaGrab();
                // Plant sway moves on after the last eye only, so both eyes draw the same sway.
                RenderTests.SkipTurbulenceNow = i == 0;
                cam.targetTexture = eyeRender[i];
                cam.Render();
                cam.targetTexture = null;
                RenderTests.SkipTurbulenceNow = false;
                Finish(i);
            }
            if (shrunk != null) foreach (var c in shrunk) if (c != null) c.ResetProjectionMatrix();
            cam.ResetWorldToCameraMatrix();
            cam.ResetProjectionMatrix();
            cam.cullingMask = 0;
            InEyeRender = false;
            post.CurrentAlphaBuffer = savedAlpha;
            renderedPairs++;

            if (Mirror) Graphics.Blit(eyeRender[0], (RenderTexture)null);
            if (wantShot)
            {
                wantShot = false;
                SaveEyes();
            }
            if (compareNow) CompareEyes();
        }

        static readonly System.Reflection.FieldInfo SubCamsField = HarmonyLib.AccessTools.Field(typeof(UberPostProcess), "s_subCams");
        readonly System.Collections.Generic.List<Camera> shrinkList = new System.Collections.Generic.List<Camera>();

        // Scales the HUD camera's and the post-process helper cameras' pictures toward the image centre by the given
        // factor, so with overscan they cover the stage only. Returns the cameras changed, to be reset after the eyes.
        System.Collections.Generic.List<Camera> ShrinkToStage(float factor)
        {
            shrinkList.Clear();
            var ui = UberUIPostProcess.Instance;
            if (ui != null && ui.Camera != null) shrinkList.Add(ui.Camera);
            var subs = SubCamsField != null ? SubCamsField.GetValue(null) as System.Collections.IEnumerable : null;
            if (subs != null) foreach (var s in subs) { var p = s as UberPostProcess; if (p != null && p.Camera != null && p.Camera != cam) shrinkList.Add(p.Camera); }
            var scale = Matrix4x4.TRS(Vector3.zero, Quaternion.identity, new Vector3(factor, factor, 1f));
            foreach (var c in shrinkList)
            {
                c.ResetProjectionMatrix();
                c.projectionMatrix = scale * c.projectionMatrix;
            }
            return shrinkList;
        }

        // Copies the eye image to the texture the native side sends on, upside down if asked, with the frame number.
        void Finish(int i)
        {
            var old = RenderTexture.active;
            RenderTexture.active = eyeOut[i];
            copyMat.mainTexture = eyeRender[i];
            GL.PushMatrix();
            GL.LoadOrtho();
            copyMat.SetPass(0);
            float top = FlipY ? 0f : 1f, bottom = 1f - top;
            GL.Begin(7);  // GL.QUADS
            GL.TexCoord2(0f, bottom); GL.Vertex3(0f, 0f, 0f);
            GL.TexCoord2(0f, top); GL.Vertex3(0f, 1f, 0f);
            GL.TexCoord2(1f, top); GL.Vertex3(1f, 1f, 0f);
            GL.TexCoord2(1f, bottom); GL.Vertex3(1f, 0f, 0f);
            GL.End();
            if (Stamp)
            {
                // 32 blocks, least significant bit first, along the image's lower left edge.
                int frame = Time.frameCount;
                for (int b = 0; b < 32; b++) stampTex.SetPixel(b, 0, ((frame >> b) & 1) != 0 ? Color.white : Color.black);
                stampTex.Apply();
                copyMat.mainTexture = stampTex;
                copyMat.SetPass(0);
                float w = 32f * 12f / eyeOut[i].width, h = 12f / eyeOut[i].height;
                GL.Begin(7);
                GL.TexCoord2(0f, 0f); GL.Vertex3(0f, 0f, 0f);
                GL.TexCoord2(0f, 1f); GL.Vertex3(0f, h, 0f);
                GL.TexCoord2(1f, 1f); GL.Vertex3(w, h, 0f);
                GL.TexCoord2(1f, 0f); GL.Vertex3(w, 0f, 0f);
                GL.End();
            }
            GL.PopMatrix();
            RenderTexture.active = old;
        }

        void CompareEyes()
        {
            var old = RenderTexture.active;
            var pixels = new Color32[2][];
            for (int i = 0; i < 2; i++)
            {
                RenderTexture.active = eyeOut[i];
                var tex = new Texture2D(eyeOut[i].width, eyeOut[i].height, TextureFormat.RGB24, false);
                tex.ReadPixels(new Rect(0, 0, tex.width, tex.height), 0, 0);
                tex.Apply();
                pixels[i] = tex.GetPixels32();
                Directory.CreateDirectory(ShotDir);
                File.WriteAllBytes(Path.Combine(ShotDir, "check_" + i + ".png"), tex.EncodeToPNG());
                Destroy(tex);
            }
            RenderTexture.active = old;
            int differing = 0, max = 0;
            for (int i = 0; i < pixels[0].Length; i++)
            {
                var a = pixels[0][i];
                var b = pixels[1][i];
                int d = Mathf.Max(Mathf.Abs(a.r - b.r), Mathf.Max(Mathf.Abs(a.g - b.g), Mathf.Abs(a.b - b.b)));
                if (d > 0) differing++;
                if (d > max) max = d;
            }
            Plugin.Log.LogInfo(string.Format("EYECHECK frame {0}, fixes {1}, cross fading {2}: differing pixels {3} of {4}, max {5}", Time.frameCount, StereoFixes,
                Game.UI.Cameras.System != null && Game.UI.Cameras.System.CrossFadeManager.IsCrossFading, differing, pixels[0].Length, max));
        }

        void SaveEyes()
        {
            Directory.CreateDirectory(ShotDir);
            var old = RenderTexture.active;
            for (int i = 0; i < 2; i++)
            {
                RenderTexture.active = eyeOut[i];
                var tex = new Texture2D(eyeOut[i].width, eyeOut[i].height, TextureFormat.RGB24, false);
                tex.ReadPixels(new Rect(0, 0, tex.width, tex.height), 0, 0);
                tex.Apply();
                File.WriteAllBytes(Path.Combine(ShotDir, "xr_eye_" + i + ".png"), tex.EncodeToPNG());
                Destroy(tex);
            }
            RenderTexture.active = old;
            Plugin.Log.LogInfo("XRSHOT saved at frame " + Time.frameCount);
        }
    }
}
