using System;
using System.IO;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;

// Checks runtime/MiyooTiles.cs with FNA and stand-ins for the few classes of the game it uses. Nothing of the game runs.
namespace Monocle
{
    public class VirtualMap<T>
    {
        public readonly int Columns, Rows; T[,] all;
        public VirtualMap(int c, int r) { Columns = c; Rows = r; all = new T[c, r]; }
        public T this[int x, int y] { get { return all[x, y]; } set { all[x, y] = value; } }
    }
    public class VirtualTexture { public Texture2D Texture; }
    public class MTexture { public VirtualTexture Texture; public Rectangle ClipRect; public Vector2 DrawOffset; }
    public static class Draw { public static SpriteBatch SpriteBatch; }
    public class TileGrid
    {
        public Color Color = Color.White; public float Alpha = 1; public VirtualMap<MTexture> Tiles; public Rectangle Seen;
        public int TileWidth { get { return 8; } } public int TileHeight { get { return 8; } }
        public int TilesX { get { return Tiles.Columns; } } public int TilesY { get { return Tiles.Rows; } }
        public Rectangle GetClippedRenderTiles() { return Seen; }
        public void RenderAt(Vector2 p)
        {
            for (int x = Seen.Left; x < Seen.Right; x++) for (int y = Seen.Top; y < Seen.Bottom; y++)
            {
                var t = Tiles[x, y];
                if (t != null) Draw.SpriteBatch.Draw(t.Texture.Texture, p + new Vector2(x * 8, y * 8), t.ClipRect, Color * Alpha, 0, -t.DrawOffset, 1, SpriteEffects.None, 0);
            }
        }
    }
}

class TilesTest : Game
{
    Monocle.VirtualTexture sheet = new Monocle.VirtualTexture(); Random random = new Random(3); int frame;
    TilesTest() { new GraphicsDeviceManager(this) { PreferredBackBufferWidth = 320, PreferredBackBufferHeight = 180 }; }
    protected override void LoadContent()
    {
        Monocle.Draw.SpriteBatch = new SpriteBatch(GraphicsDevice);
        using (var s = File.OpenRead("pattern.ref")) sheet.Texture = Texture2D.FromStream(GraphicsDevice, s);
    }
    Monocle.MTexture Piece()
    {
        int w = random.Next(4) > 0 ? 8 : random.Next(1, 9), h = random.Next(4) > 0 ? 8 : random.Next(1, 9);
        return new Monocle.MTexture { Texture = sheet, ClipRect = new Rectangle(random.Next(290), random.Next(190), w, h), DrawOffset = new Vector2(random.Next(9 - w), random.Next(9 - h)) };
    }
    Color[] Picture(Monocle.TileGrid g, Vector2 at, bool ours)
    {
        GraphicsDevice.Clear(Color.CornflowerBlue);
        var batch = Monocle.Draw.SpriteBatch;
        batch.Begin(SpriteSortMode.Deferred, BlendState.AlphaBlend, SamplerState.PointWrap, DepthStencilState.None, RasterizerState.CullNone, null, Matrix.CreateTranslation(3, -2, 0));
        batch.Draw(sheet.Texture, new Vector2(20, 20), new Rectangle(0, 0, 50, 50), Color.White);
        if (ours) { if (!MiyooTiles.Render(g, at)) throw new Exception("grid refused"); } else g.RenderAt(at);
        batch.Draw(sheet.Texture, new Vector2(100, 60), new Rectangle(0, 0, 50, 50), Color.White);
        batch.End();
        var px = new Color[320 * 180]; GraphicsDevice.GetBackBufferData(px); return px;
    }
    void Same(Monocle.TileGrid g, Vector2 at)
    {
        var a = Picture(g, at, false); var b = Picture(g, at, true);
        for (int i = 0; i < a.Length; i++) if (a[i] != b[i]) throw new Exception("frame " + frame + ", pixel " + i % 320 + "," + i / 320 + ": " + b[i] + ", expected " + a[i]);
    }
    protected override void Draw(GameTime time)
    {
        int columns = random.Next(20, 200), rows = random.Next(10, 90);
        var g = new Monocle.TileGrid { Tiles = new Monocle.VirtualMap<Monocle.MTexture>(columns, rows) };
        for (int x = 0; x < columns; x++) for (int y = 0; y < rows; y++) if (random.Next(4) > 0) g.Tiles[x, y] = Piece();
        for (int k = 0; k < 6; k++)
        {
            int x = random.Next(columns - 8), y = random.Next(rows - 6);
            g.Seen = new Rectangle(x, y, Math.Min(42, columns - x), Math.Min(24, rows - y));
            if (k == 3) g.Alpha = 0.5f;
            if (k == 4) { MiyooTiles.Changed(g); g.Tiles[x + 2, y + 2] = Piece(); }
            if (k == 5) { g.Alpha = 1; g.Tiles = new Monocle.VirtualMap<Monocle.MTexture>(columns, rows); g.Tiles[x + 1, y + 1] = Piece(); }
            Same(g, new Vector2(-x * 8 + random.Next(-9, 9), -y * 8 + random.Next(-9, 9)));
        }
        var other = new Monocle.VirtualTexture { Texture = new Texture2D(GraphicsDevice, 16, 16) };
        g.Tiles = new Monocle.VirtualMap<Monocle.MTexture>(20, 10); g.Seen = new Rectangle(0, 0, 20, 10);
        g.Tiles[1, 1] = Piece(); g.Tiles[2, 2] = new Monocle.MTexture { Texture = other, ClipRect = new Rectangle(0, 0, 8, 8) };
        Monocle.Draw.SpriteBatch.Begin();
        if (MiyooTiles.Render(g, Vector2.Zero)) throw new Exception("a grid from two sheets was accepted");
        Monocle.Draw.SpriteBatch.End();
        other.Texture.Dispose();
        GC.Collect(); GC.WaitForPendingFinalizers();
        if (++frame == 25) { Console.WriteLine("scenery through FNA is the same"); Exit(); }
        else if (frame == 12) System.Threading.Thread.Sleep(3500); // so that old pieces are released
    }
    static void Main() { using (var g = new TilesTest()) g.Run(); }
}
