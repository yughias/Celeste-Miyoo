using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.Serialization;
using Celeste;

// Called from the packaged copy of the game, where tools/patch_game.cs adds the calls.
// The game loads every map at start and keeps them all. The Miyoo has no room for that: here each map keeps only its
// totals and berry lists, and the rooms of one map at a time are in memory.
public static class MiyooMaps
{
    public static volatile MapData Current;
    static readonly object gate = new object();

    // After a map has been read for the first time
    public static void Trim(MapData map)
    {
        lock (gate) if (map != Current) Drop(map);
    }

    // Before a session uses a map that is not the current one
    public static void Use(MapData map)
    {
        lock (gate)
        {
            if (map == null || map == Current) return;
            var clock = Stopwatch.StartNew();
            var old = Current;
            Current = null;
            if (old != null) Drop(old);
            map.DetectedStrawberries = 0; // the loader adds to these two
            map.Goldenberries = new List<EntityData>();
            map.Reload();
            Current = map;
            Console.WriteLine("MAP " + map.ModeData.Path + " loaded in " + clock.ElapsedMilliseconds + " ms");
        }
    }

    // In place of MapData.Get. The game asks for the current room many times per frame, and compares names until it finds it.
    sealed class Place { public List<LevelData> In; public string Name; public LevelData Is; }
    static volatile Place last;

    public static LevelData Room(MapData map, string name)
    {
        List<LevelData> rooms = map.Levels;
        Place p = last;
        if (p != null && p.In == rooms && (object)p.Name == (object)name) return p.Is;
        for (int i = 0; i < rooms.Count; i++)
            if (rooms[i].Name.Equals(name))
            {
                last = new Place { In = rooms, Name = name, Is = rooms[i] };
                return rooms[i];
            }
        return null;
    }

    static void Drop(MapData map)
    {
        // Menus show the berries of every chapter and ask for the name of their room. Each berry points to its whole room,
        // so give it a room that has only the name and place.
        var rooms = new Dictionary<LevelData, LevelData>();
        if (map.Strawberries != null) foreach (var berry in map.Strawberries) Lighten(berry, rooms);
        foreach (var berry in map.Goldenberries) Lighten(berry, rooms);
        last = null;
        map.Levels = null;
        map.Filler = null;
        map.Strawberries = null;
        map.Foreground = map.Background = null;
    }

    static void Lighten(EntityData berry, Dictionary<LevelData, LevelData> rooms)
    {
        LevelData room = berry.Level, light;
        if (room == null) return;
        if (!rooms.TryGetValue(room, out light))
        {
            light = (LevelData)FormatterServices.GetUninitializedObject(typeof(LevelData));
            light.Name = room.Name;
            light.Bounds = room.Bounds;
            rooms[room] = light;
        }
        berry.Level = light;
    }
}
