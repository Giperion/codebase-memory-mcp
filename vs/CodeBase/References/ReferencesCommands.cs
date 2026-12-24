using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Shell;
using Newtonsoft.Json.Linq;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>Find References, and what is done with an answer afterwards.</summary>
    internal static class ReferencesCommands
    {
        /// <summary>The name at the caret.</summary>
        public static async Task FindAtCaretAsync(CodeBasePackage package)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            ReferencesQuestion question = ReferencesQuestion.AtCaret();
            if (question != null)
            {
                await FindAsync(package, question);
            }
        }

        /// <summary>
        /// Asks first what the name means. If that is not sure the user chooses: an answer about another symbol of the same
        /// name would look like a good one. Any thread; for the exceptions see Workspace.AskAsync().
        /// </summary>
        public static async Task FindAsync(CodeBasePackage package, ReferencesQuestion question)
        {
            JObject parameters = await question.ParametersAsync(package);
            JObject meaning = await package.Workspace.AskAsync("editor/goto", parameters, package.DisposalToken);
            string means = (string)meaning["means"];
            LastAnswer.Current = new LastAnswer("editor/goto", parameters, meaning, question.Place, question.Code);
            bool sure = means == "local" || (means == "symbol" && (string)meaning["certainty"] != "likely");
            if (!sure)
            {
                List<GotoEntry> choice = Candidates(package, meaning, question.Relation);
                if (choice.Count > 1 || (choice.Count == 1 && means != "symbol"))
                {
                    choice.Insert(0, GotoEntry.Title((string)meaning["word"] + (means == "symbol" ? ": что имелось в виду?" : ": " + Rows.Why(meaning) + ". Что искать?")));
                    await GotoMenu.OpenAtCaretAsync(package, choice);
                    return;
                }
            }
            if (means != "symbol" && means != "local")
            {
                throw new ServerErrorException(0, Rows.WhyUnknown(meaning));
            }
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            ReferencesWindow window = await ShowWindowAsync(package);
            window.Find(new ReferencesSearch(package, question, meaning));
        }

        /// <summary>The window with the last results.</summary>
        public static async Task ShowLastAsync(CodeBasePackage package)
        {
            ReferencesWindow window = await ShowWindowAsync(package);
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            window.FocusList();
        }

        private static async Task<ReferencesWindow> ShowWindowAsync(CodeBasePackage package) =>
            (ReferencesWindow)await package.ShowToolWindowAsync(typeof(ReferencesWindow), 0, true, package.DisposalToken);

        /// <summary>Each symbol once, the definition rather than a declaration; the first one is what the server would
        /// take.</summary>
        private static List<GotoEntry> Candidates(CodeBasePackage package, JObject meaning, string relation)
        {
            var all = new[] { "definitions", "declarations", "candidates" }.SelectMany(list => meaning[list] ?? new JArray());
            return all.GroupBy(s => (string)s["scope"] + "::" + (string)s["name"] + (Icons.IsFunction((string)s["kind"]) ? "()" : ""))
                .SelectMany(group =>
                {
                    // Of one function the declaration in the class and the definition; but two classes with one name are two.
                    JToken[] definitions = group.Where(s => (s["flags"] ?? new JArray()).Any(f => (string)f == "definition")).ToArray();
                    return definitions.Length > 0 && !Icons.IsFunction((string)definitions[0]["kind"])
                               ? definitions.GroupBy(s => (string)s["path"] + s["line"]).Select(g => g.First())
                               : (definitions.Length > 0 ? definitions : group.ToArray()).Take(1);
                })
                .Select(s =>
                {
                    GotoEntry entry = GotoEntry.OfSymbol(package.Workspace, s);
                    var question = new ReferencesQuestion(entry.Target, (string)s["name"], (string)s["code"], relation);
                    entry.Run = () => package.JoinableTaskFactory.RunAsync(() => GuardAsync(package, () => FindChosenAsync(package, question)))
                                          .FileAndForget("codebase/references");
                    return entry;
                })
                .ToList();
        }

        /// <summary>Somebody has chosen: no second question, even if the place is not quite sure.</summary>
        private static async Task FindChosenAsync(CodeBasePackage package, ReferencesQuestion question)
        {
            JObject meaning = await package.Workspace.AskAsync("editor/goto", await question.ParametersAsync(package), package.DisposalToken);
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            ReferencesWindow window = await ShowWindowAsync(package);
            window.Find(new ReferencesSearch(package, question, meaning));
        }

        /// <summary>For what is not started by a command of Visual Studio: errors go to the status bar.</summary>
        public static async Task GuardAsync(CodeBasePackage package, Func<Task> run)
        {
            try
            {
                await run();
            }
            catch (OperationCanceledException)
            {
            }
            catch (Exception e)
            {
                if (e is NotReadyException || e is ServerGoneException || e is ServerErrorException)
                {
                    Log.Write(e.Message);
                }
                else
                {
                    Log.Write("Команда не выполнена", e);
                }
                package.StatusBar.Show("CodeBase: " + e.Message);
            }
        }

        /// <summary>Writes the last question with its answer to a file and opens it.</summary>
        public static Task ReportAsync(CodeBasePackage package) => ReportAsync(package, LastAnswer.Current);

        public static Task ReportAsync(CodeBasePackage package, LastAnswer answer) => GuardAsync(package, async () =>
        {
            if (answer == null)
            {
                throw new NotReadyException("ещё ни о чём не спрашивали: сначала найдите ссылки или перейдите к определению");
            }
            string path = await Task.Run(() => answer.WriteReportAsync(package));
            Log.Write("Отчёт об ошибке ответа: " + path);
            await package.Navigator.JumpAsync(new Place(path, 3, "Что не так: ".Length + 1));
        });

        /// <summary>The question of an agent and what it got; or question and answer of the editor.</summary>
        public static Task CopyAnswerAsync(CodeBasePackage package) => GuardAsync(package, async () =>
        {
            LastAnswer last = LastAnswer.Current;
            if (last == null)
            {
                throw new NotReadyException("ещё ни о чём не спрашивали");
            }
            string text = last.Text() + (last.Agent != null && last.Agent.Request != "" ? "\r\n" + last.Agent.Request + "\r\n\r\n" + last.Agent.Text : "");
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            Copy(package, text);
        });

        /// <summary>UI thread. Another program can hold the clipboard for a moment.</summary>
        public static void Copy(CodeBasePackage package, string text)
        {
            if (string.IsNullOrEmpty(text))
            {
                return;
            }
            try
            {
                System.Windows.Forms.Clipboard.SetDataObject(LastAnswer.WithWindowsLines(text), true, 5, 20);
                package.StatusBar.Show("CodeBase: скопировано");
            }
            catch (System.Runtime.InteropServices.ExternalException)
            {
                package.StatusBar.Show("CodeBase: буфер обмена занят другой программой");
            }
        }
    }
}
