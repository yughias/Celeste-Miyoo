using System;
using System.Collections.Generic;
using System.Diagnostics;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;

// Checks runtime/MiyooWater.cs with stand-ins for the few classes of the game it uses. Nothing of the game runs.
namespace Monocle
{
    public class Scene { }
    public static class Engine { public static Scene Scene; }
    public class Camera { public Vector2 Position, Origin; public float Zoom = 1, Angle; public Viewport Viewport = new Viewport(0, 0, 320, 180); public Matrix Matrix; }
}
namespace Celeste
{
    public class Level : Monocle.Scene { public Monocle.Camera Camera = new Monocle.Camera(); }
    public static class GFX
    {
        public static List<VertexPositionColor> Sent = new List<VertexPositionColor>();
        public static void DrawVertices<T>(Matrix m, T[] v, int n, Effect e, BlendState b) { Sent.Clear(); for (int i = 0; i < n; i++) Sent.Add((VertexPositionColor)(object)v[i]); }
    }
    public class Water
    {
        public Vector2 Position; public float Width, Height;
        public class Ripple { public float Position, Speed, Height, Percent, Duration; }
        public class Tension { public float Position, Strength; }
        public class Ray { public float Position, Percent, Duration, Width, Length; }
        public class Surface
        {
            public Vector2 Position, Outwards; public int Width;
            public List<Ripple> Ripples = new List<Ripple>(); public List<Tension> Tensions = new List<Tension>(); public List<Ray> Rays = new List<Ray>();
        }
    }
}

class WaterTest
{
    static readonly Random random = new Random(5);
    static float R(float a, float b) { return a + (float)random.NextDouble() * (b - a); }
    static double Map(double v, double a, double b, double c, double d) { return c + (d - c) * Math.Max(0, Math.Min(1, (v - a) / (b - a))); }

    static double Expected(Celeste.Water.Surface s, float time, float at)
    {
        if (at < 0 || at > s.Width) return 0;
        double h = 0;
        foreach (var r in s.Ripples)
        {
            double d = Math.Abs(r.Position - at);
            h += (d < 12 ? Map(d, 0, 16, 1, -0.75) : Map(d, 16, 32, -0.75, 0)) * r.Height * Math.Pow(1 - r.Percent, 3);
        }
        h = Math.Max(-4, Math.Min(4, h));
        foreach (var t in s.Tensions) h += (1 - Math.Pow(1 - Map(Math.Abs(t.Position - at), 0, 24, 1, 0), 3)) * t.Strength * 12;
        double part = at / (double)s.Width;
        return h * Map(part, 0, 0.1, 0.5, 1) * Map(part, 0.9, 1, 1, 0.5) + Math.Sin(time + at * 0.1) + 6;
    }

    static float WorldX(Celeste.Water.Surface s, float k) { return s.Position.X - s.Outwards.Y * (k - s.Width / 2); }

    static void Main()
    {
        double worst = 0;
        int drawn = 0, whole = 0;
        for (int round = 0; round < 3000; round++)
        {
            var s = new Celeste.Water.Surface { Width = random.Next(1, 250) * 8, Position = new Vector2(random.Next(-900, 900), random.Next(-300, 300)), Outwards = new Vector2(0, round % 2 == 0 ? -1 : 1) };
            for (int i = random.Next(90); i > 0; i--) s.Ripples.Add(new Celeste.Water.Ripple { Position = R(0, s.Width), Height = R(-3, 3), Percent = R(0, 1.05f) });
            for (int i = random.Next(12); i > 0; i--) s.Tensions.Add(new Celeste.Water.Tension { Position = R(0, s.Width), Strength = R(0, 1) });
            for (int i = random.Next(20); i > 0; i--) s.Rays.Add(new Celeste.Water.Ray { Position = R(0, s.Width), Width = R(2, 16), Length = R(8, 128) });
            float time = R(0, 4000);
            for (int i = 0; i < 40; i++)
            {
                float at = i % 4 == 0 ? i * 4 : R(-5, s.Width + 5);
                worst = Math.Max(worst, Math.Abs(Celeste_Height(s, at, time) - Expected(s, time, at)));
            }

            // the same steps as the game's own loop
            var level = new Celeste.Level();
            Monocle.Engine.Scene = level;
            var camera = level.Camera.Position = new Vector2(random.Next(-900, 900), random.Next(-300, 300));
            int pieces = s.Width / 4, top = (pieces + s.Rays.Count) * 6;
            var mesh = new VertexPositionColor[(2 * pieces + s.Rays.Count) * 6];
            for (int pass = 1; pass <= 2; pass++)
            {
                int fill = 0, crest = top, ray = pieces * 6;
                for (int x = 0; ;)
                {
                    MiyooWater.Skip(s, mesh, ref x, ref fill, ref crest);
                    if (x >= s.Width) break;
                    if (fill != x / 4 * 6 || crest != top + fill) throw new Exception("the counters do not agree");
                    for (int k = 0; k < 6; k++) mesh[fill + k] = mesh[crest + k] = new VertexPositionColor(new Vector3(WorldX(s, x + (k & 1) * 4), s.Position.Y, pass), Color.White);
                    x += 4; fill += 6; crest += 6;
                }
                foreach (var r in s.Rays)
                {
                    if (!MiyooWater.HideRay(r, mesh, ray))
                        for (int k = 0; k < 6; k++) mesh[ray + k] = new VertexPositionColor(new Vector3(WorldX(s, r.Position), s.Position.Y, pass), Color.White);
                    ray += 6;
                }
            }
            Celeste.GFX.Sent.Clear();
            MiyooWater.Draw(s, level.Camera, mesh, pieces * 6, top);
            drawn += Celeste.GFX.Sent.Count; whole += mesh.Length;
            // everything that can be seen must have been worked out again and sent, in the same order
            var need = new List<VertexPositionColor>();
            for (int i = 0; i < mesh.Length; i++)
            {
                float x = mesh[i / 6 * 6].Position.X, slack = i >= pieces * 6 && i < top ? 47 : 4;
                if (mesh[i].Position.Z == 0 || x < camera.X - slack || x > camera.X + 320 + slack || Math.Abs(s.Position.Y - camera.Y - 90) > 90 + 95) continue;
                if (mesh[i].Position.Z != 2) throw new Exception("a piece on the screen did not move");
                need.Add(mesh[i]);
            }
            int found = 0;
            foreach (var v in Celeste.GFX.Sent) if (found < need.Count && v.Equals(need[found])) found++;
            if (found < need.Count) throw new Exception("round " + round + ": " + found + " of " + need.Count + " points on the screen were sent");
        }
        if (worst > 0.004) throw new Exception("heights differ by " + worst);
        Console.WriteLine("water is the same to " + worst.ToString("0.0000") + " pixels; " + drawn * 100L / whole + "% of its points sent");

        var wide = new Celeste.Water.Surface { Width = 1600, Outwards = new Vector2(0, -1) };
        for (int i = 0; i < 20; i++) wide.Ripples.Add(new Celeste.Water.Ripple { Position = R(0, 1600), Height = 2, Percent = 0.3f });
        var clock = Stopwatch.StartNew();
        double sum = 0;
        for (int n = 0; n < 20; n++) for (int x = 0; x < 1600; x += 4) sum += Expected(wide, n, x) + Expected(wide, n, x + 4);
        double before = clock.Elapsed.TotalMilliseconds;
        clock.Restart();
        for (int n = 0; n < 20; n++) for (int x = 0; x < 1600; x += 4) sum += Celeste_Height(wide, x, n) + Celeste_Height(wide, x + 4, n);
        Console.WriteLine("waves of one wide surface: " + (before / 20).ToString("0.00") + " ms as written plainly, " + (clock.Elapsed.TotalMilliseconds / 20).ToString("0.00") + " ms here" + (sum == 0 ? "?" : ""));
    }
    static float Celeste_Height(Celeste.Water.Surface s, float at, float time) { return MiyooWater.Height(s, at, time); }
}
