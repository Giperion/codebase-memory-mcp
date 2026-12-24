using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.Imaging.Interop;
using Microsoft.VisualStudio.Shell;
using Newtonsoft.Json.Linq;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The commands that jump from the name at the caret, or from the file.</summary>
    internal sealed class GotoCommands
    {
        private const int MostInMenu = 30;
        private readonly CodeBasePackage package;
        private CancellationTokenSource asking = new CancellationTokenSource();

        public GotoCommands(CodeBasePackage owner)
        {
            package = owner;
        }

        /// <summary>To the definition; from there to the declaration. If the server is not sure which one of several symbols is
        /// meant, a menu with its own guess as the first line.</summary>
        public async Task GotoImplementationAsync()
        {
            Asked asked = await AskAsync(types: false);
            if (asked == null)
            {
                return;
            }
            JObject answer = asked.Answer;
            string word = (string)answer["word"];
            string means = (string)answer["means"];
            List<GotoEntry> entries = Places(answer, "candidates");
            bool several = means == "symbol" && (string)answer["certainty"] == "likely" && entries.Count > Places(answer, null).Count;
            if (answer["go"] is JObject go && !several)
            {
                await JumpAsync(asked, PlaceOf(go));
                if (means == "unknown")
                {
                    package.StatusBar.Show($"CodeBase: {word}: {Rows.Why(answer)}. Но с этим именем больше ничего нет");
                }
                return;
            }
            if (entries.Count == 0)
            {
                package.StatusBar.Show("CodeBase: " + (means == "symbol" ? "других мест у " + word + " нет"
                                                       : means == "file" ? "файл " + word + " не найден"
                                                                         : Rows.WhyUnknown(answer)));
                return;
            }
            if (several)
            {
                entries = Places(answer, "candidates", named: true);
                entries.Insert(0, GotoEntry.Title($"{word}: что имелось в виду? Вероятно, {ReferencesSearch.NameOf(answer)}"));
            }
            else if (means == "unknown")
            {
                entries.Insert(0, GotoEntry.Title($"{word}: {Rows.Why(answer)}. С этим именем есть:"));
            }
            await GotoMenu.OpenAtCaretAsync(package, entries);
        }

        /// <summary>All places that have to do with the name, or with the file.</summary>
        public async Task GotoRelatedAsync()
        {
            Asked asked = await AskAsync(types: true);
            if (asked == null)
            {
                return;
            }
            JObject answer = asked.Answer;
            string means = (string)answer["means"], word = (string)answer["word"];
            var entries = new List<GotoEntry>();
            if (means == "symbol" || means == "local")
            {
                bool likely = (string)answer["certainty"] == "likely";
                entries.Add(GotoEntry.Title(ReferencesSearch.NameOf(answer) + (likely ? " (вероятно)" : means == "local" ? " (локальное имя)" : "")));
                entries.AddRange(means == "local" ? Local(answer) : Places(answer, null));
                AddTypes(entries, answer);
                AddRelations(entries, asked);
                if (likely)
                {
                    List<GotoEntry> others = Places(answer, "candidates").Skip(Places(answer, null).Count).ToList();
                    entries.Add(new GotoEntry("Другие символы с этим именем", KnownMonikers.StatusHelp) { Load = cancel => Task.FromResult(new GotoList { Entries = others, Total = others.Count }) });
                }
            }
            else if (means == "unknown")
            {
                entries.Add(GotoEntry.Title($"{word}: {Rows.Why(answer)}. С этим именем есть:"));
                entries.AddRange(Places(answer, "candidates"));
            }
            else if (means == "file" && answer["go"] is JObject go)
            {
                Place file = PlaceOf(go);
                entries.Add(new GotoEntry("Открыть " + System.IO.Path.GetFileName(file.Path), Icons.OfFile(file.Path)) { Where = (string)answer["file"], Target = file, Run = () => Jump(file) });
            }
            if (entries.Count > 0)
            {
                entries.Add(GotoEntry.Line());
            }
            entries.Add(new GotoEntry("Парный файл", KnownMonikers.SwitchSourceOrTarget) { Load = cancel => CounterpartsAsync(asked.Question.Place.Path, cancel) });
            entries.Add(GotoEntry.Line());
            entries.Add(new GotoEntry("Копировать вопрос и ответ сервера", KnownMonikers.Copy) { Run = () => Run(() => ReferencesCommands.CopyAnswerAsync(package)) });
            entries.Add(new GotoEntry("Сообщить об ошибке ответа", KnownMonikers.Bug) { Run = () => Run(() => ReferencesCommands.ReportAsync(package)) });
            await GotoMenu.OpenAtCaretAsync(package, entries);
        }

        private sealed class Asked
        {
            public ReferencesQuestion Question;
            public JObject Answer;
        }

        /// <summary>What the name at the caret means; null if there is no editor. A second question ends the first.</summary>
        private async Task<Asked> AskAsync(bool types)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            asking.Cancel();
            asking = CancellationTokenSource.CreateLinkedTokenSource(package.DisposalToken);
            CancellationToken cancel = asking.Token;
            ReferencesQuestion question = ReferencesQuestion.AtCaret();
            if (question == null)
            {
                return null;
            }
            JObject parameters = await question.ParametersAsync(package);
            parameters["types"] = types;
            JObject answer = await package.Workspace.AskAsync("editor/goto", parameters, cancel);
            cancel.ThrowIfCancellationRequested();
            LastAnswer.Current = new LastAnswer("editor/goto", parameters, answer, question.Place, question.Code);
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(cancel);
            if (EditorContext.Get()?.Place.SameLine(question.Place) != true)
            {
                return null; // the user has gone on in the meantime
            }
            return new Asked { Question = question, Answer = answer };
        }

        private Task JumpAsync(Asked asked, Place target)
        {
            if (asked.Question.Place.SameLine(target))
            {
                package.StatusBar.Show("CodeBase: это здесь же");
            }
            return package.Navigator.JumpAsync(target);
        }

        private void Run(Func<Task> run) =>
            package.JoinableTaskFactory.RunAsync(() => ReferencesCommands.GuardAsync(package, run)).FileAndForget("codebase/goto");

        private void Jump(Place target) => Run(() => package.Navigator.JumpAsync(target));

        private Place PlaceOf(JToken place) =>
            new Place(package.Workspace.FullPath((string)place["path"]), (int?)place["line"] ?? 1, (int?)place["column"] ?? 0);

        // ---- entries ----

        /// <summary>Definitions and declarations but for the one at the caret, then the symbols of `more`; each place
        /// once. `named`: they are different symbols, so the names matter more than what is defined or declared.</summary>
        private List<GotoEntry> Places(JObject answer, string more, bool named = false)
        {
            var entries = new List<GotoEntry>();
            var known = new HashSet<string>();
            foreach (string list in new[] { "definitions", "declarations", more }.Where(l => l != null))
            {
                foreach (JToken symbol in answer[list] ?? new JArray())
                {
                    string place = (string)symbol["path"] + ":" + symbol["line"];
                    if (!known.Add(place) || (bool?)symbol["here"] == true)
                    {
                        continue;
                    }
                    string title = named ? null : list == "definitions" ? "Определение" : list == "declarations" ? "Объявление" : null;
                    ImageMoniker icon = list == "definitions" ? KnownMonikers.GoToDefinition : KnownMonikers.GoToDeclaration;
                    GotoEntry one = GotoEntry.OfSymbol(package.Workspace, symbol);
                    entries.Add(new GotoEntry(title ?? one.Name, title != null ? icon : one.Icon)
                    {
                        Detail = one.Detail,
                        Where = one.Where,
                        Target = one.Target,
                        Run = () => Jump(one.Target),
                    });
                }
            }
            return entries;
        }

        private IEnumerable<GotoEntry> Local(JObject answer)
        {
            if (answer["go"] is JObject go)
            {
                Place target = PlaceOf(go);
                yield return new GotoEntry("Объявление", KnownMonikers.GoToDeclaration) { Where = GotoEntry.ShortPlace((string)go["path"], target.Line), Target = target, Run = () => Jump(target) };
            }
        }

        private void AddTypes(List<GotoEntry> entries, JObject answer)
        {
            bool function = Icons.IsFunction((string)answer["symbol"]?["kind"]);
            if (answer["constructor"] is JObject constructor) // an object is made here
            {
                GotoEntry entry = GotoEntry.OfSymbol(package.Workspace, constructor, "Конструктор");
                entry.Run = () => Jump(entry.Target);
                entries.Add(entry);
            }
            foreach (string list in new[] { "types", "bases" })
            {
                string title = list == "bases" ? "Базовый класс" : function ? "Тип результата" : "Тип";
                foreach (JToken type in answer[list] ?? new JArray())
                {
                    GotoEntry entry = GotoEntry.OfSymbol(package.Workspace, type, title);
                    entry.Run = () => Jump(entry.Target);
                    entries.Add(entry);
                }
            }
        }

        private void AddRelations(List<GotoEntry> entries, Asked asked)
        {
            string kind = (string)asked.Answer["symbol"]?["kind"];
            bool local = (string)asked.Answer["means"] == "local";
            entries.Add(GotoEntry.Line());
            if (Icons.IsMethod(kind))
            {
                Add("Базовая функция", KnownMonikers.Overriding, ReferencesQuestion.Overridden);
                Add("Переопределения", KnownMonikers.Overridden, ReferencesQuestion.Overrides);
            }
            if (Icons.IsFunction(kind) || kind == "macro")
            {
                Add("Вызывающие", KnownMonikers.CallTo, ReferencesQuestion.Callers);
            }
            if (Icons.IsFunction(kind))
            {
                Add("Вызываемые", KnownMonikers.CallFrom, ReferencesQuestion.Callees);
            }
            if (Icons.IsClass(kind))
            {
                Add("Производные классы", KnownMonikers.Inheritance, ReferencesQuestion.Overrides);
                Add("Кто создаёт", KnownMonikers.NewItem, ReferencesQuestion.Callers);
            }
            if (Icons.IsValue(kind))
            {
                Add("Где меняется", KnownMonikers.Edit, ReferencesQuestion.Writes);
            }
            if (local)
            {
                Add("Все места", KnownMonikers.GoToReference, ReferencesQuestion.Uses);
            }
            entries.Add(new GotoEntry("Все использования...", KnownMonikers.GoToReference) { Where = "Shift+Alt+F", Run = () => ShowAll(asked, ReferencesQuestion.Uses) });

            void Add(string name, ImageMoniker icon, string relation) =>
                entries.Add(new GotoEntry(name, icon) { Load = cancel => RelatedAsync(asked, relation, cancel) });
        }

        private void ShowAll(Asked asked, string relation) => Run(() => ReferencesCommands.FindAsync(package, asked.Question.With(relation)));

        /// <summary>The first places of a relation, and a line for all of them.</summary>
        private async Task<GotoList> RelatedAsync(Asked asked, string relation, CancellationToken cancel)
        {
            JObject question = await asked.Question.ParametersAsync(package);
            question["relation"] = relation;
            question["limit"] = MostInMenu;
            JObject answer = await package.Workspace.AskAsync("editor/references", question, cancel);
            var entries = new List<GotoEntry>();
            foreach (JToken token in answer["places"] ?? new JArray())
            {
                ReferencePlace place = ReferencePlace.Read(token, (string)token["path"]);
                bool declares = place.Use == "override", calls = relation == ReferencesQuestion.Callees;
                // Of a call the function that is called; of an override the function; else the function around the place.
                bool isClass = Icons.IsClass(place.To?.Kind);
                string name = declares ? (isClass ? place.In : place.In + "::" + (string)token["to"]?["name"]) : calls && place.To != null ? place.To.Name : place.In ?? place.Code;
                var here = new Place(package.Workspace.FullPath(place.Path), place.Line, place.Column);
                Place target = calls && place.To != null ? new Place(package.Workspace.FullPath(place.To.Path), place.To.Line) : here;
                string where = calls && place.To != null ? GotoEntry.ShortPlace(place.To.Path, place.To.Line) : GotoEntry.ShortPlace(place.Path, place.Line);
                if (relation == ReferencesQuestion.Uses)
                {
                    name = place.Code;
                }
                if (calls && entries.Any(e => e.Name == name))
                {
                    continue; // called twice
                }
                entries.Add(new GotoEntry(name, Icons.OfKind(calls && place.To != null ? place.To.Kind : place.IsWrite ? "field" : declares && isClass ? "class" : "method"))
                {
                    Detail = place.Certainty == Certainty.Likely ? "(вероятно)" : place.Certainty == Certainty.ThroughBase ? "(через базовый класс)" : place.Certainty == Certainty.Unresolved ? "(неясно)" : null,
                    Where = where,
                    Target = target,
                    Run = () => Jump(target),
                });
            }
            int total = (int?)answer["total"] ?? 0;
            if (total > 1)
            {
                entries.Add(GotoEntry.Line());
                entries.Add(new GotoEntry("Показать все в окне ссылок", KnownMonikers.GoToReference) { Where = total.ToString("N0"), Run = () => ShowAll(asked, relation) });
            }
            return new GotoList { Entries = entries, Total = total };
        }

        private async Task<GotoList> CounterpartsAsync(string path, CancellationToken cancel)
        {
            JObject answer = await package.Workspace.AskAsync("editor/counterpart", new { path }, cancel);
            GotoEntry[] entries = (answer["files"] ?? new JArray()).Select(file =>
            {
                string found = (string)file["path"];
                int slash = found.LastIndexOf('/');
                var target = new Place(package.Workspace.FullPath(found), 1, 1);
                return new GotoEntry(found.Substring(slash + 1), Icons.OfFile(found)) { Where = slash > 0 ? found.Substring(0, slash) : "", Target = target, Run = () => Jump(target) };
            }).ToArray();
            return new GotoList { Entries = entries, Total = entries.Length };
        }
    }
}
