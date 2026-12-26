using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// Connects the packaged copy of Celeste.exe to MiyooHelper.dll and removes the clean-up request between scenes.
// Usage: patch_game.exe IN.exe HELPER.dll OUT.exe     The input is only read. Stops if the code is not as expected.
class PatchGame
{
    static MethodDefinition Find(ModuleDefinition m, string type, string method)
    {
        var hits = m.GetTypes().Where(t => t.FullName == type).SelectMany(t => t.Methods).Where(x => x.Name == method && x.HasBody).ToList();
        if (hits.Count != 1) throw new Exception("expected one " + type + "." + method + ", found " + hits.Count);
        return hits[0];
    }

    static bool Calls(Instruction i, string name)
    {
        var r = i.Operand as MethodReference;
        return r != null && i.OpCode.FlowControl == FlowControl.Call && r.DeclaringType.Name + "." + r.Name == name;
    }

    // Inserting code moves the targets of short jumps out of reach
    static void LongJumps(MethodDefinition m)
    {
        foreach (var i in m.Body.Instructions)
            if (i.OpCode.OperandType == OperandType.ShortInlineBrTarget)
                i.OpCode = i.OpCode == OpCodes.Leave_S ? OpCodes.Leave : (OpCode)typeof(OpCodes).GetField(i.OpCode.Code.ToString().Replace("_S", "")).GetValue(null);
    }

    static int Local(Instruction i, MethodDefinition m, bool store) // number of the local variable that is stored, or whose address is taken
    {
        if (!store) return i.OpCode == OpCodes.Ldloca || i.OpCode == OpCodes.Ldloca_S ? ((VariableDefinition)i.Operand).Index : -1;
        if (i.OpCode == OpCodes.Stloc || i.OpCode == OpCodes.Stloc_S) return ((VariableDefinition)i.Operand).Index;
        int n = i.OpCode.Code - Code.Stloc_0;
        return n >= 0 && n < 4 ? n : -1;
    }

    static MethodReference On(TypeReference list, MethodReference model)
    {
        var r = new MethodReference(model.Name, model.ReturnType, list) { HasThis = true };
        foreach (var p in model.Parameters) r.Parameters.Add(new ParameterDefinition(p.ParameterType));
        return r;
    }

    // "foreach" over a List makes three calls into shared generic code for every item. Count through the list instead.
    // The one difference: a list that changes meanwhile is not reported as an error.
    static int CountLoops(ModuleDefinition game)
    {
        var all = game.GetTypes().SelectMany(t => t.Methods).Where(m => m.HasBody).ToList();
        Func<string, MethodReference> model = n => all.SelectMany(m => m.Body.Instructions).Select(i => i.Operand as MethodReference)
            .First(r => r != null && r.Name == n && r.DeclaringType.GetElementType().FullName == "System.Collections.Generic.List`1");
        MethodReference item = model("get_Item"), count = model("get_Count");
        int done = 0;
        foreach (var m in all.Where(x => x.Body.HasExceptionHandlers))
            foreach (var h in m.Body.ExceptionHandlers.ToList())
            {
                if (h.HandlerType != ExceptionHandlerType.Finally || h.TryStart.Previous == null || h.TryStart.Previous.Previous == null) continue;
                Instruction store = h.TryStart.Previous, start = store.Previous;
                var get = start.Operand as MethodReference;
                int v = Local(store, m, true);
                if (v < 0 || get == null || get.Name != "GetEnumerator" || get.DeclaringType.GetElementType().FullName != "System.Collections.Generic.List`1") continue;
                // the end: ldloca, constrained, callvirt Dispose, endfinally
                var tail = new[] { h.HandlerStart, h.HandlerStart.Next, h.HandlerStart.Next.Next, h.HandlerStart.Next.Next.Next };
                if (Local(tail[0], m, false) != v || tail[1].OpCode != OpCodes.Constrained || !Calls(tail[2], "IDisposable.Dispose") || tail[3].OpCode != OpCodes.Endfinally ||
                    tail[3].Next != h.HandlerEnd) continue;
                var body = new List<Instruction>();
                for (var i = h.TryStart; i != h.TryEnd; i = i.Next) body.Add(i);
                var uses = body.Where(i => Local(i, m, false) == v || Local(i, m, true) == v ||
                    ((i.OpCode == OpCodes.Ldloc || i.OpCode == OpCodes.Ldloc_S) && ((VariableDefinition)i.Operand).Index == v) || (v < 4 && i.OpCode.Code == Code.Ldloc_0 + v)).ToList();
                var current = uses.Where(i => Calls(i.Next, "Enumerator.get_Current")).ToList();
                var next = uses.Where(i => Calls(i.Next, "Enumerator.MoveNext") && (i.Next.Next.OpCode == OpCodes.Brtrue || i.Next.Next.OpCode == OpCodes.Brtrue_S)).ToList();
                if (uses.Count != 2 || current.Count != 1 || next.Count != 1) continue;

                LongJumps(m);
                var il = m.Body.GetILProcessor();
                var list = new VariableDefinition(get.DeclaringType);
                var at = new VariableDefinition(game.TypeSystem.Int32);
                m.Body.Variables.Add(list);
                m.Body.Variables.Add(at);
                m.Body.InitLocals = true;
                // start: keep the list, begin at 0. Instructions are changed in place, so jumps to them stay right.
                start.OpCode = OpCodes.Stloc; start.Operand = list;
                store.OpCode = OpCodes.Stloc; store.Operand = at;
                il.InsertBefore(store, il.Create(OpCodes.Ldc_I4_0));
                // current item, then count on
                Instruction c = current[0], call = c.Next;
                c.OpCode = OpCodes.Ldloc; c.Operand = list;
                call.OpCode = OpCodes.Ldloc; call.Operand = at;
                var last = call;
                foreach (var i in new[] { il.Create(OpCodes.Callvirt, On(get.DeclaringType, item)), il.Create(OpCodes.Ldloc, at), il.Create(OpCodes.Ldc_I4_1),
                    il.Create(OpCodes.Add), il.Create(OpCodes.Stloc, at) }) { il.InsertAfter(last, i); last = i; }
                // is there another?
                Instruction n = next[0], move = n.Next, jump = move.Next;
                n.OpCode = OpCodes.Ldloc; n.Operand = at;
                move.OpCode = OpCodes.Ldloc; move.Operand = list;
                il.InsertAfter(move, il.Create(OpCodes.Callvirt, On(get.DeclaringType, count)));
                jump.OpCode = OpCodes.Blt;
                // nothing to release at the end
                m.Body.ExceptionHandlers.Remove(h);
                foreach (var i in tail) { i.OpCode = OpCodes.Nop; i.Operand = null; }
                var after = tail[3].Next;
                tail[3].OpCode = OpCodes.Br; tail[3].Operand = after;
                PlainJumps(m);
                done++;
            }
        return done;
    }

    static bool Within(Instruction i, Instruction from, Instruction to) { for (; from != null && from != to; from = from.Next) if (from == i) return true; return false; }

    // Leaving a protected block that is gone is a plain jump
    static void PlainJumps(MethodDefinition m)
    {
        Func<Instruction, string> blocks = i => string.Join(",", m.Body.ExceptionHandlers.Select(h => Within(i, h.TryStart, h.TryEnd) ? "t" : Within(i, h.HandlerStart, h.HandlerEnd) ? "h" : "-"));
        foreach (var i in m.Body.Instructions.Where(x => x.OpCode == OpCodes.Leave)) if (blocks(i) == blocks((Instruction)i.Operand)) i.OpCode = OpCodes.Br;
    }

    static int Main(string[] a)
    {
        if (a.Length != 3) { Console.Error.WriteLine("Usage: patch_game.exe IN.exe HELPER.dll OUT.exe"); return 2; }
        try
        {
            var game = ModuleDefinition.ReadModule(a[0]);
            var maps = ModuleDefinition.ReadModule(a[1]).GetType("MiyooMaps");
            Func<string, MethodReference> helper = n => game.ImportReference(maps.Methods.Single(x => x.Name == n));
            var current = game.ImportReference(maps.Fields.Single(f => f.Name == "Current"));

            // Session.MapData: make sure that the map is the loaded one
            var get = Find(game, "Celeste.Session", "get_MapData");
            var il = get.Body.GetILProcessor();
            var ret = get.Body.Instructions.Last();
            var load = ret.Previous;
            if (ret.OpCode != OpCodes.Ret || load.OpCode != OpCodes.Ldfld || ((FieldReference)load.Operand).Name != "MapData" ||
                get.Body.Instructions.Count(i => i.OpCode == OpCodes.Ret) != 1) throw new Exception("Session.MapData looks different");
            foreach (var i in new[] {
                il.Create(OpCodes.Dup), il.Create(OpCodes.Volatile), il.Create(OpCodes.Ldsfld, current), il.Create(OpCodes.Beq, ret),
                il.Create(OpCodes.Dup), il.Create(OpCodes.Call, helper("Use")) }) il.InsertBefore(ret, i);

            // new MapData(...): keep only the totals
            var ctor = Find(game, "Celeste.MapData", ".ctor");
            il = ctor.Body.GetILProcessor();
            ret = ctor.Body.Instructions.Last();
            if (ret.OpCode != OpCodes.Ret || !Calls(ret.Previous, "MapData.Load")) throw new Exception("MapData constructor looks different");
            il.InsertBefore(ret, il.Create(OpCodes.Ldarg_0));
            il.InsertBefore(ret, il.Create(OpCodes.Call, helper("Trim")));

            // between scenes: no full clean-up, it stops the game for seconds when memory has been swapped out
            var scene = Find(game, "Monocle.Engine", "OnSceneTransition");
            var calls = scene.Body.Instructions.Where(i => Calls(i, "GC.Collect") || Calls(i, "GC.WaitForPendingFinalizers")).ToList();
            if (calls.Count != 2) throw new Exception("Engine.OnSceneTransition looks different");
            foreach (var i in calls) { i.OpCode = OpCodes.Nop; i.Operand = null; }

            // scenery: draw it in large pieces
            var tiles = ModuleDefinition.ReadModule(a[1]).GetType("MiyooTiles");
            Func<string, MethodReference> tile = n => game.ImportReference(tiles.Methods.Single(x => x.Name == n));
            var render = Find(game, "Monocle.TileGrid", "RenderAt");
            il = render.Body.GetILProcessor();
            var first = render.Body.Instructions[0];
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldarg_1), il.Create(OpCodes.Call, tile("Render")),
                il.Create(OpCodes.Brfalse, first), il.Create(OpCodes.Ret) }) il.InsertBefore(first, i);
            foreach (var name in new[] { "Populate", "Overlay", "Extend", "FillRect", "Clear" })
            {
                var change = Find(game, "Monocle.TileGrid", name);
                il = change.Body.GetILProcessor();
                first = change.Body.Instructions[0];
                il.InsertBefore(first, il.Create(OpCodes.Ldarg_0));
                il.InsertBefore(first, il.Create(OpCodes.Call, tile("Changed")));
            }
            // the one other place that changes a grid which may have been drawn already
            var stamps = game.GetTypes().Where(t => t.FullName.StartsWith("Celeste.TileInterceptor/")).SelectMany(t => t.Methods)
                .Where(x => x.HasBody && x.Body.Instructions.Any(i => i.OpCode == OpCodes.Ldfld && ((FieldReference)i.Operand).Name == "applyToGrid")).ToList();
            if (stamps.Count != 1) throw new Exception("TileInterceptor looks different");
            il = stamps[0].Body.GetILProcessor();
            var use = stamps[0].Body.Instructions.Single(i => i.OpCode == OpCodes.Ldfld && ((FieldReference)i.Operand).Name == "applyToGrid");
            il.InsertAfter(use, il.Create(OpCodes.Call, tile("Changed")));
            il.InsertAfter(use, il.Create(OpCodes.Dup));

            // pictures outside the screen, and the search for the player
            var view = ModuleDefinition.ReadModule(a[1]).GetType("MiyooView");
            Func<string, MethodReference> look = n => game.ImportReference(view.Methods.Single(x => x.Name == n));
            var level = Find(game, "Celeste.GameplayRenderer", "Render");
            il = level.Body.GetILProcessor();
            first = level.Body.Instructions[0];
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, game.GetType("Celeste.GameplayRenderer").Fields.Single(f => f.Name == "Camera")),
                il.Create(OpCodes.Call, look("Open")) }) il.InsertBefore(first, i);
            var end = level.Body.Instructions.Single(i => Calls(i, "GameplayRenderer.End"));
            LongJumps(level);
            il.InsertAfter(end, il.Create(OpCodes.Call, look("Close")));
            Action<string, string, string> swap = (type, method, by) =>
            {
                var hits = Find(game, type, method).Body.Instructions.Where(i => Calls(i, "MTexture." + by)).ToList();
                if (hits.Count != 1) throw new Exception(type + "." + method + " looks different");
                var mine = look(by);
                if (((MethodReference)hits[0].Operand).Parameters.Select(x => x.ParameterType.FullName).SequenceEqual(mine.Parameters.Skip(1).Select(x => x.ParameterType.FullName)) == false)
                    throw new Exception(type + "." + method + " draws in another way");
                hits[0].OpCode = OpCodes.Call;
                hits[0].Operand = mine;
            };
            swap("Monocle.Image", "Render", "Draw");
            swap("Celeste.Decal/DecalImage", "Render", "DrawCentered");
            int searches = 0;
            foreach (var m in game.GetTypes().SelectMany(t => t.Methods).Where(x => x.HasBody))
                foreach (var i in m.Body.Instructions)
                {
                    var g = i.Operand as GenericInstanceMethod;
                    if (g == null || i.OpCode != OpCodes.Callvirt || g.Name != "GetEntity" || g.DeclaringType.FullName != "Monocle.Tracker" ||
                        g.GenericArguments[0].FullName != "Celeste.Player") continue;
                    i.OpCode = OpCodes.Call;
                    i.Operand = look("Player");
                    searches++;
                }
            if (searches < 50) throw new Exception("the player is searched for in another way");
            scene.Body.GetILProcessor().InsertBefore(scene.Body.Instructions[0], Instruction.Create(OpCodes.Call, look("Forget")));

            // lists of components: look for waiting changes only when there are any
            var parts = game.GetType("Monocle.ComponentList");
            var waiting = new FieldDefinition("miyooWaiting", FieldAttributes.Private, game.TypeSystem.Boolean);
            parts.Fields.Add(waiting);
            var mode = Find(game, "Monocle.ComponentList", "set_LockMode");
            int marked = 0;
            foreach (var m in parts.Methods.Where(x => x.HasBody && !x.IsConstructor && x != mode && x.Body.Instructions.Any(i =>
                i.OpCode == OpCodes.Ldfld && (((FieldReference)i.Operand).Name == "toAdd" || ((FieldReference)i.Operand).Name == "toRemove"))))
            {
                il = m.Body.GetILProcessor();
                first = m.Body.Instructions[0];
                foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldc_I4_1), il.Create(OpCodes.Stfld, waiting) }) il.InsertBefore(first, i);
                marked++;
            }
            var set = mode.Body.Instructions[2];
            if (marked < 2 || set.OpCode != OpCodes.Stfld || ((FieldReference)set.Operand).Name != "lockMode") throw new Exception("ComponentList looks different");
            LongJumps(mode);
            il = mode.Body.GetILProcessor();
            var rest = set.Next;
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, waiting), il.Create(OpCodes.Brtrue, il.Create(OpCodes.Nop)), il.Create(OpCodes.Ret) }) il.InsertBefore(rest, i);
            var go = il.Create(OpCodes.Ldarg_0);
            rest.Previous.Previous.Operand = go;
            foreach (var i in new[] { go, il.Create(OpCodes.Ldc_I4_0), il.Create(OpCodes.Stfld, waiting) }) il.InsertBefore(rest, i);

            int loops = CountLoops(game);
            if (loops < 100) throw new Exception("only " + loops + " loops over lists found");
            game.Write(a[2]);
            Console.WriteLine("map loading, scene changes, scenery, pictures outside the screen, " + searches + " searches for the player and " + loops + " loops adjusted");
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine("this version of the game is not recognised: " + e.Message); return 1; }
    }
}
