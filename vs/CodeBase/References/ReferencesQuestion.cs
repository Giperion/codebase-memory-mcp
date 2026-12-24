using System.Collections.Generic;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Text;
using Microsoft.VisualStudio.Threading;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>What was asked: a name at a place, and what about it. Can be asked again after the file was edited.</summary>
    internal sealed class ReferencesQuestion
    {
        public const string Uses = "uses", Writes = "writes", Callers = "callers", Callees = "callees", Overrides = "overrides",
                            Overridden = "overridden";

        /// <summary>What can be asked about a kind of symbol, with the names for the user.</summary>
        public static IReadOnlyList<KeyValuePair<string, string>> RelationsOf(string kind)
        {
            var all = new List<KeyValuePair<string, string>>();
            Add(Uses, "Все использования");
            if (Icons.IsFunction(kind))
            {
                Add(Callers, "Кто вызывает");
                Add(Callees, "Что вызывает сама");
            }
            if (Icons.IsMethod(kind))
            {
                Add(Overrides, "Кто переопределяет");
                Add(Overridden, "Что переопределяет");
            }
            if (Icons.IsClass(kind))
            {
                Add(Callers, "Кто создаёт");
                Add(Overrides, "Производные классы");
            }
            if (Icons.IsValue(kind))
            {
                Add(Writes, "Где меняется");
            }
            if (kind == "macro")
            {
                Add(Callers, "Кто вызывает");
            }
            return all;

            void Add(string relation, string name) => all.Add(new KeyValuePair<string, string>(relation, name));
        }

        /// <summary>`name`: null if the column of the place says it. `code`: the text of the line, to find it again.</summary>
        public ReferencesQuestion(Place place, string name, string code, string relation = Uses)
        {
            Place = place;
            Name = name;
            Code = code?.Trim();
            Relation = relation;
        }

        public Place Place { get; }
        public string Name { get; }
        public string Code { get; }
        public string Relation { get; }

        /// <summary>The name at the caret of the active editor; null if there is none. UI thread.</summary>
        public static ReferencesQuestion AtCaret()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Place place = EditorContext.Get()?.Place;
            if (place == null)
            {
                return null;
            }
            ITextSnapshot text = OpenText.Find(place.Path, out _);
            string code = text != null && place.Line <= text.LineCount ? text.GetLineFromLineNumber(place.Line - 1).GetText() : null;
            return new ReferencesQuestion(place, null, code);
        }

        public ReferencesQuestion With(string relation) => new ReferencesQuestion(Place, Name, Code, relation);

        /// <summary>For editor/goto and editor/references. With the text of the file if it is not saved. Any thread.</summary>
        public async Task<JObject> ParametersAsync(AsyncPackage package)
        {
            Place now = await OpenText.FindAgainAsync(package, Place, Code);
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            ITextSnapshot text = OpenText.Find(now.Path, out bool unsaved);
            await TaskScheduler.Default;
            var question = new JObject { ["path"] = now.Path, ["line"] = now.Line };
            if (Name != null)
            {
                question["name"] = Name;
            }
            else
            {
                question["column"] = now.Column;
            }
            if (unsaved)
            {
                question["text"] = text.GetText();
            }
            return question;
        }
    }
}
