using System;
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using SmartInput;
using UnityEngine;

namespace OriVR
{
    // Lab test (only with Commands on): "padfeed <format> <steps>" plays made-up DualSense reports through the mod's own
    // reader, so they drive the menu and the game like a real pad. Formats: usb, bt, simple, padded. Steps are
    // name+name:ms, wait:ms, ls:x,y:ms (y up). "keep" leaves the pad connected at the end.
    internal class PadFeed
    {
        // First button byte in the low 8 bits, second in the high 8.
        static readonly Dictionary<string, int> Buttons = new Dictionary<string, int>
        {
            { "square", 0x10 }, { "cross", 0x20 }, { "circle", 0x40 }, { "triangle", 0x80 }, { "l1", 0x100 }, { "r1", 0x200 },
            { "l2", 0x400 }, { "r2", 0x800 }, { "create", 0x1000 }, { "options", 0x2000 }, { "l3", 0x4000 }, { "r3", 0x8000 },
        };
        static readonly Dictionary<string, int> Hat = new Dictionary<string, int> { { "up", 0 }, { "right", 2 }, { "down", 4 }, { "left", 6 } };
        static int running;

        readonly XrRig rig;
        readonly MenuUI menu;
        string seen;
        internal PadFeed(XrRig rig, MenuUI menu) { this.rig = rig; this.menu = menu; }

        // Logs, each time it changes, what the menu shows and what the game's own pad functions answer to the game.
        void Watch()
        {
            string s = "menu " + menu.LabState + ", game gets";
            foreach (XboxControllerInput.Button b in Enum.GetValues(typeof(XboxControllerInput.Button)))
                if (XboxControllerInput.GetButton(b)) s += " " + b;
            foreach (XboxControllerInput.Axis a in Enum.GetValues(typeof(XboxControllerInput.Axis)))
            {
                float v = XboxControllerInput.GetAxis(a);
                if (Mathf.Abs(v) > 0.2f) s += " " + a + "=" + v.ToString("F1", CultureInfo.InvariantCulture);
            }
            if (s == seen) return;
            seen = s;
            Plugin.Log.LogInfo("PADSEEN " + s);
        }

        internal IEnumerator Run(string text)
        {
            var words = text.Split(new[] { ' ' }, StringSplitOptions.RemoveEmptyEntries);
            int id = ++running;
            string format = words[0];
            int length = format == "usb" ? 64 : format == "simple" ? 10 : 78;
            byte report = (byte)(format == "bt" ? 0x31 : 0x01);
            int stickAt = format == "bt" ? 2 : 1, buttonsAt = format == "usb" ? 8 : format == "bt" ? 9 : 5;
            bool onChange = format == "simple" || format == "padded";  // these are sent only when something changes
            bool keep = false;
            for (int i = 1; i < words.Length && id == running; i++)
            {
                if (words[i] == "keep") { keep = true; continue; }
                var p = words[i].Split(':');
                float seconds = int.Parse(p[p.Length - 1], CultureInfo.InvariantCulture) / 1000f;
                int held = 0, hat = 8, x = 128, y = 128;
                if (p[0] == "ls")
                {
                    var v = p[1].Split(',');
                    x = Mathf.Clamp((int)(128 + 127 * float.Parse(v[0], CultureInfo.InvariantCulture)), 0, 255);
                    y = Mathf.Clamp((int)(128 - 127 * float.Parse(v[1], CultureInfo.InvariantCulture)), 0, 255);
                }
                else if (p[0] != "wait")
                    foreach (var name in p[0].Split('+'))
                    {
                        if (Hat.ContainsKey(name)) hat = Hat[name];
                        else held |= Buttons[name];
                    }
                var r = new byte[length];
                r[0] = report;
                r[stickAt] = (byte)x; r[stickAt + 1] = (byte)y; r[stickAt + 2] = 128; r[stickAt + 3] = 128;
                r[buttonsAt] = (byte)(hat | (held & 0xf0));
                r[buttonsAt + 1] = (byte)(held >> 8);
                Plugin.Log.LogInfo("PADFEED " + format + " " + words[i]);
                float end = Time.realtimeSinceStartup + seconds;
                bool sent = false;
                while (id == running && Time.realtimeSinceStartup < end)
                {
                    if (!sent || !onChange) rig.PadFeed(2, r);
                    sent = true;
                    yield return null;
                    Watch();
                }
            }
            if (id != running) yield break;
            if (!keep) rig.PadFeed(0, new byte[0]);
            yield return null;
            Watch();
            Plugin.Log.LogInfo("PADFEED " + format + " done" + (keep ? ", pad left connected" : ", pad unplugged"));
        }
    }
}
