using System;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Input;
using System.Windows.Interop;
using Microsoft.VisualStudio.Shell;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>
    /// The functions and types of the current file: a list that drops down at the top of the editor, on the function where the
    /// caret is. A click beside it closes it.
    /// </summary>
    internal sealed class SearchMethodsWindow : SearchWindow
    {
        private const string ByName = "ByName", Variables = "Variables", Macros = "Macros";
        private static readonly HashSet<string> types = new HashSet<string> { "class", "struct", "union", "interface", "enum", "delegate", "alias" };
        private static readonly HashSet<string> functions = new HashSet<string> { "function", "method", "test" };
        private static readonly HashSet<string> variables = new HashSet<string> { "field", "property", "variable", "enum_member" };

        private readonly EditorContext editor;
        private readonly Point corner; // of the text, on the screen
        private readonly SemaphoreSlim reading = new SemaphoreSlim(1);
        private JArray symbols;

        public SearchMethodsWindow(CodeBasePackage package, EditorContext context, Point topLeft)
            : base(package, "Methods", "Методы текущего файла",
                   new[] { new SearchColumn("Имя", 0.88), new SearchColumn("Строка", 0.12) },
                   new SearchSwitch { Name = ByName, Title = "По имени", Key = Key.N, Tip = "По алфавиту, а не по порядку в файле" },
                   new SearchSwitch { Name = Variables, Title = "Переменные", Key = Key.V, Tip = "Показывать также поля, переменные и элементы перечислений" },
                   new SearchSwitch { Name = Macros, Title = "Макросы", Key = Key.K, Tip = "Показывать также макросы" })
        {
            editor = context;
            corner = topLeft;
            BeDropDown(560, 520);
            SetHints("Часть имени или параметра; -слово исключает, запятая — или", "");
            ContentRendered += (s, e) =>
            {
                ThreadHelper.ThrowIfNotOnUIThread();
                LetOwnerBeClicked();
            };
        }

        /// <summary>Always at the top of the editor; only the size is remembered.</summary>
        protected override void RestorePlace(string remembered) =>
            SearchPlacement.RestoreSize(this, remembered, corner);

        protected override async Task<SearchAnswer> FindAsync(string text, int limit, CancellationToken cancel)
        {
            JArray all = await ReadAsync(cancel).ConfigureAwait(false);
            var query = new SearchQuery(text, true);
            var found = new List<(SearchItem Item, int Match, int Line, int End)>();
            int count = 0;
            foreach (JToken symbol in all)
            {
                string kind = (string)symbol["kind"];
                if (!IsShown(kind) || (symbol["flags"] as JArray)?.Any(flag => (string)flag == "forward") == true)
                {
                    continue;
                }
                count++;
                string name = (string)symbol["name"], scope = (string)symbol["scope"], parameters = (string)symbol["params"] ?? "";
                int match = query.Match(name, scope, parameters);
                if (match >= 0)
                {
                    found.Add((Item(symbol, kind, name, scope, parameters, query), match, (int)symbol["line"], (int)symbol["end_line"]));
                }
            }
            if (Switch(ByName).IsOn)
            {
                found = found.OrderBy(one => one.Item.Name, StringComparer.CurrentCultureIgnoreCase).ThenBy(one => one.Line).ToList();
            }
            return new SearchAnswer
            {
                Items = found.Select(one => one.Item).ToArray(),
                Selected = query.IsEmpty ? AtCaret(found) : Best(found),
                Status = found.Count == count ? count.ToString() : $"{found.Count} из {count}",
            };
        }

        private bool IsShown(string kind) =>
            functions.Contains(kind) || types.Contains(kind) || (kind == "macro" && Switch(Macros).IsOn)
            || (variables.Contains(kind) && Switch(Variables).IsOn);

        /// <summary>The innermost one around the caret, else the last one before it.</summary>
        private int AtCaret(List<(SearchItem Item, int Match, int Line, int End)> found)
        {
            int around = -1, before = -1, line = editor.Place.Line;
            for (int i = 0; i < found.Count; i++)
            {
                if (found[i].Line > line)
                {
                    continue;
                }
                if (found[i].End >= line && (around < 0 || found[i].Line >= found[around].Line))
                {
                    around = i;
                }
                if (before < 0 || found[i].Line >= found[before].Line)
                {
                    before = i;
                }
            }
            return Math.Max(0, around >= 0 ? around : before);
        }

        private static int Best(List<(SearchItem Item, int Match, int Line, int End)> found)
        {
            int best = 0;
            for (int i = 1; i < found.Count; i++)
            {
                best = found[i].Match < found[best].Match ? i : best;
            }
            return best;
        }

        private SearchItem Item(JToken symbol, string kind, string name, string scope, string parameters, SearchQuery query)
        {
            int line = (int)symbol["line"];
            string start = string.IsNullOrEmpty(scope) ? "" : scope + "::";
            int[] marks = query.Marks(scope, isScope: true).Concat(SearchCell.Shift(query.Marks(name), start.Length)).ToArray();
            return new SearchItem
            {
                Icon = SearchItem.IconOf(kind, (symbol["flags"] as JArray)?.Any(flag => (string)flag == "non-public") == true),
                Name = name,
                Cells = new[]
                {
                    new SearchCell(start + name + parameters, marks, start.Length, start.Length + name.Length),
                    new SearchCell(line.ToString(), null, 0, 0)
                },
                Target = new Place(editor.Place.Path, line, (int?)symbol["column"] ?? 0),
                Tip = start + name + parameters,
            };
        }

        /// <summary>The file is read once, with the first question.</summary>
        private async Task<JArray> ReadAsync(CancellationToken cancel)
        {
            await reading.WaitAsync(cancel).ConfigureAwait(false);
            try
            {
                if (symbols == null)
                {
                    JObject answer = await Workspace.AskAsync("editor/outline", editor.FileQuestion(), cancel).ConfigureAwait(false);
                    symbols = answer["symbols"] as JArray ?? new JArray();
                }
                return symbols;
            }
            finally
            {
                reading.Release();
            }
        }

        /// <summary>A modal window disables the others. This one is a drop-down: a click elsewhere counts, and closes
        /// it.</summary>
        private void LetOwnerBeClicked()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            IntPtr owner = new WindowInteropHelper(this).Owner;
            if (owner != IntPtr.Zero)
            {
                EnableWindow(owner, true);
            }
            Deactivated += (s, e) => CloseLater();
        }

        [DllImport("user32.dll")]
        private static extern bool EnableWindow(IntPtr window, bool enable);
    }
}
