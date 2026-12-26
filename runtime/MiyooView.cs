using System.Collections.Generic;
using Celeste;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;
using Monocle;

// Called from the packaged copy of the game, where tools/patch_game.cs adds the calls.
// The game sends every picture of a room to the renderer, also those far outside the screen, and looks the player up in
// a table for each object that wants to know where they are. In a large room both cost more than the drawing itself.
public static class MiyooView
{
    const float Margin = 4;
    static bool open;
    static float left, top, right, bottom;

    // Around the drawing of a level, where one unit is one pixel and only the camera's position matters
    public static void Open(Camera camera)
    {
        Viewport port = camera.Viewport;
        Vector2 at = camera.Position;
        open = camera.Zoom == 1 && camera.Angle == 0 && camera.Origin == Vector2.Zero;
        left = at.X - Margin;
        top = at.Y - Margin;
        right = at.X + port.Width + Margin;
        bottom = at.Y + port.Height + Margin;
    }

    public static void Close() { open = false; }

    // Is a picture surely outside, however it is turned? x and y: the farthest any corner can be from its position
    static bool Outside(float px, float py, float x, float y, float scaleX, float scaleY)
    {
        float far = x * (scaleX < 0 ? -scaleX : scaleX) + y * (scaleY < 0 ? -scaleY : scaleY);
        return px + far < left || px - far > right || py + far < top || py - far > bottom;
    }

    // In place of MTexture.Draw, for Image.Render
    public static void Draw(MTexture texture, Vector2 position, Vector2 origin, Color color, Vector2 scale, float rotation, SpriteEffects effects)
    {
        if (open)
        {
            float x0 = origin.X < 0 ? -origin.X : origin.X, x1 = texture.Width - origin.X, y0 = origin.Y < 0 ? -origin.Y : origin.Y, y1 = texture.Height - origin.Y;
            if (Outside(position.X, position.Y, x0 > x1 ? x0 : x1, y0 > y1 ? y0 : y1, scale.X, scale.Y)) return;
        }
        texture.Draw(position, origin, color, scale, rotation, effects);
    }

    // In place of MTexture.DrawCentered, for the decorations of a room
    public static void DrawCentered(MTexture texture, Vector2 position, Color color, Vector2 scale)
    {
        if (open && Outside(position.X, position.Y, texture.Width, texture.Height, scale.X, scale.Y)) return;
        texture.DrawCentered(position, color, scale);
    }

    // In place of Tracker.GetEntity<Player>(). The list of players of a scene stays the same object as long as the scene.
    sealed class Players { public Tracker Of; public List<Entity> List; }
    static volatile Players players;

    public static Player Player(Tracker tracker)
    {
        var p = players;
        if (p == null || p.Of != tracker || tracker == null) players = p = new Players { Of = tracker, List = tracker.Entities[typeof(Player)] };
        return p.List.Count == 0 ? null : p.List[0] as Player;
    }

    // Between scenes: do not keep the old one in memory
    public static void Forget() { players = null; }
}
