using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Shell;
using Newtonsoft.Json.Linq;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    internal enum SearchState
    {
        Running,
        Paused, // there are more places, but they are only loaded on demand
        Done,
        Stopped,
        Failed,
    }

    /// <summary>
    /// One question about references and the places that have come so far. Runs in the background, page after page: other
    /// questions get their turn in between. The window reads it on the UI thread.
    /// </summary>
    internal sealed class ReferencesSearch
    {
        private const int FirstPage = 500, Page = 10000;

        /// <summary>So many are loaded without being asked for: nobody reads more, and each page takes the server up to
        /// half a second.</summary>
        private const int LoadedByItself = 40000;
        private const int MostStarts = 3;

        private readonly CodeBasePackage package;
        private readonly object gate = new object();
        private readonly Dictionary<string, string> paths = new Dictionary<string, string>();
        private List<ReferencePlace> places = new List<ReferencePlace>();
        private List<ReferencePlace> declarations = new List<ReferencePlace>();
        private CancellationTokenSource running = new CancellationTokenSource();
        private int wanted = LoadedByItself;
        private int nextOffset;
        private string version;
        private bool projectLoaded; // all places in the game, before the others

        /// <summary>`meaning`: the answer of editor/goto for the same name, see ReferencesCommands.</summary>
        public ReferencesSearch(CodeBasePackage owner, ReferencesQuestion question, JObject meaning)
        {
            package = owner;
            Question = question;
            Meaning = meaning;
            Root = owner.Workspace.Root;
        }

        /// <summary>There is something new to be seen. Any thread.</summary>
        public event Action Changed;

        public ReferencesQuestion Question { get; }
        public JObject Meaning { get; private set; }
        public string Root { get; }

        /// <summary>The first page of the answer without its places: symbol, numbers, notes. Null until it has come.</summary>
        public JObject Head { get; private set; }

        /// <summary>For the report about a wrong answer.</summary>
        public LastAnswer Record { get; private set; }

        public SearchState State { get; private set; } = SearchState.Running;
        public string Error { get; private set; }

        /// <summary>The folder of the game project, "MyGame/"; null if there is none.</summary>
        public string ProjectFolder { get; private set; }

        public int Total => (int?)Head?["total"] ?? 0;
        public IReadOnlyList<KeyValuePair<string, string>> Relations => ReferencesQuestion.RelationsOf((string)Meaning["symbol"]?["kind"]);
        public bool IsLocal => (string)Meaning["means"] == "local";

        /// <summary>"AActor::Tick".</summary>
        public string Name => NameOf(Meaning);

        public string Title
        {
            get
            {
                string relation = Relations.FirstOrDefault(r => r.Key == Question.Relation).Value ?? Question.Relation;
                return $"{Name}: {char.ToLower(relation[0])}{relation.Substring(1)}" + (Head != null ? $" ({Total:N0})" : "");
            }
        }

        public static string NameOf(JObject meaning)
        {
            JToken symbol = meaning["symbol"];
            string scope = (string)symbol?["scope"];
            return (string.IsNullOrEmpty(scope) ? "" : scope + "::") + ((string)symbol?["name"] ?? (string)meaning["word"]);
        }

        /// <summary>What has come so far, declarations first. Any thread.</summary>
        public ReferencePlace[] Places()
        {
            lock (gate)
            {
                return declarations.Concat(places).ToArray();
            }
        }

        public int Loaded
        {
            get
            {
                lock (gate)
                {
                    return places.Count;
                }
            }
        }

        public string FullPath(string path) => Path.GetFullPath(Path.Combine(Root ?? "", path.Replace('/', '\\')));

        /// <summary>Starts, or goes on after a pause. Any thread.</summary>
        public void Start(bool all = false)
        {
            CancellationToken cancel;
            lock (gate)
            {
                running.Cancel();
                running = CancellationTokenSource.CreateLinkedTokenSource(package.DisposalToken);
                cancel = running.Token;
                wanted = all ? int.MaxValue : Math.Max(wanted, places.Count + LoadedByItself);
                State = SearchState.Running;
            }
            package.JoinableTaskFactory.RunAsync(() => Task.Run(() => RunAsync(cancel))).FileAndForget("codebase/references");
        }

        public void Stop()
        {
            lock (gate)
            {
                running.Cancel();
                State = State == SearchState.Running ? SearchState.Stopped : State;
            }
            Changed?.Invoke();
        }

        /// <summary>Forgets the places and asks once more, also what the name means.</summary>
        public void Repeat()
        {
            lock (gate)
            {
                running.Cancel();
                Forget();
                Error = null;
            }
            Start();
            Changed?.Invoke();
        }

        private void Forget()
        {
            places = new List<ReferencePlace>();
            nextOffset = 0;
            version = null;
            projectLoaded = false;
            Head = null;
        }

        private async Task RunAsync(CancellationToken cancel)
        {
            SearchState end = SearchState.Done;
            string error = null;
            var clock = System.Diagnostics.Stopwatch.StartNew();
            try
            {
                JObject question = await Question.ParametersAsync(package);
                if (Head == null)
                {
                    await BeginAsync(question, cancel);
                }
                question["relation"] = Question.Relation;
                for (int starts = 0; ;)
                {
                    if (Loaded >= wanted)
                    {
                        end = SearchState.Paused;
                        break;
                    }
                    question["offset"] = nextOffset;
                    question["limit"] = nextOffset == 0 ? FirstPage : Page;
                    JObject answer = await package.Workspace.AskAsync("editor/references", question, cancel);
                    if (!(answer["places"] is JArray))
                    {
                        throw new ServerErrorException(0, (string)answer["means"] == "symbol" ? "это новое имя, ссылки на него появятся, когда файл будет сохранён"
                                                                                              : Rows.WhyUnknown(answer));
                    }
                    if (version != null && (string)answer["version"] != version && ++starts < MostStarts)
                    {
                        lock (gate) // files have changed in between: these pages do not fit together
                        {
                            cancel.ThrowIfCancellationRequested();
                            Forget();
                        }
                        continue;
                    }
                    bool more = Take(answer, question, cancel);
                    Changed?.Invoke();
                    if (!more)
                    {
                        break;
                    }
                    if (Total > wanted && !projectLoaded && ProjectFolder != null)
                    {
                        await LoadProjectAsync((JObject)question.DeepClone(), cancel);
                    }
                }
            }
            catch (OperationCanceledException)
            {
                return; // whoever cancelled it has said what it is now
            }
            catch (Exception e)
            {
                end = SearchState.Failed;
                error = ServerText.Russian(e.Message);
                Log.Write("Ссылки: " + e.Message);
            }
            lock (gate)
            {
                if (cancel.IsCancellationRequested)
                {
                    return;
                }
                State = end;
                Error = error;
            }
            Log.Write($"{Title}: загружено {Loaded:N0} за {clock.ElapsedMilliseconds} мс");
            Changed?.Invoke();
        }

        /// <summary>Asks what the name means now: when a search is repeated, that and its declarations may have changed.</summary>
        private async Task BeginAsync(JObject question, CancellationToken cancel)
        {
            JObject state = await package.Workspace.AskAsync("editor/state", null, cancel);
            string uproject = (string)state["uproject"], root = ((string)state["root"] ?? "") + "/";
            if (uproject != null && uproject.StartsWith(root, StringComparison.OrdinalIgnoreCase) && uproject.LastIndexOf('/') > root.Length)
            {
                ProjectFolder = uproject.Substring(root.Length, uproject.LastIndexOf('/') + 1 - root.Length);
            }
            JObject meaning = await package.Workspace.AskAsync("editor/goto", question, cancel);
            string means = (string)meaning["means"];
            if (means != "symbol" && means != "local")
            {
                throw new ServerErrorException(0, Rows.WhyUnknown(meaning));
            }
            var found = new List<ReferencePlace>();
            foreach (string list in new[] { "definitions", "declarations" })
            {
                found.AddRange((meaning[list] ?? new JArray()).Select(s => ReferencePlace.ReadDeclaration(s, list == "definitions")));
            }
            lock (gate)
            {
                cancel.ThrowIfCancellationRequested();
                Meaning = meaning;
                declarations = found;
            }
        }

        /// <summary>There are too many to load all, and the engine comes first: the game must not be missing.</summary>
        private async Task LoadProjectAsync(JObject question, CancellationToken cancel)
        {
            question["below"] = ProjectFolder;
            question["limit"] = Page;
            var found = new List<ReferencePlace>();
            int offset = 0;
            do
            {
                question["offset"] = offset;
                JObject answer = await package.Workspace.AskAsync("editor/references", question, cancel);
                found.AddRange(Read(answer));
                offset = (int?)answer["next_offset"] ?? 0;
            } while (offset > 0 && found.Count < LoadedByItself);
            lock (gate)
            {
                cancel.ThrowIfCancellationRequested();
                if (offset == 0)
                {
                    places.RemoveAll(IsInProject);
                    places.AddRange(found);
                    projectLoaded = true;
                }
            }
            Changed?.Invoke();
        }

        private bool IsInProject(ReferencePlace place) => place.Path.StartsWith(ProjectFolder, StringComparison.OrdinalIgnoreCase);

        private List<ReferencePlace> Read(JObject answer)
        {
            var read = new List<ReferencePlace>();
            foreach (JToken place in answer["places"] as JArray ?? new JArray())
            {
                string path = (string)place["path"];
                if (!paths.TryGetValue(path, out string same)) // one text for all places of a file
                {
                    paths[path] = same = path;
                }
                read.Add(ReferencePlace.Read(place, same));
            }
            return read;
        }

        private bool Take(JObject answer, JObject question, CancellationToken cancel)
        {
            List<ReferencePlace> read = Read(answer);
            if (projectLoaded)
            {
                read.RemoveAll(IsInProject);
            }
            lock (gate)
            {
                cancel.ThrowIfCancellationRequested();
                places.AddRange(read);
                nextOffset = (int?)answer["next_offset"] ?? 0;
                version = (string)answer["version"];
                if (Head == null)
                {
                    Record = new LastAnswer("editor/references", question, answer, Question.Place, Question.Code);
                    LastAnswer.Current = Record;
                    Head = (JObject)answer.DeepClone();
                    Head.Remove("places");
                }
                return nextOffset > 0;
            }
        }
    }
}
