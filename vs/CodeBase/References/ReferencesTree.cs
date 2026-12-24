using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.Imaging.Interop;

namespace CodeBase
{
    /// <summary>What of the places is shown. A copy goes to the background with each question for the rows.</summary>
    internal sealed class ReferencesFilter
    {
        public HashSet<Certainty> Without { get; } = new HashSet<Certainty>();
        public bool Reads { get; set; } = true;
        public bool Writes { get; set; } = true;

        /// <summary>Only files below this folder; null: all.</summary>
        public string Folder { get; set; }

        /// <summary>Words that have to be in the line, the function or the path; "-word": must not.</summary>
        public string Text { get; set; } = "";

        public ReferencesFilter Copy()
        {
            var copy = new ReferencesFilter { Reads = Reads, Writes = Writes, Folder = Folder, Text = Text };
            copy.Without.UnionWith(Without);
            return copy;
        }

        public Func<ReferencePlace, bool> Compile()
        {
            string[] all = Text.Split(new[] { ' ' }, StringSplitOptions.RemoveEmptyEntries);
            string[] with = all.Where(w => w[0] != '-').ToArray(), without = all.Where(w => w[0] == '-' && w.Length > 1).Select(w => w.Substring(1)).ToArray();
            return p => !p.IsHidden && !Without.Contains(p.Certainty)
                        && (p.Certainty == Certainty.Declaration || p.Certainty == Certainty.Unresolved || (p.IsWrite ? Writes : Reads))
                        && (Folder == null || p.Path.StartsWith(Folder, StringComparison.OrdinalIgnoreCase))
                        && with.All(w => Has(p, w)) && !without.Any(w => Has(p, w));
        }

        private static bool Has(ReferencePlace p, string word) => Has(p.Code, word) || Has(p.In, word) || Has(p.Path, word) || Has(p.Reason, word);

        private static bool Has(string text, string word) => text != null && text.IndexOf(word, StringComparison.OrdinalIgnoreCase) >= 0;
    }

    /// <summary>One line of the list, which looks like a tree: a list can be of any length, and is drawn only where it is
    /// seen.</summary>
    internal abstract class ReferencesRow
    {
        public int Level { get; set; }
        public double Indent => 4 + 16 * Level;
        public abstract ImageMoniker Icon { get; }
    }

    /// <summary>A part of the project, a file, or the places that are not resolved.</summary>
    internal sealed class ReferencesGroupRow : ReferencesRow
    {
        public string Key { get; set; }
        public string Name { get; set; }
        public string Detail { get; set; }
        public string Path { get; set; } // of a file
        public int Count { get; set; }
        public bool IsExpanded { get; set; }
        public override ImageMoniker Icon => Path != null ? Icons.OfFile(Path) : Key == ReferencesTree.UnresolvedKey ? KnownMonikers.StatusHelp : KnownMonikers.ModulePublic;
    }

    internal sealed class ReferencesPlaceRow : ReferencesRow
    {
        public ReferencesPlaceRow(ReferencePlace place, int level)
        {
            Place = place;
            Level = level;
        }

        public ReferencePlace Place { get; }
        public int Line => Place.Line;

        /// <summary>Behind the code: what is not certain about it.</summary>
        public string Mark
        {
            get
            {
                switch (Place.Certainty)
                {
                case Certainty.Likely: return "вероятно";
                case Certainty.ThroughBase: return "через базовый класс";
                case Certainty.Unresolved: return Place.Reason ?? "неясно";
                case Certainty.Declaration: return Place.Use == "definition" ? "определение" : "объявление";
                default: return "";
                }
            }
        }

        /// <summary>At the right side: the function around it, or the one that is called there.</summary>
        public string Where => Place.To != null && Place.Use != "override" ? "→ " + Place.To.Name : Place.In ?? "";

        public override ImageMoniker Icon
        {
            get
            {
                if (Place.IsWrite)
                {
                    return KnownMonikers.Edit;
                }
                switch (Place.Use)
                {
                case "definition": return KnownMonikers.GoToDefinition;
                case "declaration": return KnownMonikers.GoToDeclaration;
                case "call": return KnownMonikers.Method;
                case "construct": return KnownMonikers.NewItem;
                case "named": return KnownMonikers.Delegate;
                case "type": return KnownMonikers.Class;
                case "namespace": return KnownMonikers.Namespace;
                case "macro": return KnownMonikers.MacroPublic;
                case "override": return KnownMonikers.Overriding;
                case "unknown": return KnownMonikers.StatusHelp;
                default: return KnownMonikers.Field;
                }
            }
        }
    }

    /// <summary>The rows for one state of the search, the filter and the groups that are closed.</summary>
    internal sealed class ReferencesTree
    {
        public const string UnresolvedKey = "?";

        public List<ReferencesRow> Rows { get; private set; }

        /// <summary>The places that pass the filter in the order of the rows, also those in closed groups.</summary>
        public List<ReferencePlace> Order { get; private set; }

        /// <summary>The keys of the groups around each place.</summary>
        public Dictionary<ReferencePlace, string[]> Groups { get; private set; }
        public List<string> Keys { get; private set; }
        public int Files { get; private set; }

        /// <summary>Of the places that have come, by certainty; and how many of them are uses that change the value.</summary>
        public int[] Counts { get; private set; }
        public int WriteCount { get; private set; }

        private sealed class FileNode
        {
            public string Path;
            public readonly List<ReferencePlace> Places = new List<ReferencePlace>();
        }

        private sealed class PartNode
        {
            public string Name, Folder;
            public bool IsProject;
            public readonly List<FileNode> Files = new List<FileNode>();
        }

        private struct Part
        {
            public string Key;
            public bool Unresolved;
            public List<PartNode> Parts;
        }

        private readonly List<Part> sections = new List<Part>();

        /// <summary>Sorts the places into the tree. In the background: there can be a hundred thousand.</summary>
        public ReferencesTree(ReferencePlace[] places, ReferencesFilter filter, string projectFolder, CancellationToken cancel)
        {
            Func<ReferencePlace, bool> takes = filter.Compile();
            var known = new Dictionary<string, FileNode>();
            var unknown = new Dictionary<string, FileNode>();
            Counts = new int[5];
            for (int i = 0; i < places.Length; i++)
            {
                if (i % 1000 == 0)
                {
                    cancel.ThrowIfCancellationRequested();
                }
                ReferencePlace p = places[i];
                Counts[(int)p.Certainty]++;
                WriteCount += p.IsWrite ? 1 : 0;
                if (!takes(p))
                {
                    continue;
                }
                Dictionary<string, FileNode> files = p.Certainty == Certainty.Unresolved ? unknown : known;
                if (!files.TryGetValue(p.Path, out FileNode file))
                {
                    files[p.Path] = file = new FileNode { Path = p.Path };
                }
                file.Places.Add(p);
            }
            Files = known.Values.Concat(unknown.Values).Where(f => f.Places.Any(p => p.Certainty != Certainty.Declaration)).Select(f => f.Path).Distinct().Count();
            sections.Add(new Part { Parts = Sort(known.Values, projectFolder) });
            if (unknown.Count > 0)
            {
                sections.Add(new Part { Key = UnresolvedKey, Unresolved = true, Parts = Sort(unknown.Values, projectFolder) });
            }
            Order = new List<ReferencePlace>();
            Groups = new Dictionary<ReferencePlace, string[]>();
            Keys = new List<string>();
            foreach (Part section in sections)
            {
                if (section.Unresolved)
                {
                    Keys.Add(section.Key);
                }
                foreach (PartNode part in section.Parts)
                {
                    cancel.ThrowIfCancellationRequested();
                    Keys.Add(KeyOf(section, part));
                    foreach (FileNode file in part.Files)
                    {
                        string[] groups = section.Unresolved ? new[] { section.Key, KeyOf(section, part), KeyOf(section, file) }
                                                             : new[] { KeyOf(section, part), KeyOf(section, file) };
                        Keys.Add(KeyOf(section, file));
                        foreach (ReferencePlace p in file.Places)
                        {
                            Order.Add(p);
                            Groups[p] = groups;
                        }
                    }
                }
            }
        }

        /// <summary>The rows with these groups closed. Quick.</summary>
        public void Flatten(HashSet<string> closed)
        {
            var rows = new List<ReferencesRow>(Order.Count + Keys.Count);
            foreach (Part section in sections)
            {
                int level = 0;
                if (section.Unresolved)
                {
                    bool open = !closed.Contains(section.Key);
                    rows.Add(new ReferencesGroupRow
                    {
                        Key = section.Key,
                        Name = "Неясные места",
                        Detail = "то же имя, но к чему оно относится, выяснить не удалось",
                        Count = section.Parts.Sum(p => p.Files.Sum(f => f.Places.Count)),
                        IsExpanded = open,
                    });
                    if (!open)
                    {
                        continue;
                    }
                    level = 1;
                }
                foreach (PartNode part in section.Parts)
                {
                    string key = KeyOf(section, part);
                    bool open = !closed.Contains(key);
                    rows.Add(new ReferencesGroupRow
                    {
                        Key = key,
                        Level = level,
                        Name = part.Name,
                        Detail = part.Folder,
                        Count = part.Files.Sum(f => f.Places.Count),
                        IsExpanded = open,
                    });
                    foreach (FileNode file in open ? part.Files : new List<FileNode>())
                    {
                        string fileKey = KeyOf(section, file);
                        bool fileOpen = !closed.Contains(fileKey);
                        int slash = file.Path.LastIndexOf('/');
                        rows.Add(new ReferencesGroupRow
                        {
                            Key = fileKey,
                            Level = level + 1,
                            Name = file.Path.Substring(slash + 1),
                            Detail = slash > part.Folder.Length ? file.Path.Substring(part.Folder.Length, slash - part.Folder.Length).Trim('/') : "",
                            Path = file.Path,
                            Count = file.Places.Count,
                            IsExpanded = fileOpen,
                        });
                        if (fileOpen)
                        {
                            rows.AddRange(file.Places.Select(p => new ReferencesPlaceRow(p, level + 2)));
                        }
                    }
                }
            }
            Rows = rows;
        }

        private static string KeyOf(Part section, PartNode part) => section.Key + "m:" + part.Folder;
        private static string KeyOf(Part section, FileNode file) => section.Key + "f:" + file.Path;

        private static List<PartNode> Sort(IEnumerable<FileNode> files, string projectFolder)
        {
            var parts = new Dictionary<string, PartNode>(StringComparer.OrdinalIgnoreCase);
            foreach (FileNode file in files)
            {
                file.Places.Sort((a, b) => a.Line != b.Line ? a.Line - b.Line : a.Column - b.Column);
                string folder = PartOf(file.Path, out string name);
                if (!parts.TryGetValue(folder, out PartNode part))
                {
                    bool project = projectFolder != null && folder.StartsWith(projectFolder, StringComparison.OrdinalIgnoreCase);
                    parts[folder] = part = new PartNode { Name = name, Folder = folder, IsProject = project };
                }
                part.Files.Add(file);
            }
            foreach (PartNode part in parts.Values)
            {
                part.Files.Sort((a, b) => string.Compare(a.Path, b.Path, StringComparison.OrdinalIgnoreCase));
            }
            // The game first: the engine is seldom what is looked for.
            return parts.Values.OrderBy(p => p.IsProject ? 0 : 1).ThenBy(p => p.Folder, StringComparer.OrdinalIgnoreCase).ToList();
        }

        /// <summary>
        /// The module of a file: "Engine/Source/Runtime/Engine/" for ".../Engine/Private/Actor.cpp". Elsewhere the folders
        /// in front of one that is usual for sources, else the first folder.
        /// </summary>
        private static string PartOf(string path, out string name)
        {
            string[] folders = path.Split('/');
            int last = folders.Length - 1; // the file
            int end = Array.FindIndex(folders, 0, last, f => Is(f, "Private") || Is(f, "Public") || Is(f, "Classes") || Is(f, "Internal"));
            if (end <= 0)
            {
                int source = Array.FindLastIndex(folders, last - (last > 0 ? 1 : 0), f => Is(f, "Source") || Is(f, "src"));
                // Engine/Source/Runtime/Engine, but MyGame/Source/MyGame.
                int depth = source == 1 && Is(folders[0], "Engine") ? 2 : 1;
                end = source > 0 ? Math.Min(source + 1 + depth, last) : Math.Min(1, last);
            }
            name = end > 0 ? folders[end - 1] : "Корень";
            return end > 0 ? string.Join("/", folders, 0, end) + "/" : "";
        }

        private static bool Is(string a, string b) => string.Equals(a, b, StringComparison.OrdinalIgnoreCase);
    }
}
