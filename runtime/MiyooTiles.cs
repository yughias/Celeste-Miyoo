using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;
using Monocle;

// The game draws its scenery one 8x8 sprite at a time, up to 2,000 per frame. Here a grid is cut into pieces of 64x32
// squares, each of which the renderer puts together once and then draws as a single sprite.
public static class MiyooTiles
{
    const int Across = 64, Down = 32, Size = 8, Few = 12;

    [StructLayout(LayoutKind.Sequential)]
    struct Cell { public short X, Y; public byte W, H, DX, DY; }

    [DllImport("libFNA3D.so.0")]
    static extern int Miyoo_SetGrid(IntPtr texture, IntPtr from, Cell[] cells, int count);

    sealed class Pieces
    {
        public VirtualMap<MTexture> Tiles;
        public Texture2D[] Ready;
        public bool[] Known;
        public int Columns;
        public bool Bad;
        ~Pieces() { Discard(Ready); }
    }

    struct Old { public Texture2D[] Textures; public int Since; }
    static readonly Queue<Old> discarded = new Queue<Old>();
    static readonly ConditionalWeakTable<TileGrid, Pieces> known = new ConditionalWeakTable<TileGrid, Pieces>();
    static readonly FieldInfo handle = typeof(Texture).GetField("texture", BindingFlags.NonPublic | BindingFlags.Instance);
    static readonly Cell[] cells = new Cell[Across * Down];

    static void Discard(Texture2D[] textures)
    {
        if (textures != null) lock (discarded) discarded.Enqueue(new Old { Textures = textures, Since = Environment.TickCount });
    }

    // Sprites wait in a batch before they are drawn, so textures are released only some time after their last use.
    static void Release()
    {
        lock (discarded)
            while (discarded.Count > 0 && Environment.TickCount - discarded.Peek().Since > 3000)
                foreach (var t in discarded.Dequeue().Textures) if (t != null) t.Dispose();
    }

    // Before the game changes a grid
    public static void Changed(TileGrid grid)
    {
        Pieces p;
        if (!known.TryGetValue(grid, out p)) return;
        known.Remove(grid);
        Discard(p.Ready);
        p.Ready = null;
        p.Tiles = null;
    }

    // In place of TileGrid.RenderAt. False: let the game draw it.
    public static bool Render(TileGrid grid, Vector2 position)
    {
        if (grid.Alpha <= 0) return true;
        if (grid.TileWidth != Size || grid.TileHeight != Size || handle == null) return false;
        Rectangle seen = grid.GetClippedRenderTiles();
        if (seen.Width <= 0 || seen.Height <= 0) return true;
        if (seen.Width * seen.Height < Few) return false;
        Pieces p;
        if (known.TryGetValue(grid, out p) && p.Tiles != grid.Tiles) { Changed(grid); p = null; }
        if (p == null)
        {
            int columns = (grid.TilesX + Across - 1) / Across, count = columns * ((grid.TilesY + Down - 1) / Down);
            p = new Pieces { Tiles = grid.Tiles, Columns = columns, Ready = new Texture2D[count], Known = new bool[count] };
            known.Add(grid, p);
        }
        if (discarded.Count > 0) Release();
        int left = seen.X / Across, right = (seen.Right - 1) / Across, top = seen.Y / Down, bottom = (seen.Bottom - 1) / Down;
        for (int y = top; y <= bottom; y++)
            for (int x = left; x <= right && !p.Bad; x++)
                if (!p.Known[y * p.Columns + x]) Make(p, x, y);
        if (p.Bad) return false;
        Color color = grid.Color * grid.Alpha;
        for (int y = top; y <= bottom; y++)
            for (int x = left; x <= right; x++)
            {
                var texture = p.Ready[y * p.Columns + x];
                if (texture == null) continue;
                int x0 = Math.Max(seen.X, x * Across), x1 = Math.Min(seen.Right, (x + 1) * Across);
                int y0 = Math.Max(seen.Y, y * Down), y1 = Math.Min(seen.Bottom, (y + 1) * Down);
                Draw.SpriteBatch.Draw(texture, position + new Vector2(x0 * Size, y0 * Size),
                    new Rectangle((x0 - x * Across) * Size, (y0 - y * Down) * Size, (x1 - x0) * Size, (y1 - y0) * Size), color);
            }
        return true;
    }

    static void Make(Pieces p, int px, int py)
    {
        int wide = Math.Min(Across, p.Tiles.Columns - px * Across), high = Math.Min(Down, p.Tiles.Rows - py * Down), n = 0;
        Texture2D from = null;
        for (int y = 0; y < high; y++)
            for (int x = 0; x < wide; x++, n++)
            {
                var tile = p.Tiles[px * Across + x, py * Down + y];
                cells[n] = new Cell();
                if (tile == null || tile.ClipRect.Width <= 0 || tile.ClipRect.Height <= 0) continue;
                Rectangle r = tile.ClipRect;
                Vector2 at = tile.DrawOffset;
                var source = tile.Texture == null ? null : tile.Texture.Texture;
                if (source == null || (from != null && from != source) || at.X != (int)at.X || at.Y != (int)at.Y || at.X < 0 || at.Y < 0 ||
                    at.X + r.Width > Size || at.Y + r.Height > Size) { p.Bad = true; return; }
                from = source;
                cells[n] = new Cell { X = (short)r.X, Y = (short)r.Y, W = (byte)r.Width, H = (byte)r.Height, DX = (byte)at.X, DY = (byte)at.Y };
            }
        if (from != null)
        {
            var texture = new Texture2D(from.GraphicsDevice, wide * Size, high * Size);
            if (Miyoo_SetGrid((IntPtr)handle.GetValue(texture), (IntPtr)handle.GetValue(from), cells, n) == 0)
            {
                texture.Dispose();
                p.Bad = true;
                return;
            }
            p.Ready[py * p.Columns + px] = texture;
        }
        p.Known[py * p.Columns + px] = true;
    }
}
