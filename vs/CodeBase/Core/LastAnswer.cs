using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Shell;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>
    /// A question that the user has asked, with the answer of the server: for the command that reports a wrong answer, and
    /// to show what an agent would have got.
    /// </summary>
    internal sealed class LastAnswer
    {
        private const int MostPlaces = 300, LinesAround = 6;

        public LastAnswer(string method, JObject question, JObject answer, Place place, string code)
        {
            Method = method;
            Question = (JObject)question.DeepClone();
            if ((string)Question["text"] is string text)
            {
                Question["text"] = $"<несохранённый текст файла, {text.Length} знаков>";
            }
            Answer = answer;
            Place = place;
            Code = code;
            Time = DateTime.Now;
        }

        /// <summary>The last one, whatever command it was. Set by the commands that ask about a name.</summary>
        public static LastAnswer Current { get; set; }

        public string Method { get; }
        public JObject Question { get; }
        public JObject Answer { get; }
        public Place Place { get; }
        public string Code { get; }
        public DateTime Time { get; }

        /// <summary>The same question as an agent would ask it, and the answer; null if nobody has asked yet.</summary>
        public AgentAnswer Agent { get; set; }

        /// <summary>Question and answer as they went over the connection, for people: each place on a line of its own.</summary>
        public string Text()
        {
            var text = new StringBuilder();
            text.AppendLine(Method + " " + Question.ToString(Formatting.None)).AppendLine();
            var head = new JObject(Answer.Properties().Where(p => !(p.Value is JArray)));
            text.AppendLine(head.ToString(Formatting.Indented));
            foreach (JProperty list in Answer.Properties().Where(p => p.Value is JArray))
            {
                var all = (JArray)list.Value;
                text.AppendLine().AppendLine($"{list.Name}: {all.Count}");
                foreach (JToken one in all.Take(MostPlaces))
                {
                    text.AppendLine("  " + one.ToString(Formatting.None));
                }
                if (all.Count > MostPlaces)
                {
                    text.AppendLine($"  ... ещё {all.Count - MostPlaces}");
                }
            }
            return text.ToString();
        }

        /// <summary>Writes the report into the folder of the index and gives its path. Not on the UI thread.</summary>
        public async Task<string> WriteReportAsync(CodeBasePackage package)
        {
            Workspace workspace = package.Workspace;
            var text = new StringBuilder();
            text.AppendLine("Ошибка в ответе CodeBase").AppendLine();
            text.AppendLine("Что не так: ").AppendLine().AppendLine("Как должно быть: ").AppendLine();
            text.AppendLine("==== Место ====").AppendLine(Place.ToString());
            AppendSource(text);
            text.AppendLine().AppendLine($"==== Вопрос и ответ, {Time:yyyy-MM-dd HH:mm:ss} ====").AppendLine(Text());
            if (Agent != null)
            {
                text.AppendLine("==== То же для агента ====").AppendLine(Agent.Request).AppendLine().AppendLine(Agent.Text);
            }
            text.AppendLine("==== Версии ====");
            text.AppendLine($"расширение от {File.GetLastWriteTime(typeof(LastAnswer).Assembly.Location):yyyy-MM-dd HH:mm:ss}");
            string exe = workspace.Server.Exe;
            if (exe != null && File.Exists(exe))
            {
                var file = new FileInfo(exe);
                text.AppendLine($"сервер {workspace.Server.Version}, {file.LastWriteTime:yyyy-MM-dd HH:mm:ss}, {file.Length} байт, {exe}");
            }
            try
            {
                text.AppendLine("индекс " + (await workspace.AskAsync("editor/state", null, package.DisposalToken)).ToString(Formatting.None));
            }
            catch (Exception e) when (e is NotReadyException || e is ServerGoneException || e is ServerErrorException)
            {
                text.AppendLine("индекс: " + e.Message);
            }
            string folder = Path.Combine(workspace.CacheFolder ?? Path.GetTempPath(), "reports");
            Directory.CreateDirectory(folder);
            string word = new string(((string)Answer["word"] ?? (string)Answer["symbol"]?["name"] ?? "").Where(char.IsLetterOrDigit).Take(40).ToArray());
            string path = Path.Combine(folder, $"{DateTime.Now:yyyy-MM-dd_HHmmss}_{word}.txt");
            File.WriteAllText(path, WithWindowsLines(text.ToString()), new UTF8Encoding(true));
            return path;
        }

        /// <summary>The server ends lines with \n; Visual Studio asks what to do with a file that has both kinds.</summary>
        public static string WithWindowsLines(string text) => text.Replace("\r\n", "\n").Replace("\n", "\r\n");

        /// <summary>The lines around the place, as they are on the disk. The line itself may have been edited.</summary>
        private void AppendSource(StringBuilder text)
        {
            text.AppendLine("Строка в редакторе: " + Code);
            try
            {
                IEnumerable<string> lines = File.ReadLines(Place.Path).Skip(Math.Max(0, Place.Line - 1 - LinesAround)).Take(2 * LinesAround + 1);
                int number = Math.Max(1, Place.Line - LinesAround);
                foreach (string line in lines)
                {
                    text.AppendLine($"{(number == Place.Line ? ">" : " ")}{number,6}  {line}");
                    number++;
                }
            }
            catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
            {
                text.AppendLine(e.Message);
            }
        }
    }

    /// <summary>What the tool find_references answers.</summary>
    internal sealed class AgentAnswer
    {
        public string Request { get; private set; }
        public string Text { get; private set; }

        /// <summary>One line: what an agent would have got.</summary>
        public string Summary { get; private set; }

        /// <summary>Asks by name, as agents do: they do not see where the caret is. Null for a name that they cannot ask
        /// for.</summary>
        public static async Task<AgentAnswer> AskAsync(CodeBasePackage package, JObject meaning, string relation, System.Threading.CancellationToken cancel)
        {
            if ((string)meaning["means"] == "local")
            {
                return new AgentAnswer { Request = "", Text = "", Summary = "Агент: о локальных именах не спрашивает" };
            }
            JObject state = await package.Workspace.AskAsync("editor/state", null, cancel);
            var arguments = new JObject { ["name"] = ReferencesSearch.NameOf(meaning), ["project"] = (string)state["project"] };
            if (relation != ReferencesQuestion.Uses)
            {
                arguments["relation"] = relation;
            }
            JObject answer = await package.Workspace.AskAsync("tools/call", new JObject { ["name"] = "find_references", ["arguments"] = arguments }, cancel);
            string text = string.Join("\n", (answer["content"] ?? new JArray()).Select(part => (string)part["text"]));
            string request = "find_references " + arguments.ToString(Formatting.None);
            return new AgentAnswer { Request = request, Text = text, Summary = Shorten(text, (bool?)answer["isError"] == true) };
        }

        private static string Shorten(string text, bool failed)
        {
            var head = new Dictionary<string, string>();
            foreach (string line in text.Split('\n').Take(40))
            {
                int colon = line.IndexOf(": ", StringComparison.Ordinal);
                if (colon > 0 && line[0] != ' ' && !head.ContainsKey(line.Substring(0, colon)))
                {
                    head[line.Substring(0, colon)] = line.Substring(colon + 2).Trim('"');
                }
            }
            string size = $"{Encoding.UTF8.GetByteCount(text) / 1024.0:0.0} КБ";
            string what = failed                                       ? "ошибка: " + text.Split('\n')[0]
                          : head.TryGetValue("ambiguous", out string a) ? "неоднозначно, символов " + a
                          : head.TryGetValue("total", out string total) ? $"всего {total}, показано {Shown(head, total)}, {size}"
                                                                        : size;
            return "Агент: " + what;
        }

        /// <summary>"1-100 of 330"; without that line all but the unresolved places, which are only counted.</summary>
        private static string Shown(Dictionary<string, string> head, string total)
        {
            if (head.TryGetValue("shown", out string shown))
            {
                return shown.Replace(" of ", " из ");
            }
            return head.TryGetValue("unresolved", out string unresolved) && int.TryParse(unresolved, out int not) && int.TryParse(total, out int all)
                       ? (all - not).ToString() : total;
        }
    }
}
