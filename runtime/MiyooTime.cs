using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using Celeste;
using Monocle;

// Called from the packaged copy of the game, where tools/patch_game.cs adds the calls. Keeps stops out of play, and makes
// the ones that remain harmless.
public static class MiyooTime
{
    // What the renderer is told: where the game is, steps left out, and whether a room is being made right now. Play means
    // that the player steers the character, so nothing may take long. Everywhere else pictures wait for all of the artwork.
    enum Note { Where, Left, Making }
    enum Where { Menu, Play, Change, Cutscene, Pause, Dead, Moved, Arrived, Made = 8 }

    [DllImport("libFNA3D.so.0")]
    static extern void Miyoo_Note(Note what, int value);

    // After a stop the game makes up for the time it lost: up to 30 steps in a row, half a second of play, before it draws
    // again. Nobody sees those steps, so the character runs on blindly, often to its death. Here the game goes on from
    // where it stopped. But where every picture takes long, it has to make as many steps as they need, or it would be in
    // slow motion all the time. So the limit follows the last pictures: one step more than the middle one of nine needed,
    // and no more than 12, which is full speed at five pictures per second.
    const int Least = 3, Most = 12, Longest = 30; // Longest: steps that can be asked for between two pictures
    static readonly int[] last = new int[9];
    static int steps, left, pictures, limit = Least;

    const int Arriving = 40; // steps after a room was made in which the character is not in danger yet
    static int since = Arriving;
    static bool made;

    // At the start of a step of the game. True: leave it out.
    public static bool Skip()
    {
        since++;
        if (++steps <= limit) return false;
        if (steps > Longest) { steps = 1; return false; } // no picture in between, for whatever reason
        since--;
        left++;
        return true;
    }

    // Before a picture is drawn
    public static void Shown()
    {
        last[pictures++ % last.Length] = steps;
        steps = 0;
        for (limit = Least; limit < Most; limit++)
        {
            int slow = 0;
            for (int i = 0; i < last.Length; i++) if (last[i] >= limit) slow++;
            if (slow <= last.Length / 2) break;
        }
        var level = Engine.Scene as Level;
        var player = level == null ? null : MiyooView.Player(level.Tracker);
        Where at = level == null ? Where.Menu : level.Transitioning ? Where.Change : level.Paused ? Where.Pause : level.InCutscene ? Where.Cutscene :
            player == null ? Where.Dead : since < Arriving ? Where.Arrived :
            !player.InControl || player.StateMachine.State == Player.StSummitLaunch ? Where.Moved : Where.Play;
        Miyoo_Note(Note.Where, (int)at | (made ? (int)Where.Made : 0));
        if (left > 0) Miyoo_Note(Note.Left, left);
        left = 0;
        made = false;
    }

    // Around the making of a room. The objects of a room that is over, about 3 MB, stay in memory until the next clean-up,
    // and Mono starts one only after 16 MB more, in the middle of play. By then Linux has moved other things to the slow
    // card to make room for them, and the game stops whenever it needs one of those. So clean up here, where the picture
    // stands still anyway: it takes 60 to 100 ms. On the way from one room to the next, do that only every few rooms, but
    // always move the new objects to where they will stay. That takes up to 60 ms, and would happen while playing.
    const long Rest = 8 << 20;
    static long began, kept;

    public static void Making()
    {
        Miyoo_Note(Note.Making, 1);
        began = Stopwatch.GetTimestamp();
    }

    public static void Made(Level level, Player.IntroTypes how, bool first)
    {
        long ready = Stopwatch.GetTimestamp(), before = GC.GetTotalMemory(false);
        bool all = how != Player.IntroTypes.Transition || before - kept > Rest;
        if (all) GC.Collect();
        else GC.Collect(0);
        long now = GC.GetTotalMemory(false), done = Stopwatch.GetTimestamp();
        if (all) kept = now;
        made = true;
        since = 0;
        Miyoo_Note(Note.Making, 0);
        Console.WriteLine("ROOM " + level.Session.Level + " (" + how + "): " + level.Entities.Count + " objects in " + Ms(began, ready) + " ms; clean-up " +
            (all ? "of all" : "of new") + " in " + Ms(ready, done) + " ms, " + before / 1024 + " KB -> " + now / 1024 + " KB");
    }

    static long Ms(long from, long to) { return (to - from) * 1000 / Stopwatch.Frequency; }

    // In place of List.Sort for the objects of a scene, which are kept in the order they are drawn in. One new object, such
    // as each picture of the trail behind a dash, made the game sort all of them again, up to 3,000. Here those out of place
    // are taken out, sorted and put back. No two objects are equal, so the result is the same.
    public static void Sort(List<Entity> list, Comparison<Entity> compare)
    {
        int n = list.Count, sorted = n == 0 ? 0 : 1;
        while (sorted < n && compare(list[sorted - 1], list[sorted]) <= 0) sorted++;
        if (sorted == n) return;
        var loose = new List<Entity>();
        int most = n / 8 + 8;
        for (int i = sorted; i < n; i++)
        {
            Entity e = list[i];
            if (sorted == 0 || compare(list[sorted - 1], e) <= 0) { list[sorted++] = e; continue; }
            loose.Add(list[--sorted]); // one of these two is out of place
            loose.Add(e);
            if (loose.Count <= most) continue;
            for (int k = 0; k < loose.Count; k++) list[sorted + k] = loose[k]; // too many: do it the usual way
            list.Sort(compare);
            return;
        }
        loose.Sort(compare);
        for (int k = loose.Count - 1, to = n - 1; k >= 0; k--)
        {
            Entity e = loose[k];
            int from = 0, end = sorted; // where does it belong?
            while (from < end)
            {
                int middle = (from + end) >> 1;
                if (compare(list[middle], e) <= 0) from = middle + 1;
                else end = middle;
            }
            while (sorted > from) list[to--] = list[--sorted];
            list[to--] = e;
        }
    }
}
