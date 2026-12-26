using System;
using System.IO;
using Microsoft.Xna.Framework;
using Microsoft.Xna.Framework.Graphics;
using Microsoft.Xna.Framework.Input;

// Exercises FNA on top of our native libraries with generated art only.
class FnaTest : Game
{
    SpriteBatch batch; Texture2D pattern, dot; RenderTarget2D small; int frame;
    FnaTest() { new GraphicsDeviceManager(this) { PreferredBackBufferWidth = 640, PreferredBackBufferHeight = 360 }; }
    protected override void LoadContent()
    {
        batch = new SpriteBatch(GraphicsDevice);
        using (var s = File.OpenRead("pattern.ref")) pattern = Texture2D.FromStream(GraphicsDevice, s);
        dot = new Texture2D(GraphicsDevice, 1, 1); dot.SetData(new[] { Color.White });
        small = new RenderTarget2D(GraphicsDevice, 320, 180);
        Console.WriteLine("texture " + pattern.Width + "x" + pattern.Height + ", pad " + GamePad.GetState(PlayerIndex.One).IsConnected + ", active " + IsActive);
    }
    protected override void Draw(GameTime time)
    {
        GraphicsDevice.SetRenderTarget(small);
        GraphicsDevice.Clear(Color.CornflowerBlue);
        batch.Begin();
        batch.Draw(pattern, new Vector2(10, 10), Color.White);
        batch.Draw(dot, new Rectangle(250, 20, 40, 30), Color.Red);
        batch.Draw(dot, new Rectangle(270, 120, 30, 30), null, Color.Yellow, 0.6f, new Vector2(0.5f), SpriteEffects.None, 0);
        batch.End();
        GraphicsDevice.SetRenderTarget(null);
        GraphicsDevice.Clear(Color.Black);
        batch.Begin(SpriteSortMode.Deferred, BlendState.Opaque, SamplerState.PointClamp, null, null, null, Matrix.CreateScale(2));
        batch.Draw(small, Vector2.Zero, Color.White);
        batch.End();
        if (++frame == 5)
        {
            var px = new Color[640 * 360]; GraphicsDevice.GetBackBufferData(px);
            Check(px[0], Color.CornflowerBlue); Check(px[60 * 640 + 520], Color.Red); Check(px[240 * 640 + 540], Color.Yellow);
            Console.WriteLine("FNA draws correctly; pad connected " + GamePad.GetState(PlayerIndex.One).IsConnected + ", active " + IsActive);
            Exit();
        }
    }
    static void Check(Color got, Color want) { if (got != want) throw new Exception("pixel " + got + ", expected " + want); }
    static void Main() { using (var g = new FnaTest()) g.Run(); }
}
