using System;
using System.Collections.Generic;
using Celeste;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;
using Monocle;

// Called from the packaged copy of the game, where tools/patch_game.cs adds the calls.
// The tentacles of chapter 6 come in four layers of about forty. The game works out all of their pieces in every frame, with
// a sine and two powers for each joint, and sends all of them to the renderer, seen or not. This makes the same pieces with
// less arithmetic, and only those near the screen.
public static class MiyooTentacles
{
    const int Joints = 10, Margin = 64; // the camera may still move after this
    const int Turn = 1024;
    const float Turns = (float)(Turn / (2 * Math.PI));
    static readonly float[] sine = Sine(), faster = Faster();
    static readonly Dictionary<object, float[]> places = new Dictionary<object, float[]>();
    static Vector2 along, across;
    static float now, left, top, right, bottom;

    static float[] Sine()
    {
        var t = new float[Turn + 1];
        for (int i = 0; i <= Turn; i++) t[i] = (float)Math.Sin(i * 2 * Math.PI / Turn);
        return t;
    }

    static float[] Faster() // how much each joint sways faster than the one before
    {
        var t = new float[Joints + 1];
        for (int i = 0; i <= Joints; i++) t[i] = (float)Math.Pow(1.10000002384186, i) * 2;
        return t;
    }

    // Before the tentacles of one layer
    public static void Begin(Vector2 outwards, float time)
    {
        along = outwards;
        across = -Calc.Perpendicular(outwards);
        now = time;
        left = top = float.MinValue;
        right = bottom = float.MaxValue;
        var level = Engine.Scene as Level;
        if (level == null) return;
        Camera camera = level.Camera;
        if (camera.Zoom != 1 || camera.Angle != 0 || camera.Origin != Vector2.Zero) return;
        Vector2 at = camera.Position;
        Viewport port = camera.Viewport;
        left = at.X - Margin;
        top = at.Y - Margin;
        right = at.X + port.Width + Margin;
        bottom = at.Y + port.Height + Margin;
    }

    // Where pictures are in their texture: left, top, right, bottom of each
    static float[] Places(object key, MTexture one, MTexture[] many)
    {
        float[] p;
        if (places.TryGetValue(key, out p)) return p;
        if (places.Count >= 256) places.Clear(); // every layer has its own list of pictures
        p = new float[(many == null ? 1 : many.Length) * 4];
        for (int i = 0; i < p.Length; i += 4)
        {
            MTexture m = many == null ? one : many[i / 4];
            Rectangle r = m.ClipRect;
            float w = 1f / m.Texture.Texture.Width, h = 1f / m.Texture.Texture.Height;
            p[i] = r.Left * w; p[i + 1] = r.Top * h; p[i + 2] = r.Right * w; p[i + 3] = r.Bottom * h;
        }
        places.Add(key, p);
        return p;
    }

    // One tentacle: what fills the space behind it, then its joints
    public static void Add(VertexPositionColorTexture[] v, ref int n, Vector2 position, float width, float length, float lerp, float wave, MTexture filler, MTexture[] arm)
    {
        float x = position.X, y = position.Y, half = width * 0.5f + 2, sx = across.X * half, sy = across.Y * half, ox = along.X, oy = along.Y;
        float bx = x - ox * 240, by = y - oy * 240, wx = sx * 1.5f, wy = sy * 1.5f;
        Piece(v, ref n, x + sx, y + sy, bx + wx, by + wy, bx - wx, by - wy, x - sx, y - sy, Places(filler, filler, null), 0);

        float step = length / 10 + (lerp <= 0.5f ? lerp * 2 : 1 - (lerp - 0.5f) * 2) * 6;
        float middle = step * Joints * 0.5f, reach = Math.Abs(middle) + half + 45; // the sway of all joints together is at most 44
        float mx = x + ox * middle, my = y + oy * middle;
        if (mx + reach < left || mx - reach > right || my + reach < top || my - reach > bottom) return;
        float[] place = Places(arm, null, arm);
        float speed = now * wave;
        for (int i = 1; i <= Joints; i++)
        {
            float part = i / 10f, angle = (speed * faster[i] + (wave * 3 + i * 0.05f)) * Turns;
            int whole = (int)angle;
            float rest = angle - whole;
            whole &= Turn - 1;
            float sway = (sine[whole] + (sine[whole + 1] - sine[whole]) * rest) * (2 + 4 * part);
            float nx = x + ox * step + across.X * sway, ny = y + oy * step + across.Y * sway, thin = half * (1 - part), tx = across.X * thin, ty = across.Y * thin;
            Piece(v, ref n, nx - tx, ny - ty, x - sx, y - sy, x + sx, y + sy, nx + tx, ny + ty, place, i * 4 - 4);
            x = nx; y = ny; sx = tx; sy = ty;
        }
    }

    static void Piece(VertexPositionColorTexture[] v, ref int count, float ax, float ay, float bx, float by, float cx, float cy, float dx, float dy, float[] place, int k)
    {
        if ((ax < left && bx < left && cx < left && dx < left) || (ax > right && bx > right && cx > right && dx > right) ||
            (ay < top && by < top && cy < top && dy < top) || (ay > bottom && by > bottom && cy > bottom && dy > bottom)) return;
        float u0 = place[k], v0 = place[k + 1], u1 = place[k + 2], v1 = place[k + 3];
        int n = count;
        Corner(ref v[n], ax, ay, u0, v0);
        Corner(ref v[n + 1], bx, by, u1, v0);
        Corner(ref v[n + 2], dx, dy, u0, v1);
        Corner(ref v[n + 3], dx, dy, u0, v1);
        Corner(ref v[n + 4], bx, by, u1, v0);
        Corner(ref v[n + 5], cx, cy, u1, v1);
        count = n + 6;
    }

    static void Corner(ref VertexPositionColorTexture c, float x, float y, float u, float v)
    {
        c.Position.X = x;
        c.Position.Y = y;
        c.Position.Z = 0;
        c.TextureCoordinate.X = u;
        c.TextureCoordinate.Y = v;
    }

    // Between scenes: do not keep the old pictures in memory
    public static void Forget() { places.Clear(); }
}
