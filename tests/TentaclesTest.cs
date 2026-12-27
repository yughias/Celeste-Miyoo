using System;
using System.Diagnostics;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;

// Checks runtime/MiyooTentacles.cs with stand-ins for the few classes of the game it uses. Nothing of the game runs.
namespace Monocle
{
    public class Scene { }
    public static class Engine { public static Scene Scene; }
    public static class Calc { public static Vector2 Perpendicular(Vector2 v) { return new Vector2(-v.Y, v.X); } }
    public class Camera { public Vector2 Position, Origin; public float Zoom = 1, Angle; public Viewport Viewport = new Viewport(0, 0, 320, 180); }
    public class Picture { public int Width = 4096, Height = 2048; }
    public class VirtualTexture { public Picture Texture = new Picture(); }
    public class MTexture { public VirtualTexture Texture = new VirtualTexture(); public Rectangle ClipRect; }
}
namespace Celeste { public class Level : Monocle.Scene { public Monocle.Camera Camera = new Monocle.Camera(); } }

class TentaclesTest
{
    static readonly Random random = new Random(7);
    static float R(float a, float b) { return a + (float)random.NextDouble() * (b - a); }
    static Monocle.MTexture Picture() { return new Monocle.MTexture { ClipRect = new Rectangle(random.Next(4000), random.Next(2000), random.Next(1, 90), random.Next(1, 40)) }; }

    // Every piece, worked out plainly
    static int Plain(VertexPositionColorTexture[] v, int n, Vector2 at, Vector2 outwards, float width, float length, float lerp, float wave, float time, Monocle.MTexture filler, Monocle.MTexture[] arm)
    {
        Vector2 across = -Monocle.Calc.Perpendicular(outwards), side = across * (width / 2 + 2), back = outwards * 240;
        n = Quad(v, n, at + side, at + side * 1.5f - back, at - side * 1.5f - back, at - side, filler);
        float step = length / 10 + (1 - Math.Abs(lerp - 0.5f) * 2) * 6;
        for (int i = 1; i <= 10; i++)
        {
            double angle = time * wave * Math.Pow(1.1, i) * 2 + wave * 3 + i * 0.05;
            Vector2 next = at + outwards * step + across * (float)(Math.Sin(angle) * (2 + 0.4 * i)), thin = across * (width / 2 + 2) * (1 - i / 10f);
            n = Quad(v, n, next - thin, at - side, at + side, next + thin, arm[i - 1]);
            at = next; side = thin;
        }
        return n;
    }

    static int Quad(VertexPositionColorTexture[] v, int n, Vector2 a, Vector2 b, Vector2 c, Vector2 d, Monocle.MTexture t)
    {
        float w = t.Texture.Texture.Width, h = t.Texture.Texture.Height;
        Vector2 ta = new Vector2(t.ClipRect.Left / w, t.ClipRect.Top / h), tc = new Vector2(t.ClipRect.Right / w, t.ClipRect.Bottom / h), tb = new Vector2(tc.X, ta.Y), td = new Vector2(ta.X, tc.Y);
        var p = new[] { a, b, d, d, b, c };
        var u = new[] { ta, tb, td, td, tb, tc };
        for (int i = 0; i < 6; i++) { v[n].Position = new Vector3(p[i], 0); v[n++].TextureCoordinate = u[i]; }
        return n;
    }

    static void Main()
    {
        var plain = new VertexPositionColorTexture[66 * 40];
        var made = new VertexPositionColorTexture[66 * 40];
        double worst = 0;
        long sent = 0, all = 0;
        for (int round = 0; round < 4000; round++)
        {
            var level = new Celeste.Level();
            Monocle.Engine.Scene = level;
            Vector2 camera = level.Camera.Position = new Vector2(random.Next(-900, 900), random.Next(-300, 300));
            double turn = round % 2 == 0 ? random.Next(4) * Math.PI / 2 : R(0, 7);
            Vector2 outwards = new Vector2((float)Math.Cos(turn), (float)Math.Sin(turn));
            float time = R(0, 300);
            var filler = Picture();
            var arm = new Monocle.MTexture[10];
            for (int i = 0; i < 10; i++) arm[i] = Picture();
            int n = 0, m = 0;
            MiyooTentacles.Begin(outwards, time);
            for (int k = 0; k < 40; k++)
            {
                Vector2 at = camera + new Vector2(R(-300, 620), R(-300, 480));
                float width = R(4, 20), length = R(32, 96), lerp = R(0, 1), wave = R(0, 1);
                n = Plain(plain, n, at, outwards, width, length, lerp, wave, time, filler, arm);
                MiyooTentacles.Add(made, ref m, at, width, length, lerp, wave, filler, arm);
            }
            // what is sent must be the same pieces in the same order; what is not sent must be out of sight
            int j = 0;
            for (int i = 0; i < n; i += 6)
            {
                bool same = j < m;
                double far = 0;
                for (int k = 0; k < 6 && same; k++)
                {
                    far = Math.Max(far, (plain[i + k].Position - made[j + k].Position).Length());
                    same = far < 0.05 && (plain[i + k].TextureCoordinate - made[j + k].TextureCoordinate).Length() < 1e-6;
                }
                if (same) { j += 6; worst = Math.Max(worst, far); continue; }
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                for (int k = 0; k < 6; k++)
                {
                    var p = plain[i + k].Position;
                    x0 = Math.Min(x0, p.X); x1 = Math.Max(x1, p.X); y0 = Math.Min(y0, p.Y); y1 = Math.Max(y1, p.Y);
                }
                if (x1 > camera.X - 63 && x0 < camera.X + 383 && y1 > camera.Y - 63 && y0 < camera.Y + 243) throw new Exception("round " + round + ": a piece near the screen is missing or wrong");
            }
            if (j != m) throw new Exception("round " + round + ": pieces that do not exist");
            sent += m; all += n;
        }
        Console.WriteLine("tentacles are the same to " + worst.ToString("0.0000") + " pixels; " + sent * 100 / all + "% of the pieces sent");
        var one = new Monocle.MTexture[10];
        for (int i = 0; i < 10; i++) one[i] = Picture();
        var clock = Stopwatch.StartNew();
        for (int f = 0; f < 60; f++) { int n = 0; for (int k = 0; k < 40; k++) n = Plain(plain, n, Vector2.Zero, Vector2.UnitX, 10, 60, 1, 0.5f, f, one[0], one); }
        double before = clock.Elapsed.TotalMilliseconds / 60;
        ((Celeste.Level)Monocle.Engine.Scene).Camera.Position = Vector2.Zero;
        clock.Restart();
        for (int f = 0; f < 60; f++) { int n = 0; MiyooTentacles.Begin(Vector2.UnitX, f); for (int k = 0; k < 40; k++) MiyooTentacles.Add(made, ref n, Vector2.Zero, 10, 60, 1, 0.5f, one[0], one); }
        Console.WriteLine("a layer of forty: " + before.ToString("0.00") + " ms as written plainly, " + (clock.Elapsed.TotalMilliseconds / 60).ToString("0.00") + " ms here");
    }
}
