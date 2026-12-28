using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;

// Checks runtime/MiyooTime.cs with stand-ins for the few classes of the game it uses. Nothing of the game runs.
// Needs a libFNA3D.so.0 with Miyoo_Note(what, value) and Last(what), which returns the last value.
namespace Monocle
{
    public class Entity { public double Depth; }
    public class Tracker { public Celeste.Player Player; }
    public class EntityList { public int Count; }
    public class Scene { public bool Paused; public Tracker Tracker = new Tracker(); public EntityList Entities = new EntityList(); }
    public static class Engine { public static Scene Scene; }
    public class StateMachine { public int State; }
}
namespace Celeste
{
    public class Player
    {
        public enum IntroTypes { Transition, Respawn }
        public const int StSummitLaunch = 10;
        public bool InControl = true;
        public Monocle.StateMachine StateMachine = new Monocle.StateMachine();
    }
    public class Session { public string Level = "a-01"; }
    public class Level : Monocle.Scene { public bool Transitioning, InCutscene; public Session Session = new Session(); }
}
public static class MiyooView { public static Celeste.Player Player(Monocle.Tracker t) { return t.Player; } }

class TimeTest
{
    [DllImport("libFNA3D.so.0")] static extern int Last(int what);
    static readonly Random random = new Random(3);
    static void Check(bool ok, string what) { if (!ok) { Console.WriteLine("FAIL: " + what); Environment.Exit(1); } }

    // The loop of FNA's Game.Tick: how many steps the game makes before each picture
    static int asked, made;
    static double due;
    static int Tick(double ms)
    {
        int steps = 0;
        due = Math.Min(due + ms, 500);
        for (; due >= 1000 / 60.0; due -= 1000 / 60.0) { asked++; if (!MiyooTime.Skip()) { steps++; made++; } }
        MiyooTime.Shown();
        return steps;
    }

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    static List<WeakReference> Leave(int n) { var all = new List<WeakReference>(); for (int i = 0; i < n; i++) all.Add(new WeakReference(new byte[i % 2 == 0 ? 100 : 100000])); return all; }

    static int Compare(Monocle.Entity a, Monocle.Entity b) { compared++; return Math.Sign(b.Depth - a.Depth); }
    static long compared;

    static void Main()
    {
        var level = new Celeste.Level();
        Monocle.Engine.Scene = level;
        level.Tracker.Player = new Celeste.Player();
        foreach (double ms in new[] { 16.6, 20, 25, 33.4, 40, 49.9, 55, 66, 100, 150, 195 }) // full speed at every steady pace
        {
            for (int i = 0; i < 9; i++) Tick(ms);
            asked = made = 0;
            for (int i = 0; i < 2000; i++) Tick(ms + (ms < 45 ? random.NextDouble() * 5 : 0));
            Check(asked == made, "steps were left out at " + ms + " ms per picture");
        }
        asked = made = 0;
        for (int i = 0; i < 200; i++) Tick(300);
        Check(made == 200 * 12, "below five pictures per second: " + made + " steps for 200 pictures");
        for (int i = 0; i < 9; i++) Tick(20);
        for (int i = 0; i < 300; i++) // stops that come often are still not made up for
            Check(Tick(i % 5 == 4 ? 80 + random.Next(400) : 20) <= 3, "a stop was made up for");
        foreach (double ms in new[] { 120.0, 400, 3000 })
        {
            asked = made = 0;
            Check(Tick(ms) == 3, "a stop of " + ms + " ms was made up for");
            Check(asked > 6 && Last(1) == asked - made, "steps left out are not counted: " + Last(1));
            for (int i = 0; i < 20; i++) Check(Tick(30) <= 2, "the game did not go on as before");
        }
        for (int i = 0; i < 100; i++) MiyooTime.Skip(); // never drawn: it must go on all the same
        Check(!Enumerable(30, MiyooTime.Skip), "stuck without a picture");

        // where the game is
        MiyooTime.Shown(); Check(Last(0) == 1, "play");
        level.Tracker.Player.InControl = false; MiyooTime.Shown(); Check(Last(0) == 6, "not steered");
        level.Tracker.Player.InControl = true; level.Tracker.Player.StateMachine.State = 10; MiyooTime.Shown(); Check(Last(0) == 6, "thrown up");
        level.Tracker.Player.StateMachine.State = 0; MiyooTime.Shown(); Check(Last(0) == 1, "play again");
        MiyooTime.Making(); MiyooTime.Made(level, Celeste.Player.IntroTypes.Respawn, false);
        MiyooTime.Shown(); Check(Last(0) == 15, "just arrived, room made");
        int arriving = 0;
        for (; Last(0) != 1; arriving++) { MiyooTime.Skip(); MiyooTime.Shown(); Check(arriving < 100 && (Last(0) == 1 || Last(0) == 7), "just arrived"); }
        Check(arriving == 40, "arrived after " + arriving + " steps");
        level.Tracker.Player = null; MiyooTime.Shown(); Check(Last(0) == 5, "no player");
        level.InCutscene = true; MiyooTime.Shown(); Check(Last(0) == 3, "cutscene");
        level.Paused = true; MiyooTime.Shown(); Check(Last(0) == 4, "pause");
        level.Transitioning = true; MiyooTime.Shown(); Check(Last(0) == 2, "room change");
        MiyooTime.Making(); Check(Last(2) == 1, "making");
        var garbage = Leave(50);
        MiyooTime.Made(level, Celeste.Player.IntroTypes.Respawn, false);
        Check(Last(2) == 0 && garbage.FindAll(x => x.IsAlive).Count < 5, "no clean-up"); // a few may still be on the stack
        MiyooTime.Making(); MiyooTime.Made(level, Celeste.Player.IntroTypes.Transition, false);
        MiyooTime.Shown(); Check(Last(0) == 10, "room made");
        MiyooTime.Shown(); Check(Last(0) == 2, "room made twice");
        Monocle.Engine.Scene = null; MiyooTime.Shown(); Check(Last(0) == 0, "menu");

        // the order of objects
        Comparison<Monocle.Entity> compare = Compare;
        for (int round = 0; round < 3000; round++)
        {
            int n = round < 40 ? round / 4 : random.Next(1, 300), more = random.Next(4) == 0 ? random.Next(n + 1) : random.Next(4), moved = random.Next(3) == 0 ? random.Next(1, 6) : 0;
            var list = new List<Monocle.Entity>();
            for (int i = 0; i < n; i++) list.Add(new Monocle.Entity { Depth = random.Next(-9, 9) * 1000 - i * 1e-6 });
            if (random.Next(20) > 0) list.Sort(compare);
            for (int i = 0; i < more; i++) list.Add(new Monocle.Entity { Depth = random.Next(-9, 9) * 1000 - (n + i) * 1e-6 });
            for (int i = 0; i < moved && list.Count > 0; i++) list[random.Next(list.Count)].Depth = random.Next(-9, 9) * 1000 - (n + more + i) * 1e-6;
            var right = new List<Monocle.Entity>(list);
            right.Sort(compare);
            MiyooTime.Sort(list, compare);
            Check(list.Count == right.Count, "objects lost");
            for (int i = 0; i < list.Count; i++) Check(list[i] == right[i], "order differs at " + i + " of " + list.Count + " in round " + round);
        }
        var many = new List<Monocle.Entity>();
        for (int i = 0; i < 2500; i++) many.Add(new Monocle.Entity { Depth = random.Next(-9, 9) * 1000 - i * 1e-6 });
        many.Sort(compare);
        double[] ms2 = new double[2];
        long[] count = new long[2];
        for (int round = 0; round < 60; round++)
        {
            var entity = new Monocle.Entity { Depth = random.Next(-9, 9) * 1000 - (9000 + round) * 1e-6 };
            var other = new List<Monocle.Entity>(many);
            other.Add(entity); many.Add(entity);
            compared = 0; var clock = Stopwatch.StartNew(); other.Sort(compare); ms2[0] += clock.Elapsed.TotalMilliseconds; count[0] += compared;
            compared = 0; clock.Restart(); MiyooTime.Sort(many, compare); ms2[1] += clock.Elapsed.TotalMilliseconds; count[1] += compared;
            for (int i = 0; i < many.Count; i++) Check(many[i] == other[i], "order differs");
        }
        Console.WriteLine("steps, clean-up and order are right; one new object among 2500: " + count[0] / 60 + " comparisons before, now " + count[1] / 60 +
            string.Format(", {0:0.00} ms and {1:0.00} ms here", ms2[0] / 60, ms2[1] / 60));
    }
    static bool Enumerable(int n, Func<bool> f) { bool all = true; for (int i = 0; i < n; i++) all &= f(); return all; }
}
