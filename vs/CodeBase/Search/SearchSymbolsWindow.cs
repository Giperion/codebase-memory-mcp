using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Input;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>All symbols of the index by fragments of their names.</summary>
    internal sealed class SearchSymbolsWindow : SearchWindow
    {
        private const string Types = "Types", Functions = "Functions", Variables = "Variables", Macros = "Macros", Project = "Project",
                             NoThirdParty = "NoThirdParty", Abbreviations = "Abbreviations", Code = "Code";

        public SearchSymbolsWindow(CodeBasePackage package)
            : base(package, "FindSymbol", "Найти символ в решении",
                   new[]
                   {
                       new SearchColumn("Символ", 0.38), new SearchColumn("Область", 0.2), new SearchColumn("Файл", 0.35),
                       new SearchColumn("Строка", 0.07)
                   },
                   new SearchSwitch { Name = Types, Title = "Типы", Key = Key.C, Tip = "Только классы, структуры, перечисления и пространства имён" },
                   new SearchSwitch { Name = Functions, Title = "Функции", Key = Key.U, Tip = "Только функции и методы" },
                   new SearchSwitch { Name = Variables, Title = "Переменные", Key = Key.V, Tip = "Только поля, переменные и элементы перечислений" },
                   new SearchSwitch { Name = Macros, Title = "Макросы", Key = Key.K, Tip = "Только макросы" },
                   new SearchSwitch { Name = Project, Title = "Только проект", Key = Key.S, Tip = "Без движка, его плагинов и стороннего кода" },
                   new SearchSwitch { Name = NoThirdParty, Title = "Без стороннего", Key = Key.T, Tip = "Без стороннего кода" },
                   new SearchSwitch { Name = Abbreviations, Title = "Сокращения", Key = Key.F, IsOn = true, Tip = "gtwrld находит GetWorld" },
                   new SearchSwitch { Name = FromEditor, Title = "Из редактора", Key = Key.I, IsOn = true, Filters = false,
                                      Tip = "Начинать с выделенного или со слова под курсором, иначе с прошлого текста" },
                   new SearchSwitch { Name = Code, Title = "Код", Key = Key.L, IsOn = true, Filters = false, Tip = "Показывать строки исходника" })
        {
            SetHints("Часть имени, сокращение (gtwrld), Класс::Имя; несколько слов через пробел; -слово исключает",
                     "Enter — открыть, Ctrl+Enter — не закрывая окна");
            Preview.Visibility = Switch(Code).IsOn ? Visibility.Visible : Visibility.Collapsed;
        }

        protected override void OnSwitched(SearchSwitch changed)
        {
            if (changed.Name == Code)
            {
                Preview.Visibility = changed.IsOn ? Visibility.Visible : Visibility.Collapsed;
            }
        }

        protected override async Task<SearchAnswer> FindAsync(string text, int limit, CancellationToken cancel)
        {
            bool abbreviations = Switch(Abbreviations).IsOn;
            var query = new SearchQuery(text, abbreviations);
            if (query.IsEmpty)
            {
                return new SearchAnswer { Status = Workspace.NotReady ?? "" };
            }
            var question = new JObject
            {
                ["query"] = text,
                ["limit"] = limit,
                ["code"] = true,
                ["wait"] = false,
                ["abbreviations"] = abbreviations,
                ["kinds"] = Kinds(),
                ["origins"] = Origins(Switch(Project), Switch(NoThirdParty)),
            };
            JObject answer = await Workspace.AskAsync("editor/symbols", question, cancel).ConfigureAwait(false);
            return new SearchAnswer
            {
                Items = (answer["symbols"] ?? new JArray()).Select(symbol => Item(symbol, query)).ToArray(),
                Status = Rows.Count(answer, "symbols"),
                HasMore = (answer["symbols"] as JArray)?.Count < (long?)answer["total"],
                IsPreliminary = Rows.IsPreliminary(answer),
            };
        }

        /// <summary>None of the switches means all kinds.</summary>
        private string Kinds()
        {
            var kinds = new List<string>();
            foreach (var one in new[] { (Types, "type,namespace"), (Functions, "function"), (Variables, "variable,field,enum_member"), (Macros, "macro") })
            {
                if (Switch(one.Item1).IsOn)
                {
                    kinds.Add(one.Item2);
                }
            }
            return string.Join(",", kinds);
        }

        private SearchItem Item(JToken symbol, SearchQuery query)
        {
            string name = (string)symbol["name"], scope = (string)symbol["scope"], path = (string)symbol["path"];
            string parameters = (string)symbol["params"] ?? "";
            int line = (int)symbol["line"], slash = path.LastIndexOf('/');
            string file = path.Substring(slash + 1), folder = slash > 0 ? path.Substring(0, slash) : "";
            string full = Workspace.FullPath(path);
            return new SearchItem
            {
                Icon = SearchItem.IconOf((string)symbol["kind"], (symbol["flags"] as JArray)?.Any(flag => (string)flag == "non-public") == true),
                Name = name,
                Cells = new[]
                {
                    new SearchCell(name + parameters, query.Marks(name), 0, name.Length),
                    new SearchCell(scope, query.Marks(scope, isScope: true)),
                    new SearchCell(file + "   " + folder, null, 0, file.Length),
                    new SearchCell(line.ToString())
                },
                Target = new Place(full, line, (int?)symbol["column"] ?? 0),
                Tip = (scope == "" ? name : scope + "::" + name) + parameters + "\n" + full + ":" + line,
            };
        }
    }
}
