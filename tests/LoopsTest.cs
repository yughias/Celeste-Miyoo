using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using System.Text;

// Are loops over lists the same after tools/patch_game.cs has changed them?
// Usage: LoopsTest.exe patch_game.exe     changes a copy of this program and compares what both print
public static class Loops
{
    static readonly StringBuilder log = new StringBuilder();
    struct Pair { public int A; public string B; }
    class Node { public List<Node> Under = new List<Node>(); public int N; public int Sum() { int s = N; foreach (var u in Under) s += u.Sum(); return s; } }

    static int First(List<int> l, int over) { foreach (int x in l) if (x > over) return x; return -1; }
    static string Generic<T>(List<T> l) { string s = ""; foreach (T x in l) s += x + ";"; return s; }
    static int Guarded(List<int> l)
    {
        int s = 0;
        try
        {
            foreach (int x in l)
            {
                try { if (x == 3) throw new Exception("three"); s += x; }
                catch (Exception e) { s += e.Message.Length * 100; continue; }
                finally { s += 1; }
                if (x == 5) return s;
                if (x == 7) break;
            }
            s += 10000;
        }
        finally { log.Append("[out " + s + "]"); }
        return s;
    }
    static IEnumerable<int> Lazy(List<int> l) { foreach (int x in l) yield return x * 2; }
    static int Throws(List<int> l) { foreach (int x in l) if (x == 2) throw new InvalidOperationException("two"); return 0; }

    public static string Run()
    {
        log.Length = 0;
        var a = Enumerable.Range(1, 9).ToList();
        var none = new List<int>();
        var pairs = a.Select(x => new Pair { A = x, B = "p" + x }).ToList();
        foreach (var l in new List<List<int>> { a, none, a.Take(4).ToList(), a.Where(x => x != 5).ToList() })
        {
            log.Append(First(l, 2)).Append(' ').Append(First(l, 100)).Append(' ').Append(Generic(l)).Append(' ').Append(Guarded(l)).Append(' ');
            foreach (int x in l) foreach (var p in pairs) { if (p.A > x) break; if (p.A % 2 == 0) continue; log.Append(p.B); }
            foreach (int x in l) switch (x) { case 1: log.Append("one"); break; case 4: log.Append("four"); goto default; default: log.Append('.'); break; }
            foreach (int x in Lazy(l)) log.Append(x).Append(',');
            try { Throws(l); log.Append("no"); } catch (InvalidOperationException e) { log.Append(e.Message); }
            var actions = new List<Action>();
            foreach (int x in l) { int y = x; actions.Add(() => log.Append(x + y)); }
            foreach (var f in actions) f();
            log.Append('\n');
        }
        log.Append(Generic(new List<string> { "a", null, "c" })).Append(a[0]).Append(a.Count);
        var root = new Node { N = 1 };
        for (int i = 0; i < 4; i++) { var n = new Node { N = i }; n.Under.Add(new Node { N = 10 * i }); root.Under.Add(n); }
        log.Append(root.Sum());
        var gone = new List<int> { 1, 2, 3 };
        foreach (int x in gone) if (x == 2) { gone.Remove(x); break; }
        foreach (int x in gone) log.Append(x);
        try { List<int> no = null; foreach (int x in no) log.Append(x); } catch (NullReferenceException) { log.Append("null"); }
        return log.ToString();
    }

    public static int Main(string[] a)
    {
        var patch = Assembly.LoadFrom(a[0]).GetType("PatchGame").GetMethod("CountLoops", BindingFlags.NonPublic | BindingFlags.Static);
        var read = patch.GetParameters()[0].ParameterType.GetMethod("ReadModule", new[] { typeof(string) });
        object module = read.Invoke(null, new object[] { Assembly.GetExecutingAssembly().Location });
        object changed = patch.Invoke(null, new[] { module });
        string copy = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "LoopsChanged.exe");
        module.GetType().GetProperty("Name").SetValue(module, "LoopsChanged.exe", null);
        object assembly = module.GetType().GetProperty("Assembly").GetValue(module, null), name = assembly.GetType().GetProperty("Name").GetValue(assembly, null);
        name.GetType().GetProperty("Name").SetValue(name, "LoopsChanged", null);
        module.GetType().GetMethod("Write", new[] { typeof(string) }).Invoke(module, new object[] { copy });
        string before = Run(), after = (string)Assembly.LoadFrom(copy).GetType("Loops").GetMethod("Run").Invoke(null, null);
        Console.WriteLine(changed + " loops changed; the result is " + (before == after ? "the same" : "DIFFERENT\n" + before + "\n--\n" + after));
        return before == after && (int)changed >= 12 ? 0 : 1;
    }
}
