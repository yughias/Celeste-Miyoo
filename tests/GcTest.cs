using System;
using System.Diagnostics;

// Measures how long memory clean-ups stop a program that holds as much data as the game. No game code involved.
class GcTest
{
    class Node { public Node A, B; public int[] Data = new int[8]; }
    static Node Tree(int depth) { return depth == 0 ? null : new Node { A = Tree(depth - 1), B = Tree(depth - 1) }; }
    static void Main()
    {
        var keep = Tree(18); // about 20 MB of small objects
        var old = new Node[60000];
        var clock = Stopwatch.StartNew(); double worst = 0, sum = 0; int n = 0; var random = new Random(1);
        for (int frame = 0; frame < 1500; frame++)
        {
            double start = clock.Elapsed.TotalMilliseconds;
            for (int i = 0; i < 400; i++) old[random.Next(old.Length)] = new Node();
            double ms = clock.Elapsed.TotalMilliseconds - start;
            worst = Math.Max(worst, ms); sum += ms; n++;
        }
        double t = clock.Elapsed.TotalMilliseconds; GC.Collect(); t = clock.Elapsed.TotalMilliseconds - t;
        GC.KeepAlive(keep);
        Console.WriteLine("frames {0:0.0} ms, worst {1:0} ms; requested clean-up {2:0} ms; old-memory clean-ups {3}", sum / n, worst, t, GC.CollectionCount(1));
    }
}
