using System;
using System.Collections.Generic;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Imaging.Interop;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>One line of the menu at the caret.</summary>
    internal sealed class GotoEntry
    {
        public GotoEntry(string name, ImageMoniker icon)
        {
            Name = name;
            Icon = icon;
        }

        private GotoEntry()
        {
        }

        public string Name { get; private set; }
        public ImageMoniker Icon { get; private set; }

        /// <summary>Behind the name and paler.</summary>
        public string Detail { get; set; }

        /// <summary>At the right side: the place, or a key.</summary>
        public string Where { get; set; }

        /// <summary>Where it leads; the menu itself does not jump, that is up to `Run`.</summary>
        public Place Target { get; set; }

        public Action Run { get; set; }

        /// <summary>
        /// Asked in the background as soon as the menu is there. One entry takes the place of this one, several make a menu
        /// of their own, none: "нет".
        /// </summary>
        public Func<CancellationToken, Task<GotoList>> Load { get; set; }

        public bool IsTitle { get; private set; }
        public bool IsLine { get; private set; }

        public static GotoEntry Title(string text) => new GotoEntry { Name = text, IsTitle = true };
        public static GotoEntry Line() => new GotoEntry { IsLine = true };

        /// <summary>A symbol of an answer, with its place but nothing to run.</summary>
        public static GotoEntry OfSymbol(Workspace workspace, JToken symbol, string title = null)
        {
            string scope = (string)symbol["scope"], path = (string)symbol["path"];
            string name = (string.IsNullOrEmpty(scope) ? "" : scope + "::") + (string)symbol["name"];
            return new GotoEntry(title == null ? name : title + " " + name, Icons.OfKind((string)symbol["kind"]))
            {
                Detail = (string)symbol["params"],
                Where = ShortPlace(path, (int)symbol["line"]),
                Target = new Place(workspace.FullPath(path), (int)symbol["line"], (int?)symbol["column"] ?? 0),
            };
        }

        /// <summary>"Actor.cpp:120".</summary>
        public static string ShortPlace(string path, int line) => path.Substring(path.LastIndexOf('/') + 1) + ":" + line;
    }

    /// <summary>What `GotoEntry.Load` has found.</summary>
    internal sealed class GotoList
    {
        public IReadOnlyList<GotoEntry> Entries { get; set; } = new GotoEntry[0];

        /// <summary>Of all there are; not all have to be in `Entries`.</summary>
        public int Total { get; set; }
    }
}
