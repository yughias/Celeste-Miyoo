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

    static int Loaded(Instruction i) // number of the local variable that is read
    {
        if (i.OpCode == OpCodes.Ldloc || i.OpCode == OpCodes.Ldloc_S) return ((VariableDefinition)i.Operand).Index;
        int n = i.OpCode.Code - Code.Ldloc_0;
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

    // Leave all of a method to another one, which takes the same arguments
    static void Instead(MethodDefinition m, MethodReference by)
    {
        int skip = m.HasThis && by.Parameters.Count == m.Parameters.Count ? 1 : 0;
        m.Body.ExceptionHandlers.Clear();
        m.Body.Variables.Clear();
        m.Body.Instructions.Clear();
        var il = m.Body.GetILProcessor();
        for (int i = skip; i < by.Parameters.Count + skip; i++) il.Emit(i == 0 ? OpCodes.Ldarg_0 : i == 1 ? OpCodes.Ldarg_1 : OpCodes.Ldarg_2);
        il.Emit(OpCodes.Call, by);
        il.Emit(OpCodes.Ret);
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
                var mine = game.ImportReference(view.Methods.Single(x => x.Name == by && x.Parameters.Count == ((MethodReference)hits[0].Operand).Parameters.Count + 1));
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

            // water: only near the screen, and with less arithmetic
            var water = ModuleDefinition.ReadModule(a[1]).GetType("MiyooWater");
            Func<string, MethodReference> wave = n => game.ImportReference(water.Methods.Single(x => x.Name == n));
            var surface = game.GetType("Celeste.Water/Surface");
            Func<string, FieldDefinition> part = n => surface.Fields.Single(f => f.Name == n);
            Func<Instruction, string, bool> loads = (i, n) => i.OpCode == OpCodes.Ldfld && ((FieldReference)i.Operand).Name == n;
            var height = surface.Methods.Single(x => x.Name == "GetSurfaceHeight" && x.Parameters[0].ParameterType.FullName == "System.Single");
            var numbers = height.Body.Instructions.Where(i => i.OpCode == OpCodes.Ldc_R4).Select(i => (float)i.Operand);
            if (!numbers.SequenceEqual(new[] { 0, 0, 0, 0, 12, 0, 16, 1, -0.75f, 16, 32, -0.75f, 0, 1, -4, 4, 0, 24, 1, 0, 12, 0, 0.1f, 0.5f, 1, 0.9f, 1, 1, 0.5f, 0.1f, 6 }))
                throw new Exception("the waves of water look different");
            height.Body.ExceptionHandlers.Clear();
            height.Body.Variables.Clear();
            height.Body.Instructions.Clear();
            il = height.Body.GetILProcessor();
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldarg_1), il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, part("timer")),
                il.Create(OpCodes.Call, wave("Height")), il.Create(OpCodes.Ret) }) il.Append(i);

            var move = surface.Methods.Single(x => x.Name == "Update");
            LongJumps(move);
            var code = move.Body.Instructions;
            Func<string, VariableDefinition> counter = n => move.Body.Variables[Local(code.Single(i => loads(i, n)).Next, move, true)];
            VariableDefinition fill = counter("fillStartIndex"), crest = counter("surfaceStartIndex"), rays = counter("rayStartIndex");
            var enter = code.First(i => Calls(i, "Surface.GetSurfaceHeight"));
            while (enter.OpCode != OpCodes.Br) enter = enter.Previous;
            var test = (Instruction)enter.Operand;
            var place = move.Body.Variables[Loaded(enter.Next)];
            var lit = code.Single(i => i.OpCode == OpCodes.Stfld && ((FieldReference)i.Operand).FullName == "System.Single Celeste.Water/Ray::Percent");
            var ray = move.Body.Variables.Single(v => v.VariableType.FullName == "Celeste.Water/Ray");
            var skip = code.Last(i => Local(i, move, true) == rays.Index).Previous.Previous.Previous;
            if (test.Next.Next.Next.OpCode != OpCodes.Blt || !loads(test.Next.Next, "Width") || Loaded(skip) != rays.Index || skip.Next.OpCode != OpCodes.Ldc_I4_6)
                throw new Exception("Water.Surface.Update looks different");
            il = move.Body.GetILProcessor();
            var ask = il.Create(OpCodes.Ldarg_0);
            foreach (var i in new[] { ask, il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, part("mesh")), il.Create(OpCodes.Ldloca, place), il.Create(OpCodes.Ldloca, fill),
                il.Create(OpCodes.Ldloca, crest), il.Create(OpCodes.Call, wave("Skip")) }) il.InsertBefore(test, i);
            enter.Operand = ask;
            var show = lit.Next;
            foreach (var i in new[] { il.Create(OpCodes.Ldloc, ray), il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, part("mesh")), il.Create(OpCodes.Ldloc, rays),
                il.Create(OpCodes.Call, wave("HideRay")), il.Create(OpCodes.Brtrue, skip) }) il.InsertBefore(show, i);

            var paint = surface.Methods.Single(x => x.Name == "Render");
            if (!paint.Body.Instructions.Any(i => i.OpCode == OpCodes.Call && ((MethodReference)i.Operand).Name == "DrawVertices") || paint.Body.Instructions.Count > 12)
                throw new Exception("Water.Surface.Render looks different");
            paint.Body.Instructions.Clear();
            il = paint.Body.GetILProcessor();
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldarg_1), il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, part("mesh")),
                il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, part("rayStartIndex")), il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldfld, part("surfaceStartIndex")),
                il.Create(OpCodes.Call, wave("Draw")), il.Create(OpCodes.Ret) }) il.Append(i);

            var pool = Find(game, "Celeste.Water", "Render");
            il = pool.Body.GetILProcessor();
            first = pool.Body.Instructions[0];
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Call, wave("Outside")), il.Create(OpCodes.Brfalse, first), il.Create(OpCodes.Ret) }) il.InsertBefore(first, i);

            var bend = Find(game, "Celeste.Water", "RenderDisplacement");
            LongJumps(bend);
            var sizes = bend.Body.Instructions.Where(i => Calls(i, "Array.GetLength")).ToList();
            enter = sizes.Count == 2 ? sizes[1].Next.Next : null;
            if (enter == null || enter.OpCode != OpCodes.Br || Local(sizes[0].Next, bend, true) != 2 || Loaded((Instruction)enter.Operand) != 1)
                throw new Exception("Water.RenderDisplacement looks different");
            il = bend.Body.GetILProcessor();
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldloca, bend.Body.Variables[1]), il.Create(OpCodes.Ldloca, bend.Body.Variables[2]),
                il.Create(OpCodes.Call, wave("Columns")) }) il.InsertBefore(enter, i);
            scene.Body.GetILProcessor().InsertBefore(scene.Body.Instructions[0], Instruction.Create(OpCodes.Call, wave("Forget")));

            // tentacles: only near the screen, and with less arithmetic
            var tentacles = ModuleDefinition.ReadModule(a[1]).GetType("MiyooTentacles");
            Func<string, MethodReference> limb = n => game.ImportReference(tentacles.Methods.Single(x => x.Name == n));
            var bones = Find(game, "Celeste.ReflectionTentacles", "UpdateVertices");
            var corner = Find(game, "Celeste.ReflectionTentacles", "Quad");
            var old = bones.Body.Instructions.ToList();
            numbers = old.Where(i => i.OpCode == OpCodes.Ldc_R4).Select(i => (float)i.Operand);
            if (!numbers.SequenceEqual(new[] { 0.5f, 2, 1.5f, 240, 1.5f, 240, 10, 6, 10, 2, 3, 0.05f, 2, 4, 1 }) || old.Count(i => Calls(i, "ReflectionTentacles.Quad")) != 2 ||
                !corner.Body.Instructions.Where(i => i.OpCode == OpCodes.Ldc_R4).Select(i => (float)i.Operand).SequenceEqual(new[] { 1f, 1, 0, 0, 0, 0, 0, 0 }))
                throw new Exception("the tentacles look different");
            Func<string, FieldReference> its = n => (FieldReference)old.Concat(corner.Body.Instructions).First(i => i.Operand is FieldReference && ((FieldReference)i.Operand).Name == n).Operand;
            Func<string, MethodReference> asks = n => (MethodReference)old.First(i => i.Operand is MethodReference && ((MethodReference)i.Operand).FullName.Contains(n)).Operand;
            var one = (TypeReference)old.First(i => i.OpCode == OpCodes.Ldelema).Operand;
            MethodReference fillerAt = asks("List`1<Monocle.MTexture>::get_Item"), armAt = asks("List`1<Monocle.MTexture[]>::get_Item");
            bones.Body.Instructions.Clear();
            bones.Body.Variables.Clear();
            bones.Body.InitLocals = true;
            VariableDefinition made = new VariableDefinition(game.TypeSystem.Int32), which = new VariableDefinition(game.TypeSystem.Int32);
            bones.Body.Variables.Add(made);
            bones.Body.Variables.Add(which);
            il = bones.Body.GetILProcessor();
            Action<string> ours = n => { il.Emit(OpCodes.Ldarg_0); il.Emit(OpCodes.Ldfld, its(n)); };
            Action<string> each = n => { ours("tentacles"); il.Emit(OpCodes.Ldloc, which); il.Emit(OpCodes.Ldelema, one); il.Emit(OpCodes.Ldfld, its(n)); };
            ours("outwards");
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Call, asks("Entity::get_Scene"));
            il.Emit(OpCodes.Ldfld, its("TimeActive"));
            il.Emit(OpCodes.Call, limb("Begin"));
            Instruction body = il.Create(OpCodes.Nop), more = il.Create(OpCodes.Ldloc, which);
            il.Emit(OpCodes.Br, more);
            il.Append(body);
            ours("vertices");
            il.Emit(OpCodes.Ldloca, made);
            foreach (string n in new[] { "Position", "Width", "Length", "LerpPercent", "WaveOffset" }) each(n);
            ours("fillers"); each("FillerTexIndex"); il.Emit(OpCodes.Callvirt, fillerAt);
            ours("arms"); each("TexIndex"); il.Emit(OpCodes.Callvirt, armAt);
            il.Emit(OpCodes.Call, limb("Add"));
            il.Emit(OpCodes.Ldloc, which); il.Emit(OpCodes.Ldc_I4_1); il.Emit(OpCodes.Add); il.Emit(OpCodes.Stloc, which);
            il.Append(more);
            ours("tentacleCount");
            il.Emit(OpCodes.Blt, body);
            il.Emit(OpCodes.Ldarg_0); il.Emit(OpCodes.Ldloc, made); il.Emit(OpCodes.Stfld, its("vertexCount"));
            il.Emit(OpCodes.Ret);
            scene.Body.GetILProcessor().InsertBefore(scene.Body.Instructions[0], Instruction.Create(OpCodes.Call, limb("Forget")));

            // things that are looked up by name again and again
            var room = Find(game, "Celeste.MapData", "Get");
            if (room.Body.Instructions.Count(i => Calls(i, "String.Equals")) != 1 || room.Parameters.Count != 1) throw new Exception("MapData.Get looks different");
            Instead(room, helper("Room"));
            var picture = Find(game, "Monocle.Atlas", "get_Item");
            var pictures = picture.Body.Instructions[1];
            if (picture.Body.Instructions.Count != 5 || pictures.OpCode != OpCodes.Ldfld || !Calls(picture.Body.Instructions[3], "Dictionary`2.get_Item")) throw new Exception("Atlas looks different");
            picture.Body.Instructions[3].OpCode = OpCodes.Call;
            picture.Body.Instructions[3].Operand = look("Picture");
            var replace = Find(game, "Monocle.Atlas", "set_Item");
            replace.Body.GetILProcessor().InsertBefore(replace.Body.Instructions.Last(), Instruction.Create(OpCodes.Call, look("ForgetPictures")));

            // snow in the wind, and the outlines of crystals
            var flake = Find(game, "Celeste.WindSnowFG", "Render").Body.Instructions.Single(i => Calls(i, "MTexture.DrawCentered"));
            if (((MethodReference)flake.Operand).Parameters.Count != 4) throw new Exception("WindSnowFG looks different");
            flake.OpCode = OpCodes.Call;
            flake.Operand = game.ImportReference(view.Methods.Single(x => x.Name == "DrawCentered" && x.Parameters.Count == 5));
            var border = Find(game, "Celeste.CrystalStaticSpinner/Border", "DrawBorder");
            if (!border.Body.Instructions.Where(i => i.OpCode == OpCodes.Ldc_R4).Select(i => (float)i.Operand).SequenceEqual(new[] { 0f, -1, 0, 1, -1, 0, 1, 0 }) ||
                border.Body.Instructions.Count(i => Calls(i, "Component.Render")) != 4) throw new Exception("the outlines of crystals look different");
            Instead(border, look("Border"));

            // Crystals bring two more objects each, which only hold pictures. In a large room thousands of them were asked to do nothing.
            var active = game.ImportReference(game.GetType("Monocle.Entity").Fields.Single(f => f.Name == "Active"));
            var frame = Find(game, "Celeste.CrystalStaticSpinner/Border", ".ctor");
            il = frame.Body.GetILProcessor();
            ret = frame.Body.Instructions.Last();
            foreach (var i in new[] { il.Create(OpCodes.Ldarg_0), il.Create(OpCodes.Ldc_I4_0), il.Create(OpCodes.Stfld, active) }) il.InsertBefore(ret, i);
            var add = Find(game, "Celeste.CrystalStaticSpinner", "AddSprite");
            var made2 = add.Body.Instructions.Single(i => i.OpCode == OpCodes.Newobj && ((MethodReference)i.Operand).DeclaringType.FullName == "Monocle.Entity");
            il = add.Body.GetILProcessor();
            LongJumps(add);
            foreach (var i in new[] { il.Create(OpCodes.Stfld, active), il.Create(OpCodes.Ldc_I4_0), il.Create(OpCodes.Dup) }) il.InsertAfter(made2, i);

            int loops = CountLoops(game);
            if (loops < 100) throw new Exception("only " + loops + " loops over lists found");
            game.Write(a[2]);
            Console.WriteLine("map loading, scene changes, scenery, pictures outside the screen, water, tentacles, crystals, snow, " + searches + " searches for the player and " + loops + " loops adjusted");
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine("this version of the game is not recognised: " + e.Message); return 1; }
    }
}
