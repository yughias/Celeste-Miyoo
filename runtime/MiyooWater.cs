using System;
using Celeste;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;
using Monocle;

// Called from the packaged copy of the game, where tools/patch_game.cs adds the calls.
// The game works out the waves of all water of a room in every frame, each point twice, and sends all of it to the
// renderer. In a wide room that takes longer than everything else together. Here only the water near the screen moves:
// waves have no effect on play.
public static class MiyooWater
{
    const int Margin = 64;   // the camera may still move after the waves have been worked out
    const int Reach = 100;   // the farthest that waves and rays of light go from the surface, up or down
    const int Step = 4, Corners = 6; // pixels and points of each piece of a surface

    // The first and the last pixel of the surface that can be seen; the whole surface when that is not known
    static void Range(Water.Surface s, VertexPositionColor[] mesh, out int from, out int to)
    {
        from = 0;
        to = s.Width;
        int pieces = s.Width / Step;
        var level = Engine.Scene as Level;
        // a new surface is worked out once as a whole, so that no piece is ever without a shape
        if (level == null || pieces == 0 || mesh[(pieces - 1) * Corners].Position == Vector3.Zero) return;
        Camera camera = level.Camera;
        if (camera.Zoom != 1 || camera.Angle != 0 || camera.Origin != Vector2.Zero || s.Outwards.X != 0) return;
        Vector2 at = camera.Position;
        Viewport port = camera.Viewport;
        if (s.Position.Y + Reach + Margin < at.Y || s.Position.Y - Reach - Margin > at.Y + port.Height) { to = 0; return; }
        // a surface that points up runs from left to right, one that points down from right to left
        float middle = s.Outwards.Y < 0 ? at.X - s.Position.X : s.Position.X - at.X - port.Width;
        from = Limit((int)middle + s.Width / 2 - Margin, s.Width);
        to = Limit((int)middle + s.Width / 2 + port.Width + Margin + Step, s.Width);
    }

    static int Limit(int x, int width) { return x < 0 ? 0 : x > width ? width : x / Step * Step; }

    // Before each piece of Surface.Update: go on to the next one that can be seen
    static int first, last;
    public static void Skip(Water.Surface s, VertexPositionColor[] mesh, ref int at, ref int fill, ref int top)
    {
        if (at == 0) Range(s, mesh, out first, out last);
        int next = at >= last ? s.Width : at < first ? first : at;
        if (next == at) return;
        int points = (next - at) / Step * Corners;
        at = next;
        fill += points;
        top += points;
    }

    // In Surface.Update, after the waves: is this ray of light out of sight? Then make sure that its old picture is too
    public static bool HideRay(Water.Ray ray, VertexPositionColor[] mesh, int at)
    {
        if (ray.Position >= first && ray.Position <= last && last > 0) return false;
        mesh[at].Color = mesh[at + 1].Color = mesh[at + 3].Color = Color.Transparent;
        return true;
    }

    // In place of Surface.Render
    static VertexPositionColor[] seen = new VertexPositionColor[1536];
    public static void Draw(Water.Surface s, Camera camera, VertexPositionColor[] mesh, int rays, int top)
    {
        int from, to, n = 0;
        Range(s, mesh, out from, out to);
        if (to <= from) return;
        if (seen.Length < mesh.Length) seen = new VertexPositionColor[mesh.Length];
        int start = from / Step * Corners, count = (to - from) / Step * Corners;
        Array.Copy(mesh, start, seen, 0, count);
        n = count;
        for (int i = rays; i < top; i += Corners)
        {
            if (mesh[i].Color.PackedValue == 0) continue;
            for (int k = 0; k < Corners; k++) seen[n++] = mesh[i + k];
        }
        Array.Copy(mesh, top + start, seen, n, count);
        GFX.DrawVertices(camera.Matrix, seen, n + count, null, null);
    }

    // At the start of Water.Render: nothing of it on the screen?
    public static bool Outside(Water water)
    {
        var level = Engine.Scene as Level;
        if (level == null) return false;
        Camera camera = level.Camera;
        if (camera.Zoom != 1 || camera.Angle != 0 || camera.Origin != Vector2.Zero) return false;
        Vector2 at = camera.Position, place = water.Position;
        Viewport port = camera.Viewport;
        return place.X + water.Width + Margin < at.X || place.X - Margin > at.X + port.Width ||
            place.Y + water.Height + Reach < at.Y || place.Y - Reach > at.Y + port.Height;
    }

    // In Water.RenderDisplacement, which goes through all columns of eight pixels
    public static void Columns(Water water, ref int from, ref int to)
    {
        var level = Engine.Scene as Level;
        if (level == null) return;
        Camera camera = level.Camera;
        if (camera.Zoom != 1 || camera.Angle != 0 || camera.Origin != Vector2.Zero) return;
        int left = (int)(camera.Position.X - water.Position.X) - Margin, right = left + camera.Viewport.Width + 2 * Margin;
        if (left / 8 > from) from = left / 8;
        if (right < 0) to = 0; else if (right / 8 + 1 < to) to = right / 8 + 1;
    }

    // In place of Surface.GetSurfaceHeight. What does not depend on the place is worked out once per surface and frame.
    const int Turn = 1024;
    const float Turns = (float)(Turn / (2 * Math.PI));
    static readonly float[] sine = Sine();
    static float[] ripplePlace = new float[64], rippleSize = new float[64], pullPlace = new float[8], pullSize = new float[8];
    static int ripples, pulls;
    static Water.Surface ready;
    static float readyTime, lastPlace, lastHeight;

    static float[] Sine()
    {
        var t = new float[Turn + 1];
        for (int i = 0; i <= Turn; i++) t[i] = (float)Math.Sin(i * 2 * Math.PI / Turn);
        return t;
    }

    static void Prepare(Water.Surface s, float time)
    {
        ready = s;
        readyTime = time;
        lastPlace = -1;
        int n = s.Ripples.Count;
        if (n > ripplePlace.Length) { ripplePlace = new float[n * 2]; rippleSize = new float[n * 2]; }
        for (int i = 0; i < n; i++)
        {
            var r = s.Ripples[i];
            float left = 1 - r.Percent;
            ripplePlace[i] = r.Position;
            rippleSize[i] = r.Height * left * left * left;
        }
        ripples = n;
        n = s.Tensions.Count;
        if (n > pullPlace.Length) { pullPlace = new float[n * 2]; pullSize = new float[n * 2]; }
        for (int i = 0; i < n; i++)
        {
            var t = s.Tensions[i];
            pullPlace[i] = t.Position;
            pullSize[i] = t.Strength * 12;
        }
        pulls = n;
    }

    public static float Height(Water.Surface s, float at, float time)
    {
        int width = s.Width;
        if (at < 0 || at > width) return 0;
        if (s != ready || time != readyTime) Prepare(s, time);
        else if (at == lastPlace) return lastHeight; // each piece begins where the one before it ends
        float h = 0;
        for (int i = 0; i < ripples; i++)
        {
            float d = ripplePlace[i] - at;
            if (d < 0) d = -d;
            if (d >= 32) continue;
            h += rippleSize[i] * (d < 12 ? 1 - d * (1.75f / 16) : d < 16 ? -0.75f : (d - 32) * (0.75f / 16));
        }
        if (h < -4) h = -4; else if (h > 4) h = 4;
        for (int i = 0; i < pulls; i++)
        {
            float d = pullPlace[i] - at;
            if (d < 0) d = -d;
            if (d >= 24) continue;
            d *= 1f / 24;
            h += (1 - d * d * d) * pullSize[i];
        }
        float part = at / width;
        if (part < 0.1f) h *= 0.5f + part * 5; else if (part > 0.9f) h *= 1 - (part - 0.9f) * 5;
        float angle = (time + at * 0.1f) * Turns;
        int whole = (int)angle;
        float rest = angle - whole;
        whole &= Turn - 1;
        h += sine[whole] + (sine[whole + 1] - sine[whole]) * rest + 6;
        lastPlace = at;
        return lastHeight = h;
    }

    // Between scenes: do not keep the old water in memory
    public static void Forget() { ready = null; }
}
