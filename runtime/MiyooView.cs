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

    // In place of MTexture.DrawCentered for snow in the wind. It is spread over an area four times as large as the screen,
    // in screen coordinates.
    public static void DrawCentered(MTexture texture, Vector2 position, Color color, Vector2 scale, float rotation)
    {
        float x = scale.X < 0 ? -scale.X : scale.X, y = scale.Y < 0 ? -scale.Y : scale.Y, far = texture.Width * x + texture.Height * y;
        if (position.X + far < 0 || position.X - far > 320 || position.Y + far < 0 || position.Y - far > 180) return;
        texture.DrawCentered(position, color, scale, rotation);
    }

    // In place of CrystalStaticSpinner.Border.DrawBorder: every picture in black, moved by one pixel in four directions.
    // The renderer knows this colour and does the four at once; see RASTER_OUTLINE in raster.h.
    static readonly Color Outline = new Color(3, 2, 1, 255);

    public static void Border(Entity entity)
    {
        if (entity == null) return;
        ComponentList parts = entity.Components;
        for (int i = 0, n = parts.Count; i < n; i++)
        {
            var image = parts[i] as Image;
            if (image == null) continue;
            Color color = image.Color;
            Vector2 position = image.Position;
            if (open && image.GetType() == typeof(Image))
            {
                if (image.Texture != null) Draw(image.Texture, image.RenderPosition, image.Origin, Outline, image.Scale, image.Rotation, image.Effects);
                continue;
            }
            image.Color = Color.Black;
            for (int k = 0; k < 4; k++)
            {
                image.Position = position + new Vector2(k == 2 ? -1 : k == 3 ? 1 : 0, k == 0 ? -1 : k == 1 ? 1 : 0);
                image.Render();
            }
            image.Color = color;
            image.Position = position;
        }
    }

    // In place of the dictionary in Atlas[name]. Some code asks for the same picture by name hundreds of times per frame.
    sealed class Found { public Dictionary<string, MTexture> In; public string Name; public MTexture Is; }
    static Found[] found = new Found[64];

    public static MTexture Picture(Dictionary<string, MTexture> pictures, string name)
    {
        if (string.IsNullOrEmpty(name)) return pictures[name];
        Found[] all = found;
        int k = (name.Length * 5 + name[name.Length - 1] * 3 + name[name.Length >> 1]) & 63;
        Found f = all[k];
        if (f != null && (object)f.Name == (object)name && f.In == pictures) return f.Is;
        MTexture texture = pictures[name];
        all[k] = new Found { In = pictures, Name = name, Is = texture };
        return texture;
    }

    public static void ForgetPictures() { found = new Found[64]; }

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
    public static void Forget() { players = null; ForgetPictures(); }
}
