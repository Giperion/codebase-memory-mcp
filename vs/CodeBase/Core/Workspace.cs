using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Microsoft.VisualStudio.Threading;
using Newtonsoft.Json.Linq;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>
    /// The open solution and its index. When a solution is opened the index is looked for, built if there is none, and
    /// the user told so. Everything that takes time is done in the background.
    /// </summary>
    internal sealed class Workspace : IVsSolutionEvents, IVsSolutionEvents7, IDisposable
    {
        private const int PollMs = 500;
        private readonly AsyncPackage package;
        private readonly StatusBar statusBar;
        private IVsSolution solution;
        private uint cookie;
        private CancellationTokenSource opening = new CancellationTokenSource();

        public Workspace(AsyncPackage owner, Settings settings, StatusBar bar)
        {
            package = owner;
            Settings = settings;
            statusBar = bar;
            Server.Crashed += () => statusBar.Show("CodeBase: сервер упал, со следующим вопросом запустится заново");
        }

        public Server Server { get; } = new Server();
        public Settings Settings { get; }

        /// <summary>The solution file or the open folder; null if there is none.</summary>
        public string Solution { get; private set; }

        /// <summary>The folder that is indexed, once that is known.</summary>
        public string Root { get; private set; }

        /// <summary>Belongs to a game project of Unreal; else no file is told to be of an engine.</summary>
        public bool HasGame { get; private set; }

        /// <summary>Where the index is.</summary>
        public string CacheFolder { get; private set; }

        /// <summary>Why there are no answers now, in words for the user; null if there can be.</summary>
        public string NotReady { get; private set; } = "Решение не открыто";

        public async Task StartAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (await package.GetServiceAsync(typeof(SVsSolution)) is IVsSolution found)
            {
                await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                solution = found;
                ErrorHandler.ThrowOnFailure(solution.AdviseSolutionEvents(this, out cookie));
                Open(); // the package may come later than the solution
            }
        }

        /// <summary>An answer's path, as Windows wants it.</summary>
        public string FullPath(string path) => Path.GetFullPath(Path.Combine(Root ?? "", path.Replace('/', '\\')));

        /// <summary>Opens the solution once more, after a change of the settings or on demand. `index`: build the index in
        /// any case.</summary>
        public void Reopen(bool index)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Close();
            Open(index);
        }

        /// <summary>Asks the server about the open solution; see Server.CallAsync() for the exceptions.</summary>
        public async Task<JObject> AskAsync(string method, object parameters, CancellationToken cancel)
        {
            if (NotReady != null)
            {
                throw new NotReadyException(NotReady);
            }
            return await Server.CallAsync(method, parameters, cancel).ConfigureAwait(false) as JObject
                   ?? throw new ServerErrorException(0, method + ": пустой ответ");
        }

        public void Dispose()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            opening.Cancel();
            if (solution != null && cookie != 0)
            {
                solution.UnadviseSolutionEvents(cookie);
                cookie = 0;
            }
            Server.Dispose();
        }

        private void Open(bool index = false)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (ErrorHandler.Failed(solution.GetSolutionInfo(out string folder, out string file, out _)) || string.IsNullOrEmpty(folder))
            {
                return;
            }
            string path = string.IsNullOrEmpty(file) ? folder.TrimEnd('\\') : file;
            if (string.Equals(path, Solution, StringComparison.OrdinalIgnoreCase))
            {
                return; // told twice
            }
            Solution = path;
            NotReady = "Индекс ещё не готов";
            string startup = StartupProject();
            SolutionSettings settings = Settings.Load(path);
            string exe = Settings.ServerExe, cache = Settings.CacheFolder;
            CancellationToken cancel = opening.Token;
            package.JoinableTaskFactory.RunAsync(async () =>
            {
                try
                {
                    await TaskScheduler.Default;
                    await FindIndexAsync(path, folder, startup, settings, exe, cache, index, cancel);
                }
                catch (OperationCanceledException) when (cancel.IsCancellationRequested)
                {
                    // Closed.
                }
                catch (Exception e)
                {
                    NotReady = "Индекса нет: " + e.Message;
                    if (e is ServerGoneException || e is ServerErrorException || e is IOException)
                    {
                        Log.Write(NotReady);
                    }
                    else
                    {
                        Log.Write(NotReady, e);
                    }
                    statusBar.Show("CodeBase: " + e.Message);
                }
            }).FileAndForget("codebase/open");
        }

        private void Close()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            opening.Cancel();
            opening = new CancellationTokenSource();
            if (Solution != null)
            {
                Log.Write("Решение закрыто: " + Solution);
            }
            Solution = null;
            Root = null;
            NotReady = "Решение не открыто";
            Server.Configure(null, null); // it has more than a gigabyte in memory
        }

        private async Task FindIndexAsync(string path, string folder, string startup, SolutionSettings settings, string exe,
                                          string cache, bool index, CancellationToken cancel)
        {
            Log.Write("Решение открыто: " + path);
            string root = settings.Root != "" ? Path.GetFullPath(settings.Root) : SourceTree.FindRoot(folder);
            if (!Directory.Exists(root))
            {
                throw new DirectoryNotFoundException("нет папки " + root);
            }
            root = root.Length > 3 ? root.TrimEnd('\\') : root;
            exe = exe != "" ? exe : Settings.DefaultServerExe;
            cache = cache != "" ? Path.GetFullPath(cache) : Settings.DefaultCacheFolder(root);
            cancel.ThrowIfCancellationRequested();
            Server.Configure(exe, cache);
            Root = root;
            CacheFolder = cache;

            JObject state = await Server.OpenAsync(new JObject { ["path"] = root }, cancel);
            bool exists = (string)state["state"] != "missing" && IsSamePath((string)state["root"], root);
            if (exists && settings.Uproject != "" && !IsUproject(settings.Uproject, (string)state["uproject"]))
            {
                index = true;
            }
            if (!exists || index)
            {
                string uproject = settings.Uproject;
                if (uproject == "" && !exists)
                {
                    uproject = SourceTree.FindUproject(folder, root, startup, Path.GetFileNameWithoutExtension(path)) ?? "";
                }
                state = await BuildAsync(root, uproject, settings.ThirdParty, cache, exists, cancel);
            }
            HasGame = (string)state["uproject"] != null;
            NotReady = null;
            string ready = $"CodeBase: индекс готов, файлов {state["files"]:N0}, символов {state["symbols"]:N0}";
            Log.Write($"{ready}; корень {root}, проект {(string)state["uproject"] ?? "—"}, индекс в {cache}");
            statusBar.Show(ready);
        }

        private async Task<JObject> BuildAsync(string root, string uproject, string thirdParty, string cache, bool exists,
                                               CancellationToken cancel)
        {
            Log.Write($"Строю индекс: {root}; проект {(uproject != "" ? uproject : "выберет сервер")}; "
                      + $"сторонний код {(thirdParty != "" ? thirdParty : "как раньше, вначале used")}; пишу в {cache}");
            if (!exists)
            {
                await InfoBar.ShowAsync(package, $"CodeBase: новый индекс папки {root}, хранится в {cache}.",
                                        "Параметры...", CodeBasePackage.ShowOptions);
            }
            var question = new JObject { ["root"] = root };
            if (uproject != "")
            {
                question["uproject"] = uproject;
            }
            if (thirdParty != "")
            {
                question["third_party"] = thirdParty;
            }
            DateTime start = DateTime.UtcNow;
            var state = (JObject)await Server.CallAsync("editor/index", question, cancel);
            // The server that comes after a crash has to know the project, too.
            using (await statusBar.StartAsync(cancel))
            {
                while ((string)state["state"] == "indexing")
                {
                    statusBar.Show($"CodeBase: строю индекс {root}, {(DateTime.UtcNow - start).TotalSeconds:0} с");
                    await Task.Delay(PollMs, cancel);
                    state = (JObject)await Server.CallAsync("editor/state", null, cancel);
                }
            }
            if ((string)state["problem"] is string problem)
            {
                throw new ServerErrorException(ServerErrorException.NoProject, problem);
            }
            state = await Server.OpenAsync(new JObject { ["path"] = root }, cancel);
            if ((string)state["state"] == "missing")
            {
                throw new ServerErrorException(ServerErrorException.NoProject, "сервер не построил индекс, см. журнал");
            }
            Log.Write($"Индекс построен за {(DateTime.UtcNow - start).TotalSeconds:0.0} с");
            return state;
        }

        private string StartupProject()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            try
            {
                var dte = Package.GetGlobalService(typeof(EnvDTE.DTE)) as EnvDTE.DTE;
                return dte?.Solution?.SolutionBuild?.StartupProjects is Array names && names.Length > 0
                           ? Path.GetFileNameWithoutExtension((string)names.GetValue(0))
                           : null;
            }
            catch (Exception e) when (e is System.Runtime.InteropServices.COMException || e is NotImplementedException
                                      || e is ArgumentException)
            {
                return null; // there is none yet
            }
        }

        private static bool IsSamePath(string a, string b) =>
            a != null && string.Equals(Path.GetFullPath(a).TrimEnd('\\'), Path.GetFullPath(b).TrimEnd('\\'),
                                       StringComparison.OrdinalIgnoreCase);

        private static bool IsUproject(string wanted, string used) =>
            wanted == "none" ? used == null : wanted == "auto" || IsSamePath(used, wanted);

        int IVsSolutionEvents.OnAfterOpenSolution(object pUnkReserved, int fNewSolution)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Open();
            return VSConstants.S_OK;
        }

        int IVsSolutionEvents.OnAfterCloseSolution(object pUnkReserved)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Close();
            return VSConstants.S_OK;
        }

        void IVsSolutionEvents7.OnAfterOpenFolder(string folderPath)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Open();
        }

        void IVsSolutionEvents7.OnAfterCloseFolder(string folderPath)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Close();
        }

        int IVsSolutionEvents.OnAfterOpenProject(IVsHierarchy pHierarchy, int fAdded) => VSConstants.S_OK;
        int IVsSolutionEvents.OnQueryCloseProject(IVsHierarchy pHierarchy, int fRemoving, ref int pfCancel) => VSConstants.S_OK;
        int IVsSolutionEvents.OnBeforeCloseProject(IVsHierarchy pHierarchy, int fRemoved) => VSConstants.S_OK;
        int IVsSolutionEvents.OnAfterLoadProject(IVsHierarchy pStubHierarchy, IVsHierarchy pRealHierarchy) => VSConstants.S_OK;
        int IVsSolutionEvents.OnQueryUnloadProject(IVsHierarchy pRealHierarchy, ref int pfCancel) => VSConstants.S_OK;
        int IVsSolutionEvents.OnBeforeUnloadProject(IVsHierarchy pRealHierarchy, IVsHierarchy pStubHierarchy) => VSConstants.S_OK;
        int IVsSolutionEvents.OnQueryCloseSolution(object pUnkReserved, ref int pfCancel) => VSConstants.S_OK;
        int IVsSolutionEvents.OnBeforeCloseSolution(object pUnkReserved) => VSConstants.S_OK;
        void IVsSolutionEvents7.OnBeforeCloseFolder(string folderPath)
        {
        }
        void IVsSolutionEvents7.OnQueryCloseFolder(string folderPath, ref int pfCancel)
        {
        }
        void IVsSolutionEvents7.OnAfterLoadAllDeferredProjects()
        {
        }
    }

    /// <summary>There is no index to ask yet; the message is for the user.</summary>
    internal sealed class NotReadyException : Exception
    {
        public NotReadyException(string message) : base(message)
        {
        }
    }
}
