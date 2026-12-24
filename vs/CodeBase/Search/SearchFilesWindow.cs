using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Input;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>
    /// All files of the project by fragments of their names; the open ones first. A header stands next to its source. Behind the
    /// name may be a line: world.cpp:15, world.cpp(15,40).
    /// </summary>
    internal sealed class SearchFilesWindow : SearchWindow
    {
        private const string Project = "Project", NoThirdParty = "NoThirdParty", Abbreviations = "Abbreviations";
        private static readonly Regex lineBehind = new Regex(@"^(.*[^\s:(,])\s*(?::(\d+)(?:[:,](\d+))?|\((\d+)(?:,\s*(\d+))?\)?):?\s*$", RegexOptions.Compiled);

        /// <summary>Folders that divide a module into headers and sources.</summary>
        private static readonly HashSet<string> partFolders = new HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            "Public", "Private", "Classes", "Internal", "Include", "Inc", "Src"
        };

        private readonly string[] open;
        private readonly HashSet<string> isOpen;

        public SearchFilesWindow(CodeBasePackage package, IReadOnlyList<string> openFiles)
            : base(package, "OpenFile", "Открыть файл в решении",
                   new[] { new SearchColumn("Файл", 0.35), new SearchColumn("Папка", 0.53), new SearchColumn("Откуда", 0.12) },
                   new SearchSwitch { Name = Project, Title = "Только проект", Key = Key.S, Tip = "Без движка, его плагинов и стороннего кода" },
                   new SearchSwitch { Name = NoThirdParty, Title = "Без стороннего", Key = Key.T, Tip = "Без стороннего кода" },
                   new SearchSwitch { Name = Abbreviations, Title = "Сокращения", Key = Key.F, IsOn = true, Tip = "tskgr находит TaskGraph.cpp" },
                   new SearchSwitch { Name = FromEditor, Title = "Из редактора", Key = Key.I, IsOn = true, Filters = false,
                                      Tip = "Начинать с выделенного в редакторе" })
        {
            open = openFiles.ToArray();
            isOpen = new HashSet<string>(open, StringComparer.OrdinalIgnoreCase);
            SetHints("Часть имени или папка/; несколько слов через пробел; -слово исключает, запятая — или; имя.cpp:строка",
                     "Enter — открыть, Ctrl+Enter — не закрывая окна, Alt+O — парный файл");
        }

        protected override bool SelectsAllRows => true;
        protected override bool HasSymbols => false;

        protected override async Task<SearchAnswer> FindAsync(string text, int limit, CancellationToken cancel)
        {
            int line = 1, column = 1;
            Match behind = lineBehind.Match(text);
            if (behind.Success)
            {
                text = behind.Groups[1].Value;
                line = Number(behind.Groups[2], behind.Groups[4]);
                column = Number(behind.Groups[3], behind.Groups[5]);
            }
            string pasted = text.Trim().Trim('"');
            bool abbreviations = Switch(Abbreviations).IsOn;
            var question = new JObject
            {
                ["query"] = WithoutRoot(pasted == "" ? text : pasted),
                ["limit"] = limit,
                ["wait"] = false,
                ["abbreviations"] = abbreviations,
                ["origins"] = Origins(Switch(Project), Switch(NoThirdParty)),
                ["open"] = new JArray(open.Take(500)),
            };
            var query = new SearchQuery((string)question["query"], abbreviations);
            JObject answer = await Workspace.AskAsync("editor/files", question, cancel).ConfigureAwait(false);
            List<SearchItem> items = (answer["files"] ?? new JArray())
                .Select(file => Item(Workspace.FullPath((string)file["path"]), (string)file["path"], (string)file["origin"], query, line, column))
                .ToList();
            if (items.Count == 0 && IsFile(pasted))
            {
                items.Add(Item(pasted, pasted.Replace('\\', '/'), "", query, line, column)); // not of this solution
            }
            return new SearchAnswer
            {
                Items = query.IsEmpty ? items : WithPairs(items),
                Status = items.Count > 0 && (long?)answer["total"] == 0 ? "Файл не из решения" : Rows.Count(answer, "files"),
                HasMore = (answer["files"] as JArray)?.Count < (long?)answer["total"],
                IsPreliminary = Rows.IsPreliminary(answer),
            };
        }

        private static int Number(params Group[] groups)
        {
            Group found = groups.FirstOrDefault(group => group.Success);
            return found != null && int.TryParse(found.Value, out int number) && number > 0 ? number : 1;
        }

        /// <summary>A path that is pasted from somewhere begins with the root, which the server does not know as a part of
        /// it.</summary>
        private string WithoutRoot(string text)
        {
            string root = Workspace.Root?.TrimEnd('\\') + "\\", path = text.Replace('/', '\\');
            return root.Length > 1 && path.StartsWith(root, StringComparison.OrdinalIgnoreCase) ? path.Substring(root.Length) : text;
        }

        private static bool IsFile(string path)
        {
            return path.Length > 3 && path.IndexOfAny(Path.GetInvalidPathChars()) < 0 && Path.IsPathRooted(path) && File.Exists(path);
        }

        private SearchItem Item(string full, string path, string origin, SearchQuery query, int line, int column)
        {
            int slash = path.LastIndexOf('/');
            string file = path.Substring(slash + 1), folder = slash > 0 ? path.Substring(0, slash) : "";
            bool openNow = isOpen.Contains(full);
            return new SearchItem
            {
                Icon = Icons.OfFile(path),
                Name = file,
                Cells = new[]
                {
                    new SearchCell(file, query.Marks(file)),
                    new SearchCell(folder, null, 0, 0),
                    new SearchCell(openNow ? "открыт" : NameOf(origin), null, 0, openNow ? int.MaxValue : 0)
                },
                Target = new Place(full, line, column),
                Tip = full,
            };
        }

        private string NameOf(string origin)
        {
            switch (origin)
            {
            case "project": return "проект";
            case "engine": return Workspace.HasGame ? "движок" : "";
            case "plugin": return "плагин";
            case "third_party": return "сторонний";
            default: return "";
            }
        }

        /// <summary>Header and source of one module stand together, where the better one of both was.</summary>
        private static IReadOnlyList<SearchItem> WithPairs(List<SearchItem> items)
        {
            string[] keys = items.Select(item => PairKey(item.Target.Path)).ToArray();
            ILookup<string, int> pairs = Enumerable.Range(0, items.Count).ToLookup(i => keys[i], StringComparer.OrdinalIgnoreCase);
            var taken = new bool[items.Count];
            var sorted = new List<SearchItem>(items.Count);
            for (int i = 0; i < items.Count; i++)
            {
                foreach (int k in keys[i] == null ? new[] { i } : pairs[keys[i]].Where(k => k >= i))
                {
                    if (!taken[k])
                    {
                        taken[k] = true;
                        sorted.Add(items[k]);
                    }
                }
            }
            return sorted;
        }

        /// <summary>Name without extension and the module, that is the folder that has Public, Private and so on; null for files that
        /// are neither header nor source.</summary>
        private static string PairKey(string path)
        {
            if (!SearchCounterpart.IsHeader(path) && !SearchCounterpart.IsSource(path))
            {
                return null;
            }
            string[] folders = Path.GetDirectoryName(path).Split('\\');
            int parts = Array.FindLastIndex(folders, folder => partFolders.Contains(folder));
            return string.Join("\\", folders, 0, parts > 0 ? parts : folders.Length) + "|" + Path.GetFileNameWithoutExtension(path);
        }
    }
}
